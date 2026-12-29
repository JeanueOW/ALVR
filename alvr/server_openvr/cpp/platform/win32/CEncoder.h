#pragma once
#include "shared/d3drender.h"

#include "shared/threadtools.h"

#include "FrameGeneration.h"
#include "VideoEncoder.h"
#include "VideoEncoderAMF.h"
#include "VideoEncoderNVENC.h"
#include "VideoEncoderVPL.h"
#include "alvr_server/Utils.h"
#include <d3d11.h>
#include <d3d11_1.h>
#include <map>
#include <wincodec.h>
#include <wincodecsdk.h>
#include <wrl.h>
#ifdef ALVR_GPL
#include "VideoEncoderSW.h"
#endif
#include "alvr_server/IDRScheduler.h"

using Microsoft::WRL::ComPtr;

class CEncoder : public CThread {
public:
    CEncoder();
    ~CEncoder();

    void Initialize(std::shared_ptr<CD3DRender> d3dRender);

    void SetViewParams(
        vr::HmdRect2_t projLeft,
        vr::HmdMatrix34_t eyeToHeadLeft,
        vr::HmdRect2_t projRight,
        vr::HmdMatrix34_t eyeToHeadRight
    );

    bool CopyToStaging(
        ID3D11Texture2D* pTexture[][2],
        vr::VRTextureBounds_t bounds[][2],
        vr::HmdMatrix34_t poses[],
        int layerCount,
        bool recentering,
        uint64_t presentationTime,
        uint64_t targetTimestampNs,
        const std::string& message,
        const std::string& debugText,
        ID3D11ShaderResourceView* pSrvs[][2] = nullptr
    );

    virtual void Run();

    virtual void Stop();

    std::unique_lock<std::mutex> LockPresent() { return std::unique_lock(m_presentMutex); }
    FrameGeneration& Frames() { return *m_frames; }
    void NewFrameReady();

    void WaitForEncode();

    void OnStreamStart();

    void InsertIDR();

    void CaptureFrame();

private:
    std::mutex m_presentMutex;
    std::unique_ptr<FrameGeneration> m_frames;
    std::shared_ptr<VideoEncoder> m_videoEncoder;

    uint64_t m_presentationTime;
    uint64_t m_targetTimestampNs;

    std::shared_ptr<FrameRender> m_FrameRender;

    IDRScheduler m_scheduler;
};
