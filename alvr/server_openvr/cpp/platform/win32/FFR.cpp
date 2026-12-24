#include "FFR.h"

#include "alvr_server/Utils.h"

using namespace d3d_render_utils;

namespace {

struct FoveationVars {
    uint32_t targetEyeWidth;
    uint32_t targetEyeHeight;
    FfiFoveatedEncodingParams params;
    uint32_t encodeSrgb;
    float padding;
};

static_assert(sizeof(FoveationVars) == 64, "FoveationVars must match the HLSL constant buffer");

FoveationVars CalculateFoveationVars(bool encodeSrgb) {
    const auto* settings = Settings_Instance();
    return { settings->m_renderWidth / 2,
             settings->m_renderHeight,
             settings->m_foveatedEncoding,
             encodeSrgb,
             0.0f };
}
}

void FFR::GetOptimizedResolution(uint32_t* width, uint32_t* height) {
    const auto& resolution = Settings_Instance()->m_foveatedEncoding.encodedViewResolution;
    *width = resolution[0] * 2;
    *height = resolution[1];
}

FFR::FFR(ID3D11Device* device)
    : mDevice(device)
    , mPipeline(device) { }

void FFR::Initialize(ID3D11Texture2D* compositionTexture, bool outputYuv) {
    const auto* settings = Settings_Instance();
    mEncodeSrgb = outputYuv && !settings->m_enableHdr;
    auto fovVars = CalculateFoveationVars(mEncodeSrgb);
    mFoveatedRenderingBuffer.Attach(CreateBuffer(mDevice.Get(), fovVars, D3D11_USAGE_DEFAULT));
    mDevice->GetImmediateContext(&mImmediateContext);

    std::vector<uint8_t> quadShaderCSO(
        QUAD_SHADER_CSO_PTR, QUAD_SHADER_CSO_PTR + QUAD_SHADER_CSO_LEN
    );
    mQuadVertexShader.Attach(CreateVertexShader(mDevice.Get(), quadShaderCSO));

    DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    if (settings->m_enableHdr) {
        format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    } else if (mEncodeSrgb) {
        format = settings->m_use10bitEncoder ? DXGI_FORMAT_R16G16B16A16_UNORM
                                             : DXGI_FORMAT_R10G10B10A2_UNORM;
    }
    mOptimizedTexture.Attach(CreateTexture(
        mDevice.Get(),
        fovVars.params.encodedViewResolution[0] * 2,
        fovVars.params.encodedViewResolution[1],
        format
    ));

    std::vector<uint8_t> compressAxisAlignedShaderCSO(
        COMPRESS_AXIS_ALIGNED_CSO_PTR, COMPRESS_AXIS_ALIGNED_CSO_PTR + COMPRESS_AXIS_ALIGNED_CSO_LEN
    );
    mPipeline.Initialize(
        { compositionTexture },
        mQuadVertexShader.Get(),
        compressAxisAlignedShaderCSO,
        mOptimizedTexture.Get(),
        mFoveatedRenderingBuffer.Get()
    );
}

FfiFoveatedEncodingParams FFR::Render(uint64_t targetTimestampNs) {
    auto fovVars = CalculateFoveationVars(mEncodeSrgb);
    const auto centers = GetEyeTrackedFoveationCenters(targetTimestampNs);
    auto& shifts = fovVars.params.centerShifts;
    if (centers.valid) {
        memcpy(shifts, centers.centerShifts, sizeof(shifts));
    }
    UpdateBuffer(mImmediateContext.Get(), mFoveatedRenderingBuffer.Get(), &fovVars);

    // Publish the same centers that were uploaded for this frame, without re-aligning them.
    ReportEncoderFoveationCenters(
        targetTimestampNs, shifts[0][0], shifts[0][1], shifts[1][0], shifts[1][1]
    );

    mPipeline.Render();
    return fovVars.params;
}

ID3D11Texture2D* FFR::GetOutputTexture() { return mOptimizedTexture.Get(); }
