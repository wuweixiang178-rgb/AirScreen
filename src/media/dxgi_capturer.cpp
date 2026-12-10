#include "airscreen_media.h"
#include "airscreen_utils.h"
#include "d3d11_video_processor.h"

#ifdef _WIN32
#include <d3d11_4.h>
#include <dxgi1_5.h>
#include <algorithm>

namespace airscreen::media {

namespace {

void ConvertDxgiCursorToBgra32(
    uint32_t shapeType,
    uint32_t width,
    uint32_t height,
    uint32_t pitch,
    const uint8_t* rawBuf,
    std::vector<uint8_t>* outBgra,
    uint16_t* outRealHeight)
{
    if (shapeType == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) {
        uint32_t realH = height / 2;
        *outRealHeight = static_cast<uint16_t>(realH);
        outBgra->resize(width * realH * 4, 0);

        const uint8_t* andMask = rawBuf;
        const uint8_t* xorMask = rawBuf + (realH * pitch);

        for (uint32_t y = 0; y < realH; ++y) {
            for (uint32_t x = 0; x < width; ++x) {
                uint8_t bitMask = 0x80 >> (x % 8);
                bool andBit = (andMask[y * pitch + (x / 8)] & bitMask) != 0;
                bool xorBit = (xorMask[y * pitch + (x / 8)] & bitMask) != 0;

                uint8_t* px = &(*outBgra)[(y * width + x) * 4];
                if (!andBit && !xorBit) {
                    px[0] = 0; px[1] = 0; px[2] = 0; px[3] = 255;
                } else if (!andBit && xorBit) {
                    px[0] = 255; px[1] = 255; px[2] = 255; px[3] = 255;
                } else if (andBit && !xorBit) {
                    px[0] = 0; px[1] = 0; px[2] = 0; px[3] = 0;
                } else {
                    px[0] = 0; px[1] = 0; px[2] = 0; px[3] = 192;
                }
            }
        }
    } else {
        *outRealHeight = static_cast<uint16_t>(height);
        outBgra->resize(width * height * 4);
        for (uint32_t y = 0; y < height; ++y) {
            memcpy(&(*outBgra)[y * width * 4], rawBuf + y * pitch, width * 4);
            if (shapeType == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) {
                for (uint32_t x = 0; x < width; ++x) {
                    uint8_t* px = &(*outBgra)[(y * width + x) * 4];
                    px[3] = (px[3] == 0) ? 255 : 192;
                }
            }
        }
    }
}

} // namespace

class DxgiDesktopCapturer : public IDesktopCapturer {
public:
    DxgiDesktopCapturer() = default;
    ~DxgiDesktopCapturer() override {
        Shutdown();
    }

    AirScreenError Initialize(
        const std::wstring& target_gdi_device_name,
        uint32_t target_encode_width,
        uint32_t target_encode_height) override
    {
        Shutdown();
        m_targetGdiName = target_gdi_device_name;
        m_encodeWidth = target_encode_width;
        m_encodeHeight = target_encode_height;
        m_colorConverterInitialized = false;
        m_directVideoProcSupported = true;

        AirScreenError err = SetupDuplicationSession();
        if (err != AS_OK) return err;

        err = m_colorConverter.Initialize(
            m_d3dDevice.Get(),
            m_desktopWidth,
            m_desktopHeight,
            m_encodeWidth,
            m_encodeHeight);
        if (err == AS_OK) {
            m_colorConverterInitialized = true;
        }
        return err;
    }

    ID3D11Device* GetD3D11Device() const override {
        return m_d3dDevice.Get();
    }

    AirScreenError CaptureNextFrame(
        uint32_t timeout_ms,
        GpuFramePacket* out_gpu_frame,
        CursorPacket* out_cursor,
        bool force_frame) override
    {
        if (!m_duplication) {
            AirScreenError reinitErr = SetupDuplicationSession();
            if (reinitErr != AS_OK) return reinitErr;
        }

        const uint64_t deadlineMs = util::NowMillis() + timeout_ms;
        DXGI_OUTDUPL_FRAME_INFO frameInfo = {};
        ComPtr<IDXGIResource> desktopRes;
        bool haveFrame = false;
        bool hasDesktopUpdate = false;
        bool reinitAttempted = false;

        for (;;) {
            const uint64_t nowMs = util::NowMillis();
            const uint32_t remMs = (nowMs < deadlineMs)
                ? static_cast<uint32_t>(deadlineMs - nowMs)
                : 0u;

            frameInfo = {};
            desktopRes.Reset();
            HRESULT hr = m_duplication->AcquireNextFrame(remMs, &frameInfo, &desktopRes);
            haveFrame = SUCCEEDED(hr);

            if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
                if (!force_frame) return AS_ERR_CAP_WAIT_TIMEOUT;
                break;
            }
            if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_INVALID_CALL) {
                AS_LOG_WARN("Capturer", "IDXGIOutputDuplication access lost (hr=0x%08X), re-initializing inline", hr);
                m_duplication.Reset();
                // Immediately re-initialize duplication inline instead of returning an error that
                // stalls StreamingLoop; if m_canvasTexture already holds the last desktop image,
                // we can still serve a keepalive/IDR frame immediately if needed!
                if (!reinitAttempted) {
                    reinitAttempted = true;
                    if (SetupDuplicationSession() == AS_OK) {
                        continue;
                    }
                }
                if (force_frame && m_canvasTexture) {
                    break;
                }
                return AS_ERR_CAP_ACCESS_LOST;
            }
            if (FAILED(hr)) {
                return AS_ERR_CAP_ACCESS_DENIED;
            }

            hasDesktopUpdate = (desktopRes != nullptr) ||
                               (frameInfo.LastPresentTime.QuadPart != 0) ||
                               (frameInfo.AccumulatedFrames > 0);

            if (!hasDesktopUpdate && out_cursor == nullptr && !force_frame) {
                m_duplication->ReleaseFrame();
                haveFrame = false;
                if (util::NowMillis() >= deadlineMs) {
                    return AS_ERR_CAP_WAIT_TIMEOUT;
                }
                continue;
            }
            break;
        }

        uint64_t nowUs = util::NowMicros();

        if (out_cursor && haveFrame) {
            out_cursor->capture_qpc_us = nowUs;
            out_cursor->shape_updated = false;

            if (frameInfo.LastMouseUpdateTime.QuadPart != 0) {
                m_lastCursorVisible = (frameInfo.PointerPosition.Visible != FALSE);
                m_lastCursorX = frameInfo.PointerPosition.Position.x;
                m_lastCursorY = frameInfo.PointerPosition.Position.y;
            }
            out_cursor->visible = m_lastCursorVisible;
            out_cursor->x = m_lastCursorX;
            out_cursor->y = m_lastCursorY;

            if (frameInfo.PointerShapeBufferSize > 0) {
                std::vector<uint8_t> rawShape(frameInfo.PointerShapeBufferSize);
                UINT bufSizeRequired = 0;
                DXGI_OUTDUPL_POINTER_SHAPE_INFO shapeInfo = {};
                if (SUCCEEDED(m_duplication->GetFramePointerShape(
                        frameInfo.PointerShapeBufferSize,
                        rawShape.data(),
                        &bufSizeRequired,
                        &shapeInfo))) {
                    uint16_t realH = 0;
                    std::vector<uint8_t> bgraData;
                    ConvertDxgiCursorToBgra32(
                        shapeInfo.Type,
                        shapeInfo.Width,
                        shapeInfo.Height,
                        shapeInfo.Pitch,
                        rawShape.data(),
                        &bgraData,
                        &realH);

                    uint32_t hash = util::HashFnv1a32(bgraData.data(), bgraData.size());
                    if (hash != m_lastCursorShapeHash) {
                        m_lastCursorShapeHash = hash;
                        out_cursor->shape_updated = true;
                        out_cursor->shape_type = shapeInfo.Type;
                        out_cursor->width = static_cast<uint16_t>(shapeInfo.Width);
                        out_cursor->height = realH;
                        out_cursor->pitch = static_cast<uint16_t>(shapeInfo.Width * 4);
                        out_cursor->hotspot_x = static_cast<uint16_t>(shapeInfo.HotSpot.x);
                        out_cursor->hotspot_y = static_cast<uint16_t>(shapeInfo.HotSpot.y);
                        out_cursor->shape_rgba_data = std::move(bgraData);
                    }
                }
            }
            out_cursor->shape_hash = m_lastCursorShapeHash;
        }

        if (hasDesktopUpdate && desktopRes) {
            ComPtr<ID3D11Texture2D> srcTex;
            if (SUCCEEDED(desktopRes.As(&srcTex))) {
                bool convertedDirect = false;
                if (m_directVideoProcSupported) {
                    ComPtr<ID3D11Texture2D> directNv12;
                    if (m_colorConverter.ConvertBgraToNv12(srcTex.Get(), &directNv12, /*cacheInputView=*/false) == AS_OK) {
                        m_lastNv12Texture = std::move(directNv12);
                        convertedDirect = true;
                    } else {
                        m_directVideoProcSupported = false;
                        AS_LOG_INFO("Capturer", "Direct VideoProcessor on duplication surface unsupported; falling back to canvas CopyResource");
                    }
                }
                if (!convertedDirect && m_canvasTexture) {
                    m_d3dContext->CopyResource(m_canvasTexture.Get(), srcTex.Get());
                }
            }
        }

        if (haveFrame && m_duplication) {
            m_duplication->ReleaseFrame();
        }

        if (out_gpu_frame) {
            out_gpu_frame->width = m_encodeWidth;
            out_gpu_frame->height = m_encodeHeight;
            out_gpu_frame->capture_qpc_us = nowUs;

            if (!hasDesktopUpdate && force_frame) {
                hasDesktopUpdate = true;
            }
            out_gpu_frame->has_desktop_update = hasDesktopUpdate;

            if (hasDesktopUpdate) {
                if (m_lastNv12Texture && (!haveFrame || !desktopRes || m_directVideoProcSupported)) {
                    out_gpu_frame->nv12_texture = m_lastNv12Texture;
                } else if (m_canvasTexture) {
                    AirScreenError convErr = m_colorConverter.ConvertBgraToNv12(
                        m_canvasTexture.Get(),
                        &out_gpu_frame->nv12_texture,
                        /*cacheInputView=*/true);
                    if (convErr != AS_OK) return convErr;
                    m_lastNv12Texture = out_gpu_frame->nv12_texture;
                }
            }
            out_gpu_frame->convert_done_qpc_us = util::NowMicros();
        }

        return AS_OK;
    }

    void Shutdown() override {
        m_lastNv12Texture.Reset();
        m_colorConverter.ResetCache();
        m_colorConverterInitialized = false;
        m_directVideoProcSupported = true;
        m_duplication.Reset();
        m_canvasTexture.Reset();
        m_d3dContext.Reset();
        m_d3dDevice.Reset();
    }

private:
    AirScreenError SetupDuplicationSession() {
        ComPtr<IDXGIFactory1> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
            return AS_ERR_CAP_OUTPUT_NOT_FOUND;
        }

        ComPtr<IDXGIAdapter1> matchedAdapter;
        ComPtr<IDXGIOutput> matchedOutput;
        DXGI_OUTPUT_DESC matchedDesc = {};

        for (UINT aIdx = 0; ; ++aIdx) {
            ComPtr<IDXGIAdapter1> adapter;
            if (factory->EnumAdapters1(aIdx, &adapter) == DXGI_ERROR_NOT_FOUND) break;

            for (UINT oIdx = 0; ; ++oIdx) {
                ComPtr<IDXGIOutput> output;
                if (adapter->EnumOutputs(oIdx, &output) == DXGI_ERROR_NOT_FOUND) break;

                DXGI_OUTPUT_DESC desc = {};
                output->GetDesc(&desc);
                if (m_targetGdiName.empty() || _wcsicmp(desc.DeviceName, m_targetGdiName.c_str()) == 0) {
                    matchedAdapter = adapter;
                    matchedOutput = output;
                    matchedDesc = desc;
                    break;
                }
            }
            if (matchedOutput) break;
        }

        if (!matchedOutput) {
            AS_LOG_ERROR("Capturer", "Target display output '%ls' not found", m_targetGdiName.c_str());
            return AS_ERR_CAP_OUTPUT_NOT_FOUND;
        }

        if (!m_d3dDevice) {
            D3D_FEATURE_LEVEL featureLevels[] = {
                D3D_FEATURE_LEVEL_11_1,
                D3D_FEATURE_LEVEL_11_0
            };
            D3D_FEATURE_LEVEL actualLevel;
            UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
            HRESULT hr = D3D11CreateDevice(
                matchedAdapter.Get(),
                D3D_DRIVER_TYPE_UNKNOWN,
                nullptr,
                flags,
                featureLevels,
                ARRAYSIZE(featureLevels),
                D3D11_SDK_VERSION,
                &m_d3dDevice,
                &actualLevel,
                &m_d3dContext);
            if (FAILED(hr)) {
                AS_LOG_ERROR("Capturer", "D3D11CreateDevice failed on target adapter (hr=0x%08X)", hr);
                return AS_ERR_CODEC_INIT_FAILED;
            }

            ComPtr<ID3D10Multithread> mt;
            if (SUCCEEDED(m_d3dDevice.As(&mt))) {
                mt->SetMultithreadProtected(TRUE);
            }

            ComPtr<IDXGIDevice> dxgiDev;
            if (SUCCEEDED(m_d3dDevice.As(&dxgiDev))) {
                if (FAILED(dxgiDev->SetGPUThreadPriority(7))) {
                    dxgiDev->SetGPUThreadPriority(3);
                }
            }
        }

        ComPtr<IDXGIOutput1> output1;
        if (FAILED(matchedOutput.As(&output1))) {
            return AS_ERR_CAP_OUTPUT_NOT_FOUND;
        }

        HRESULT hr = output1->DuplicateOutput(m_d3dDevice.Get(), &m_duplication);
        if (hr == E_ACCESSDENIED) {
            return AS_ERR_CAP_ACCESS_DENIED;
        }
        if (FAILED(hr)) {
            AS_LOG_ERROR("Capturer", "DuplicateOutput failed on '%ls' (hr=0x%08X)", matchedDesc.DeviceName, hr);
            return AS_ERR_CAP_ACCESS_LOST;
        }

        DXGI_OUTDUPL_DESC duplDesc = {};
        m_duplication->GetDesc(&duplDesc);
        m_desktopWidth = duplDesc.ModeDesc.Width;
        m_desktopHeight = duplDesc.ModeDesc.Height;
        if (m_encodeWidth == 0) m_encodeWidth = m_desktopWidth;
        if (m_encodeHeight == 0) m_encodeHeight = m_desktopHeight;

        // Reuse existing m_canvasTexture across DXGI_ERROR_ACCESS_LOST re-initializations if
        // dimensions match, preserving the last desktop image and avoiding VRAM re-allocation!
        bool needNewCanvas = !m_canvasTexture;
        if (m_canvasTexture) {
            D3D11_TEXTURE2D_DESC existingDesc = {};
            m_canvasTexture->GetDesc(&existingDesc);
            if (existingDesc.Width != m_desktopWidth || existingDesc.Height != m_desktopHeight) {
                needNewCanvas = true;
            }
        }

        if (needNewCanvas) {
            m_lastNv12Texture.Reset();
            m_colorConverter.ResetCache();
            m_canvasTexture.Reset();
            D3D11_TEXTURE2D_DESC canvasDesc = {};
            canvasDesc.Width = m_desktopWidth;
            canvasDesc.Height = m_desktopHeight;
            canvasDesc.MipLevels = 1;
            canvasDesc.ArraySize = 1;
            canvasDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            canvasDesc.SampleDesc.Count = 1;
            canvasDesc.Usage = D3D11_USAGE_DEFAULT;
            canvasDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

            if (FAILED(m_d3dDevice->CreateTexture2D(&canvasDesc, nullptr, &m_canvasTexture))) {
                return AS_ERR_OUT_OF_MEMORY;
            }

            ComPtr<ID3D11RenderTargetView> rtv;
            if (SUCCEEDED(m_d3dDevice->CreateRenderTargetView(m_canvasTexture.Get(), nullptr, &rtv))) {
                const float clearColor[4] = { 0.06f, 0.07f, 0.09f, 1.0f };
                m_d3dContext->ClearRenderTargetView(rtv.Get(), clearColor);
            }

            if (m_colorConverterInitialized) {
                m_directVideoProcSupported = true;
                m_colorConverter.Initialize(
                    m_d3dDevice.Get(),
                    m_desktopWidth,
                    m_desktopHeight,
                    m_encodeWidth,
                    m_encodeHeight);
            }
        }

        AS_LOG_INFO("Capturer", "Attached IDXGIOutputDuplication to %ls (desktop=%ux%u -> encode=%ux%u)",
                    matchedDesc.DeviceName, m_desktopWidth, m_desktopHeight, m_encodeWidth, m_encodeHeight);
        return AS_OK;
    }

    std::wstring m_targetGdiName;
    uint32_t m_desktopWidth = 1800;
    uint32_t m_desktopHeight = 1200;
    uint32_t m_encodeWidth = 1800;
    uint32_t m_encodeHeight = 1200;

    ComPtr<ID3D11Device> m_d3dDevice;
    ComPtr<ID3D11DeviceContext> m_d3dContext;
    ComPtr<IDXGIOutputDuplication> m_duplication;
    ComPtr<ID3D11Texture2D> m_canvasTexture;
    ComPtr<ID3D11Texture2D> m_lastNv12Texture;
    D3D11ColorConverter m_colorConverter;
    bool m_colorConverterInitialized = false;
    bool m_directVideoProcSupported = true;

    bool m_lastCursorVisible = true;
    int32_t m_lastCursorX = 0;
    int32_t m_lastCursorY = 0;
    uint32_t m_lastCursorShapeHash = 0;
};

std::unique_ptr<IDesktopCapturer> CreateDxgiDesktopCapturer() {
    return std::make_unique<DxgiDesktopCapturer>();
}

} // namespace airscreen::media
#endif
