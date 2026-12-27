#pragma once

#include "RenderUtils.h"

namespace d3d_render_utils {

class RenderPipelineYUV {
public:
    RenderPipelineYUV(ID3D11Device* device);

    void Initialize(
        ID3D11Texture2D* inputTexture,
        ID3D11VertexShader* quadVertexShader,
        std::vector<uint8_t>& lumaCSO,
        std::vector<uint8_t>& statsCSO,
        std::vector<uint8_t>& chromaCSO,
        ID3D11Texture2D* renderTarget,
        ID3D11Buffer* shaderBuffer
    );

    void Render(ID3D11ShaderResourceView* input = nullptr);

private:
    D3D11_VIEWPORT mViewportY;
    D3D11_VIEWPORT mViewportUV;
    Microsoft::WRL::ComPtr<ID3D11Device> mDevice;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> mImmediateContext;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> mInputTextureView;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> mStatsView;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> mStatsTarget;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> mRenderTargetViewY;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> mRenderTargetViewUV;
    Microsoft::WRL::ComPtr<ID3D11Buffer> mShaderBuffer;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> mVertexShader;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> mLumaShader;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> mStatsShader;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> mChromaShader;
    Microsoft::WRL::ComPtr<ID3D11BlendState> mBlendState;
};
}
