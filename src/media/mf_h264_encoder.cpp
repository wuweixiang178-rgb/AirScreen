#include "airscreen_media.h"
#include "airscreen_bitstream.h"
#include "airscreen_utils.h"

#ifdef _WIN32
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <codecapi.h>
#include <wmcodecdsp.h>

#include <deque>
#include <algorithm>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <chrono>

namespace airscreen::media {

class MfH264HardwareEncoder : public IVideoEncoder {
private:
    class MftEventCallback : public IMFAsyncCallback {
    public:
        explicit MftEventCallback(MfH264HardwareEncoder* owner)
            : m_owner(owner) {}

        void DetachOwner() noexcept {
            m_owner.store(nullptr, std::memory_order_release);
        }

        // IUnknown
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
            if (!ppv) return E_POINTER;
            if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFAsyncCallback)) {
                *ppv = static_cast<IMFAsyncCallback*>(this);
                AddRef();
                return S_OK;
            }
            *ppv = nullptr;
            return E_NOINTERFACE;
        }

        ULONG STDMETHODCALLTYPE AddRef() override {
            return static_cast<ULONG>(m_refCount.fetch_add(1, std::memory_order_relaxed) + 1);
        }

        ULONG STDMETHODCALLTYPE Release() override {
            ULONG rc = static_cast<ULONG>(m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1);
            if (rc == 0) {
                delete this;
            }
            return rc;
        }

        // IMFAsyncCallback
        HRESULT STDMETHODCALLTYPE GetParameters(DWORD* pdwFlags, DWORD* pdwQueue) override {
            if (pdwFlags) *pdwFlags = MFASYNC_FAST_IO_PROCESSING_CALLBACK;
            if (pdwQueue) *pdwQueue = MFASYNC_CALLBACK_QUEUE_MULTITHREADED;
            return S_OK;
        }

        HRESULT STDMETHODCALLTYPE Invoke(IMFAsyncResult* pAsyncResult) override {
            MfH264HardwareEncoder* owner = m_owner.load(std::memory_order_acquire);
            if (owner) {
                owner->OnAsyncEvent(pAsyncResult);
            }
            return S_OK;
        }

    private:
        ~MftEventCallback() = default;
        std::atomic<LONG> m_refCount{1};
        std::atomic<MfH264HardwareEncoder*> m_owner{nullptr};
    };

public:
    MfH264HardwareEncoder() {
        MFStartup(MF_VERSION);
    }

    ~MfH264HardwareEncoder() override {
        Shutdown();
        MFShutdown();
    }

    AirScreenError Initialize(
        ID3D11Device* shared_d3d_device,
        const VideoEncoderConfig& config,
        std::string* out_encoder_name) override
    {
        Shutdown();
        m_config = config;
        m_d3dDevice = shared_d3d_device;
        m_isAsyncMft = false;
        m_asyncEventMode = false;
        m_isD3dAware = false;
        m_shuttingDown = false;
        m_inCallback = false;
        m_needInputCount = 0;
        m_haveOutputCount = 0;
        m_inFlightFrames = 0;
        m_pendingIdr = true;
        m_outSamples.clear();
        m_cachedSps.clear();
        m_cachedPps.clear();

        MFT_REGISTER_TYPE_INFO outInfo = { MFMediaType_Video, MFVideoFormat_H264 };
        IMFActivate** ppActivate = nullptr;
        UINT32 count = 0;

        UINT32 hwFlags = MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER;
        HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, hwFlags, nullptr, &outInfo, &ppActivate, &count);
        if (FAILED(hr) || count == 0) {
            UINT32 swFlags = MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER;
            hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, swFlags, nullptr, &outInfo, &ppActivate, &count);
        }

        if (FAILED(hr) || count == 0) {
            AS_LOG_ERROR("Encoder", "No H.264 Media Foundation encoder MFT found (hr=0x%08X)", hr);
            return AS_ERR_CODEC_INIT_FAILED;
        }

        bool activatedAndConfigured = false;
        auto tryConfigureCandidate = [&](IMFActivate* act) -> bool {
            m_codecApi.Reset();
            m_encoder.Reset();
            m_dxgiManager.Reset();
            m_isAsyncMft = false;
            m_isD3dAware = false;

            WCHAR friendlyName[128] = L"Media Foundation H.264 Encoder";
            act->GetString(MFT_FRIENDLY_NAME_Attribute, friendlyName, ARRAYSIZE(friendlyName), nullptr);
            m_encoderName = util::WideToUtf8(friendlyName);

            if (FAILED(act->ActivateObject(IID_PPV_ARGS(&m_encoder))) || !m_encoder) {
                return false;
            }

            ComPtr<IMFAttributes> attr;
            if (SUCCEEDED(m_encoder->GetAttributes(&attr)) && attr) {
                UINT32 isAsync = 0;
                if (SUCCEEDED(attr->GetUINT32(MF_TRANSFORM_ASYNC, &isAsync)) && isAsync) {
                    attr->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
                    m_isAsyncMft = true;
                }
                UINT32 d3dAware = 0;
                if (SUCCEEDED(attr->GetUINT32(MF_SA_D3D11_AWARE, &d3dAware)) && d3dAware) {
                    m_isD3dAware = true;
                }
                attr->SetUINT32(MF_LOW_LATENCY, TRUE);
            }

            if (m_d3dDevice) {
                UINT resetToken = 0;
                if (SUCCEEDED(MFCreateDXGIDeviceManager(&resetToken, &m_dxgiManager))) {
                    m_dxgiManager->ResetDevice(m_d3dDevice.Get(), resetToken);
                    m_encoder->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(m_dxgiManager.Get()));
                }
            }

            m_encoder.As(&m_codecApi);
            ApplyLowLatencyCodecProperties();

            auto makeOutType = [&](UINT32 profile, bool setHighLevel) -> ComPtr<IMFMediaType> {
                ComPtr<IMFMediaType> ot;
                MFCreateMediaType(&ot);
                ot->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                ot->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
                ot->SetUINT32(MF_MT_AVG_BITRATE, m_config.target_bitrate_kbps * 1000);
                ot->SetUINT32(MF_MT_MAX_KEYFRAME_SPACING, m_config.gop_size_frames > 0 ? m_config.gop_size_frames : 300);
                MFSetAttributeSize(ot.Get(), MF_MT_FRAME_SIZE, m_config.width, m_config.height);
                MFSetAttributeRatio(ot.Get(), MF_MT_FRAME_RATE, m_config.fps, 1);
                MFSetAttributeRatio(ot.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
                ot->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
                if (profile != 0) {
                    ot->SetUINT32(MF_MT_MPEG2_PROFILE, profile);
                }
                if (setHighLevel) {
                    ot->SetUINT32(MF_MT_MPEG2_LEVEL, eAVEncH264VLevel5_1);
                }
                return ot;
            };

            const UINT32 profiles[] = {
                eAVEncH264VProfile_High,
                eAVEncH264VProfile_Main,
                eAVEncH264VProfile_Base,
                0u
            };
            const bool needHighLevel = (m_config.width * m_config.height > 1920u * 1080u) || (m_config.target_bitrate_kbps > 25000u);
            HRESULT outHr = E_FAIL;
            bool outOk = false;
            for (UINT32 p : profiles) {
                if (needHighLevel) {
                    auto ot51 = makeOutType(p, true);
                    outHr = m_encoder->SetOutputType(0, ot51.Get(), 0);
                    if (SUCCEEDED(outHr)) {
                        outOk = true;
                        break;
                    }
                }
                auto ot = makeOutType(p, false);
                outHr = m_encoder->SetOutputType(0, ot.Get(), 0);
                if (SUCCEEDED(outHr)) {
                    outOk = true;
                    break;
                }
            }
            if (!outOk) {
                AS_LOG_WARN("Encoder", "Encoder '%s' rejected SetOutputType (%ux%u @ %ufps, %u kbps, hr=0x%08X)",
                            m_encoderName.c_str(), m_config.width, m_config.height, m_config.fps,
                            m_config.target_bitrate_kbps, outHr);
                return false;
            }

            ComPtr<IMFMediaType> inType;
            MFCreateMediaType(&inType);
            inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
            MFSetAttributeSize(inType.Get(), MF_MT_FRAME_SIZE, m_config.width, m_config.height);
            MFSetAttributeRatio(inType.Get(), MF_MT_FRAME_RATE, m_config.fps, 1);
            MFSetAttributeRatio(inType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
            inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);

            HRESULT inHr = m_encoder->SetInputType(0, inType.Get(), 0);
            if (FAILED(inHr)) {
                AS_LOG_WARN("Encoder", "Encoder '%s' rejected SetInputType NV12 (%ux%u, hr=0x%08X)",
                            m_encoderName.c_str(), m_config.width, m_config.height, inHr);
                return false;
            }

            if (out_encoder_name) *out_encoder_name = m_encoderName;
            return true;
        };

        for (UINT32 i = 0; i < count; ++i) {
            if (!activatedAndConfigured && tryConfigureCandidate(ppActivate[i])) {
                activatedAndConfigured = true;
            }
            ppActivate[i]->Release();
        }
        CoTaskMemFree(ppActivate);

        if (!activatedAndConfigured) {
            // Try software / sync fallback MFT if hardware MFT rejected the resolution/parameters
            IMFActivate** swAct = nullptr;
            UINT32 swCount = 0;
            if (SUCCEEDED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER,
                                    MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
                                    nullptr, &outInfo, &swAct, &swCount))) {
                for (UINT32 i = 0; i < swCount; ++i) {
                    if (!activatedAndConfigured && tryConfigureCandidate(swAct[i])) {
                        activatedAndConfigured = true;
                    }
                    swAct[i]->Release();
                }
                CoTaskMemFree(swAct);
            }
        }

        if (!activatedAndConfigured) {
            m_codecApi.Reset();
            m_encoder.Reset();
            m_dxgiManager.Reset();
            return AS_ERR_CODEC_INIT_FAILED;
        }

        ApplyLowLatencyCodecProperties();

        ComPtr<IMFMediaType> curOutType;
        if (SUCCEEDED(m_encoder->GetOutputCurrentType(0, &curOutType)) && curOutType) {
            UINT8* seqHdr = nullptr;
            UINT32 seqLen = 0;
            if (SUCCEEDED(curOutType->GetAllocatedBlob(MF_MT_MPEG_SEQUENCE_HEADER, &seqHdr, &seqLen)) &&
                seqHdr && seqLen > 0) {
                H264BitstreamHelper::ExtractSpsPps(seqHdr, seqLen, &m_cachedSps, &m_cachedPps);
                if (!m_cachedSps.empty()) {
                    m_cachedSps = H264BitstreamHelper::RewriteSpsForZeroReorder(m_cachedSps);
                }
                CoTaskMemFree(seqHdr);
            }
        }

        m_encoder->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);

        if (m_isAsyncMft && SUCCEEDED(m_encoder.As(&m_eventGen)) && m_eventGen) {
            m_eventCb.Attach(new MftEventCallback(this));
            HRESULT bgeHr = m_eventGen->BeginGetEvent(m_eventCb.Get(), nullptr);
            if (SUCCEEDED(bgeHr)) {
                m_asyncEventMode = true;
            } else {
                AS_LOG_WARN("Encoder", "BeginGetEvent failed (hr=0x%08X); falling back to polling drain", bgeHr);
                m_eventCb->DetachOwner();
                m_eventCb.Reset();
                m_eventGen.Reset();
            }
        }

        m_encoder->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

        AS_LOG_INFO("Encoder", "Initialized H.264 encoder '%s' (%ux%u @ %ufps, %u kbps, gop=%u, async_cb=%d)",
                    m_encoderName.c_str(), m_config.width, m_config.height, m_config.fps,
                    m_config.target_bitrate_kbps, m_config.gop_size_frames, m_asyncEventMode ? 1 : 0);
        return AS_OK;
    }

    AirScreenError EncodeFrame(
        const GpuFramePacket& input_frame,
        bool force_idr_keyframe,
        EncodedFramePacket* out_encoded) override
    {
        if (!m_encoder || !input_frame.nv12_texture || !out_encoded) {
            return AS_ERR_INVALID_ARG;
        }

        if (force_idr_keyframe) {
            m_pendingIdr = true;
        }

        if (m_isAsyncMft) {
            if (m_asyncEventMode) {
                PullReadyOutputs();
                bool readyForInput = false;
                {
                    std::unique_lock<std::mutex> lk(m_eventMutex);
                    readyForInput = m_eventCv.wait_for(lk, std::chrono::milliseconds(2), [this]() {
                        return m_shuttingDown || m_needInputCount > 0;
                    });
                    if (m_shuttingDown) return AS_ERR_NOT_INITIALIZED;
                    readyForInput = (m_needInputCount > 0);
                }
                if (!readyForInput) {
                    PullReadyOutputs();
                    if (!m_outSamples.empty()) {
                        return EmitQueuedSample(input_frame.capture_qpc_us, out_encoded);
                    }
                    return AS_ERR_CODEC_NEED_MORE_INPUT;
                }
            } else {
                DrainOutputs(m_needInputCount > 0 ? 0 : 2, /*stopOnSampleReady=*/false);
                if (m_needInputCount == 0) {
                    if (!m_outSamples.empty()) {
                        return EmitQueuedSample(input_frame.capture_qpc_us, out_encoded);
                    }
                    return AS_ERR_CODEC_NEED_MORE_INPUT;
                }
            }
        }

        if (m_pendingIdr && m_codecApi) {
            VARIANT var = {};
            var.vt = VT_UI4;
            var.ulVal = 1;
            m_codecApi->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &var);
        }

        ComPtr<IMFMediaBuffer> dxgiMediaBuffer;
        HRESULT hr = MFCreateDXGISurfaceBuffer(
            __uuidof(ID3D11Texture2D),
            input_frame.nv12_texture.Get(),
            0,
            FALSE,
            &dxgiMediaBuffer);
        if (FAILED(hr)) {
            AS_LOG_WARN("Encoder", "MFCreateDXGISurfaceBuffer failed hr=0x%08X", hr);
            return AS_ERR_CODEC_INIT_FAILED;
        }

        ComPtr<IMFSample> inSample;
        MFCreateSample(&inSample);
        inSample->AddBuffer(dxgiMediaBuffer.Get());
        LONGLONG sampleTime100ns = static_cast<LONGLONG>(input_frame.capture_qpc_us * 10);
        LONGLONG duration100ns = 10000000LL / (m_config.fps > 0 ? m_config.fps : 60);
        inSample->SetSampleTime(sampleTime100ns);
        inSample->SetSampleDuration(duration100ns);
        if (m_pendingIdr) {
            inSample->SetUINT32(MFSampleExtension_CleanPoint, 1);
        }

        hr = m_encoder->ProcessInput(0, inSample.Get(), 0);
        if (FAILED(hr)) {
            if (hr == MF_E_NOTACCEPTING && m_asyncEventMode) {
                std::lock_guard<std::mutex> lk(m_eventMutex);
                m_needInputCount = 0;
            }
            return AS_ERR_CODEC_NEED_MORE_INPUT;
        }
        m_pendingIdr = false;
        m_lastInputQpcUs = input_frame.capture_qpc_us;
        if (m_isAsyncMft) {
            if (m_asyncEventMode) {
                {
                    std::lock_guard<std::mutex> lk(m_eventMutex);
                    if (m_needInputCount > 0) m_needInputCount--;
                    m_inFlightFrames++;
                }
                {
                    std::unique_lock<std::mutex> lk(m_eventMutex);
                    m_eventCv.wait_for(lk, std::chrono::milliseconds(12), [this]() {
                        return m_shuttingDown || m_haveOutputCount > 0;
                    });
                    if (m_shuttingDown) return AS_ERR_NOT_INITIALIZED;
                }
                PullReadyOutputs();
            } else {
                if (m_needInputCount > 0) m_needInputCount--;
                m_inFlightFrames++;
                DrainOutputs(5, /*stopOnSampleReady=*/true);
            }
            if (m_outSamples.empty()) {
                return AS_ERR_CODEC_NEED_MORE_INPUT;
            }
            return EmitQueuedSample(input_frame.capture_qpc_us, out_encoded);
        }

        MFT_OUTPUT_STREAM_INFO streamInfo = {};
        m_encoder->GetOutputStreamInfo(0, &streamInfo);

        MFT_OUTPUT_DATA_BUFFER outData = {};
        ComPtr<IMFSample> allocatedSample;
        if ((streamInfo.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) == 0) {
            MFCreateSample(&allocatedSample);
            ComPtr<IMFMediaBuffer> outMemBuf;
            MFCreateMemoryBuffer(streamInfo.cbSize > 0 ? streamInfo.cbSize : 1024 * 1024, &outMemBuf);
            allocatedSample->AddBuffer(outMemBuf.Get());
            outData.pSample = allocatedSample.Get();
        }

        DWORD status = 0;
        hr = m_encoder->ProcessOutput(0, 1, &outData, &status);
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            return AS_ERR_CODEC_NEED_MORE_INPUT;
        }
        if (FAILED(hr)) {
            return AS_ERR_CODEC_INIT_FAILED;
        }

        AirScreenError fillErr = FillEncodedPacket(outData.pSample, input_frame.capture_qpc_us, out_encoded);
        if (!allocatedSample && outData.pSample) {
            outData.pSample->Release();
        }
        if (outData.pEvents) {
            outData.pEvents->Release();
        }
        return fillErr;
    }

    AirScreenError DrainPendingFrame(EncodedFramePacket* out_encoded) override {
        if (!m_encoder || !out_encoded || !m_isAsyncMft) {
            return AS_ERR_CODEC_NEED_MORE_INPUT;
        }
        if (m_asyncEventMode) {
            PullReadyOutputs();
            if (m_outSamples.empty() && m_inFlightFrames > 0) {
                {
                    std::unique_lock<std::mutex> lk(m_eventMutex);
                    if (m_haveOutputCount == 0 && !m_shuttingDown) {
                        m_eventCv.wait_for(lk, std::chrono::milliseconds(1), [this]() {
                            return m_shuttingDown || m_haveOutputCount > 0;
                        });
                    }
                }
                PullReadyOutputs();
            }
        } else {
            if (m_outSamples.empty() && m_inFlightFrames > 0) {
                DrainOutputs(1, /*stopOnSampleReady=*/true);
            }
        }
        if (m_outSamples.empty()) {
            return AS_ERR_CODEC_NEED_MORE_INPUT;
        }
        return EmitQueuedSample(m_lastInputQpcUs, out_encoded);
    }

    static uint32_t ComputeMinQpForBitrate(uint32_t bitrateKbps) noexcept {
        if (bitrateKbps >= 25000u) return 10u;
        if (bitrateKbps >= 15000u) return 14u;
        if (bitrateKbps >= 8000u)  return 16u;
        return 18u;
    }

    static uint32_t ComputeMaxQpForBitrate(uint32_t bitrateKbps) noexcept {
        if (bitrateKbps >= 25000u) return 26u;
        if (bitrateKbps >= 15000u) return 32u;
        if (bitrateKbps >= 8000u)  return 38u;
        return 44u;
    }

    AirScreenError SetDynamicBitrate(uint32_t new_bitrate_kbps) override {
        m_config.target_bitrate_kbps = new_bitrate_kbps;
        m_config.max_bitrate_kbps = (new_bitrate_kbps * 8) / 5;
        if (!m_codecApi) {
            return AS_ERR_NOT_INITIALIZED;
        }
        VARIANT var = {};
        var.vt = VT_UI4;
        var.ulVal = new_bitrate_kbps * 1000;
        HRESULT hrMean = m_codecApi->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &var);

        var.vt = VT_UI4;
        var.ulVal = m_config.max_bitrate_kbps * 1000;
        m_codecApi->SetValue(&CODECAPI_AVEncCommonMaxBitRate, &var);

        var.vt = VT_UI4;
        var.ulVal = (new_bitrate_kbps * 1000) / 4;
        m_codecApi->SetValue(&CODECAPI_AVEncCommonBufferSize, &var);

        var.vt = VT_UI4;
        var.ulVal = ComputeMinQpForBitrate(new_bitrate_kbps);
        m_codecApi->SetValue(&CODECAPI_AVEncVideoMinQP, &var);

        var.vt = VT_UI4;
        var.ulVal = ComputeMaxQpForBitrate(new_bitrate_kbps);
        m_codecApi->SetValue(&CODECAPI_AVEncVideoMaxQP, &var);

        if (FAILED(hrMean)) {
            AS_LOG_WARN("Encoder", "SetDynamicBitrate(%u kbps) rejected by MFT (hr=0x%08X)",
                        new_bitrate_kbps, hrMean);
            return AS_ERR_CODEC_INIT_FAILED;
        }
        return AS_OK;
    }

    void Shutdown() override {
        if (m_asyncEventMode) {
            {
                std::unique_lock<std::mutex> lk(m_eventMutex);
                m_shuttingDown = true;
                m_eventCv.notify_all();
                m_shutdownCv.wait(lk, [this]() { return !m_inCallback; });
            }
            if (m_eventCb) {
                m_eventCb->DetachOwner();
            }
        }
        if (m_encoder) {
            m_encoder->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            m_encoder->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
        }
        m_outSamples.clear();
        m_inFlightFrames = 0;
        m_needInputCount = 0;
        m_haveOutputCount = 0;
        m_asyncEventMode = false;
        m_eventCb.Reset();
        m_eventGen.Reset();
        m_codecApi.Reset();
        m_encoder.Reset();
        m_dxgiManager.Reset();
        m_d3dDevice.Reset();
    }

private:
    void ApplyLowLatencyCodecProperties() {
        if (!m_codecApi) return;
        VARIANT var = {};

        // 1. Enable low-latency single-frame delivery
        var.vt = VT_BOOL;
        var.boolVal = VARIANT_TRUE;
        m_codecApi->SetValue(&CODECAPI_AVLowLatencyMode, &var);

        // 2. Enable CABAC entropy coding (+15~20% text/scrolling sharpness at 15 Mbps)
        var.vt = VT_BOOL;
        var.boolVal = VARIANT_TRUE;
        m_codecApi->SetValue(&CODECAPI_AVEncH264CABACEnable, &var);

        // 3. Strictly disable B-frames (zero reordering delay)
        var.vt = VT_UI4;
        var.ulVal = 0;
        m_codecApi->SetValue(&CODECAPI_AVEncMPVDefaultBPictureCount, &var);

        // 4. Cap reference frames to 1 and set GOP size to 300 frames (5 seconds at 60fps)
        var.vt = VT_UI4;
        var.ulVal = 1;
        m_codecApi->SetValue(&CODECAPI_AVEncVideoMaxNumRefFrame, &var);

        var.vt = VT_UI4;
        var.ulVal = m_config.gop_size_frames > 0 ? m_config.gop_size_frames : 300;
        m_codecApi->SetValue(&CODECAPI_AVEncMPVGOPSize, &var);

        // 5. Rate control with tight 250ms VBV buffer for lower frame-size spikes & latency
        const uint32_t meanBps = m_config.target_bitrate_kbps * 1000;
        const uint32_t maxBps = (m_config.max_bitrate_kbps > m_config.target_bitrate_kbps)
            ? (m_config.max_bitrate_kbps * 1000)
            : ((meanBps * 8) / 5);

        var.vt = VT_UI4;
        var.ulVal = eAVEncCommonRateControlMode_CBR;
        m_codecApi->SetValue(&CODECAPI_AVEncCommonRateControlMode, &var);

        var.vt = VT_UI4;
        var.ulVal = meanBps;
        m_codecApi->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &var);

        var.vt = VT_UI4;
        var.ulVal = maxBps;
        m_codecApi->SetValue(&CODECAPI_AVEncCommonMaxBitRate, &var);

        var.vt = VT_UI4;
        var.ulVal = meanBps / 4;
        m_codecApi->SetValue(&CODECAPI_AVEncCommonBufferSize, &var);

        // 6. Scale Min/Max QP with target bitrate so high bitrates deliver sharp text
        //    and lower bitrates respect VBV limits on constrained Wi-Fi links
        var.vt = VT_UI4;
        var.ulVal = ComputeMinQpForBitrate(m_config.target_bitrate_kbps);
        m_codecApi->SetValue(&CODECAPI_AVEncVideoMinQP, &var);

        var.vt = VT_UI4;
        var.ulVal = ComputeMaxQpForBitrate(m_config.target_bitrate_kbps);
        m_codecApi->SetValue(&CODECAPI_AVEncVideoMaxQP, &var);

        // 7. Keep QualityVsSpeed at 15 (NVENC zero-lookahead P1/P2 low-latency preset)
        var.vt = VT_UI4;
        var.ulVal = 15;
        m_codecApi->SetValue(&CODECAPI_AVEncCommonQualityVsSpeed, &var);
    }

    AirScreenError FillEncodedPacket(IMFSample* resultSample, uint64_t fallback_ts_us, EncodedFramePacket* out_encoded) {
        if (!resultSample || !out_encoded) return AS_ERR_INVALID_ARG;

        ComPtr<IMFMediaBuffer> contiguousBuf;
        if (FAILED(resultSample->ConvertToContiguousBuffer(&contiguousBuf)) || !contiguousBuf) {
            return AS_ERR_CODEC_INIT_FAILED;
        }

        BYTE* rawBytes = nullptr;
        DWORD curLen = 0;
        if (SUCCEEDED(contiguousBuf->Lock(&rawBytes, nullptr, &curLen)) && rawBytes && curLen > 0) {
            out_encoded->nalu_data.assign(rawBytes, rawBytes + curLen);
            contiguousBuf->Unlock();
        } else {
            return AS_ERR_CODEC_INIT_FAILED;
        }

        H264BitstreamHelper::ExtractSpsPps(
            out_encoded->nalu_data.data(),
            out_encoded->nalu_data.size(),
            &m_cachedSps,
            &m_cachedPps);
        if (!m_cachedSps.empty()) {
            m_cachedSps = H264BitstreamHelper::RewriteSpsForZeroReorder(m_cachedSps);
        }

        UINT32 cleanPoint = 0;
        bool isKey = H264BitstreamHelper::ContainsIdrOrSps(out_encoded->nalu_data.data(), out_encoded->nalu_data.size());
        if (SUCCEEDED(resultSample->GetUINT32(MFSampleExtension_CleanPoint, &cleanPoint)) && cleanPoint != 0) {
            isKey = true;
        }

        if (isKey) {
            H264BitstreamHelper::EnsureIdrHasSpsPps(&out_encoded->nalu_data, m_cachedSps, m_cachedPps);
            H264BitstreamHelper::EnsureZeroReorderInAccessUnit(&out_encoded->nalu_data);
        }

        out_encoded->frame_id = m_nextFrameId++;
        out_encoded->is_keyframe = isKey;
        LONGLONG sampleTime100ns = 0;
        uint64_t captureUs = fallback_ts_us;
        if (SUCCEEDED(resultSample->GetSampleTime(&sampleTime100ns)) && sampleTime100ns > 0) {
            captureUs = static_cast<uint64_t>(sampleTime100ns / 10);
        }
        out_encoded->capture_qpc_us = captureUs;
        out_encoded->encode_done_qpc_us = util::NowMicros();
        return AS_OK;
    }

    void OnAsyncEvent(IMFAsyncResult* pAsyncResult) {
        ComPtr<IMFMediaEventGenerator> eventGen;
        ComPtr<MftEventCallback> eventCb;
        {
            std::lock_guard<std::mutex> lk(m_eventMutex);
            if (m_shuttingDown || !m_eventGen) return;
            m_inCallback = true;
            eventGen = m_eventGen;
            eventCb = m_eventCb;
        }

        IMFMediaEvent* rawEvent = nullptr;
        HRESULT hr = eventGen->EndGetEvent(pAsyncResult, &rawEvent);
        MediaEventType type = MEUnknown;
        HRESULT eventStatus = S_OK;
        if (SUCCEEDED(hr) && rawEvent) {
            rawEvent->GetType(&type);
            rawEvent->GetStatus(&eventStatus);
            rawEvent->Release();
        }

        {
            std::lock_guard<std::mutex> lk(m_eventMutex);
            if (!m_shuttingDown && SUCCEEDED(hr)) {
                if (SUCCEEDED(eventStatus)) {
                    if (type == METransformNeedInput) {
                        m_needInputCount++;
                        m_eventCv.notify_all();
                    } else if (type == METransformHaveOutput) {
                        m_haveOutputCount++;
                        m_eventCv.notify_all();
                    }
                } else {
                    AS_LOG_WARN("Encoder", "MFT async event status 0x%08X (type=%d)", eventStatus, static_cast<int>(type));
                }
                if (m_eventGen && m_eventCb) {
                    m_eventGen->BeginGetEvent(m_eventCb.Get(), nullptr);
                }
            }
            m_inCallback = false;
        }
        m_shutdownCv.notify_all();
    }

    void PullReadyOutputs() {
        MFT_OUTPUT_STREAM_INFO streamInfo = {};
        m_encoder->GetOutputStreamInfo(0, &streamInfo);

        for (;;) {
            {
                std::lock_guard<std::mutex> lk(m_eventMutex);
                if (m_haveOutputCount == 0 || m_shuttingDown) break;
                m_haveOutputCount--;
            }

            MFT_OUTPUT_DATA_BUFFER outData = {};
            ComPtr<IMFSample> allocatedSample;
            if ((streamInfo.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) == 0) {
                MFCreateSample(&allocatedSample);
                ComPtr<IMFMediaBuffer> outMemBuf;
                MFCreateMemoryBuffer(streamInfo.cbSize > 0 ? streamInfo.cbSize : 1024 * 1024, &outMemBuf);
                allocatedSample->AddBuffer(outMemBuf.Get());
                outData.pSample = allocatedSample.Get();
            }

            DWORD processStatus = 0;
            HRESULT outHr = m_encoder->ProcessOutput(0, 1, &outData, &processStatus);
            if (outData.pEvents) outData.pEvents->Release();

            if (outHr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
                if (!allocatedSample && outData.pSample) outData.pSample->Release();
                continue;
            }
            if (FAILED(outHr)) {
                if (!allocatedSample && outData.pSample) outData.pSample->Release();
                AS_LOG_WARN("Encoder", "ProcessOutput failed hr=0x%08X", outHr);
                continue;
            }

            {
                std::lock_guard<std::mutex> lk(m_eventMutex);
                if (m_inFlightFrames > 0) m_inFlightFrames--;
            }

            if (!outData.pSample) continue;

            ComPtr<IMFSample> sampleHolder;
            if (allocatedSample) {
                sampleHolder = std::move(allocatedSample);
            } else {
                sampleHolder.Attach(outData.pSample);
            }
            m_outSamples.push_back(std::move(sampleHolder));

            while (m_outSamples.size() > 4) {
                m_outSamples.pop_front();
                m_pendingIdr = true;
            }
        }
    }

    void DrainOutputs(uint32_t timeout_ms, bool stopOnSampleReady) {
        ComPtr<IMFMediaEventGenerator> eventGen;
        if (FAILED(m_encoder.As(&eventGen)) || !eventGen) return;

        MFT_OUTPUT_STREAM_INFO streamInfo = {};
        m_encoder->GetOutputStreamInfo(0, &streamInfo);

        const uint64_t deadlineUs = util::NowMicros() + static_cast<uint64_t>(timeout_ms) * 1000ull;
        for (;;) {
            IMFMediaEvent* rawEvent = nullptr;
            HRESULT hr = eventGen->GetEvent(MF_EVENT_FLAG_NO_WAIT, &rawEvent);
            if (hr == MF_E_NO_EVENTS_AVAILABLE) {
                if ((stopOnSampleReady && !m_outSamples.empty()) || util::NowMicros() >= deadlineUs) {
                    return;
                }
                YieldProcessor();
                if (util::NowMicros() + 1500ull < deadlineUs) {
                    Sleep(1);
                }
                continue;
            }
            if (FAILED(hr) || !rawEvent) return;

            MediaEventType type = MEUnknown;
            rawEvent->GetType(&type);
            HRESULT eventStatus = S_OK;
            rawEvent->GetStatus(&eventStatus);
            rawEvent->Release();

            if (FAILED(eventStatus)) {
                AS_LOG_WARN("Encoder", "MFT event status 0x%08X (type=%d)", eventStatus, static_cast<int>(type));
                continue;
            }

            if (type == METransformNeedInput) {
                m_needInputCount++;
            } else if (type == METransformHaveOutput) {
                MFT_OUTPUT_DATA_BUFFER outData = {};
                ComPtr<IMFSample> allocatedSample;
                if ((streamInfo.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) == 0) {
                    MFCreateSample(&allocatedSample);
                    ComPtr<IMFMediaBuffer> outMemBuf;
                    MFCreateMemoryBuffer(streamInfo.cbSize > 0 ? streamInfo.cbSize : 1024 * 1024, &outMemBuf);
                    allocatedSample->AddBuffer(outMemBuf.Get());
                    outData.pSample = allocatedSample.Get();
                }

                DWORD processStatus = 0;
                HRESULT outHr = m_encoder->ProcessOutput(0, 1, &outData, &processStatus);
                if (outData.pEvents) outData.pEvents->Release();

                if (outHr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
                    if (!allocatedSample && outData.pSample) outData.pSample->Release();
                    continue;
                }
                if (FAILED(outHr)) {
                    if (!allocatedSample && outData.pSample) outData.pSample->Release();
                    AS_LOG_WARN("Encoder", "ProcessOutput failed hr=0x%08X", outHr);
                    continue;
                }

                if (m_inFlightFrames > 0) m_inFlightFrames--;

                if (!outData.pSample) continue;

                // CRITICAL MEMORY LEAK FIX (+34 MB/min leak in 诊断报告-20261110.md):
                // When the MFT provides samples (allocatedSample == nullptr), ProcessOutput returns
                // outData.pSample with refcount = 1. Previously, calling produced->AddRef() AND
                // m_outSamples.push_back(produced) (whose ComPtr constructor ALSO called AddRef!)
                // followed by produced->Release() left refcount = 2 instead of 1, leaking every
                // single encoded IMFSample + IMFMediaBuffer (~9.6 KB/frame * 36,602 frames = 337 MB)!
                // Using ComPtr::Attach transfers ownership of ProcessOutput's reference with zero leak.
                ComPtr<IMFSample> sampleHolder;
                if (allocatedSample) {
                    sampleHolder = std::move(allocatedSample);
                } else {
                    sampleHolder.Attach(outData.pSample);
                }
                m_outSamples.push_back(std::move(sampleHolder));

                while (m_outSamples.size() > 4) {
                    m_outSamples.pop_front();
                    m_pendingIdr = true;
                }
            }
        }
    }

    AirScreenError EmitQueuedSample(uint64_t fallback_ts_us, EncodedFramePacket* out_encoded) {
        if (m_outSamples.empty()) return AS_ERR_CODEC_NEED_MORE_INPUT;
        ComPtr<IMFSample> sample = std::move(m_outSamples.front());
        m_outSamples.pop_front();
        return FillEncodedPacket(sample.Get(), fallback_ts_us, out_encoded);
    }

    VideoEncoderConfig m_config;
    std::string m_encoderName;
    bool m_isAsyncMft = false;
    bool m_asyncEventMode = false;
    bool m_isD3dAware = false;
    bool m_shuttingDown = false;
    bool m_inCallback = false;
    uint32_t m_needInputCount = 0;
    uint32_t m_haveOutputCount = 0;
    uint32_t m_inFlightFrames = 0;
    uint64_t m_lastInputQpcUs = 0;
    bool m_pendingIdr = true;
    uint32_t m_nextFrameId = 0;

    std::vector<uint8_t> m_cachedSps;
    std::vector<uint8_t> m_cachedPps;

    std::mutex m_eventMutex;
    std::condition_variable m_eventCv;
    std::condition_variable m_shutdownCv;

    ComPtr<ID3D11Device> m_d3dDevice;
    std::deque<ComPtr<IMFSample>> m_outSamples;
    ComPtr<IMFDXGIDeviceManager> m_dxgiManager;
    ComPtr<IMFTransform> m_encoder;
    ComPtr<IMFMediaEventGenerator> m_eventGen;
    ComPtr<MftEventCallback> m_eventCb;
    ComPtr<ICodecAPI> m_codecApi;
};

std::unique_ptr<IVideoEncoder> CreateMfH264HardwareEncoder() {
    return std::make_unique<MfH264HardwareEncoder>();
}

} // namespace airscreen::media
#endif
