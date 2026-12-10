#include "airscreen_media.h"
#include "airscreen_utils.h"

#ifdef _WIN32
#include <d3d11_4.h>
#include <dxgi1_5.h>
#include <d2d1.h>
#include <d2d1_1.h>
#include <d2d1helper.h>
#include <d2d1_1helper.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <codecapi.h>
#include <wmcodecdsp.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <thread>

namespace airscreen::media {

namespace {

const float kArrowPoly[7][2] = {
    { 0.0f, 0.0f }, { 0.0f, 21.0f }, { 5.0f, 16.6f }, { 9.2f, 25.2f },
    { 13.2f, 23.4f }, { 9.0f, 14.6f }, { 16.2f, 14.6f }
};

bool PointInPolygon(const float (*poly)[2], int n, float x, float y) {
    bool inside = false;
    for (int i = 0, j = n - 1; i < n; j = i++) {
        const float yi = poly[i][1], yj = poly[j][1];
        if ((yi > y) != (yj > y)) {
            const float xi = poly[i][0], xj = poly[j][0];
            if (x < xi + (y - yi) * (xj - xi) / (yj - yi)) inside = !inside;
        }
    }
    return inside;
}

float DistanceToSegment(float px, float py, float ax, float ay, float bx, float by) {
    const float dx = bx - ax, dy = by - ay;
    const float len2 = dx * dx + dy * dy;
    float t = len2 > 0.0f ? ((px - ax) * dx + (py - ay) * dy) / len2 : 0.0f;
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    const float qx = ax + t * dx - px, qy = ay + t * dy - py;
    return sqrtf(qx * qx + qy * qy);
}

float DistanceToPolygon(const float (*poly)[2], int n, float x, float y) {
    float best = 1e9f;
    for (int i = 0, j = n - 1; i < n; j = i++) {
        const float d = DistanceToSegment(x, y, poly[j][0], poly[j][1], poly[i][0], poly[i][1]);
        if (d < best) best = d;
    }
    return best;
}

} // namespace

// Surface Go Client Hardware Video Decoder (D3D11VA) + DXGI Triple-Buffered Flip-Discard Renderer
class SurfaceGoClientVideoPipeline : public IClientVideoPipeline {
public:
    SurfaceGoClientVideoPipeline() {
        MFStartup(MF_VERSION);
    }

    ~SurfaceGoClientVideoPipeline() override {
        Shutdown();
        MFShutdown();
    }

    AirScreenError Initialize(
        void* target_hwnd,
        uint32_t stream_width,
        uint32_t stream_height,
        std::string* out_decoder_name) override
    {
        Shutdown();
        m_hwnd = static_cast<HWND>(target_hwnd);
        m_streamWidth = stream_width > 0 ? stream_width : 1800;
        m_streamHeight = stream_height > 0 ? stream_height : 1200;

        D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
        D3D_FEATURE_LEVEL actualLevel;
        UINT flags = D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        HRESULT hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            flags,
            levels,
            ARRAYSIZE(levels),
            D3D11_SDK_VERSION,
            &m_d3dDevice,
            &actualLevel,
            &m_d3dContext);
        if (FAILED(hr)) {
            AS_LOG_ERROR("ClientMedia", "Failed to create hardware D3D11Device (hr=0x%08X)", hr);
            return AS_ERR_CODEC_INIT_FAILED;
        }

        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(m_d3dDevice.As(&mt))) {
            mt->SetMultithreadProtected(TRUE);
        }

        ComPtr<IDXGIDevice> dxgiDev;
        ComPtr<IDXGIAdapter> adapter;
        if (SUCCEEDED(m_d3dDevice.As(&dxgiDev))) {
            if (FAILED(dxgiDev->SetGPUThreadPriority(7))) {
                dxgiDev->SetGPUThreadPriority(3);
            }
            if (SUCCEEDED(dxgiDev->GetAdapter(&adapter))) {
                DXGI_ADAPTER_DESC desc = {};
                adapter->GetDesc(&desc);
                m_decoderName = util::WideToUtf8(desc.Description) + " (D3D11VA Low-Latency)";
                if (out_decoder_name) *out_decoder_name = m_decoderName;
            }
        }

        if (m_hwnd) {
            AirScreenError scErr = InitFlipSwapChain();
            if (scErr != AS_OK) return scErr;
            StartCursorThread();
        }

        if (FAILED(MFCreateDXGIDeviceManager(&m_dxgiResetToken, &m_dxgiManager))) {
            AS_LOG_ERROR("ClientMedia", "Failed to create IMFDXGIDeviceManager");
            return AS_ERR_CODEC_INIT_FAILED;
        }
        m_dxgiManager->ResetDevice(m_d3dDevice.Get(), m_dxgiResetToken);

        AirScreenError decErr = InitDecoderMft();
        if (decErr != AS_OK) return decErr;

        AS_LOG_INFO("ClientMedia", "Initialized Surface Go D3D11VA Decoder & Flip Renderer: %s (%ux%u, tearing=%d)",
                    m_decoderName.c_str(), m_streamWidth, m_streamHeight, m_allowTearing ? 1 : 0);
        return AS_OK;
    }

    AirScreenError ReconfigureStream(uint32_t stream_width, uint32_t stream_height) override {
        if (!m_d3dDevice) {
            return AS_ERR_NOT_INITIALIZED;
        }
        const uint32_t nextW = stream_width > 0 ? stream_width : m_streamWidth;
        const uint32_t nextH = stream_height > 0 ? stream_height : m_streamHeight;
        AS_LOG_INFO("ClientMedia", "Reconfiguring client decode pipeline: %ux%u -> %ux%u",
                    m_streamWidth, m_streamHeight, nextW, nextH);

        m_streamWidth = nextW;
        m_streamHeight = nextH;
        ClearInputViewCache();
        m_cachedSrcW = 0;
        m_cachedSrcH = 0;

        AirScreenError decErr = InitDecoderMft();
        if (decErr != AS_OK) {
            AS_LOG_ERROR("ClientMedia", "ReconfigureStream InitDecoderMft failed (%d)", static_cast<int>(decErr));
            return decErr;
        }

        if (m_videoDevice && m_windowWidth > 0 && m_windowHeight > 0) {
            EnsureVideoProcessor(m_streamWidth, m_streamHeight, m_windowWidth, m_windowHeight);
        }
        return AS_OK;
    }

    AirScreenError DecodeAndPresentFrame(
        const uint8_t* nalu_data,
        size_t nalu_size,
        uint64_t /*capture_ts_us*/,
        float* out_decode_ms,
        float* out_render_ms,
        bool skip_present = false) override
    {
        if (!m_decoder || !nalu_data || nalu_size == 0) {
            return AS_ERR_INVALID_ARG;
        }

        uint64_t t0 = util::NowMicros();

        ComPtr<IMFMediaBuffer> inBuf;
        MFCreateMemoryBuffer(static_cast<DWORD>(nalu_size), &inBuf);
        BYTE* dst = nullptr;
        if (SUCCEEDED(inBuf->Lock(&dst, nullptr, nullptr))) {
            memcpy(dst, nalu_data, nalu_size);
            inBuf->Unlock();
            inBuf->SetCurrentLength(static_cast<DWORD>(nalu_size));
        }

        ComPtr<IMFSample> inSample;
        MFCreateSample(&inSample);
        inSample->AddBuffer(inBuf.Get());

        HRESULT hr = m_decoder->ProcessInput(0, inSample.Get(), 0);
        bool needRetryInput = (hr == MF_E_NOTACCEPTING);
        if (FAILED(hr) && !needRetryInput) {
            return AS_ERR_CODEC_NEED_MORE_INPUT;
        }

        ComPtr<IMFSample> decodedSample;
        ComPtr<ID3D11Texture2D> decodedTex;
        UINT subresourceIdx = 0;
        HRESULT lastOutHr = S_OK;

        for (int pass = 0; pass < 2; ++pass) {
            for (;;) {
                MFT_OUTPUT_DATA_BUFFER outData = {};
                ComPtr<IMFSample> allocSample;
                if (!m_decoderProvidesSamples) {
                    MFCreateSample(&allocSample);
                    ComPtr<IMFMediaBuffer> memBuf;
                    MFCreateMemoryBuffer(m_decoderOutputCbSize > 0 ? m_decoderOutputCbSize : m_streamWidth * m_streamHeight * 2, &memBuf);
                    allocSample->AddBuffer(memBuf.Get());
                    outData.pSample = allocSample.Get();
                }

                DWORD status = 0;
                lastOutHr = m_decoder->ProcessOutput(0, 1, &outData, &status);
                if (lastOutHr == MF_E_TRANSFORM_STREAM_CHANGE) {
                    if (outData.pEvents) outData.pEvents->Release();
                    ConfigureDecoderNv12Output();
                    ApplyDecoderLowLatencyFlags();
                    continue;
                }
                if (lastOutHr == MF_E_TRANSFORM_NEED_MORE_INPUT || FAILED(lastOutHr)) {
                    if (outData.pEvents) outData.pEvents->Release();
                    break;
                }

                ComPtr<IMFSample> outSampleHolder;
                if (outData.pSample) {
                    if (allocSample) {
                        outSampleHolder = std::move(allocSample);
                    } else {
                        outSampleHolder.Attach(outData.pSample);
                    }
                    if (!skip_present) {
                        ComPtr<IMFMediaBuffer> outMediaBuf;
                        if (SUCCEEDED(outSampleHolder->GetBufferByIndex(0, &outMediaBuf))) {
                            ComPtr<IMFDXGIBuffer> dxgiBuf;
                            if (SUCCEEDED(outMediaBuf.As(&dxgiBuf))) {
                                ComPtr<ID3D11Texture2D> candidateTex;
                                UINT candidateIdx = 0;
                                if (SUCCEEDED(dxgiBuf->GetResource(IID_PPV_ARGS(&candidateTex))) && candidateTex) {
                                    dxgiBuf->GetSubresourceIndex(&candidateIdx);
                                    decodedTex = std::move(candidateTex);
                                    subresourceIdx = candidateIdx;
                                    decodedSample = std::move(outSampleHolder);
                                }
                            }
                        }
                    }
                }
                if (outData.pEvents) outData.pEvents->Release();
            }

            if (needRetryInput) {
                needRetryInput = false;
                hr = m_decoder->ProcessInput(0, inSample.Get(), 0);
                if (FAILED(hr)) {
                    return AS_ERR_CODEC_NEED_MORE_INPUT;
                }
                continue;
            }
            break;
        }

        if (!skip_present && !decodedTex && FAILED(lastOutHr) && lastOutHr != MF_E_TRANSFORM_NEED_MORE_INPUT) {
            return AS_ERR_CODEC_NEED_MORE_INPUT;
        }

        if (!skip_present && decodedTex) {
            D3D11_TEXTURE2D_DESC decDesc = {};
            decodedTex->GetDesc(&decDesc);
            m_lastFrameWidth = decDesc.Width;
            m_lastFrameHeight = decDesc.Height;
        }

        uint64_t tDecodeDone = util::NowMicros();
        if (out_decode_ms) {
            *out_decode_ms = static_cast<float>(tDecodeDone - t0) / 1000.0f;
        }

        // Fast catch-up mode: when a newer frame is already waiting in the decode queue, we decoded
        // this P-frame into the H.264 DPB (~0.7ms) so the reference chain stays 100% valid, and skip
        // VideoProcessorBlt + Present1 so the queue drains immediately without dropping frames!
        if (!skip_present && decodedTex && m_swapChain && m_videoProcessor) {
            BlitAndPresentNv12(decodedTex.Get(), subresourceIdx);
        }

        uint64_t tRenderDone = util::NowMicros();
        if (out_render_ms) {
            *out_render_ms = skip_present ? 0.0f : (static_cast<float>(tRenderDone - tDecodeDone) / 1000.0f);
        }

        return AS_OK;
    }

    AirScreenError UpdateHardwareCursor(const CursorPacket& cursor) override {
        {
            std::lock_guard<std::mutex> lk(m_cursorStateMutex);
            m_cursorStreamX = cursor.x;
            m_cursorStreamY = cursor.y;
            m_cursorVisible = cursor.visible;
            m_cursorHasSample = true;
        }
        if (m_cursorWakeEvent) {
            SetEvent(m_cursorWakeEvent);
        }
        return AS_OK;
    }

    AirScreenError OnWindowResize(uint32_t window_width, uint32_t window_height) override {
        if (!m_swapChain || window_width == 0 || window_height == 0) return AS_OK;
        m_windowWidth = window_width;
        m_windowHeight = window_height;
        ClearOutputViewCache();
        m_cachedDstW = 0;
        m_cachedDstH = 0;
        m_swapChain->ResizeBuffers(
            2,
            window_width,
            window_height,
            DXGI_FORMAT_B8G8R8A8_UNORM,
            m_swapChainFlags);
        return AS_OK;
    }

    void Shutdown() override {
        StopCursorThread();

        ClearInputViewCache();
        ClearOutputViewCache();
        m_cachedSrcW = 0;
        m_cachedSrcH = 0;
        m_cachedDstW = 0;
        m_cachedDstH = 0;

        m_lastFrame.Reset();
        m_cursorBitmap.Reset();
        m_d2dContext.Reset();
        m_d2dDevice.Reset();
        m_d2dFactory.Reset();
        if (m_waitableObject) {
            CloseHandle(m_waitableObject);
            m_waitableObject = nullptr;
        }
        m_videoProcessor.Reset();
        m_procEnum.Reset();
        m_procInW = 0;
        m_procInH = 0;
        m_procOutW = 0;
        m_procOutH = 0;
        m_videoContext.Reset();
        m_videoDevice.Reset();
        if (m_decoder) {
            m_decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            m_decoder->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        }
        m_decoder.Reset();
        m_dxgiManager.Reset();
        m_swapChain.Reset();
        m_d3dContext.Reset();
        m_d3dDevice.Reset();
    }

private:
    AirScreenError InitDecoderMft() {
        if (m_decoder) {
            m_decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            m_decoder->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
            m_decoder.Reset();
        }

        HRESULT hr = CoCreateInstance(CLSID_CMSH264DecoderMFT, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&m_decoder));
        if (FAILED(hr)) {
            AS_LOG_ERROR("ClientMedia", "Failed to instantiate CLSID_CMSH264DecoderMFT (hr=0x%08X)", hr);
            return AS_ERR_CODEC_INIT_FAILED;
        }

        ApplyDecoderLowLatencyFlags();

        if (m_dxgiManager) {
            m_decoder->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(m_dxgiManager.Get()));
        }

        ComPtr<IMFMediaType> inType;
        MFCreateMediaType(&inType);
        inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        MFSetAttributeSize(inType.Get(), MF_MT_FRAME_SIZE, m_streamWidth, m_streamHeight);
        MFSetAttributeRatio(inType.Get(), MF_MT_FRAME_RATE, 60, 1);
        inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        hr = m_decoder->SetInputType(0, inType.Get(), 0);
        if (FAILED(hr)) {
            AS_LOG_ERROR("ClientMedia", "Decoder SetInputType(%ux%u) failed (hr=0x%08X)",
                         m_streamWidth, m_streamHeight, hr);
            return AS_ERR_CODEC_INIT_FAILED;
        }

        ConfigureDecoderNv12Output();
        ApplyDecoderLowLatencyFlags();

        m_decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        m_decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        return AS_OK;
    }

    bool EnsureVideoProcessor(uint32_t inW, uint32_t inH, uint32_t outW, uint32_t outH) {
        if (!m_videoDevice || !m_videoContext || inW == 0 || inH == 0 || outW == 0 || outH == 0) {
            return false;
        }
        if (m_videoProcessor && m_procEnum &&
            inW == m_procInW && inH == m_procInH &&
            outW == m_procOutW && outH == m_procOutH) {
            return true;
        }

        ClearInputViewCache();
        ClearOutputViewCache();
        m_cachedSrcW = 0;
        m_cachedSrcH = 0;
        m_cachedDstW = 0;
        m_cachedDstH = 0;
        m_videoProcessor.Reset();
        m_procEnum.Reset();

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC contentDesc = {};
        contentDesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        contentDesc.InputFrameRate = { 60, 1 };
        contentDesc.InputWidth = inW;
        contentDesc.InputHeight = inH;
        contentDesc.OutputFrameRate = { 60, 1 };
        contentDesc.OutputWidth = outW;
        contentDesc.OutputHeight = outH;
        contentDesc.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;

        HRESULT hrEnum = m_videoDevice->CreateVideoProcessorEnumerator(&contentDesc, &m_procEnum);
        HRESULT hrProc = SUCCEEDED(hrEnum)
            ? m_videoDevice->CreateVideoProcessor(m_procEnum.Get(), 0, &m_videoProcessor)
            : E_FAIL;
        if (FAILED(hrEnum) || FAILED(hrProc) || !m_videoProcessor) {
            AS_LOG_ERROR("ClientMedia", "EnsureVideoProcessor(%ux%u -> %ux%u) failed (enum=0x%08X proc=0x%08X)",
                         inW, inH, outW, outH, hrEnum, hrProc);
            m_procInW = 0;
            m_procInH = 0;
            m_procOutW = 0;
            m_procOutH = 0;
            return false;
        }

        m_videoContext->VideoProcessorSetStreamAutoProcessingMode(m_videoProcessor.Get(), 0, FALSE);

        D3D11_VIDEO_PROCESSOR_COLOR_SPACE inColorSpace = {};
        inColorSpace.Usage = 0;
        inColorSpace.RGB_Range = 0;
        inColorSpace.YCbCr_Matrix = 1;  // BT.709
        inColorSpace.Nominal_Range = 1; // Studio [16-235]
        m_videoContext->VideoProcessorSetStreamColorSpace(m_videoProcessor.Get(), 0, &inColorSpace);

        D3D11_VIDEO_PROCESSOR_COLOR_SPACE outColorSpace = {};
        outColorSpace.Usage = 0;
        outColorSpace.RGB_Range = 0;
        outColorSpace.YCbCr_Matrix = 1;  // BT.709
        outColorSpace.Nominal_Range = 2; // Full [0-255] RGB display output
        m_videoContext->VideoProcessorSetOutputColorSpace(m_videoProcessor.Get(), &outColorSpace);

        m_procInW = inW;
        m_procInH = inH;
        m_procOutW = outW;
        m_procOutH = outH;
        AS_LOG_INFO("ClientMedia", "VideoProcessor configured: in=%ux%u -> out=%ux%u",
                    inW, inH, outW, outH);
        return true;
    }
    void ApplyDecoderLowLatencyFlags() {
        if (!m_decoder) return;
        ComPtr<IMFAttributes> decAttr;
        if (SUCCEEDED(m_decoder->GetAttributes(&decAttr)) && decAttr) {
            decAttr->SetUINT32(MF_LOW_LATENCY, TRUE);
            decAttr->SetUINT32(CODECAPI_AVLowLatencyMode, TRUE);
        }
        ComPtr<ICodecAPI> decCodecApi;
        if (SUCCEEDED(m_decoder.As(&decCodecApi)) && decCodecApi) {
            VARIANT var = {};
            var.vt = VT_BOOL;
            var.boolVal = VARIANT_TRUE;
            decCodecApi->SetValue(&CODECAPI_AVLowLatencyMode, &var);
        }
    }

    void ClearInputViewCache() {
        for (auto& entry : m_inViewCache) {
            entry.tex = nullptr;
            entry.subresource = 0;
            entry.view.Reset();
        }
        m_inViewCacheNext = 0;
    }

    void ClearOutputViewCache() {
        for (auto& entry : m_outViewCache) {
            entry.tex = nullptr;
            entry.view.Reset();
        }
        m_outViewCacheNext = 0;
    }

    void ConfigureDecoderNv12Output() {
        ClearInputViewCache();
        m_cachedSrcW = 0;
        m_cachedSrcH = 0;
        for (DWORD idx = 0; ; ++idx) {
            ComPtr<IMFMediaType> availOut;
            if (FAILED(m_decoder->GetOutputAvailableType(0, idx, &availOut))) break;
            GUID subType = {};
            availOut->GetGUID(MF_MT_SUBTYPE, &subType);
            if (subType == MFVideoFormat_NV12) {
                m_decoder->SetOutputType(0, availOut.Get(), 0);
                UINT32 w = 0, h = 0;
                if (SUCCEEDED(MFGetAttributeSize(availOut.Get(), MF_MT_FRAME_SIZE, &w, &h)) && w > 0 && h > 0) {
                    MFVideoArea area = {};
                    if (SUCCEEDED(availOut->GetBlob(MF_MT_GEOMETRIC_APERTURE, reinterpret_cast<UINT8*>(&area), sizeof(area), nullptr)) &&
                        area.Area.cx > 0 && area.Area.cy > 0) {
                        m_streamWidth = static_cast<uint32_t>(area.Area.cx);
                        m_streamHeight = static_cast<uint32_t>(area.Area.cy);
                    } else {
                        const uint32_t alignedStreamW = (m_streamWidth + 15u) & ~15u;
                        const uint32_t alignedStreamH = (m_streamHeight + 15u) & ~15u;
                        if (w != alignedStreamW || h != alignedStreamH) {
                            m_streamWidth = w;
                            m_streamHeight = h;
                        }
                    }
                }
                break;
            }
        }
        MFT_OUTPUT_STREAM_INFO streamInfo = {};
        if (SUCCEEDED(m_decoder->GetOutputStreamInfo(0, &streamInfo))) {
            m_decoderProvidesSamples =
                (streamInfo.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
            m_decoderOutputCbSize = streamInfo.cbSize;
        }
    }

    AirScreenError InitFlipSwapChain() {
        RECT rc = {};
        GetClientRect(m_hwnd, &rc);
        m_windowWidth = (rc.right - rc.left) > 0 ? (rc.right - rc.left) : m_streamWidth;
        m_windowHeight = (rc.bottom - rc.top) > 0 ? (rc.bottom - rc.top) : m_streamHeight;

        ComPtr<IDXGIDevice> dxgiDev;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIFactory2> factory2;
        if (FAILED(m_d3dDevice.As(&dxgiDev)) ||
            FAILED(dxgiDev->GetAdapter(&adapter)) ||
            FAILED(adapter->GetParent(IID_PPV_ARGS(&factory2)))) {
            return AS_ERR_RENDER_SWAPCHAIN_FAILED;
        }

        m_allowTearing = false;
        ComPtr<IDXGIFactory5> factory5;
        BOOL tearingSupported = FALSE;
        if (SUCCEEDED(factory2.As(&factory5)) &&
            SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearingSupported, sizeof(tearingSupported)))) {
            m_allowTearing = (tearingSupported != FALSE);
        }

        DXGI_SWAP_CHAIN_DESC1 scDesc = {};
        scDesc.Width = m_windowWidth;
        scDesc.Height = m_windowHeight;
        scDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        scDesc.Stereo = FALSE;
        scDesc.SampleDesc.Count = 1;
        scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scDesc.BufferCount = 2;
        scDesc.Scaling = DXGI_SCALING_STRETCH;
        scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        scDesc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        m_swapChainFlags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT |
                           (m_allowTearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
        scDesc.Flags = m_swapChainFlags;

        if (FAILED(factory2->CreateSwapChainForHwnd(m_d3dDevice.Get(), m_hwnd, &scDesc, nullptr, nullptr, &m_swapChain))) {
            m_allowTearing = false;
            m_swapChainFlags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
            scDesc.Flags = m_swapChainFlags;
            if (FAILED(factory2->CreateSwapChainForHwnd(m_d3dDevice.Get(), m_hwnd, &scDesc, nullptr, nullptr, &m_swapChain))) {
                m_swapChainFlags = 0;
                scDesc.Flags = 0;
                if (FAILED(factory2->CreateSwapChainForHwnd(m_d3dDevice.Get(), m_hwnd, &scDesc, nullptr, nullptr, &m_swapChain))) {
                    scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
                    if (FAILED(factory2->CreateSwapChainForHwnd(m_d3dDevice.Get(), m_hwnd, &scDesc, nullptr, nullptr, &m_swapChain))) {
                        return AS_ERR_RENDER_SWAPCHAIN_FAILED;
                    }
                }
            }
        }

        ComPtr<IDXGISwapChain2> sc2;
        if (SUCCEEDED(m_swapChain.As(&sc2)) && sc2) {
            sc2->SetMaximumFrameLatency(1);
            m_waitableObject = sc2->GetFrameLatencyWaitableObject();
        }

        m_d3dDevice.As(&m_videoDevice);
        m_d3dContext.As(&m_videoContext);

        if (!EnsureVideoProcessor(m_streamWidth, m_streamHeight, m_windowWidth, m_windowHeight)) {
            return AS_ERR_RENDER_SWAPCHAIN_FAILED;
        }

        return AS_OK;
    }

    void StartCursorThread() {
        if (m_cursorThread.joinable()) return;
        m_cursorWakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        m_cursorStop.store(false);
        m_cursorThread = std::thread([this]() { CursorThreadMain(); });
    }

    void StopCursorThread() {
        m_cursorStop.store(true);
        if (m_cursorWakeEvent) {
            SetEvent(m_cursorWakeEvent);
        }
        if (m_cursorThread.joinable()) {
            m_cursorThread.join();
        }
        if (m_cursorWakeEvent) {
            CloseHandle(m_cursorWakeEvent);
            m_cursorWakeEvent = nullptr;
        }
    }

    void CursorThreadMain() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        bool bitmapUploaded = false;
        POINT lastPt = { LONG_MIN, LONG_MIN };
        SIZE lastSize = { 0, 0 };

        while (!m_cursorStop.load()) {
            if (m_cursorWakeEvent) {
                MsgWaitForMultipleObjects(1, &m_cursorWakeEvent, FALSE, 50, QS_ALLINPUT);
            } else {
                Sleep(4);
            }
            if (m_cursorStop.load()) break;

            if (m_cursorWindow) {
                MSG msg;
                while (PeekMessageW(&msg, m_cursorWindow, 0, 0, PM_REMOVE)) {
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
            }

            int32_t streamX = 0, streamY = 0;
            bool visible = false, hasSample = false;
            {
                std::lock_guard<std::mutex> lk(m_cursorStateMutex);
                streamX = m_cursorStreamX;
                streamY = m_cursorStreamY;
                visible = m_cursorVisible;
                hasSample = m_cursorHasSample;
            }

            if (!hasSample || !visible) {
                if (m_cursorWindow && m_cursorShown) {
                    ShowWindow(m_cursorWindow, SW_HIDE);
                    m_cursorShown = false;
                }
                continue;
            }

            if (!m_cursorWindow) {
                InitCursorOverlay();
                bitmapUploaded = false;
            }
            if (!m_cursorWindow) continue;

            uint32_t winW = m_windowWidth;
            uint32_t winH = m_windowHeight;
            POINT originScreen = { 0, 0 };
            if (m_hwnd) {
                RECT rc = {};
                if (GetClientRect(m_hwnd, &rc)) {
                    if (rc.right > rc.left) winW = static_cast<uint32_t>(rc.right - rc.left);
                    if (rc.bottom > rc.top) winH = static_cast<uint32_t>(rc.bottom - rc.top);
                }
                ClientToScreen(m_hwnd, &originScreen);
            }

            const uint32_t sW = m_streamWidth > 0 ? m_streamWidth : 1800u;
            const uint32_t sH = m_streamHeight > 0 ? m_streamHeight : 1200u;
            const float scaleX = static_cast<float>(winW) / static_cast<float>(sW);
            const float scaleY = static_cast<float>(winH) / static_cast<float>(sH);
            const float scale = scaleX < scaleY ? scaleX : scaleY;

            POINT screenPt = {
                originScreen.x + static_cast<LONG>(streamX * scaleX),
                originScreen.y + static_cast<LONG>(streamY * scaleY)
            };
            SIZE targetSize = {
                (std::max)(8L, static_cast<LONG>(32.0f * scale + 0.5f)),
                (std::max)(8L, static_cast<LONG>(32.0f * scale + 0.5f))
            };

            if (m_cursorShown && bitmapUploaded &&
                screenPt.x == lastPt.x && screenPt.y == lastPt.y &&
                targetSize.cx == lastSize.cx && targetSize.cy == lastSize.cy) {
                continue;
            }

            if (!bitmapUploaded || targetSize.cx != lastSize.cx || targetSize.cy != lastSize.cy) {
                POINT src = { 0, 0 };
                BLENDFUNCTION blend = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
                HDC screenDc = GetDC(nullptr);
                if (screenDc) {
                    UpdateLayeredWindow(m_cursorWindow, screenDc, &screenPt, &targetSize, m_cursorMemDc, &src, 0,
                                        &blend, ULW_ALPHA);
                    ReleaseDC(nullptr, screenDc);
                }
                bitmapUploaded = true;
            } else {
                // Zero-copy position-only layered window move
                UpdateLayeredWindow(m_cursorWindow, nullptr, &screenPt, nullptr, nullptr, nullptr, 0, nullptr, 0);
            }

            if (!m_cursorShown) {
                SetWindowPos(m_cursorWindow, HWND_TOPMOST, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
                m_cursorShown = true;
            }

            lastPt = screenPt;
            lastSize = targetSize;

            if (!m_cursorDrawLogged) {
                m_cursorDrawLogged = true;
                AS_LOG_INFO("ClientMedia", "Cursor overlay active on dedicated thread (%d,%d) stream %ux%u window %ux%u",
                            streamX, streamY, sW, sH, winW, winH);
            }
        }

        if (m_cursorWindow) {
            ShowWindow(m_cursorWindow, SW_HIDE);
            DestroyWindow(m_cursorWindow);
            m_cursorWindow = nullptr;
        }
        if (m_cursorMemDc) {
            DeleteDC(m_cursorMemDc);
            m_cursorMemDc = nullptr;
        }
        if (m_cursorDib) {
            DeleteObject(m_cursorDib);
            m_cursorDib = nullptr;
        }
        m_cursorShown = false;
    }

    void InitCursorOverlay() {
        if (m_cursorWindow) return;

        const int kSize = 32;
        const float kSamples = 4.0f;
        BITMAPINFO bmi = {};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = kSize;
        bmi.bmiHeader.biHeight = -kSize;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        HDC screenDc = GetDC(nullptr);
        m_cursorMemDc = CreateCompatibleDC(screenDc);
        void* bits = nullptr;
        m_cursorDib = CreateDIBSection(screenDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        ReleaseDC(nullptr, screenDc);
        if (!m_cursorMemDc || !m_cursorDib || !bits) {
            AS_LOG_WARN("ClientMedia", "Cursor overlay DIB creation failed; cursor overlay disabled");
            return;
        }
        SelectObject(m_cursorMemDc, m_cursorDib);

        // macOS-style crisp black core arrow with pure 1.65px white outline
        uint32_t* pixels = static_cast<uint32_t*>(bits);
        for (int py = 0; py < kSize; ++py) {
            for (int px = 0; px < kSize; ++px) {
                int insideCount = 0;
                int edgeCount = 0;
                for (int sy = 0; sy < 4; ++sy) {
                    for (int sx = 0; sx < 4; ++sx) {
                        const float x = static_cast<float>(px) + (sx + 0.5f) / kSamples;
                        const float y = static_cast<float>(py) + (sy + 0.5f) / kSamples;
                        if (!PointInPolygon(kArrowPoly, 7, x, y)) continue;
                        ++insideCount;
                        if (DistanceToPolygon(kArrowPoly, 7, x, y) < 1.65f) ++edgeCount;
                    }
                }
                const float coverage = static_cast<float>(insideCount) / (kSamples * kSamples);
                const float edgeFrac = insideCount > 0 ? static_cast<float>(edgeCount) / insideCount : 0.0f;
                const float lum = 18.0f + (255.0f - 18.0f) * edgeFrac;
                const uint32_t a = static_cast<uint32_t>(coverage * 255.0f + 0.5f);
                const uint32_t c = static_cast<uint32_t>(coverage * lum + 0.5f);
                pixels[py * kSize + px] = (a << 24) | (c << 16) | (c << 8) | c;
            }
        }

        static const wchar_t kCursorClass[] = L"AirScreenCursorOverlay";
        WNDCLASSEXW wc = {};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = kCursorClass;
        RegisterClassExW(&wc);

        m_cursorWindow = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
            kCursorClass, L"", WS_POPUP, 0, 0, kSize, kSize, nullptr, nullptr, wc.hInstance, nullptr);
        if (!m_cursorWindow) {
            AS_LOG_WARN("ClientMedia", "Cursor overlay window creation failed (err=%lu)", GetLastError());
            return;
        }
        AS_LOG_INFO("ClientMedia", "Cursor overlay ready (macOS-style 32x32 arrow)");
    }

    void BlitAndPresentNv12(ID3D11Texture2D* nv12Tex, UINT subresourceIdx) {
        if (m_hwnd) {
            RECT rc = {};
            if (GetClientRect(m_hwnd, &rc)) {
                const uint32_t curW = (rc.right > rc.left) ? static_cast<uint32_t>(rc.right - rc.left) : 0;
                const uint32_t curH = (rc.bottom > rc.top) ? static_cast<uint32_t>(rc.bottom - rc.top) : 0;
                if (curW > 0 && curH > 0 && (curW != m_windowWidth || curH != m_windowHeight)) {
                    OnWindowResize(curW, curH);
                }
            }
        }

        D3D11_TEXTURE2D_DESC inDesc = {};
        nv12Tex->GetDesc(&inDesc);
        if (!EnsureVideoProcessor(inDesc.Width, inDesc.Height, m_windowWidth, m_windowHeight)) {
            return;
        }

        if (m_waitableObject) {
            WaitForSingleObjectEx(m_waitableObject, 4, TRUE);
        }

        ComPtr<ID3D11Texture2D> backBuffer;
        if (FAILED(m_swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer)))) return;

        ID3D11VideoProcessorOutputView* outView = nullptr;
        for (const auto& entry : m_outViewCache) {
            if (entry.tex == backBuffer.Get() && entry.view) {
                outView = entry.view.Get();
                break;
            }
        }
        if (!outView) {
            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outViewDesc = {};
            outViewDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
            outViewDesc.Texture2D.MipSlice = 0;
            ComPtr<ID3D11VideoProcessorOutputView> createdOut;
            HRESULT outHr = m_videoDevice->CreateVideoProcessorOutputView(backBuffer.Get(), m_procEnum.Get(), &outViewDesc, &createdOut);
            if (FAILED(outHr)) {
                AS_LOG_WARN("ClientMedia", "CreateVideoProcessorOutputView failed hr=0x%08X (win=%ux%u)",
                            outHr, m_windowWidth, m_windowHeight);
                return;
            }
            m_outViewCache[m_outViewCacheNext].tex = backBuffer.Get();
            m_outViewCache[m_outViewCacheNext].view = createdOut;
            m_outViewCacheNext = (m_outViewCacheNext + 1) % kOutViewCacheSize;
            outView = createdOut.Get();
        }

        ID3D11VideoProcessorInputView* inView = nullptr;
        for (const auto& entry : m_inViewCache) {
            if (entry.tex == nv12Tex && entry.subresource == subresourceIdx && entry.view) {
                inView = entry.view.Get();
                break;
            }
        }
        if (!inView) {
            D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inViewDesc = {};
            inViewDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
            inViewDesc.Texture2D.MipSlice = 0;
            inViewDesc.Texture2D.ArraySlice = subresourceIdx;
            ComPtr<ID3D11VideoProcessorInputView> createdIn;
            HRESULT inHr = m_videoDevice->CreateVideoProcessorInputView(nv12Tex, m_procEnum.Get(), &inViewDesc, &createdIn);
            if (FAILED(inHr)) {
                AS_LOG_WARN("ClientMedia", "CreateVideoProcessorInputView failed hr=0x%08X (tex=%ux%u procIn=%ux%u)",
                            inHr, inDesc.Width, inDesc.Height, m_procInW, m_procInH);
                return;
            }
            m_inViewCache[m_inViewCacheNext].tex = nv12Tex;
            m_inViewCache[m_inViewCacheNext].subresource = subresourceIdx;
            m_inViewCache[m_inViewCacheNext].view = createdIn;
            m_inViewCacheNext = (m_inViewCacheNext + 1) % kInViewCacheSize;
            inView = createdIn.Get();
        }

        const uint32_t srcW = (m_streamWidth > 0 && m_streamWidth <= inDesc.Width) ? m_streamWidth : inDesc.Width;
        const uint32_t srcH = (m_streamHeight > 0 && m_streamHeight <= inDesc.Height) ? m_streamHeight : inDesc.Height;
        if (srcW != m_cachedSrcW || srcH != m_cachedSrcH ||
            m_windowWidth != m_cachedDstW || m_windowHeight != m_cachedDstH) {
            RECT srcRect = { 0, 0, static_cast<LONG>(srcW), static_cast<LONG>(srcH) };
            RECT dstRect = { 0, 0, static_cast<LONG>(m_windowWidth), static_cast<LONG>(m_windowHeight) };
            m_videoContext->VideoProcessorSetStreamSourceRect(m_videoProcessor.Get(), 0, TRUE, &srcRect);
            m_videoContext->VideoProcessorSetStreamDestRect(m_videoProcessor.Get(), 0, TRUE, &dstRect);
            m_videoContext->VideoProcessorSetOutputTargetRect(m_videoProcessor.Get(), TRUE, &dstRect);
            m_cachedSrcW = srcW;
            m_cachedSrcH = srcH;
            m_cachedDstW = m_windowWidth;
            m_cachedDstH = m_windowHeight;
        }

        D3D11_VIDEO_PROCESSOR_STREAM stream = {};
        stream.Enable = TRUE;
        stream.pInputSurface = inView;

        HRESULT bltHr = m_videoContext->VideoProcessorBlt(m_videoProcessor.Get(), outView, 0, 1, &stream);
        if (FAILED(bltHr)) {
            AS_LOG_WARN("ClientMedia", "VideoProcessorBlt failed hr=0x%08X (src=%ux%u dst=%ux%u)",
                        bltHr, srcW, srcH, m_windowWidth, m_windowHeight);
            return;
        }

        DXGI_PRESENT_PARAMETERS presentParams = {};
        const UINT presentFlags = m_allowTearing ? DXGI_PRESENT_ALLOW_TEARING : 0;
        HRESULT presentHr = m_swapChain->Present1(0, presentFlags, &presentParams);
        if (presentHr == DXGI_ERROR_INVALID_CALL && m_allowTearing) {
            m_allowTearing = false;
            presentHr = m_swapChain->Present1(0, 0, &presentParams);
        }
        if (presentHr == DXGI_ERROR_DEVICE_REMOVED || presentHr == DXGI_ERROR_DEVICE_RESET) {
            AS_LOG_WARN("ClientMedia", "Present1 device lost (hr=0x%08X)", presentHr);
        }
    }

    struct InViewCacheEntry {
        ID3D11Texture2D* tex = nullptr;
        UINT subresource = 0;
        ComPtr<ID3D11VideoProcessorInputView> view;
    };
    struct OutViewCacheEntry {
        ID3D11Texture2D* tex = nullptr;
        ComPtr<ID3D11VideoProcessorOutputView> view;
    };

    static constexpr int kInViewCacheSize = 16;
    static constexpr int kOutViewCacheSize = 2;
    InViewCacheEntry m_inViewCache[kInViewCacheSize] = {};
    int m_inViewCacheNext = 0;
    OutViewCacheEntry m_outViewCache[kOutViewCacheSize] = {};
    int m_outViewCacheNext = 0;
    uint32_t m_cachedSrcW = 0;
    uint32_t m_cachedSrcH = 0;
    uint32_t m_cachedDstW = 0;
    uint32_t m_cachedDstH = 0;
    uint32_t m_procInW = 0;
    uint32_t m_procInH = 0;
    uint32_t m_procOutW = 0;
    uint32_t m_procOutH = 0;
    UINT m_dxgiResetToken = 0;

    bool m_decoderProvidesSamples = false;
    DWORD m_decoderOutputCbSize = 0;
    UINT m_swapChainFlags = 0;

    std::mutex m_cursorStateMutex;
    std::thread m_cursorThread;
    std::atomic<bool> m_cursorStop{false};
    HANDLE m_cursorWakeEvent = nullptr;

    ComPtr<ID3D11Texture2D> m_lastFrame;
    uint32_t m_lastFrameWidth = 0;
    uint32_t m_lastFrameHeight = 0;
    ComPtr<ID2D1Factory1> m_d2dFactory;
    ComPtr<ID2D1Device> m_d2dDevice;
    ComPtr<ID2D1DeviceContext> m_d2dContext;
    ComPtr<ID2D1Bitmap1> m_cursorBitmap;
    bool m_cursorDrawLogged = false;
    HWND m_cursorWindow = nullptr;
    HBITMAP m_cursorDib = nullptr;
    HDC m_cursorMemDc = nullptr;
    bool m_cursorShown = false;
    int32_t m_cursorStreamX = 0;
    int32_t m_cursorStreamY = 0;
    HWND m_hwnd = nullptr;
    uint32_t m_streamWidth = 1800;
    uint32_t m_streamHeight = 1200;
    uint32_t m_windowWidth = 1800;
    uint32_t m_windowHeight = 1200;
    bool m_allowTearing = false;
    std::string m_decoderName;

    int32_t m_cursorX = 0;
    int32_t m_cursorY = 0;
    bool m_cursorVisible = false;
    bool m_cursorHasSample = false;

    HANDLE m_waitableObject = nullptr;
    ComPtr<ID3D11Device> m_d3dDevice;
    ComPtr<ID3D11DeviceContext> m_d3dContext;
    ComPtr<IDXGISwapChain1> m_swapChain;
    ComPtr<IMFDXGIDeviceManager> m_dxgiManager;
    ComPtr<IMFTransform> m_decoder;
    ComPtr<ID3D11VideoDevice> m_videoDevice;
    ComPtr<ID3D11VideoContext> m_videoContext;
    ComPtr<ID3D11VideoProcessorEnumerator> m_procEnum;
    ComPtr<ID3D11VideoProcessor> m_videoProcessor;
};

std::unique_ptr<IClientVideoPipeline> CreateSurfaceGoClientVideoPipeline() {
    return std::make_unique<SurfaceGoClientVideoPipeline>();
}

} // namespace airscreen::media
#endif
