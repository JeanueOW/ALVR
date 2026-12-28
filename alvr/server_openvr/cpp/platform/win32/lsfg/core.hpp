#pragma once
#include <array>
#include <cstdint>
#include <d3d11.h>
#include <filesystem>
#include <memory>
#include <vector>
#include <wrl/client.h>

namespace lsfg {
using Microsoft::WRL::ComPtr;

struct Status {
    HRESULT hr = S_OK;
    const char* reason = "OK";
    unsigned shader_id = 0;
    explicit operator bool() const noexcept { return SUCCEEDED(hr); }
};

enum class Algorithm {
    Lsfg4,
    Lsfg3Balanced,
    Lsfg3Performance,
    FxfgStandard,
    FxfgBalanced,
    FxfgPerformance,
};
inline bool is_fxfg(Algorithm algorithm) noexcept {
    return algorithm >= Algorithm::FxfgStandard && algorithm <= Algorithm::FxfgPerformance;
}
enum class InputEncoding { Sdr, ScRgbHdr, ScRgbSdrRange, Hdr10Pq };

struct GeneratorDesc {
    uint32_t width, height;
    DXGI_FORMAT color_format;
    InputEncoding encoding;
    Algorithm algorithm;
    float flow_scale = 1;
    bool ui_detection = true;
    float ui_threshold = 0.5f;
    bool operator==(const GeneratorDesc&) const = default;
};

class ShaderPack {
public:
    // Reads the shaders of Lossless.dll without running any of its code.
    Status load(const std::filesystem::path& path) noexcept;
    Status
    create_shader(ID3D11Device* device, unsigned id, ID3D11ComputeShader** shader) const noexcept;

private:
    std::array<std::vector<unsigned char>, 81> code_;
};

class FrameGenerator {
public:
    virtual ~FrameGenerator() = default;
    // Build on a worker with a multithreaded device. Call activate once on
    // the engine thread before push/reset.
    static Status build(
        ID3D11Device* device,
        const ShaderPack& pack,
        const GeneratorDesc& desc,
        std::unique_ptr<FrameGenerator>& result
    ) noexcept;
    static Status build_fxfg(
        ID3D11Device* device, const GeneratorDesc& desc, std::unique_ptr<FrameGenerator>& result
    ) noexcept;
    virtual void activate() noexcept = 0;
    // Supply a non-MSAA 2D SRV of the configured size, using UNORM (not sRGB)
    // for SDR. The immediate context belongs exclusively to the engine.
    virtual Status push_frame(ID3D11ShaderResourceView* input) noexcept = 0;
    virtual Status replace_previous(ID3D11ShaderResourceView* input) noexcept = 0;
    // Renders the image at 0 < t < 1 between the last two frames. The target
    // needs the configured size and format.
    virtual Status generate(float t, ID3D11UnorderedAccessView* target) noexcept = 0;
    // Motion between the last two frames: LSFG 4 provides four RG textures (backward/forward
    // coarse and refined), LSFG 3 provides two RGBA textures (xy=backward, zw=forward).
    struct Motion {
        std::array<ID3D11ShaderResourceView*, 4> textures { };
        float pixelScale = 0;
        bool packed = false;
    };
    virtual Motion motion() const noexcept { return { }; }
    virtual void reset() noexcept = 0;
    virtual bool ready() const noexcept = 0;
};
} // namespace lsfg
