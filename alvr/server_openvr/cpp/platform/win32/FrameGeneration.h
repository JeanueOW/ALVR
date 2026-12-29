#pragma once

#include "FrameRender.h"

class IDRScheduler;
class VideoEncoder;
struct ID3D11Multithread;

class FrameGeneration {
public:
    FrameGeneration(
        std::shared_ptr<CD3DRender> render,
        std::shared_ptr<FrameRender> frames,
        std::shared_ptr<VideoEncoder> encoder
    );
    ~FrameGeneration();

    void SetViewParams(
        vr::HmdRect2_t left,
        vr::HmdMatrix34_t leftEye,
        vr::HmdRect2_t right,
        vr::HmdMatrix34_t rightEye
    );
    void Reset();
    enum class Mode { Plain, Generate, Skip };
    Mode Begin(double arrival, uint64_t timestamp);
    ID3D11Multithread* SharedContext() const;
    bool HasPlainRing() const;
    void Capture(const vr::HmdMatrix34_t& pose, const FfiFoveatedEncodingParams& params);
    void CapturePlain(const FfiFoveatedEncodingParams& params);
    void Submit(uint64_t presentationTime, uint64_t timestamp);
    void WaitForEncode();
    // Waits for a busy encoder. Returns when the game may start its next frame, 0 for no limit.
    double Throttle();
    // The game starts a frame now. pose is the newest one that SteamVR has.
    void Refreshed(double time, uint64_t pose);
    void Run(IDRScheduler& scheduler);
    void Stop();
    void Shutdown();

private:
    struct Impl;
    std::unique_ptr<Impl> m;
};
