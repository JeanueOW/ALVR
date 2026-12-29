#pragma once

#include "FrameRender.h"
#include "NvEncoderD3D11.h"
#include "VideoEncoder.h"
#include "shared/d3drender.h"
#include <d3d11_4.h>
#include <memory>
#include <unordered_map>

enum AdaptiveQuantizationMode { SpatialAQ = 1, TemporalAQ = 2 };

// Video encoder for NVIDIA NvEnc.
class VideoEncoderNVENC : public VideoEncoder {
public:
    VideoEncoderNVENC(
        std::shared_ptr<CD3DRender> pD3DRender, std::shared_ptr<FrameRender> frameRender
    );
    ~VideoEncoderNVENC();

    void Initialize();
    void Shutdown();
    unsigned int GetCenterQualityBias() const { return m_centerQualityBias; }

    ComPtr<ID3D11Texture2D> CreateInput() override;
    bool HasSeparateDevice() const override { return m_separateDevice; }
    void Transmit(
        ID3D11Texture2D* pTexture,
        uint64_t presentationTime,
        uint64_t targetTimestampNs,
        bool insertIDR
    );

private:
    void FillEncodeConfig(
        NV_ENC_INITIALIZE_PARAMS& initializeParams,
        int refreshRate,
        int renderWidth,
        int renderHeight,
        uint64_t bitrate_bps
    );
    ComPtr<ID3D11Texture2D> OpenOnRenderDevice(ID3D11Texture2D* encodeTexture);
    void WaitPlainFence(uint64_t value);

    std::ofstream fpOut;
    std::shared_ptr<NvEncoder> m_NvNecoder;

    std::shared_ptr<CD3DRender> m_pD3DRender;
    ComPtr<ID3D11Device> m_encodeDevice;
    ComPtr<ID3D11DeviceContext> m_encodeContext;
    ComPtr<ID3D11DeviceContext4> m_renderContext4;
    ComPtr<ID3D11Fence> m_plainFence;
    HANDLE m_plainFenceEvent = nullptr;
    uint64_t m_plainFenceValue = 0;
    bool m_separateDevice = false;
    std::vector<ComPtr<ID3D11Texture2D>> m_plainInputs;
    std::unordered_map<ID3D11Texture2D*, int> m_sharedInputs;

    std::shared_ptr<FrameRender> m_frameRender;
    unsigned int m_centerQualityBias;
    unsigned int m_sliceCount;
    bool m_subFrameWrite = false;
    float m_lastCenterShifts[2][2] = { };
    std::vector<int8_t> m_qpDeltaMap;

    int m_codec;
    int m_refreshRate;
    int m_renderWidth;
    int m_renderHeight;
    int m_bitrateInMBits;
};
