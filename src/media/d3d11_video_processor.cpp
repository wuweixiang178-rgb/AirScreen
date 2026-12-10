#include "d3d11_video_processor.h"
#include "airscreen_utils.h"

#ifdef _WIN32
namespace airscreen::media {

AirScreenError D3D11ColorConverter::Initialize(
    ID3D11Device* device,
    uint32_t srcWidth,
    uint32_t srcHeight,
    uint32_t dstWidth,
    uint32_t dstHeight)
{
    if (!device || srcWidth == 0 || srcHeight == 0 || dstWidth == 0 || dstHeight == 0) {
        return AS_ERR_INVALID_ARG;
    }

    m_device = device;
    m_srcWidth = srcWidth;
    m_srcHeight = srcHeight;
    m_dstWidth = dstWidth;
    m_dstHeight = dstHeight;
    ResetCache();
    for (int i = 0; i < kRingSize; ++i) {
        m_outViews[i].Reset();
        m_nv12Ring[i].Reset();
    }
    m_processor.Reset();
    m_procEnum.Reset();
    m_ringIndex = 0;

    m_device->GetImmediateContext(&m_immCtx);

    if (FAILED(m_device.As(&m_videoDevice)) || FAILED(m_immCtx.As(&m_videoContext))) {
        AS_LOG_ERROR("VideoProc", "ID3D11Device does not support ID3D11VideoDevice/ID3D11VideoContext");
        return AS_ERR_CODEC_INIT_FAILED;
    }

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC contentDesc = {};
    contentDesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    contentDesc.InputFrameRate.Numerator = 60;
    contentDesc.InputFrameRate.Denominator = 1;
    contentDesc.InputWidth = srcWidth;
    contentDesc.InputHeight = srcHeight;
    contentDesc.OutputFrameRate.Numerator = 60;
    contentDesc.OutputFrameRate.Denominator = 1;
    contentDesc.OutputWidth = dstWidth;
    contentDesc.OutputHeight = dstHeight;
    contentDesc.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;

    if (FAILED(m_videoDevice->CreateVideoProcessorEnumerator(&contentDesc, &m_procEnum))) {
        AS_LOG_ERROR("VideoProc", "CreateVideoProcessorEnumerator failed");
        return AS_ERR_CODEC_INIT_FAILED;
    }

    if (FAILED(m_videoDevice->CreateVideoProcessor(m_procEnum.Get(), 0, &m_processor))) {
        AS_LOG_ERROR("VideoProc", "CreateVideoProcessor failed");
        return AS_ERR_CODEC_INIT_FAILED;
    }

    m_videoContext->VideoProcessorSetStreamAutoProcessingMode(m_processor.Get(), 0, FALSE);

    // Explicitly bind source & destination rectangles so GPU VideoProcessor performs true
    // hardware scaling whenever capture desktop size differs from encode resolution.
    RECT srcRect = { 0, 0, static_cast<LONG>(srcWidth), static_cast<LONG>(srcHeight) };
    RECT dstRect = { 0, 0, static_cast<LONG>(dstWidth), static_cast<LONG>(dstHeight) };
    m_videoContext->VideoProcessorSetStreamSourceRect(m_processor.Get(), 0, TRUE, &srcRect);
    m_videoContext->VideoProcessorSetStreamDestRect(m_processor.Get(), 0, TRUE, &dstRect);
    m_videoContext->VideoProcessorSetOutputTargetRect(m_processor.Get(), TRUE, &dstRect);

    // Configure BT.709 color space conversion (sRGB Full Range -> Rec.709 NV12)
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE inColorSpace = {};
    inColorSpace.Usage = 0;
    inColorSpace.RGB_Range = 0; // Full range [0-255]
    inColorSpace.YCbCr_Matrix = 1; // BT.709
    m_videoContext->VideoProcessorSetStreamColorSpace(m_processor.Get(), 0, &inColorSpace);

    D3D11_VIDEO_PROCESSOR_COLOR_SPACE outColorSpace = {};
    outColorSpace.Usage = 0;
    outColorSpace.RGB_Range = 0;
    outColorSpace.YCbCr_Matrix = 1; // BT.709
    outColorSpace.Nominal_Range = 1; // Studio [16-235] for standard H.264 hardware encoders
    m_videoContext->VideoProcessorSetOutputColorSpace(m_processor.Get(), &outColorSpace);

    // Pre-allocate 3 NV12 textures in GPU VRAM so encoding & color conversion never stall
    D3D11_TEXTURE2D_DESC nv12Desc = {};
    nv12Desc.Width = dstWidth;
    nv12Desc.Height = dstHeight;
    nv12Desc.MipLevels = 1;
    nv12Desc.ArraySize = 1;
    nv12Desc.Format = DXGI_FORMAT_NV12;
    nv12Desc.SampleDesc.Count = 1;
    nv12Desc.Usage = D3D11_USAGE_DEFAULT;
    nv12Desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outViewDesc = {};
    outViewDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    outViewDesc.Texture2D.MipSlice = 0;

    for (int i = 0; i < kRingSize; ++i) {
        HRESULT hr = m_device->CreateTexture2D(&nv12Desc, nullptr, &m_nv12Ring[i]);
        if (FAILED(hr)) {
            AS_LOG_ERROR("VideoProc", "Failed to create NV12 ring texture %d (hr=0x%08X)", i, hr);
            return AS_ERR_OUT_OF_MEMORY;
        }
        hr = m_videoDevice->CreateVideoProcessorOutputView(m_nv12Ring[i].Get(), m_procEnum.Get(), &outViewDesc, &m_outViews[i]);
        if (FAILED(hr)) {
            AS_LOG_ERROR("VideoProc", "Failed to create VideoProcessorOutputView %d (hr=0x%08X)", i, hr);
            return AS_ERR_CODEC_INIT_FAILED;
        }
    }

    AS_LOG_INFO("VideoProc", "Initialized GPU D3D11VideoProcessor BGRA(%ux%u) -> NV12(%ux%u)",
                srcWidth, srcHeight, dstWidth, dstHeight);
    return AS_OK;
}

void D3D11ColorConverter::ResetCache() {
    for (int i = 0; i < kInputViewCacheSize; ++i) {
        m_inViewCache[i].tex = nullptr;
        m_inViewCache[i].view.Reset();
    }
    m_inViewCacheNext = 0;
    m_lastOutputNv12.Reset();
}

AirScreenError D3D11ColorConverter::ConvertBgraToNv12(
    ID3D11Texture2D* srcBgraTexture,
    ComPtr<ID3D11Texture2D>* outNv12Texture,
    bool cacheInputView)
{
    if (!srcBgraTexture || !outNv12Texture || !m_processor) {
        return AS_ERR_INVALID_ARG;
    }

    D3D11_TEXTURE2D_DESC inDesc = {};
    srcBgraTexture->GetDesc(&inDesc);
    if (inDesc.Width > 0 && inDesc.Height > 0 &&
        (inDesc.Width != m_srcWidth || inDesc.Height != m_srcHeight)) {
        AS_LOG_INFO("VideoProc", "Input BGRA dimensions changed (%ux%u -> %ux%u); reinitializing scaler to %ux%u",
                    m_srcWidth, m_srcHeight, inDesc.Width, inDesc.Height, m_dstWidth, m_dstHeight);
        AirScreenError reinitErr = Initialize(m_device.Get(), inDesc.Width, inDesc.Height, m_dstWidth, m_dstHeight);
        if (reinitErr != AS_OK) {
            return reinitErr;
        }
    }

    ComPtr<ID3D11VideoProcessorInputView> transientInView;
    ID3D11VideoProcessorInputView* activeInView = nullptr;
    if (cacheInputView) {
        for (int i = 0; i < kInputViewCacheSize; ++i) {
            if (m_inViewCache[i].tex == srcBgraTexture && m_inViewCache[i].view) {
                activeInView = m_inViewCache[i].view.Get();
                break;
            }
        }
    }

    if (!activeInView) {
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inViewDesc = {};
        inViewDesc.FourCC = 0;
        inViewDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        inViewDesc.Texture2D.MipSlice = 0;
        inViewDesc.Texture2D.ArraySlice = 0;

        ComPtr<ID3D11VideoProcessorInputView> createdView;
        HRESULT hr = m_videoDevice->CreateVideoProcessorInputView(
            srcBgraTexture, m_procEnum.Get(), &inViewDesc, &createdView);
        if (FAILED(hr)) {
            AS_LOG_WARN("VideoProc", "CreateVideoProcessorInputView failed hr=0x%08X (in=%ux%u expected=%ux%u)",
                        hr, inDesc.Width, inDesc.Height, m_srcWidth, m_srcHeight);
            return AS_ERR_CODEC_INIT_FAILED;
        }
        if (cacheInputView) {
            m_inViewCache[m_inViewCacheNext].tex = srcBgraTexture;
            m_inViewCache[m_inViewCacheNext].view = createdView;
            m_inViewCacheNext = (m_inViewCacheNext + 1) % kInputViewCacheSize;
            activeInView = createdView.Get();
        } else {
            transientInView = std::move(createdView);
            activeInView = transientInView.Get();
        }
    }

    int slot = m_ringIndex;
    m_ringIndex = (m_ringIndex + 1) % kRingSize;

    D3D11_VIDEO_PROCESSOR_STREAM stream = {};
    stream.Enable = TRUE;
    stream.pInputSurface = activeInView;

    HRESULT hr = m_videoContext->VideoProcessorBlt(
        m_processor.Get(),
        m_outViews[slot].Get(),
        0,
        1,
        &stream);

    if (FAILED(hr)) {
        AS_LOG_ERROR("VideoProc", "VideoProcessorBlt failed with hr=0x%08X", hr);
        return AS_ERR_CODEC_INIT_FAILED;
    }

    // Flush the D3D11 command buffer immediately so the hardware encoder MFT (running on the
    // GPU video encode engine) sees the completed NV12 surface without waiting for driver batching.
    if (m_immCtx) {
        m_immCtx->Flush();
    }

    m_lastOutputNv12 = m_nv12Ring[slot];
    *outNv12Texture = m_nv12Ring[slot];
    return AS_OK;
}

} // namespace airscreen::media
#endif
