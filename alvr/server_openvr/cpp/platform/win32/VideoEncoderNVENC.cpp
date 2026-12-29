#include "VideoEncoderNVENC.h"
#include "FoveationQpMap.h"
#include "NvCodecUtils.h"

#include "alvr_server/Logger.h"
#include "alvr_server/Utils.h"
#include "alvr_server/bindings.h"
#include <algorithm>
#include <dxgi1_2.h>

VideoEncoderNVENC::VideoEncoderNVENC(
    std::shared_ptr<CD3DRender> pD3DRender, std::shared_ptr<FrameRender> frameRender
)
    : m_pD3DRender(pD3DRender)
    , m_frameRender(frameRender)
    , m_centerQualityBias(0)
    , m_sliceCount(std::clamp(Settings_Instance()->m_nvencSlices, 1u, 8u))
    , m_codec(Settings_Instance()->m_codec)
    , m_refreshRate(Settings_Instance()->m_refreshRate)
    , m_bitrateInMBits(30) {
    if (m_codec == ALVR_CODEC_H264 && Settings_Instance()->m_enableFoveatedEncoding) {
        m_centerQualityBias = Settings_Instance()->m_nvencCenterQualityBias;
    }
}

VideoEncoderNVENC::~VideoEncoderNVENC() {
    if (m_plainFenceEvent) {
        CloseHandle(m_plainFenceEvent);
        m_plainFenceEvent = nullptr;
    }
}

void VideoEncoderNVENC::Initialize() {
    //
    // Initialize Encoder
    //

    D3D11_TEXTURE2D_DESC desc;
    m_frameRender->GetTexture()->GetDesc(&desc);
    m_renderWidth = desc.Width;
    m_renderHeight = desc.Height;
    NV_ENC_BUFFER_FORMAT format;
    switch (desc.Format) {
    case DXGI_FORMAT_NV12:
        format = NV_ENC_BUFFER_FORMAT_NV12;
        break;
    case DXGI_FORMAT_P010:
        format = NV_ENC_BUFFER_FORMAT_YUV420_10BIT;
        break;
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
        format = NV_ENC_BUFFER_FORMAT_ABGR;
        break;
    default:
        throw MakeException("Unsupported NVENC input format %d", desc.Format);
    }

    Debug(
        "Initializing CNvEncoder. Width=%d Height=%d Format=%d\n",
        m_renderWidth,
        m_renderHeight,
        format
    );

    // Keep NVENC on its own D3D11 device on the same adapter so a KeyedMutex wait queued
    // on the render context (e.g. a heavy game frame) cannot stall encoding completed inputs.
    m_separateDevice = false;
    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<ID3D11Device5> renderDevice5;
    if (SUCCEEDED(m_pD3DRender->GetDevice()->QueryInterface(IID_PPV_ARGS(&dxgiDevice)))
        && SUCCEEDED(dxgiDevice->GetAdapter(&adapter))
        && SUCCEEDED(m_pD3DRender->GetDevice()->QueryInterface(IID_PPV_ARGS(&renderDevice5)))
        && SUCCEEDED(m_pD3DRender->GetContext()->QueryInterface(IID_PPV_ARGS(&m_renderContext4)))
        && SUCCEEDED(renderDevice5->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_plainFence)))) {
        m_plainFenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        D3D_FEATURE_LEVEL level;
        if (m_plainFenceEvent
            && SUCCEEDED(D3D11CreateDevice(
                adapter.Get(),
                D3D_DRIVER_TYPE_UNKNOWN,
                nullptr,
                0,
                nullptr,
                0,
                D3D11_SDK_VERSION,
                &m_encodeDevice,
                &level,
                &m_encodeContext
            ))) {
            m_separateDevice = true;
        }
    }

    auto initEncoder = [&](ID3D11Device* device, bool sharedInputs) {
        try {
            m_NvNecoder = std::make_shared<NvEncoderD3D11>(
                device, m_renderWidth, m_renderHeight, format, 0, false, false, sharedInputs
            );
        } catch (NVENCException e) {
            throw MakeException(
                "NvEnc NvEncoderD3D11 failed. Code=%d %hs\n", e.getErrorCode(), e.what()
            );
        }

        NV_ENC_INITIALIZE_PARAMS initializeParams = { NV_ENC_INITIALIZE_PARAMS_VER };
        NV_ENC_CONFIG encodeConfig = { NV_ENC_CONFIG_VER };
        initializeParams.encodeConfig = &encodeConfig;

        const GUID codecGuid = m_codec == ALVR_CODEC_HEVC ? NV_ENC_CODEC_HEVC_GUID
            : m_codec == ALVR_CODEC_AV1                   ? NV_ENC_CODEC_AV1_GUID
                                                          : NV_ENC_CODEC_H264_GUID;
        const bool allowSubFrame = m_sliceCount > 1
            && (m_codec == ALVR_CODEC_H264 || m_codec == ALVR_CODEC_HEVC)
            && (Settings_Instance()->m_nvencPFrameStrategy == -1
                || Settings_Instance()->m_nvencPFrameStrategy == 1);
        m_subFrameWrite = allowSubFrame
            && m_NvNecoder->GetCapabilityValue(codecGuid, NV_ENC_CAPS_SUPPORT_SUBFRAME_READBACK)
                == 1;

        FillEncodeConfig(
            initializeParams,
            m_refreshRate,
            m_renderWidth,
            m_renderHeight,
            m_bitrateInMBits * 1'000'000L
        );
        try {
            m_NvNecoder->CreateEncoder(&initializeParams);
        } catch (NVENCException e) {
            m_NvNecoder.reset();
            if (e.getErrorCode() == NV_ENC_ERR_INVALID_PARAM) {
                throw MakeException(
                    "This GPU does not support H.265 encoding. (NvEncoderCuda NV_ENC_ERR_INVALID_PARAM)"
                );
            }
            throw MakeException("NvEnc CreateEncoder failed. Code=%d %hs", e.getErrorCode(), e.what());
        }
    };

    if (m_separateDevice) {
        bool ok = false;
        try {
            initEncoder(m_encodeDevice.Get(), true);
            const uint32_t count = m_NvNecoder->GetEncoderBufferCount();
            m_plainInputs.reserve(count);
            ok = true;
            for (uint32_t i = 0; i < count; ++i) {
                auto opened = OpenOnRenderDevice(
                    static_cast<ID3D11Texture2D*>(m_NvNecoder->GetInputFrame(i)->inputPtr)
                );
                if (!opened) {
                    ok = false;
                    break;
                }
                m_plainInputs.push_back(std::move(opened));
            }
        } catch (const std::exception& e) {
            Warn("NVENC dedicated device unavailable, falling back to shared device: %s", e.what());
        }
        if (ok) {
            Info("NVENC using dedicated D3D11 device.\n");
        } else {
            m_plainInputs.clear();
            if (m_NvNecoder) {
                m_NvNecoder->DestroyEncoder();
                m_NvNecoder.reset();
            }
            m_encodeContext.Reset();
            m_encodeDevice.Reset();
            m_plainFence.Reset();
            m_renderContext4.Reset();
            if (m_plainFenceEvent) {
                CloseHandle(m_plainFenceEvent);
                m_plainFenceEvent = nullptr;
            }
            m_separateDevice = false;
        }
    }

    if (!m_separateDevice) {
        initEncoder(m_pD3DRender->GetDevice(), false);
    }

    if (m_subFrameWrite) {
        Info("NVENC sub-frame streaming enabled (%u slices).\n", m_sliceCount);
    } else if (m_sliceCount > 1) {
        Info("NVENC multi-slice enabled (%u slices, whole-frame readback).\n", m_sliceCount);
    }

    Debug("CNvEncoder is successfully initialized.\n");
}

void VideoEncoderNVENC::Shutdown() {
    std::vector<std::vector<uint8_t>> vPacket;
    if (m_NvNecoder)
        m_NvNecoder->EndEncode(vPacket);

    for (std::vector<uint8_t>& packet : vPacket) {
        if (fpOut) {
            fpOut.write(reinterpret_cast<char*>(packet.data()), packet.size());
        }
    }
    if (m_NvNecoder) {
        m_NvNecoder->DestroyEncoder();
        m_NvNecoder.reset();
    }
    m_sharedInputs.clear();
    m_plainInputs.clear();
    m_plainFence.Reset();
    m_renderContext4.Reset();
    m_encodeContext.Reset();
    m_encodeDevice.Reset();
    if (m_plainFenceEvent) {
        CloseHandle(m_plainFenceEvent);
        m_plainFenceEvent = nullptr;
    }
    m_separateDevice = false;

    Debug("CNvEncoder::Shutdown\n");

    if (fpOut) {
        fpOut.close();
    }
}

ComPtr<ID3D11Texture2D> VideoEncoderNVENC::OpenOnRenderDevice(ID3D11Texture2D* encodeTexture) {
    ComPtr<IDXGIResource1> resource;
    HANDLE handle = nullptr;
    if (!encodeTexture || FAILED(encodeTexture->QueryInterface(IID_PPV_ARGS(&resource)))
        || FAILED(resource->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &handle))) {
        return nullptr;
    }
    ComPtr<ID3D11Device1> renderDevice1;
    ComPtr<ID3D11Texture2D> opened;
    const HRESULT hr = SUCCEEDED(m_pD3DRender->GetDevice()->QueryInterface(IID_PPV_ARGS(&renderDevice1)))
        ? renderDevice1->OpenSharedResource1(handle, IID_PPV_ARGS(&opened))
        : E_FAIL;
    CloseHandle(handle);
    return SUCCEEDED(hr) ? opened : nullptr;
}

void VideoEncoderNVENC::WaitPlainFence(uint64_t value) {
    if (m_plainFence->GetCompletedValue() < value) {
        if (SUCCEEDED(m_plainFence->SetEventOnCompletion(value, m_plainFenceEvent))) {
            WaitForSingleObject(m_plainFenceEvent, 2000);
        }
    }
}

ComPtr<ID3D11Texture2D> VideoEncoderNVENC::CreateInput() {
    // With B-frames an input stays in use after Transmit.
    if (m_NvNecoder->GetEncoderBufferCount() > 1) {
        return nullptr;
    }
    auto* encodeTexture = static_cast<ID3D11Texture2D*>(m_NvNecoder->AddInput());
    if (!m_separateDevice) {
        return encodeTexture;
    }
    auto opened = OpenOnRenderDevice(encodeTexture);
    if (!opened) {
        return nullptr;
    }
    m_sharedInputs[opened.Get()] = m_NvNecoder->FindInput(encodeTexture);
    return opened;
}

void VideoEncoderNVENC::Transmit(
    ID3D11Texture2D* pTexture, uint64_t presentationTime, uint64_t targetTimestampNs, bool insertIDR
) {
    auto params = GetDynamicEncoderParams();
    if (params.updated) {
        m_bitrateInMBits = params.bitrate_bps / 1'000'000;
        NV_ENC_INITIALIZE_PARAMS initializeParams = { NV_ENC_INITIALIZE_PARAMS_VER };
        NV_ENC_CONFIG encodeConfig = { NV_ENC_CONFIG_VER };
        initializeParams.encodeConfig = &encodeConfig;
        FillEncodeConfig(
            initializeParams,
            params.framerate,
            m_renderWidth,
            m_renderHeight,
            m_bitrateInMBits * 1'000'000L
        );
        NV_ENC_RECONFIGURE_PARAMS reconfigureParams = { NV_ENC_RECONFIGURE_PARAMS_VER };
        reconfigureParams.reInitEncodeParams = initializeParams;
        m_NvNecoder->Reconfigure(&reconfigureParams);
    }

    std::vector<std::vector<uint8_t>> vPacket;

    int input = -1;
    ContextLock lock(m_separateDevice ? nullptr : m_sharedContext);
    if (m_separateDevice) {
        auto it = m_sharedInputs.find(pTexture);
        if (it != m_sharedInputs.end()) {
            input = it->second;
        } else {
            const uint32_t bfrIdx = m_NvNecoder->GetNextInputIndex();
            uint64_t fenceValue = 0;
            {
                ContextLock renderLock(m_sharedContext);
                m_pD3DRender->GetContext()->CopyResource(m_plainInputs[bfrIdx].Get(), pTexture);
                fenceValue = ++m_plainFenceValue;
                m_renderContext4->Signal(m_plainFence.Get(), fenceValue);
                m_renderContext4->Flush();
            }
            WaitPlainFence(fenceValue);
        }
    } else {
        input = m_NvNecoder->FindInput(pTexture);
        if (input < 0) {
            const NvEncInputFrame* encoderInputFrame = m_NvNecoder->GetNextInputFrame();

            ID3D11Texture2D* pInputTexture
                = reinterpret_cast<ID3D11Texture2D*>(encoderInputFrame->inputPtr);
            m_pD3DRender->GetContext()->CopyResource(pInputTexture, pTexture);
        }
    }

    NV_ENC_PIC_PARAMS picParams = {};
    if (insertIDR) {
        Debug("Inserting IDR frame.\n");
        picParams.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR;
    }
    if (m_centerQualityBias) {
        // The centers belong to this output, even if composition has moved on.
        const auto& foveation = m_frameRender->GetFoveationParams();
        const auto& shifts = foveation.centerShifts;
        if (m_qpDeltaMap.empty() || memcmp(m_lastCenterShifts, shifts, sizeof(shifts)) != 0) {
            m_qpDeltaMap = BuildFoveationQpMap(foveation, m_centerQualityBias);
            memcpy(m_lastCenterShifts, shifts, sizeof(shifts));
        }
        picParams.qpDeltaMap = m_qpDeltaMap.data();
        picParams.qpDeltaMapSize = static_cast<uint32_t>(m_qpDeltaMap.size());
    }
    if (m_subFrameWrite) {
        bool headersParsed = false;
        uint8_t nextSliceIdx = 0;
        std::vector<unsigned char> headerAccum;
        m_NvNecoder->EncodeFrameSubFrame(
            &picParams,
            lock,
            input,
            [&](const uint8_t* data, uint32_t size, bool isFinal) {
                if (fpOut && data && size > 0) {
                    fpOut.write(reinterpret_cast<const char*>(data), size);
                }
                auto* ptr = const_cast<unsigned char*>(data);
                int len = static_cast<int>(size);
                if (!headersParsed) {
                    if (!headerAccum.empty()) {
                        // NVENC can emit SPS+PPS alone as a tiny leading chunk before Slice 0.
                        // Once Slice 0 arrives, emit the accumulated config NALs and forward Slice 0
                        // directly without copying the slice payload.
                        const bool nextStartsWithNal = ptr && len >= 4
                            && ((ptr[0] == 0 && ptr[1] == 0 && ptr[2] == 1)
                                || (ptr[0] == 0 && ptr[1] == 0 && ptr[2] == 0 && ptr[3] == 1));
                        if (nextStartsWithNal
                            && HasCompleteConfigHeaders(
                                m_codec, headerAccum.data(), static_cast<int>(headerAccum.size())
                            )) {
                            SetVideoConfigNals(
                                headerAccum.data(), static_cast<int>(headerAccum.size()), m_codec
                            );
                            headerAccum.clear();
                            headersParsed = true;
                        } else {
                            if (ptr && len > 0) {
                                headerAccum.insert(headerAccum.end(), ptr, ptr + len);
                            }
                            unsigned char* accPtr = headerAccum.data();
                            int accLen = static_cast<int>(headerAccum.size());
                            if (ExtractVideoConfigNals(m_codec, accPtr, accLen) || isFinal) {
                                headersParsed = true;
                                if (accLen > 0 || (isFinal && nextSliceIdx > 0)) {
                                    VideoSendSlice(
                                        targetTimestampNs,
                                        accPtr,
                                        accLen,
                                        insertIDR,
                                        nextSliceIdx++,
                                        isFinal
                                    );
                                }
                                headerAccum.clear();
                            }
                            return;
                        }
                    } else if (ptr && len >= 4 && StartsWithConfigHeader(m_codec, ptr, len)) {
                        if (ExtractVideoConfigNals(m_codec, ptr, len)) {
                            headersParsed = true;
                        } else if (!isFinal) {
                            headerAccum.assign(ptr, ptr + len);
                            return;
                        } else {
                            headersParsed = true;
                        }
                    } else {
                        headersParsed = true;
                    }
                }
                if (len > 0 || (isFinal && nextSliceIdx > 0)) {
                    VideoSendSlice(
                        targetTimestampNs, ptr, len, insertIDR, nextSliceIdx++, isFinal
                    );
                }
            }
        );
        return;
    }

    m_NvNecoder->EncodeFrame(vPacket, &picParams, lock, input);

    for (std::vector<uint8_t>& packet : vPacket) {
        uint8_t* buf = packet.data();
        int len = (int)packet.size();

        // NVENC's AV1 encoding includes a bunch of IVF wrapping,
        // so we need to strip it down to just the OBUs
        if (m_codec == ALVR_CODEC_AV1) {
            const uint8_t ivf_magic[4] = { 0x44, 0x4B, 0x49, 0x46 };
            if (len >= 4 && !memcmp(buf, ivf_magic, 4)) {
                buf += 32;
                len -= 32;
            }
            if (len <= 12) {
                continue;
            }
            buf += 12; // skip past the IVF packet size header thing
            len -= 12;
        }

        if (len <= 0) {
            continue;
        }

        if (fpOut) {
            fpOut.write(reinterpret_cast<char*>(buf), len);
        }

        ParseFrameNals(m_codec, buf, len, targetTimestampNs, insertIDR);
    }
}

void VideoEncoderNVENC::FillEncodeConfig(
    NV_ENC_INITIALIZE_PARAMS& initializeParams,
    int refreshRate,
    int renderWidth,
    int renderHeight,
    uint64_t bitrate_bps
) {
    auto& encodeConfig = *initializeParams.encodeConfig;

    GUID encoderGUID;
    switch (m_codec) {
    case ALVR_CODEC_H264:
        encoderGUID = NV_ENC_CODEC_H264_GUID;
        break;
    case ALVR_CODEC_HEVC:
        encoderGUID = NV_ENC_CODEC_HEVC_GUID;
        break;
    case ALVR_CODEC_AV1:
        encoderGUID = NV_ENC_CODEC_AV1_GUID;
        break;
    }

    GUID qualityPreset;
    // See recommended NVENC settings for low-latency encoding.
    // https://docs.nvidia.com/video-technologies/video-codec-sdk/nvenc-video-encoder-api-prog-guide/#recommended-nvenc-settings
    switch (Settings_Instance()->m_nvencQualityPreset) {
    case 7:
        qualityPreset = NV_ENC_PRESET_P7_GUID;
        break;
    case 6:
        qualityPreset = NV_ENC_PRESET_P6_GUID;
        break;
    case 5:
        qualityPreset = NV_ENC_PRESET_P5_GUID;
        break;
    case 4:
        qualityPreset = NV_ENC_PRESET_P4_GUID;
        break;
    case 3:
        qualityPreset = NV_ENC_PRESET_P3_GUID;
        break;
    case 2:
        qualityPreset = NV_ENC_PRESET_P2_GUID;
        break;
    case 1:
    default:
        qualityPreset = NV_ENC_PRESET_P1_GUID;
        break;
    }

    NV_ENC_TUNING_INFO tuningPreset
        = static_cast<NV_ENC_TUNING_INFO>(Settings_Instance()->m_nvencTuningPreset);

    m_NvNecoder->CreateDefaultEncoderParams(
        &initializeParams, encoderGUID, qualityPreset, tuningPreset
    );

    initializeParams.encodeWidth = initializeParams.darWidth = renderWidth;
    initializeParams.encodeHeight = initializeParams.darHeight = renderHeight;
    initializeParams.frameRateNum = refreshRate;
    initializeParams.frameRateDen = 1;

    if (Settings_Instance()->m_nvencRefreshRate != -1) {
        initializeParams.frameRateNum = Settings_Instance()->m_nvencRefreshRate;
    }

    initializeParams.enableWeightedPrediction
        = Settings_Instance()->m_nvencEnableWeightedPrediction;

    // 16 is recommended when using reference frame invalidation. But it has caused bad visual
    // quality. Now, use 0 (use default).
    uint32_t maxNumRefFrames = 0;
    uint32_t gopLength = NVENC_INFINITE_GOPLENGTH;

    if (Settings_Instance()->m_nvencMaxNumRefFrames != -1) {
        maxNumRefFrames = Settings_Instance()->m_nvencMaxNumRefFrames;
    }
    if (Settings_Instance()->m_nvencGopLength != -1) {
        gopLength = Settings_Instance()->m_nvencGopLength;
    }

    switch (m_codec) {
    case ALVR_CODEC_H264: {
        // Each chroma sample covers four pixels, making quantization errors more visible.
        encodeConfig.rcParams.cbQPIndexOffset = -2;
        encodeConfig.rcParams.crQPIndexOffset = -2;
        auto& config = encodeConfig.encodeCodecConfig.h264Config;
        config.repeatSPSPPS = 1;
        config.enableIntraRefresh = Settings_Instance()->m_nvencEnableIntraRefresh;

        if (Settings_Instance()->m_nvencIntraRefreshPeriod != -1) {
            config.intraRefreshPeriod = Settings_Instance()->m_nvencIntraRefreshPeriod;
        }
        if (Settings_Instance()->m_nvencIntraRefreshCount != -1) {
            config.intraRefreshCnt = Settings_Instance()->m_nvencIntraRefreshCount;
        }

        switch (Settings_Instance()->m_entropyCoding) {
        case ALVR_CABAC:
            config.entropyCodingMode = NV_ENC_H264_ENTROPY_CODING_MODE_CABAC;
            break;
        case ALVR_CAVLC:
            config.entropyCodingMode = NV_ENC_H264_ENTROPY_CODING_MODE_CAVLC;
            break;
        }

        config.maxNumRefFrames = maxNumRefFrames;
        config.idrPeriod = gopLength;
        if (m_sliceCount > 1) {
            config.sliceMode = 3;
            config.sliceModeData = m_sliceCount;
        }

        if (Settings_Instance()->m_fillerData) {
            config.enableFillerDataInsertion = Settings_Instance()->m_rateControlMode == ALVR_CBR;
        }

        config.h264VUIParameters.videoSignalTypePresentFlag = 1;
        config.h264VUIParameters.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
        config.h264VUIParameters.videoFullRangeFlag = 1;
        config.h264VUIParameters.colourDescriptionPresentFlag = 1;
        if (Settings_Instance()->m_enableHdr) {
            config.h264VUIParameters.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT2020;
            config.h264VUIParameters.transferCharacteristics
                = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_SRGB;
            config.h264VUIParameters.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT2020_NCL;
        } else {
            config.h264VUIParameters.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
            config.h264VUIParameters.transferCharacteristics
                = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_SRGB;
            config.h264VUIParameters.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT709;
        }
    } break;
    case ALVR_CODEC_HEVC: {
        auto& config = encodeConfig.encodeCodecConfig.hevcConfig;
        config.repeatSPSPPS = 1;
        config.enableIntraRefresh = Settings_Instance()->m_nvencEnableIntraRefresh;

        if (Settings_Instance()->m_nvencIntraRefreshPeriod != -1) {
            config.intraRefreshPeriod = Settings_Instance()->m_nvencIntraRefreshPeriod;
        }
        if (Settings_Instance()->m_nvencIntraRefreshCount != -1) {
            config.intraRefreshCnt = Settings_Instance()->m_nvencIntraRefreshCount;
        }

        config.maxNumRefFramesInDPB = maxNumRefFrames;
        config.idrPeriod = gopLength;
        if (m_sliceCount > 1) {
            config.sliceMode = 3;
            config.sliceModeData = m_sliceCount;
        }

        if (Settings_Instance()->m_use10bitEncoder) {
            encodeConfig.encodeCodecConfig.hevcConfig.pixelBitDepthMinus8 = 2;
        }

        if (Settings_Instance()->m_fillerData) {
            config.enableFillerDataInsertion = Settings_Instance()->m_rateControlMode == ALVR_CBR;
        }

        config.hevcVUIParameters.videoSignalTypePresentFlag = 1;
        config.hevcVUIParameters.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
        config.hevcVUIParameters.videoFullRangeFlag = 1;
        config.hevcVUIParameters.colourDescriptionPresentFlag = 1;
        if (Settings_Instance()->m_enableHdr) {
            config.hevcVUIParameters.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT2020;
            config.hevcVUIParameters.transferCharacteristics
                = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_SRGB;
            config.hevcVUIParameters.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT2020_NCL;
        } else {
            config.hevcVUIParameters.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
            config.hevcVUIParameters.transferCharacteristics
                = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_SRGB;
            config.hevcVUIParameters.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT709;
        }
    } break;
    case ALVR_CODEC_AV1: {
        auto& config = encodeConfig.encodeCodecConfig.av1Config;
        config.repeatSeqHdr = 1;
        config.enableIntraRefresh = Settings_Instance()->m_nvencEnableIntraRefresh;

        if (Settings_Instance()->m_nvencIntraRefreshPeriod != -1) {
            config.intraRefreshPeriod = Settings_Instance()->m_nvencIntraRefreshPeriod;
        }
        if (Settings_Instance()->m_nvencIntraRefreshCount != -1) {
            config.intraRefreshCnt = Settings_Instance()->m_nvencIntraRefreshCount;
        }

        config.maxNumRefFramesInDPB = maxNumRefFrames;
        config.idrPeriod = gopLength;

        if (Settings_Instance()->m_use10bitEncoder) {
            config.pixelBitDepthMinus8 = 2;
        }

        if (Settings_Instance()->m_fillerData) {
            config.enableBitstreamPadding = Settings_Instance()->m_rateControlMode == ALVR_CBR;
        }

        config.chromaFormatIDC = 1; // 4:2:0, 4:4:4 currently not supported
        config.colorRange = 1;
        if (Settings_Instance()->m_enableHdr) {
            config.colorPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT2020;
            config.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_SRGB;
            config.matrixCoefficients = NV_ENC_VUI_MATRIX_COEFFS_BT2020_NCL;
        } else {
            config.colorPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
            config.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_SRGB;
            config.matrixCoefficients = NV_ENC_VUI_MATRIX_COEFFS_BT709;
        }
    } break;
    }

    // Disable automatic IDR insertion by NVENC. We need to manually insert IDR when packet is
    // dropped if don't use reference frame invalidation.
    encodeConfig.gopLength = gopLength;
    encodeConfig.frameIntervalP = 1;

    if (Settings_Instance()->m_nvencPFrameStrategy != -1) {
        encodeConfig.frameIntervalP = Settings_Instance()->m_nvencPFrameStrategy;
    }

    if (m_subFrameWrite) {
        initializeParams.enableEncodeAsync = 0;
        initializeParams.reportSliceOffsets = 1;
        initializeParams.enableSubFrameWrite = 1;
    }

    switch (Settings_Instance()->m_rateControlMode) {
    case ALVR_CBR:
        encodeConfig.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
        break;
    case ALVR_VBR:
        encodeConfig.rcParams.rateControlMode = NV_ENC_PARAMS_RC_VBR;
        break;
    }
    encodeConfig.rcParams.multiPass
        = static_cast<NV_ENC_MULTI_PASS>(Settings_Instance()->m_nvencMultiPass);
    encodeConfig.rcParams.lowDelayKeyFrameScale = 1;
    if (m_centerQualityBias) {
        encodeConfig.rcParams.qpMapMode = NV_ENC_QP_MAP_DELTA;
    }

    if (Settings_Instance()->m_nvencLowDelayKeyFrameScale != -1) {
        encodeConfig.rcParams.lowDelayKeyFrameScale
            = Settings_Instance()->m_nvencLowDelayKeyFrameScale;
    }

    uint32_t maxFrameSize = static_cast<uint32_t>(bitrate_bps / refreshRate);
    Debug("VideoEncoderNVENC: maxFrameSize=%d bits\n", maxFrameSize);
    encodeConfig.rcParams.vbvBufferSize = maxFrameSize * 1.1;
    encodeConfig.rcParams.vbvInitialDelay = maxFrameSize * 1.1;
    encodeConfig.rcParams.maxBitRate = static_cast<uint32_t>(bitrate_bps);
    encodeConfig.rcParams.averageBitRate = static_cast<uint32_t>(bitrate_bps);
    if (Settings_Instance()->m_nvencAdaptiveQuantizationMode == SpatialAQ) {
        encodeConfig.rcParams.enableAQ = 1;
    } else if (Settings_Instance()->m_nvencAdaptiveQuantizationMode == TemporalAQ) {
        encodeConfig.rcParams.enableTemporalAQ = 1;
    }

    if (Settings_Instance()->m_nvencRateControlMode != -1) {
        encodeConfig.rcParams.rateControlMode
            = (NV_ENC_PARAMS_RC_MODE)Settings_Instance()->m_nvencRateControlMode;
    }
    if (Settings_Instance()->m_nvencRcBufferSize != -1) {
        encodeConfig.rcParams.vbvBufferSize = Settings_Instance()->m_nvencRcBufferSize;
    }
    if (Settings_Instance()->m_nvencRcInitialDelay != -1) {
        encodeConfig.rcParams.vbvInitialDelay = Settings_Instance()->m_nvencRcInitialDelay;
    }
    if (Settings_Instance()->m_nvencRcMaxBitrate != -1) {
        encodeConfig.rcParams.maxBitRate = Settings_Instance()->m_nvencRcMaxBitrate;
    }
    if (Settings_Instance()->m_nvencRcAverageBitrate != -1) {
        encodeConfig.rcParams.averageBitRate = Settings_Instance()->m_nvencRcAverageBitrate;
    }
}
