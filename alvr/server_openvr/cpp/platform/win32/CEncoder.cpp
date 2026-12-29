#include "CEncoder.h"
#include <cmath>

CEncoder::CEncoder() = default;

CEncoder::~CEncoder() {
    Stop();
    if (m_videoEncoder) {
        m_videoEncoder->Shutdown();
        m_videoEncoder.reset();
    }
}

void CEncoder::Initialize(std::shared_ptr<CD3DRender> d3dRender) {
    const auto* settings = Settings_Instance();
    ComPtr<IDXGIDevice> device;
    ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC adapterDesc = { };
    const bool preferNvenc = !settings->m_forceSwEncoding
        && SUCCEEDED(d3dRender->GetDevice()->QueryInterface(IID_PPV_ARGS(&device)))
        && SUCCEEDED(device->GetAdapter(&adapter)) && SUCCEEDED(adapter->GetDesc(&adapterDesc))
        && adapterDesc.VendorId == 0x10DE;

    uint32_t encoderWidth, encoderHeight;
    auto startRenderer = [&](bool outputYuv) {
        m_FrameRender = std::make_shared<FrameRender>(d3dRender, outputYuv);
        if (!m_FrameRender->Startup()) {
            throw MakeException("FrameRender startup failed.");
        }
        m_FrameRender->GetEncodingResolution(&encoderWidth, &encoderHeight);
    };
    auto startEncoder = [&](std::shared_ptr<VideoEncoder> encoder, unsigned int bias = 0) {
        encoder->Initialize();
        m_videoEncoder = encoder;
        m_frames = std::make_unique<FrameGeneration>(d3dRender, m_FrameRender, encoder);

        D3D11_TEXTURE2D_DESC desc;
        m_FrameRender->GetTexture()->GetDesc(&desc);
        const char* format = desc.Format == DXGI_FORMAT_NV12 ? "NV12"
            : desc.Format == DXGI_FORMAT_P010                ? "P010"
                                                             : "RGBA8_SRGB";
        const auto& center = settings->m_foveatedEncoding.centerSize;
        const bool ffr = settings->m_enableFoveatedEncoding;
        const bool refinedChroma = !settings->m_enableHdr
            && (desc.Format == DXGI_FORMAT_NV12 || desc.Format == DXGI_FORMAT_P010);
        Info(
            "Encoder input %s %ux%u, 1:1 center per eye %ldx%ld, center quality bias %u%s\n",
            format,
            desc.Width,
            desc.Height,
            std::lround(settings->m_renderWidth * 0.5 * (ffr ? center[0] : 1.0)),
            std::lround(settings->m_renderHeight * (ffr ? center[1] : 1.0)),
            bias,
            refinedChroma ? ", refined chroma" : ""
        );
    };
    auto startNvenc = [&]() {
        Debug("Try to use VideoEncoderNVENC.\n");
        auto encoder = std::make_shared<VideoEncoderNVENC>(d3dRender, m_FrameRender);
        startEncoder(encoder, encoder->GetCenterQualityBias());
    };

    Exception vplException;
    Exception vceException;
    Exception nvencException;
    if (preferNvenc) {
        try {
            startRenderer(true);
            startNvenc();
            return;
        } catch (const std::exception& e) {
            nvencException = Exception(e.what());
            Warn("NVENC initialization failed, trying other encoders. %s", e.what());
            m_FrameRender.reset();
        }
    }

    startRenderer(false);
#ifdef ALVR_GPL
    Exception swException;

    if (Settings_Instance()->m_forceSwEncoding) {
        try {
            Debug("Try to use VideoEncoderSW.\n");
            startEncoder(std::make_shared<VideoEncoderSW>(d3dRender, encoderWidth, encoderHeight));
            return;
        } catch (Exception e) {
            swException = e;
        }
    }
#endif

    try {
        Debug("Try to use VideoEncoderAMF.\n");
        startEncoder(std::make_shared<VideoEncoderAMF>(d3dRender, encoderWidth, encoderHeight));
        return;
    } catch (Exception e) {
        vceException = e;
    }
    if (!preferNvenc) {
        try {
            startNvenc();
            return;
        } catch (const std::exception& e) {
            nvencException = Exception(e.what());
        }
    }
    try {
        Debug("Try to use VideoEncoderVPL.\n");
        startEncoder(std::make_shared<VideoEncoderVPL>(d3dRender, encoderWidth, encoderHeight));
        return;
    } catch (Exception e) {
        vplException = e;
    }
#ifdef ALVR_GPL
    try {
        Debug("Try to use VideoEncoderSW.\n");
        startEncoder(std::make_shared<VideoEncoderSW>(d3dRender, encoderWidth, encoderHeight));
        return;
    } catch (Exception e) {
        swException = e;
    }
    throw MakeException(
        "All VideoEncoder are not available. VCE: %s, NVENC: %s, VPL: %s, SW: %s",
        vceException.what(),
        nvencException.what(),
        vplException.what(),
        swException.what()
    );
#else
    throw MakeException(
        "All VideoEncoder are not available. VCE: %s, NVENC: %s, VPL: %s",
        vceException.what(),
        nvencException.what(),
        vplException.what()
    );
#endif
}

void CEncoder::SetViewParams(
    vr::HmdRect2_t projLeft,
    vr::HmdMatrix34_t leftEye,
    vr::HmdRect2_t projRight,
    vr::HmdMatrix34_t rightEye
) {
    auto lock = LockPresent();
    m_frames->SetViewParams(projLeft, leftEye, projRight, rightEye);
}

bool CEncoder::CopyToStaging(
    ID3D11Texture2D* pTexture[][2],
    vr::VRTextureBounds_t bounds[][2],
    vr::HmdMatrix34_t poses[],
    int layerCount,
    bool recentering,
    uint64_t presentationTime,
    uint64_t targetTimestampNs,
    const std::string& message,
    const std::string& debugText,
    ID3D11ShaderResourceView* pSrvs[][2]
) {
    m_presentationTime = presentationTime;
    m_targetTimestampNs = targetTimestampNs;
    auto* shared = m_frames->SharedContext();
    const bool usePlainRing = !shared && m_frames->HasPlainRing();
    ContextLock lock(shared);
    FfiFoveatedEncodingParams params = { };
    m_FrameRender->Startup();

    m_FrameRender->RenderFrame(
        pTexture,
        bounds,
        poses,
        layerCount,
        recentering,
        targetTimestampNs,
        message,
        debugText,
        shared ? &params : nullptr,
        pSrvs,
        usePlainRing
    );
    if (shared) {
        m_frames->Capture(layerCount ? poses[0] : vr::HmdMatrix34_t { }, params);
    } else if (usePlainRing) {
        m_frames->CapturePlain(m_FrameRender->GetFoveationParams());
    }
    return true;
}

void CEncoder::Run() {
    Debug("CEncoder: Start thread. Id=%d\n", GetCurrentThreadId());
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_MOST_URGENT);

    m_frames->Run(m_scheduler);
}

void CEncoder::Stop() {
    if (m_frames) {
        m_frames->Stop();
        Join();
        auto lock = LockPresent();
        m_frames->Shutdown();
    }
    m_FrameRender.reset();
}

void CEncoder::NewFrameReady() { m_frames->Submit(m_presentationTime, m_targetTimestampNs); }

void CEncoder::WaitForEncode() { m_frames->WaitForEncode(); }

void CEncoder::OnStreamStart() {
    auto lock = LockPresent();
    m_frames->Reset();
    m_scheduler.OnStreamStart();
}

void CEncoder::InsertIDR() { m_scheduler.InsertIDR(); }

void CEncoder::CaptureFrame() { }
