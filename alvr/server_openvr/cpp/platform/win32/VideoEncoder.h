#pragma once

#include "ContextLock.h"
#include "NvEncoderD3D11.h"
#include "shared/d3drender.h"
#include <functional>
#include <memory>
#include <wrl/client.h>

class VideoEncoder {
public:
    void SetSharedContext(ID3D11Multithread* context) { m_sharedContext = context; }
    virtual void Initialize() = 0;
    virtual void Shutdown() = 0;

    // A texture that Transmit can encode without copying it, null if there is none. Call this only
    // while nothing is being encoded.
    virtual Microsoft::WRL::ComPtr<ID3D11Texture2D> CreateInput() { return nullptr; }
    // True when Transmit encodes CreateInput() textures on a dedicated device without touching
    // the shared D3D11 render context.
    virtual bool HasSeparateDevice() const { return false; }
    virtual void Transmit(
        ID3D11Texture2D* pTexture,
        uint64_t presentationTime,
        uint64_t targetTimestampNs,
        bool insertIDR
    ) = 0;

protected:
    ID3D11Multithread* m_sharedContext = nullptr;
};
