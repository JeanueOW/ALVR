#include "FrameGeneration.h"
#include "ContextLock.h"
#include "VideoEncoder.h"
#include "alvr_server/IDRScheduler.h"
#include "alvr_server/Logger.h"
#include "lsfg/clock.hpp"
#include "lsfg/core.hpp"
#include "lsfg/pacer.hpp"
#include "lsfg/steam.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <future>
#include <optional>
#include <utility>
#include <winternl.h>

#include <d3dkmthk.h>

#pragma comment(lib, "gdi32.lib")

using namespace std::chrono_literals;

namespace {
using Config = FfiFrameGenerationConfig;
using Matrix = vr::HmdMatrix34_t;

bool SameOptions(const Config& a, const Config& b) {
    const bool fxfg = lsfg::is_fxfg(static_cast<lsfg::Algorithm>(a.algorithm));
    return a.enabled == b.enabled && a.algorithm == b.algorithm && a.adaptive == b.adaptive
        && a.multiplier == b.multiplier && a.targetFps == b.targetFps
        && a.uiDetection == b.uiDetection && a.syncInterval == b.syncInterval
        && a.maxFrameLatency == b.maxFrameLatency && a.baseFpsLimit == b.baseFpsLimit
        && a.queueTarget == b.queueTarget && a.gpuQueuedFrames == b.gpuQueuedFrames
        && a.hdr == b.hdr
        && (fxfg
            || (a.flowScale == b.flowScale && a.uiThreshold == b.uiThreshold
                && strcmp(a.dllPath, b.dllPath) == 0));
}

bool HotkeyDown(const Config& config) {
    auto down = [](int key) { return (GetAsyncKeyState(key) & 0x8000) != 0; };
    if (!config.toggleKey || !down(config.toggleKey))
        return false;
    unsigned modifiers = down(VK_CONTROL) | down(VK_MENU) << 1 | down(VK_SHIFT) << 2
        | (down(VK_LWIN) || down(VK_RWIN)) << 3;
    return modifiers == config.toggleModifiers;
}

void Check(HRESULT hr, const char* reason) {
    if (FAILED(hr))
        throw lsfg::Status { hr, reason };
}
void Check(lsfg::Status status) {
    if (!status)
        throw status;
}

struct Views {
    vr::HmdRect2_t proj[2];
    Matrix eye[2];
};

struct WarpConstants {
    struct Eye {
        DirectX::XMFLOAT3X4 rotation;
        vr::HmdRect2_t tangents;
        float oldShift[2], newShift[2];
    } eyes[2];
    float eyeSize[2], ratio[2], center[2], edge[2];
    unsigned detectUI, linearInput, foveated, padding;
};
static_assert(sizeof(WarpConstants) == 208);

struct ComposeConstants {
    float size[2], phase, flowScale;
    unsigned linearInput, packedFlow, padding[2];
};
static_assert(sizeof(ComposeConstants) == 32);

DirectX::XMMATRIX Rotation(const Matrix& pose) {
    using namespace DirectX;
    const auto& r = pose.m;
    // A compositor may supply an empty eye transform for a parallel display.
    if (r[0][0] == 0 && r[0][1] == 0 && r[0][2] == 0)
        return XMMatrixIdentity();
    return XMMatrixSet(
        r[0][0],
        r[0][1],
        r[0][2],
        0,
        r[1][0],
        r[1][1],
        r[1][2],
        0,
        r[2][0],
        r[2][1],
        r[2][2],
        0,
        0,
        0,
        0,
        1
    );
}

struct Image {
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11ShaderResourceView> input, output;
    ComPtr<ID3D11UnorderedAccessView> uav;
    Matrix pose { };
    FfiFoveatedEncodingParams params { };
    uint64_t timestamp = 0;
    double arrival = 0;
    double refresh = 0; // The game started this frame then.

    Image(ID3D11Device* device, D3D11_TEXTURE2D_DESC desc, bool writable) {
        const bool srgb = desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        if (srgb)
            desc.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
        if (writable && desc.Format == DXGI_FORMAT_R16G16B16A16_UNORM)
            desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | (writable ? D3D11_BIND_UNORDERED_ACCESS : 0);
        desc.MiscFlags = 0;
        Check(device->CreateTexture2D(&desc, nullptr, &texture), "Cannot allocate frame texture");
        D3D11_SHADER_RESOURCE_VIEW_DESC view { };
        view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        view.Texture2D.MipLevels = 1;
        view.Format = srgb ? DXGI_FORMAT_R8G8B8A8_UNORM : desc.Format;
        Check(
            device->CreateShaderResourceView(texture.Get(), &view, &input), "Cannot create RGB view"
        );
        if (writable) {
            D3D11_UNORDERED_ACCESS_VIEW_DESC target { };
            target.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
            target.Format = view.Format;
            Check(
                device->CreateUnorderedAccessView(texture.Get(), &target, &uav),
                "Cannot create interpolation target"
            );
        }
        if (srgb) {
            view.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
            Check(
                device->CreateShaderResourceView(texture.Get(), &view, &output),
                "Cannot create sRGB view"
            );
        } else
            output = input;
    }
};

// Takes the time until the GPU has finished a frame. The encoder thread is usually busy then.
struct Stopwatch {
    lsfg::Event finished;
    double begin = 0;
    std::atomic<double> cost = 0;
    std::atomic<bool> running = false;
    PTP_WAIT wait = CreateThreadpoolWait(
        [](PTP_CALLBACK_INSTANCE, void* self, PTP_WAIT, TP_WAIT_RESULT) {
            auto& watch = *static_cast<Stopwatch*>(self);
            watch.cost = lsfg::now() - watch.begin;
            watch.running = false;
        },
        this,
        nullptr
    );

    ~Stopwatch() {
        if (wait) {
            SetThreadpoolWait(wait, nullptr, nullptr);
            WaitForThreadpoolWaitCallbacks(wait, TRUE);
            CloseThreadpoolWait(wait);
        }
    }

    void Start(ID3D11Fence* fence, uint64_t value, double time) {
        // Frames overlap on a busy GPU. The older one is still being timed then.
        if (!wait || running.exchange(true))
            return;
        begin = time;
        SetThreadpoolWait(wait, finished.value, nullptr);
        fence->SetEventOnCompletion(value, finished.value);
    }
};

// Optional dynamic NVML loader for hardware GR-engine utilization & clock scaling on NVIDIA GPUs.
// Prevents P-state downclocking and Windows HAGS scheduler inflation from masking GPU headroom.
struct NvmlApi {
    struct Utilization {
        unsigned int gpu;
        unsigned int memory;
    };
    using InitFn = int (*)();
    using GetCountFn = int (*)(unsigned int*);
    using GetHandleFn = int (*)(unsigned int, void**);
    using GetNameFn = int (*)(void*, char*, unsigned int);
    using GetUtilFn = int (*)(void*, Utilization*);
    using GetClockFn = int (*)(void*, int, unsigned int*);

    bool ready = false;
    GetCountFn getCount = nullptr;
    GetHandleFn getHandle = nullptr;
    GetNameFn getName = nullptr;
    GetUtilFn getUtil = nullptr;
    GetClockFn getClock = nullptr;

    static const NvmlApi& Get() {
        static NvmlApi api;
        return api;
    }

private:
    NvmlApi() {
        HMODULE mod = LoadLibraryW(L"nvml.dll");
        if (!mod)
            return;
        auto init = reinterpret_cast<InitFn>(GetProcAddress(mod, "nvmlInit_v2"));
        getCount = reinterpret_cast<GetCountFn>(GetProcAddress(mod, "nvmlDeviceGetCount_v2"));
        getHandle
            = reinterpret_cast<GetHandleFn>(GetProcAddress(mod, "nvmlDeviceGetHandleByIndex_v2"));
        getName = reinterpret_cast<GetNameFn>(GetProcAddress(mod, "nvmlDeviceGetName"));
        getUtil
            = reinterpret_cast<GetUtilFn>(GetProcAddress(mod, "nvmlDeviceGetUtilizationRates"));
        getClock = reinterpret_cast<GetClockFn>(GetProcAddress(mod, "nvmlDeviceGetClockInfo"));
        if (init && getCount && getHandle && getUtil && getClock && init() == 0)
            ready = true;
    }
};

// GPU busy fraction across all programs. Uses clock-normalized NVML hardware utilization on NVIDIA
// GPUs (sampled every 250 ms over a 1 s rolling window) and falls back to D3DKMT on other vendors.
class GpuLoad {
    LUID adapter { };
    double time = 0, busy = 0;
    LONGLONG total = 0, ours = 0;
    const NvmlApi* nvml = nullptr;
    void* nvmlDevice = nullptr;
    double peakClock = 0;
    std::array<double, 4> nvmlSamples { };
    unsigned nvmlCount = 0;

    // in 100 ns, 0 if unknown
    LONGLONG Running(D3DKMT_QUERYSTATISTICS_TYPE type) const {
        // The first engine does the 3D and compute work.
        D3DKMT_QUERYSTATISTICS query { };
        query.Type = type;
        query.AdapterLuid = adapter;
        query.hProcess = GetCurrentProcess();
        if (D3DKMTQueryStatistics(&query) < 0)
            return 0;
        const auto& result = query.QueryResult;
        return type == D3DKMT_QUERYSTATISTICS_NODE
            ? result.NodeInformation.GlobalInformation.RunningTime.QuadPart
            : result.ProcessNodeInformation.RunningTime.QuadPart;
    }

public:
    explicit GpuLoad(ID3D11Device* device) {
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> owner;
        DXGI_ADAPTER_DESC desc { };
        if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi)))
            && SUCCEEDED(dxgi->GetAdapter(&owner)) && SUCCEEDED(owner->GetDesc(&desc))) {
            adapter = desc.AdapterLuid;
            if (desc.VendorId == 0x10DE) {
                const auto& api = NvmlApi::Get();
                unsigned int count = 0;
                if (api.ready && api.getCount(&count) == 0 && count > 0) {
                    char target[128] { };
                    WideCharToMultiByte(
                        CP_UTF8, 0, desc.Description, -1, target, sizeof(target), nullptr, nullptr
                    );
                    void* fallback = nullptr;
                    for (unsigned int i = 0; i < count; ++i) {
                        void* handle = nullptr;
                        if (api.getHandle(i, &handle) != 0 || !handle)
                            continue;
                        if (!fallback)
                            fallback = handle;
                        if (count == 1) {
                            nvmlDevice = handle;
                            break;
                        }
                        char name[128] { };
                        if (api.getName && api.getName(handle, name, sizeof(name)) == 0
                            && (strstr(name, target) || strstr(target, name))) {
                            nvmlDevice = handle;
                            break;
                        }
                    }
                    if (!nvmlDevice)
                        nvmlDevice = fallback;
                    if (nvmlDevice)
                        nvml = &api;
                }
            }
        }
    }

    bool ClockNormalized() const noexcept { return nvml && nvmlDevice && peakClock > 0; }

    // Returns 0 if unknown. Windows counts too much for this program while the GPU has nothing else
    // to do, so own is what it needs at most on the D3DKMT fallback path.
    double Get(double now, double own) {
        if (nvml && nvmlDevice) {
            if (time && now - time < 250)
                return busy;
            NvmlApi::Utilization util { };
            unsigned int clk = 0;
            if (nvml->getUtil(nvmlDevice, &util) == 0 && nvml->getClock(nvmlDevice, 0, &clk) == 0
                && clk > 0) {
                const double raw = std::clamp(util.gpu / 100.0, 0.0, 1.0);
                if (peakClock <= 0 || (clk > peakClock && (raw >= 0.20 || peakClock < 800))) {
                    peakClock = clk;
                } else if (raw >= 0.90 && clk < peakClock) {
                    // Track down gradually if thermal or power limits lower sustained boost clock.
                    peakClock = peakClock * 0.95 + clk * 0.05;
                }
                const double scale
                    = peakClock > 0 ? std::clamp(clk / peakClock, 0.1, 1.0) : 1.0;
                nvmlSamples[nvmlCount++ % nvmlSamples.size()] = std::clamp(raw * scale, 0.0, 1.0);
                const unsigned n = std::min<unsigned>(nvmlCount, unsigned(nvmlSamples.size()));
                double sum = 0;
                for (unsigned i = 0; i < n; ++i)
                    sum += nvmlSamples[i];
                busy = sum / n;
                time = now;
                return busy;
            }
            // Disable NVML if runtime queries fail and fall back to D3DKMT.
            nvml = nullptr;
            nvmlDevice = nullptr;
            peakClock = 0;
            time = 0;
        }
        if (now - time < 1000)
            return busy;
        const auto oldTotal = std::exchange(total, Running(D3DKMT_QUERYSTATISTICS_NODE));
        const auto oldOurs = std::exchange(ours, Running(D3DKMT_QUERYSTATISTICS_PROCESS_NODE));
        const double unit = 1e4 * (now - time);
        busy = oldTotal && total > oldTotal
            ? (total - oldTotal - (ours - oldOurs)) / unit + std::min((ours - oldOurs) / unit, own)
            : 0;
        time = now;
        return busy;
    }
};

// Timing of each game frame, kept next to session.json. It tells whether the game, the GPU or the
// encoder caused a stutter that was seen in the headset.
class TimingLog {
    static constexpr unsigned LIMIT = 300'000;
    std::unique_ptr<FILE, decltype(&fclose)> file { nullptr, fclose };
    unsigned rows = 0;

public:
    // What the encoder thread did since the last row
    struct Sent {
        double late = 0, encode = 0;
        unsigned skipped = 0;
    };

    void Open(const char* title) {
        if (!file && g_sessionPath && rows < LIMIT) {
            const std::string_view session = g_sessionPath;
            auto path = std::filesystem::path(std::u8string(session.begin(), session.end()));
            path.replace_filename(L"frame_generation_timing.csv");
            // Start anew with each stream, continue when frame generation is turned on again.
            FILE* handle = _wfsopen(path.c_str(), rows ? L"a" : L"w", _SH_DENYWR);
            if (!handle)
                return;
            file.reset(handle);
            setvbuf(handle, nullptr, _IOFBF, 1 << 16);
        }
        if (file)
            fprintf(
                file.get(),
                "# %s\narrival_ms,game_latency_ms,game_interval_ms,missed_refreshes,slots,images,"
                "delay_ms,gpu_ms,gpu_busy,cpu_ms,late_ms,encode_ms,skipped\n",
                title
            );
    }
    void
    Row(double arrival,
        double latency,
        double interval,
        unsigned missed,
        double slots,
        size_t images,
        double delay,
        double gpu, // of the last frame that has finished since the row before, else 0
        double busy,
        double cpu, // from the arrival until the GPU had all of the work
        const Sent& sent) {
        if (file && ++rows <= LIMIT)
            fprintf(
                file.get(),
                "%.2f,%.2f,%.2f,%u,%.3g,%zu,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%u\n",
                arrival,
                latency,
                interval,
                missed,
                slots,
                images,
                delay,
                gpu,
                busy,
                cpu,
                sent.late,
                sent.encode,
                sent.skipped
            );
    }
    void Close() { file.reset(); }
};

// Normal GPU budget for frame generation at high rates. Async games (e.g. OpenXR/UEVR) can submit
// Present() while the game's own GPU work is still queued on the KeyedMutex, so gpu_ms can
// legitimately approach one game frame interval without the stream being stalled.
constexpr double MOST_GPU_TIME = 25;
constexpr double MAX_PACER_GPU_TIME = 120;
// Match original LSFG: generate frames at 10 FPS and above, suspend below 10 FPS.
constexpr double MIN_BASE_FPS_INTERVAL_MS = 100.0;
constexpr double DISABLE_AVG_INTERVAL_MS = 102.0;
constexpr double DISABLE_SINGLE_GAP_MS = 110.0;

struct Generator {
    Config config;
    D3D11_TEXTURE2D_DESC rgb;
    double refresh, output = 0; // FPS. Without an output limit each game frame gets the multiplier.
    float scale;
    bool foveated, linear;
    bool unlocked = false; // The game runs at a rate of its own.
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext4> context;
    ComPtr<ID3D11Multithread> shared;
    ComPtr<ID3D11Fence> frameFence, imageFence; // count what the GPU has finished
    ComPtr<ID3D11ComputeShader> warp, motion, compose;
    ComPtr<ID3D11Buffer> constants, composeConstants;
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11ShaderResourceView> motionInput;
    ComPtr<ID3D11UnorderedAccessView> motionOutput;
    std::unique_ptr<lsfg::FrameGenerator> engine;
    std::unique_ptr<Image> warped, guide, generated;
    ID3D11ShaderResourceView* turned = nullptr; // The previous image in the current orientation
    std::array<std::unique_ptr<Image>, 2> ring;
    Image* previous = nullptr;
    lsfg::Timer timer;
    lsfg::Pacer pacer;
    lsfg::Resampler resampler; // instead of the pacer and the cadence when unlocked
    lsfg::Cadence cadence;
    lsfg::Cost processing;
    GpuLoad load;
    Stopwatch stopwatch;
    bool previousPrepared = false;
    bool belowMinFps = false;
    double baseInterval = 0, lastArrival = 0, recentGpu = 0;
    uint64_t lastTimestamp = 0;
    unsigned missed = 0; // Refreshes since the last game frame
    uint64_t frameCount = 0, imageCount = 0; // given to the GPU
    std::atomic<bool> failed = false;

    Generator(
        const Config& options,
        CD3DRender& render,
        ID3D11Texture2D& source,
        double hz,
        bool hdr,
        bool ffr
    )
        : config(options)
        , refresh(hz)
        , foveated(ffr)
        , device(render.GetDevice())
        , load(render.GetDevice()) {
        const auto alg = static_cast<lsfg::Algorithm>(config.algorithm);
        const bool fxfg = lsfg::is_fxfg(alg);
        lsfg::ShaderPack pack;
        if (!fxfg) {
            namespace fs = std::filesystem;
            const auto& path = config.dllPath;
            fs::path dll = *path ? fs::path(std::u8string(path, path + strlen(path)))
                                 : lsfg::steam::installed_dll();
            std::error_code ec;
            if (fs::is_directory(dll, ec))
                dll /= L"Lossless.dll";
            Check(pack.load(dll));
        }
        source.GetDesc(&rgb);
        linear = rgb.Format == DXGI_FORMAT_R16G16B16A16_FLOAT && !hdr && !ffr;
        SetRates();
        scale = config.flowScale ? config.flowScale
                                 : std::clamp(std::round(21600.f / rgb.Height) * 0.05f, 0.25f, 1.f);
        auto format = rgb.Format;
        if (format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)
            format = DXGI_FORMAT_R8G8B8A8_UNORM;
        if (format == DXGI_FORMAT_R16G16B16A16_UNORM)
            format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        const auto encoding = linear                  ? lsfg::InputEncoding::ScRgbSdrRange
            : (fxfg && hdr && format == DXGI_FORMAT_R10G10B10A2_UNORM)
            ? lsfg::InputEncoding::Hdr10Pq
            : lsfg::InputEncoding::Sdr;
        lsfg::GeneratorDesc desc { rgb.Width,     rgb.Height,         format,
                                   encoding,      alg,                scale,
                                   config.uiDetection, config.uiThreshold };
        if (fxfg)
            Check(lsfg::FrameGenerator::build_fxfg(device.Get(), desc, engine));
        else
            Check(lsfg::FrameGenerator::build(device.Get(), pack, desc, engine));
        ComPtr<ID3D11Device5> device5;
        Check(device.As(&device5), "D3D11 fences are unavailable");
        auto createFence = [&](ComPtr<ID3D11Fence>& fence) {
            Check(
                device5->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)),
                "Cannot create frame fence"
            );
        };
        createFence(frameFence);
        createFence(imageFence);
        Check(
            render.GetContext()->QueryInterface(IID_PPV_ARGS(&context)), "D3D11.4 is unavailable"
        );
        Check(context.As(&shared), "Cannot share the D3D11 context");
        Check(
            shared->GetMultithreadProtected() && timer.value ? S_OK : E_FAIL,
            "D3D11 threading or high resolution timer unavailable"
        );
        Check(
            device->CreateComputeShader(
                FRAME_GENERATION_WARP_CSO_PTR, FRAME_GENERATION_WARP_CSO_LEN, nullptr, &warp
            ),
            "Cannot create head rotation shader"
        );
        D3D11_BUFFER_DESC buffer { };
        buffer.ByteWidth = sizeof(WarpConstants);
        buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        Check(
            device->CreateBuffer(&buffer, nullptr, &constants), "Cannot create head rotation buffer"
        );
        D3D11_SAMPLER_DESC sample { };
        sample.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sample.AddressU = sample.AddressV = sample.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sample.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sample.MaxLOD = D3D11_FLOAT32_MAX;
        Check(device->CreateSamplerState(&sample, &sampler), "Cannot create head rotation sampler");
        for (auto& slot : ring)
            slot = std::make_unique<Image>(device.Get(), rgb, false);
        warped = std::make_unique<Image>(device.Get(), rgb, true);
        generated = std::make_unique<Image>(device.Get(), rgb, true);
        // The thresholds of the composition are made for SDR.
        if (engine->motion().textures[0] && !hdr)
            CreateComposition();
    }

    // Every slot of the output gets an image. The game runs at a whole fraction of that rate, so
    // that all of its frames are among them. Without a limit it runs as fast as it can instead.
    void SetRates() {
        const double cap = config.syncInterval ? refresh / config.syncInterval : 0;
        double limit = std::min<double>(config.baseFpsLimit, refresh);
        if (config.adaptive) {
            output = config.targetFps ? config.targetFps : refresh;
        } else {
            if (limit < 0)
                limit = (cap ? cap : refresh) / config.multiplier;
            output = limit * config.multiplier;
        }
        if (!output)
            return;
        if (cap)
            output = std::min(output, cap);
        // SteamVR must not run faster than the headset.
        const double shortest = std::max(1., output / refresh);
        // Half the refresh rate leaves the GPU time for the images in between.
        const double steps = limit > 0 ? output / limit
            : limit < 0                ? std::ceil(2 * output / refresh - 0.01)
                                       : 1;
        cadence
            = { 1000 / output, std::max(steps, shortest), std::ceil(shortest - 0.01), limit != 0 };
        unlocked = limit == 0;
        if (unlocked)
            resampler = { 1000 / output, shortest * 1000 / output };
    }

    void CreateComposition() {
        const char* reason = "Cannot create composition shader";
        Check(
            device->CreateComputeShader(
                FRAME_GENERATION_MOTION_CSO_PTR, FRAME_GENERATION_MOTION_CSO_LEN, nullptr, &motion
            ),
            reason
        );
        Check(
            device->CreateComputeShader(
                FRAME_GENERATION_COMPOSE_CSO_PTR,
                FRAME_GENERATION_COMPOSE_CSO_LEN,
                nullptr,
                &compose
            ),
            reason
        );
        D3D11_BUFFER_DESC buffer { };
        buffer.ByteWidth = sizeof(ComposeConstants);
        buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        Check(device->CreateBuffer(&buffer, nullptr, &composeConstants), reason);
        D3D11_TEXTURE2D_DESC desc { };
        desc.Width = (rgb.Width + 7) / 8;
        desc.Height = (rgb.Height + 7) / 8;
        desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        ComPtr<ID3D11Texture2D> texture;
        Check(device->CreateTexture2D(&desc, nullptr, &texture), reason);
        Check(device->CreateShaderResourceView(texture.Get(), nullptr, &motionInput), reason);
        Check(device->CreateUnorderedAccessView(texture.Get(), nullptr, &motionOutput), reason);
        guide = std::make_unique<Image>(device.Get(), rgb, true);
    }

    // Encoder inputs for the images of a game frame and for those that wait up to 200 ms
    size_t InputCount() const {
        const double most = output ? cadence.slowest() : config.multiplier;
        const double fps = output ? output : refresh * config.multiplier;
        return size_t(std::min(most + 0.20 * fps, 40.));
    }

    void Warp(const Image& current, const Views& views) {
        using namespace DirectX;
        const auto& old = *previous;
        auto delta = XMMatrixTranspose(Rotation(old.pose)) * Rotation(current.pose);
        auto diff = delta - XMMatrixIdentity();
        float norm = 0;
        for (int i = 0; i < 3; ++i)
            norm += XMVectorGetX(XMVector3LengthSq(diff.r[i]));
        const auto& p = current.params;
        turned = old.input.Get();
        if (norm < 6.1e-8f
            && !memcmp(old.params.centerShifts, p.centerShifts, sizeof(p.centerShifts))) {
            if (!previousPrepared)
                Check(engine->replace_previous(old.input.Get()));
            return;
        }
        WarpConstants data { };
        for (int i = 0; i < 2; ++i) {
            auto& eye = data.eyes[i];
            auto transform = Rotation(views.eye[i]);
            // XMStoreFloat3x4 transposes a row-vector matrix on store.
            XMStoreFloat3x4(
                &eye.rotation, XMMatrixTranspose(XMMatrixTranspose(transform) * delta * transform)
            );
            eye.tangents = views.proj[i];
            // OpenVR's raw Y bounds are (down, up) in eye space. The warp
            // interpolates from the top scanline to the bottom, positive down.
            eye.tangents.vTopLeft.v[1] = -views.proj[i].vBottomRight.v[1];
            eye.tangents.vBottomRight.v[1] = -views.proj[i].vTopLeft.v[1];
            memcpy(eye.oldShift, old.params.centerShifts[i], sizeof(eye.oldShift));
            memcpy(eye.newShift, p.centerShifts[i], sizeof(eye.newShift));
            data.ratio[i] = p.viewRatio[i];
            data.center[i] = p.centerSize[i];
            data.edge[i] = p.edgeRatio[i];
        }
        data.eyeSize[0] = rgb.Width * 0.5f;
        data.eyeSize[1] = float(rgb.Height);
        data.detectUI = config.uiDetection;
        data.linearInput = linear;
        data.foveated = foveated;
        context->UpdateSubresource(constants.Get(), 0, nullptr, &data, 0, 0);
        context->CSSetConstantBuffers(0, 1, constants.GetAddressOf());
        context->CSSetSamplers(0, 1, sampler.GetAddressOf());
        context->CSSetShader(warp.Get(), nullptr, 0);
        ID3D11ShaderResourceView* inputs[] = { old.input.Get(), current.input.Get() };
        context->CSSetShaderResources(0, 2, inputs);
        context->CSSetUnorderedAccessViews(0, 1, warped->uav.GetAddressOf(), nullptr);
        context->Dispatch((rgb.Width + 7) / 8, (rgb.Height + 7) / 8, 1);
        ID3D11ShaderResourceView* empty[2] { };
        ID3D11UnorderedAccessView* none = nullptr;
        context->CSSetShaderResources(0, 2, empty);
        context->CSSetUnorderedAccessViews(0, 1, &none, nullptr);
        turned = warped->input.Get();
        Check(engine->replace_previous(turned));
    }

    void Interpolate(const Image& current, float phase, const Image& target) {
        Check(engine->generate(phase, (compose ? guide.get() : &target)->uav.Get()));
        if (!compose)
            return;
        const auto flow = engine->motion();
        const ComposeConstants data {
            { float(rgb.Width), float(rgb.Height) }, phase, flow.pixelScale, linear, flow.packed
        };
        context->UpdateSubresource(composeConstants.Get(), 0, nullptr, &data, 0, 0);
        context->CSSetConstantBuffers(0, 1, composeConstants.GetAddressOf());
        context->CSSetSamplers(0, 1, sampler.GetAddressOf());
        ID3D11ShaderResourceView* inputs[8] = { turned,           current.input.Get(),
                                                flow.textures[0], flow.textures[1],
                                                flow.textures[2], flow.textures[3] };
        ID3D11ShaderResourceView* empty[8] { };
        auto run = [&](ID3D11ComputeShader* shader, ID3D11UnorderedAccessView* uav, UINT size) {
            context->CSSetShader(shader, nullptr, 0);
            context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
            context->CSSetShaderResources(0, 8, inputs);
            context->Dispatch((rgb.Width + size - 1) / size, (rgb.Height + size - 1) / size, 1);
            uav = nullptr;
            context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
            context->CSSetShaderResources(0, 8, empty);
        };
        run(motion.Get(), motionOutput.Get(), 64);
        inputs[6] = motionInput.Get();
        inputs[7] = guide->input.Get();
        run(compose.Get(), target.uav.Get(), 8);
    }

    void Fail(const char* reason) {
        if (!failed.exchange(true))
            Warn("Frame generation is off: %s", reason);
    }
};

struct Job {
    uint64_t presentation, timestamp;
    std::shared_ptr<Generator> generator;
    std::shared_ptr<ID3D11Texture2D> input; // ready for the encoder
    FfiFoveatedEncodingParams params;
    uint64_t frame, image; // when the fences reach these
    double arrival, due;
    bool generated, first;
};

bool WaitFence(ID3D11Fence* fence, uint64_t value, HANDLE stop, DWORD timeout = INFINITE) {
    if (fence->GetCompletedValue() < value) {
        lsfg::Event event;
        HANDLE handles[] = { stop, event.value };
        if (!event.value || FAILED(fence->SetEventOnCompletion(value, event.value))
            || WaitForMultipleObjects(2, handles, FALSE, timeout) != WAIT_OBJECT_0 + 1)
            return false;
    }
    return fence->GetCompletedValue() != UINT64_MAX; // the value of a lost device
}
} // namespace

struct FrameGeneration::Impl {
    std::shared_ptr<CD3DRender> render;
    std::shared_ptr<FrameRender> frames;
    std::shared_ptr<VideoEncoder> encoder;
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<Job> jobs;
    bool busy = false;
    std::atomic<bool> stopping = false;
    lsfg::Event stop { true };
    Views views { };
    bool reset = false, stalled = false, draining = false, repeated = false;
    lsfg::Refreshes refreshes;
    TimingLog::Sent sent;
    TimingLog timing;

    // Only the compositor changes the active generator. Queued jobs retain their resources.
    std::future<std::shared_ptr<Generator>> worker;
    Config building { };
    std::optional<Config> failed;
    std::shared_ptr<Generator> active;
    Image* current = nullptr;
    std::vector<std::shared_ptr<ID3D11Texture2D>> inputs; // One is free while no job uses it.
    ComPtr<ID3D11DeviceContext4> plainContext4;
    ComPtr<ID3D11Fence> plainFence;
    uint64_t plainImageCount = 0;
    bool plainRingReady = false;
    std::shared_ptr<ID3D11Texture2D> pendingPlainInput;
    uint64_t pendingPlainFence = 0;
    FfiFoveatedEncodingParams pendingPlainParams { };
    bool keyDown = false;
    uint64_t lastOutput = 0;
    double lastReport = 0;
    unsigned baseCount = 0, outputCount = 0, skipped = 0;

    void Deactivate() {
        if (active) {
            Info("Frame generation stopped.");
            draining = true;
            active.reset();
            timing.Close();
        }
    }

    void Configure(Config config) {
        auto settings = Settings_Instance();
        bool pressed = HotkeyDown(config);
        if (pressed && !keyDown)
            ToggleFrameGeneration();
        keyDown = pressed;
        // Fixed + Off always uses the full multiplier. Changing an inactive output limit
        // must not rebuild the generator and interrupt a running stream.
        if (!config.adaptive && config.baseFpsLimit == 0)
            config.syncInterval = 0;
        if ((!config.adaptive && config.multiplier <= 1) || (settings->m_enableHdr && !config.hdr)
            || config.algorithm > unsigned(lsfg::Algorithm::FxfgPerformance))
            config.enabled = false;
        if (active && active->failed) {
            failed = active->config;
            Deactivate();
        }
        if (failed && !SameOptions(*failed, config))
            failed.reset();
        if (!config.enabled)
            Deactivate();
        try {
            if (worker.valid() && worker.wait_for(0ms) == std::future_status::ready) {
                if (config.enabled && SameOptions(config, building)) {
                    // Finish the last plain job before sharing its staging texture. New inputs
                    // need an idle encoder too.
                    Deactivate();
                    {
                        std::lock_guard lock(mutex);
                        if (stopping || busy || !jobs.empty())
                            return;
                    }
                    auto next = worker.get();
                    AddInputs(next->InputCount());
                    active = std::move(next);
                    {
                        ContextLock lock(active->shared.Get());
                        active->engine->activate();
                    }
                    const char* names[] = { "LSFG 4",           "LSFG 3.1",
                                            "LSFG 3.1 Performance", "FXFG Standard",
                                            "FXFG Balanced",    "FXFG Performance" };
                    char title[160];
                    if (lsfg::is_fxfg(static_cast<lsfg::Algorithm>(config.algorithm))) {
                        snprintf(
                            title,
                            sizeof(title),
                            "%s, %.3g%s, %ux%u",
                            names[config.algorithm],
                            config.adaptive ? active->output : config.multiplier,
                            config.adaptive ? " FPS" : "x",
                            active->rgb.Width,
                            active->rgb.Height
                        );
                    } else {
                        snprintf(
                            title,
                            sizeof(title),
                            "%s, %.3g%s, %ux%u, flow %.0f%%",
                            names[config.algorithm],
                            config.adaptive ? active->output : config.multiplier,
                            config.adaptive ? " FPS" : "x",
                            active->rgb.Width,
                            active->rgb.Height,
                            active->scale * 100
                        );
                    }
                    Info("Frame generation started: %s", title);
                    timing.Open(title);
                    lastReport = lsfg::now();
                    std::lock_guard statsLock(mutex);
                    baseCount = outputCount = skipped = 0;
                } else
                    worker = { };
            }
            if (!config.enabled || failed || worker.valid()
                || (active && SameOptions(config, active->config)))
                return;
            building = config;
            worker = std::async(
                std::launch::async,
                [this,
                 config,
                 hz = settings->m_refreshRate,
                 hdr = settings->m_enableHdr,
                 ffr = settings->m_enableFoveatedEncoding] {
                    return std::make_shared<Generator>(
                        config, *render, *frames->GetRgbTexture(), hz, hdr, ffr
                    );
                }
            );
        } catch (lsfg::Status error) {
            Warn("Frame generation is off: %s (0x%08lx)", error.reason, error.hr);
            failed = config;
            Deactivate();
        } catch (const std::exception& error) {
            Warn("Frame generation is off: %s", error.what());
            failed = config;
            Deactivate();
        }
    }

    // The encoder has to be idle.
    void AddInputs(size_t count) {
        while (inputs.size() < count) {
            auto texture = encoder->CreateInput();
            if (!texture) {
                D3D11_TEXTURE2D_DESC desc;
                frames->GetTexture()->GetDesc(&desc);
                Check(
                    render->GetDevice()->CreateTexture2D(&desc, nullptr, &texture),
                    "Cannot create encoder input texture"
                );
            }
            inputs.emplace_back(texture.Detach(), [](ID3D11Texture2D* input) { input->Release(); });
        }
    }

    void Enqueue(std::span<const Job> batch) {
        std::lock_guard lock(mutex);
        for (auto& job : batch) {
            jobs.push_back(job);
            lastOutput = job.timestamp;
        }
        changed.notify_all();
    }

    // Called under mutex. Only discard unencoded work, never the frame the encoder owns.
    // Keep real images through normal jitter. After a stall, keep the inputs for fresh images
    // instead of transmitting a burst of old poses when the encoder wakes up.
    void DiscardLate(double now) {
        while (!jobs.empty()) {
            const auto& job = jobs.front();
            if (!job.generator || !job.due)
                break;
            const auto latency = std::max(1u, job.generator->config.maxFrameLatency);
            if (jobs.size() <= latency || jobs[latency].generator != job.generator
                || jobs[latency].due > now)
                break;
            if (!job.generated && now - job.due < 3000 / job.generator->refresh)
                break;
            if (job.first && jobs[1].frame == job.frame)
                jobs[1].first = true;
            jobs.pop_front();
            ++skipped;
            ++sent.skipped;
        }
    }

    void Generate(uint64_t presentation, uint64_t timestamp) {
        auto& g = *active;
        auto& slot = *current;
        slot.timestamp = timestamp;
        const unsigned missed = std::exchange(g.missed, 0);
        const double gpuTime = g.stopwatch.cost.exchange(0);
        double cost = 3;
        bool hardRestart;
        TimingLog::Sent before;
        {
            std::lock_guard lock(mutex);
            slot.refresh = refreshes.find(timestamp);
            before = std::exchange(sent, { });
            hardRestart = std::exchange(reset, false) || !timestamp
                || (g.lastTimestamp && timestamp <= g.lastTimestamp);
            if (hardRestart)
                g.processing = { };
            else if (gpuTime)
                g.processing.add(gpuTime);
            if (g.processing)
                cost = g.processing.most();
            ++baseCount;
            double elapsed = slot.arrival - lastReport;
            if (elapsed >= 10000) {
                Debug(
                    "Frame generation: %.1f base FPS, %.1f output FPS, %.2f ms processing, %u "
                    "skipped",
                    baseCount * 1000 / elapsed,
                    outputCount * 1000 / elapsed,
                    cost,
                    skipped
                );
                baseCount = outputCount = skipped = 0;
                lastReport = slot.arrival;
            }
        }
        const double unit = g.cadence.slot() ? g.cadence.slot() : 1000 / g.refresh;
        if (!slot.refresh)
            slot.refresh = slot.arrival - unit;
        double gap = 0;
        if (hardRestart) {
            g.baseInterval = 0;
            g.belowMinFps = false;
            g.lastArrival = 0;
            g.lastTimestamp = 0;
        } else if (g.lastArrival > 0) {
            gap = slot.arrival - g.lastArrival;
            const double sample = std::min(gap, 200.0);
            g.baseInterval = g.baseInterval ? g.baseInterval * 0.65 + sample * 0.35 : sample;
            if (!g.belowMinFps) {
                if (gap > DISABLE_SINGLE_GAP_MS || g.baseInterval > DISABLE_AVG_INTERVAL_MS)
                    g.belowMinFps = true;
            } else if (gap <= DISABLE_SINGLE_GAP_MS && g.baseInterval <= MIN_BASE_FPS_INTERVAL_MS) {
                g.belowMinFps = false;
            }
        }
        const bool suspend = g.belowMinFps;
        double interval = 0;
        if (!hardRestart && !suspend && g.previous) {
            // SteamVR can start two frames with one refresh. The motion still goes on.
            const auto& last = *g.previous;
            if (slot.refresh <= last.refresh) {
                const double steps = (slot.arrival - last.arrival) / unit;
                slot.refresh = last.refresh
                    + unit * (g.unlocked ? std::max(0.5, steps) : std::max(1., std::round(steps)));
            }
            interval = slot.refresh - last.refresh;
        }
        const double busy
            = g.load.Get(slot.arrival, g.processing.least() / (unit * g.cadence.steps()));
        if (hardRestart || suspend) {
            g.recentGpu = 0;
            g.cadence.suspend();
        } else {
            if (gpuTime > 0)
                g.recentGpu = gpuTime;
            const double gpuBudget = std::max(MOST_GPU_TIME, unit * g.cadence.steps());
            const double observedSteps = interval > 0 ? interval / unit : 0;
            // Require the frame itself (or recent arrival EMA) to actually arrive late before
            // counting a pose-interval jump as late; otherwise a single hitch with a pose jump on
            // an on-time frame followed by missed=1 on the next frame gets double-counted.
            const bool arrivalLate = gap > unit * g.cadence.steps() + 0.5
                || g.baseInterval > unit * g.cadence.steps() + 0.5;
            const bool intervalLate = g.cadence.slot() > 0
                && observedSteps > g.cadence.steps() + 0.5 && (!gap || arrivalLate);
            // When frames are arriving faster than the tier interval after a step-down, queued GPU
            // backlog is actively draining; do not cascade-drop again until pace actually lags.
            const bool gpuLate
                = gpuTime > gpuBudget && (!gap || gap >= unit * g.cadence.steps() - 0.5);
            g.cadence.frame(
                slot.arrival,
                missed || gpuLate || intervalLate,
                busy,
                observedSteps,
                g.load.ClockNormalized(),
                g.recentGpu
            );
        }
        const double nudge = g.unlocked ? GetPhaseNudgeMs() : 0;
        std::vector<Job> batch;
        uint64_t after = lastOutput;
        unsigned missing = 0;
        {
            ContextLock lock(g.shared.Get());
            if ((hardRestart || suspend) && (g.previous || suspend)) {
                g.engine->reset();
                g.pacer = { };
                g.resampler.restart();
                g.previous = nullptr;
                g.previousPrepared = false;
            }
            if (suspend) {
                if (timestamp > after) {
                    auto input = std::ranges::find_if(inputs, [](auto& input) {
                        return input.use_count() == 1;
                    });
                    if (input != inputs.end()) {
                        auto* yuv = frames->ConvertToYuv(slot.output.Get());
                        g.context->CopyResource(input->get(), yuv ? yuv : slot.texture.Get());
                        Check(
                            g.context->Signal(g.imageFence.Get(), ++g.imageCount),
                            "Cannot signal frame fence"
                        );
                        g.context->Flush();
                        g.stopwatch.Start(g.imageFence.Get(), g.imageCount, slot.arrival);
                        batch.push_back(
                            { .presentation = presentation,
                              .timestamp = timestamp,
                              .generator = active,
                              .input = *input,
                              .params = slot.params,
                              .frame = g.frameCount + 1,
                              .image = g.imageCount,
                              .arrival = slot.arrival,
                              .due = 0,
                              .generated = false,
                              .first = true }
                        );
                    } else {
                        ++missing;
                    }
                }
            } else {
                const double ready = slot.arrival + std::min(cost, MAX_PACER_GPU_TIME);
                const auto plan = g.unlocked
                    ? g.resampler.plan(slot.refresh, ready, nudge)
                    : g.pacer.plan(slot.refresh, ready, g.cadence.slot(), g.config.multiplier);
                // LSFG 4 estimates both flows in push_frame. Defer this until a gap has a
                // usable tracking sample. LSFG 3's UI detection needs three successive inputs.
                bool prepared = false;
                auto prepare = [&] {
                    if (g.previous)
                        g.Warp(slot, views);
                    Check(g.engine->push_frame(slot.input.Get()));
                    prepared = true;
                };
                const bool lsfg3 = g.config.algorithm == unsigned(lsfg::Algorithm::Lsfg3Balanced)
                    || g.config.algorithm == unsigned(lsfg::Algorithm::Lsfg3Performance);
                if (lsfg3 && g.config.uiDetection)
                    prepare();
                for (auto& output : plan) {
                    const Image* image = &slot;
                    auto ts = timestamp;
                    auto input = std::ranges::find_if(inputs, [](auto& input) {
                        return input.use_count() == 1;
                    });
                    if (input == inputs.end()) {
                        ++missing;
                        continue;
                    }
                    if (output.interpolated()) {
                        ts = RegisterGeneratedFrame(
                            g.previous->timestamp, timestamp, after, float(output.phase)
                        );
                        if (!ts || ts <= after || ts >= timestamp) {
                            ++missing;
                            continue;
                        }
                        if (!prepared)
                            prepare();
                        image = g.generated.get();
                        g.Interpolate(slot, float(output.phase), *image);
                    }
                    if (ts <= after)
                        continue;
                    // Converting it once it is due would have to wait for the next game frame's
                    // work.
                    auto* yuv = frames->ConvertToYuv(image->output.Get());
                    g.context->CopyResource(input->get(), yuv ? yuv : image->texture.Get());
                    Check(
                        g.context->Signal(g.imageFence.Get(), ++g.imageCount),
                        "Cannot signal frame fence"
                    );
                    // Flush each completed image so the dedicated encoder device starts right away.
                    g.context->Flush();
                    if (batch.empty())
                        g.stopwatch.Start(g.imageFence.Get(), g.imageCount, slot.arrival);
                    batch.push_back(
                        { .presentation = presentation,
                          .timestamp = ts,
                          .generator = active,
                          .input = *input,
                          .params = slot.params,
                          .frame = g.frameCount + 1,
                          .image = g.imageCount,
                          .arrival = slot.arrival,
                          .due = output.display,
                          .generated = output.interpolated(),
                          .first = batch.empty() }
                    );
                    after = ts;
                }
                g.previousPrepared = prepared;
            }
            // The context retains bound objects even after the last generator has been released.
            g.context->CSSetShader(nullptr, nullptr, 0);
            ID3D11SamplerState* empty[2] { };
            g.context->CSSetSamplers(0, 2, empty);
            ID3D11Buffer* buffer = nullptr;
            g.context->CSSetConstantBuffers(0, 1, &buffer);
            Check(
                g.context->Signal(g.frameFence.Get(), ++g.frameCount), "Cannot signal frame fence"
            );
            g.context->Flush();
        }
        if (missing) {
            std::lock_guard lock(mutex);
            skipped += missing;
            sent.skipped += missing;
        }
        g.previous = suspend ? nullptr : current;
        g.lastArrival = slot.arrival;
        g.lastTimestamp = timestamp;
        Enqueue(batch);
        const double cpu = lsfg::now() - slot.arrival;
        timing.Row(
            slot.arrival,
            slot.arrival - slot.refresh,
            interval,
            missed,
            g.unlocked ? 0 : g.cadence.steps(),
            batch.size(),
            g.unlocked ? g.resampler.delay() : g.pacer.delay(),
            gpuTime,
            busy,
            cpu,
            before
        );
    }

    void WaitUntilDue(const Job& job) {
        const double remaining = job.due - lsfg::now();
        if (remaining <= 0)
            return;
        auto& g = *job.generator;
        HANDLE handles[] = { stop.value, g.timer.value };
        if ((!g.timer.arm(remaining)
             || WaitForMultipleObjects(2, handles, FALSE, 1000) != WAIT_OBJECT_0 + 1)
            && !stopping)
            g.Fail("Frame timer wait failed");
    }

    void Encode(const Job& job, IDRScheduler& scheduler) {
        auto texture = frames->GetTexture();
        double begin = 0;
        if (job.generator) {
            auto& g = *job.generator;
            if (!WaitFence(g.imageFence.Get(), job.image, stop.value)) {
                if (!stopping)
                    g.Fail("GPU fence wait failed");
                return;
            }
            WaitUntilDue(job);
            if (stopping)
                return;
            texture = job.input.get();
            frames->SetFoveationParams(job.params);
            encoder->SetSharedContext(g.shared.Get());
            begin = lsfg::now();
            ReportPresent(job.timestamp, 0, uint64_t((begin - job.arrival) * 1e6));
            ReportComposed(job.timestamp, 0);
        } else if (job.input) {
            if (!WaitFence(plainFence.Get(), job.image, stop.value))
                return;
            if (stopping)
                return;
            texture = job.input.get();
            frames->SetFoveationParams(job.params);
        }
        if (texture)
            encoder->Transmit(
                texture.Get(), job.presentation, job.timestamp, scheduler.CheckIDRInsertion()
            );
        encoder->SetSharedContext(nullptr);
        if (begin) {
            const double end = lsfg::now();
            std::lock_guard lock(mutex);
            sent.late = std::max(sent.late, job.due ? begin - job.due : 0);
            sent.encode = std::max(sent.encode, end - begin);
        }
    }
};

FrameGeneration::FrameGeneration(
    std::shared_ptr<CD3DRender> render,
    std::shared_ptr<FrameRender> frames,
    std::shared_ptr<VideoEncoder> encoder
)
    : m(std::make_unique<Impl>()) {
    m->render = std::move(render);
    m->frames = std::move(frames);
    m->encoder = std::move(encoder);
    for (auto& proj : m->views.proj)
        proj = { -1, -1, 1, 1 };
    if (m->encoder && m->encoder->HasSeparateDevice() && m->render) {
        ComPtr<ID3D11Device5> device5;
        if (SUCCEEDED(m->render->GetDevice()->QueryInterface(IID_PPV_ARGS(&device5)))
            && SUCCEEDED(
                m->render->GetContext()->QueryInterface(IID_PPV_ARGS(&m->plainContext4))
            )
            && SUCCEEDED(
                device5->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&m->plainFence))
            )) {
            bool ok = true;
            for (int i = 0; i < 2; ++i) {
                auto tex = m->encoder->CreateInput();
                if (!tex) {
                    ok = false;
                    break;
                }
                m->inputs.emplace_back(
                    tex.Detach(), [](ID3D11Texture2D* input) { input->Release(); }
                );
            }
            m->plainRingReady = ok && m->inputs.size() >= 2;
        }
    }
}

FrameGeneration::~FrameGeneration() = default;

void FrameGeneration::Shutdown() {
    if (m->worker.valid()) {
        m->worker.wait();
        m->worker = { };
    }
    m->Deactivate();
    m->timing = { };
    m->jobs.clear();
    m->pendingPlainInput.reset();
    m->inputs.clear();
    m->plainFence.Reset();
    m->plainContext4.Reset();
    m->plainRingReady = false;
    m->current = nullptr;
    m->encoder.reset();
    m->frames.reset();
    m->render.reset();
}

void FrameGeneration::SetViewParams(
    vr::HmdRect2_t left, Matrix leftEye, vr::HmdRect2_t right, Matrix rightEye
) {
    Views next { { left, right }, { leftEye, rightEye } };
    std::lock_guard lock(m->mutex);
    if (m->frames && memcmp(&next, &m->views, sizeof(next))) {
        m->views = next;
        m->frames->SetViewParams(left, right);
        m->reset = true;
    }
}

void FrameGeneration::Reset() {
    std::lock_guard lock(m->mutex);
    m->reset = true;
    m->lastOutput = 0;
    m->refreshes = { };
}

void FrameGeneration::Refreshed(double time, uint64_t pose) {
    std::lock_guard lock(m->mutex);
    m->refreshes.add(time, pose);
}

FrameGeneration::Mode FrameGeneration::Begin(double arrival, uint64_t timestamp) {
    if (m->stopping)
        return Mode::Skip;
    m->current = nullptr;
    m->pendingPlainInput.reset();
    m->Configure(GetFrameGenerationConfig());
    if (m->stopping)
        return Mode::Skip;
    std::lock_guard lock(m->mutex);
    if (!m->active) {
        // Don't block Present on an in-flight texture when switching between plain and
        // generated frames. The encoder keeps its own reference until the job finishes.
        if ((m->draining || m->worker.valid()) && (m->busy || !m->jobs.empty()))
            return Mode::Skip;
        m->draining = false;
        return Mode::Plain;
    }
    m->stalled = m->repeated = false;
    auto& g = *m->active;
    if (timestamp && g.lastTimestamp && g.lastTimestamp == timestamp
        && (!m->reset || m->lastOutput)) {
        m->repeated = true;
        ++g.missed;
        if (arrival - g.lastArrival <= DISABLE_SINGLE_GAP_MS)
            return Mode::Skip;
        m->stalled = true;
        if (m->busy || !m->jobs.empty())
            return Mode::Skip;
        return Mode::Plain;
    }
    // The clock of a restarted headset begins anew. Tracking remembers far less than a second.
    if (timestamp && timestamp + 1'000'000'000 < m->lastOutput) {
        m->lastOutput = 0;
        m->reset = true;
    }
    if (!timestamp || timestamp <= m->lastOutput) {
        // An older tracking entry cannot be sent again. Restart on the next usable pose.
        m->reset = true;
        return Mode::Skip;
    }
    m->DiscardLate(arrival);
    // A busy GPU must not collect ever more work. Waiting here would keep SteamVR from reusing
    // its swap textures.
    if (g.frameCount > g.frameFence->GetCompletedValue() + 2) {
        ++g.missed;
        ++m->skipped;
        return Mode::Skip;
    }
    m->current = g.ring[g.ring[0].get() == g.previous].get();
    m->current->arrival = arrival;
    return Mode::Generate;
}

ID3D11Multithread* FrameGeneration::SharedContext() const {
    return m->current ? m->active->shared.Get() : nullptr;
}

bool FrameGeneration::HasPlainRing() const { return m->plainRingReady; }

void FrameGeneration::Capture(const Matrix& pose, const FfiFoveatedEncodingParams& params) {
    m->current->pose = pose;
    m->current->params = params;
    m->render->GetContext()->CopyResource(m->current->texture.Get(), m->frames->GetRgbTexture());
}

void FrameGeneration::CapturePlain(const FfiFoveatedEncodingParams& params) {
    m->pendingPlainInput.reset();
    if (!m->plainRingReady)
        return;
    const size_t limit = std::min<size_t>(2, m->inputs.size());
    std::shared_ptr<ID3D11Texture2D> slot;
    for (size_t i = 0; i < limit; ++i) {
        if (m->inputs[i].use_count() == 1) {
            slot = m->inputs[i];
            break;
        }
    }
    if (!slot)
        return;
    auto staging = m->frames->GetTexture();
    if (!staging)
        return;
    m->plainContext4->CopyResource(slot.get(), staging.Get());
    const uint64_t fenceValue = ++m->plainImageCount;
    if (FAILED(m->plainContext4->Signal(m->plainFence.Get(), fenceValue))) {
        m->plainContext4->Flush();
        return;
    }
    m->plainContext4->Flush();
    m->pendingPlainInput = std::move(slot);
    m->pendingPlainFence = fenceValue;
    m->pendingPlainParams = params;
}

void FrameGeneration::Submit(uint64_t presentationTime, uint64_t timestamp) {
    if (m->stopping)
        return;
    if (!m->current) {
        Job job { .presentation = presentationTime, .timestamp = timestamp };
        if (m->pendingPlainInput) {
            job.input = std::move(m->pendingPlainInput);
            job.params = m->pendingPlainParams;
            job.image = m->pendingPlainFence;
        }
        m->Enqueue({ &job, 1 });
        return;
    }
    try {
        m->Generate(presentationTime, timestamp);
    } catch (lsfg::Status error) {
        m->active->Fail(error.reason);
    } catch (const std::exception& error) {
        m->active->Fail(error.what());
    }
    m->current = nullptr;
}

void FrameGeneration::WaitForEncode() {
    std::unique_lock lock(m->mutex);
    if (m->plainRingReady && !m->active && !m->draining && !m->worker.valid()) {
        const size_t limit = std::min<size_t>(2, m->inputs.size());
        m->changed.wait(lock, [&] {
            if (m->stopping)
                return true;
            for (size_t i = 0; i < limit; ++i) {
                if (m->inputs[i].use_count() == 1)
                    return true;
            }
            return false;
        });
        return;
    }
    m->changed.wait(lock, [&] { return m->stopping || (m->jobs.empty() && !m->busy); });
}

double FrameGeneration::Throttle() {
    if (m->stopping || !m->active || m->active->failed || m->stalled || m->active->belowMinFps)
        return 0;
    auto& g = *m->active;
    auto& config = g.config;
    if (g.previous) {
        // Submitting optical flow has already spent part of this refresh. Only use the
        // remaining time for backpressure. Duplicate submissions get no extra wait.
        const double deadline = g.previous->arrival + 1000 / g.refresh;
        std::unique_lock lock(m->mutex);
        const auto remaining = std::chrono::duration<double, std::milli>(deadline - lsfg::now());
        m->changed.wait_for(lock, remaining, [&] {
            const double time = lsfg::now();
            const auto late = std::ranges::count_if(m->jobs, [&](const Job& job) {
                return job.first && job.due <= time;
            });
            return m->stopping || late <= ptrdiff_t(config.queueTarget);
        });
    }
    if (m->stopping)
        return 0;
    if (config.gpuQueuedFrames >= 0 && g.frameCount > uint64_t(config.gpuQueuedFrames)) {
        WaitFence(g.frameFence.Get(), g.frameCount - config.gpuQueuedFrames, m->stop.value, 100);
    }
    if (g.unlocked)
        return g.resampler.next(lsfg::now());
    return g.cadence.slot() ? g.cadence.next(lsfg::now(), m->repeated, GetPhaseNudgeMs()) : 0;
}

void FrameGeneration::Run(IDRScheduler& scheduler) {
    std::unique_lock lock(m->mutex);
    while (!m->stopping) {
        m->changed.wait(lock, [&] { return m->stopping || !m->jobs.empty(); });
        if (m->stopping)
            break;
        m->DiscardLate(lsfg::now());
        Job job = std::move(m->jobs.front());
        m->jobs.pop_front();
        m->busy = true;
        m->changed.notify_all();
        lock.unlock();
        m->Encode(job, scheduler);
        const bool wasGenerated = job.generator != nullptr;
        job = { }; // Release input texture ref before waking WaitForEncode().
        lock.lock();
        if (wasGenerated)
            ++m->outputCount;
        m->busy = false;
        m->changed.notify_all();
    }
}

void FrameGeneration::Stop() {
    {
        std::lock_guard lock(m->mutex);
        m->stopping = true;
    }
    m->stop.set();
    m->changed.notify_all();
}
