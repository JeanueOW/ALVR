#include "RenderPipelineYUV.h"

namespace d3d_render_utils {

RenderPipelineYUV::RenderPipelineYUV(ID3D11Device* device)
    : mDevice(device) {
    mDevice->GetImmediateContext(&mImmediateContext);
}

void RenderPipelineYUV::Initialize(
    ID3D11Texture2D* inputTexture,
    ID3D11VertexShader* quadVertexShader,
    std::vector<uint8_t>& lumaCSO,
    std::vector<uint8_t>& statsCSO,
    std::vector<uint8_t>& chromaCSO,
    ID3D11Texture2D* renderTarget,
    ID3D11Buffer* shaderBuffer
) {
    OK_OR_THROW(
        mDevice->CreateShaderResourceView(inputTexture, nullptr, &mInputTextureView),
        "Failed to create YUV input view."
    );

    D3D11_TEXTURE2D_DESC desc;
    renderTarget->GetDesc(&desc);
    const bool tenBit = desc.Format == DXGI_FORMAT_P010;
    D3D11_RENDER_TARGET_VIEW_DESC view = { };
    view.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    view.Format = tenBit ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
    OK_OR_THROW(
        mDevice->CreateRenderTargetView(renderTarget, &view, &mRenderTargetViewY),
        "Failed to create luma render target."
    );
    view.Format = tenBit ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;
    OK_OR_THROW(
        mDevice->CreateRenderTargetView(renderTarget, &view, &mRenderTargetViewUV),
        "Failed to create chroma render target."
    );

    mViewportY = { 0, 0, (float)desc.Width, (float)desc.Height, 0, 1 };
    mViewportUV = { 0, 0, desc.Width * 0.5f, desc.Height * 0.5f, 0, 1 };

    D3D11_BLEND_DESC blend = { };
    blend.RenderTarget[0].BlendEnable = FALSE;
    blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    OK_OR_THROW(
        mDevice->CreateBlendState(&blend, &mBlendState), "Failed to create YUV blend state."
    );

    mShaderBuffer = shaderBuffer;
    mVertexShader = quadVertexShader;
    mLumaShader.Attach(CreatePixelShader(mDevice.Get(), lumaCSO));
    mChromaShader.Attach(CreatePixelShader(mDevice.Get(), chromaCSO));
    if (!statsCSO.empty()) {
        mStatsShader.Attach(CreatePixelShader(mDevice.Get(), statsCSO));
        Microsoft::WRL::ComPtr<ID3D11Texture2D> stats;
        stats.Attach(CreateTexture(
            mDevice.Get(), desc.Width / 2, desc.Height / 2, DXGI_FORMAT_R16G16B16A16_FLOAT
        ));
        OK_OR_THROW(
            mDevice->CreateRenderTargetView(stats.Get(), nullptr, &mStatsTarget),
            "Failed to create chroma statistics target."
        );
        OK_OR_THROW(
            mDevice->CreateShaderResourceView(stats.Get(), nullptr, &mStatsView),
            "Failed to create chroma statistics view."
        );
    }
}

void RenderPipelineYUV::Render(ID3D11ShaderResourceView* input) {
    auto* context = mImmediateContext.Get();
    context->OMSetBlendState(mBlendState.Get(), nullptr, 0xffffffff);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    context->VSSetShader(mVertexShader.Get(), nullptr, 0);
    auto draw = [&](const D3D11_VIEWPORT& viewport,
                    ID3D11RenderTargetView* target,
                    ID3D11PixelShader* shader,
                    ID3D11ShaderResourceView* stats = nullptr) {
        // Release the previous target before binding it as a shader input.
        context->OMSetRenderTargets(1, &target, nullptr);
        ID3D11ShaderResourceView* inputs[] = { input ? input : mInputTextureView.Get(), stats };
        context->PSSetShaderResources(0, 2, inputs);
        context->PSSetConstantBuffers(0, 1, mShaderBuffer.GetAddressOf());
        context->RSSetViewports(1, &viewport);
        context->PSSetShader(shader, nullptr, 0);
        context->Draw(4, 0);
    };

    draw(mViewportY, mRenderTargetViewY.Get(), mLumaShader.Get());
    if (mStatsShader) {
        draw(mViewportUV, mStatsTarget.Get(), mStatsShader.Get());
    }
    draw(mViewportUV, mRenderTargetViewUV.Get(), mChromaShader.Get(), mStatsView.Get());
    ID3D11ShaderResourceView* empty[2] = { };
    context->PSSetShaderResources(0, 2, empty);
}

}
