#ifndef AIRSCREEN_D3D11_VIDEO_PROCESSOR_H
#define AIRSCREEN_D3D11_VIDEO_PROCESSOR_H

#include "airscreen_types.h"
#ifdef _WIN32
#include <d3d11.h>
#include <wrl/client.h>

namespace airscreen::media {

using Microsoft::WRL::ComPtr;

class D3D11ColorConverter {
public:
    D3D11ColorConverter() = default;
    ~D3D11ColorConverter() = default;

    AirScreenError Initialize(
        ID3D11Device* device,
        uint32_t srcWidth,
        uint32_t srcHeight,
        uint32_t dstWidth,
        uint32_t dstHeight);

    // Executes GPU hardware BGRA32 -> NV12 conversion (and scaling if src != dst) into a ring buffer of NV12 textures
    AirScreenError ConvertBgraToNv12(
        ID3D11Texture2D* srcBgraTexture,
        ComPtr<ID3D11Texture2D>* outNv12Texture,
        bool cacheInputView = true);

    ID3D11Texture2D* GetLastNv12Texture() const noexcept { return m_lastOutputNv12.Get(); }
    void ResetCache();

private:
    struct InputViewCacheEntry {
        ID3D11Texture2D* tex = nullptr;
        ComPtr<ID3D11VideoProcessorInputView> view;
    };

    ComPtr<ID3D11Device> m_device;
    ComPtr<ID3D11DeviceContext> m_immCtx;
    ComPtr<ID3D11VideoDevice> m_videoDevice;
    ComPtr<ID3D11VideoContext> m_videoContext;
    ComPtr<ID3D11VideoProcessorEnumerator> m_procEnum;
    ComPtr<ID3D11VideoProcessor> m_processor;

    static constexpr int kInputViewCacheSize = 4;
    InputViewCacheEntry m_inViewCache[kInputViewCacheSize] = {};
    int m_inViewCacheNext = 0;

    static constexpr int kRingSize = 3;
    ComPtr<ID3D11Texture2D> m_nv12Ring[kRingSize];
    ComPtr<ID3D11VideoProcessorOutputView> m_outViews[kRingSize];
    ComPtr<ID3D11Texture2D> m_lastOutputNv12;
    int m_ringIndex = 0;

    uint32_t m_srcWidth = 0;
    uint32_t m_srcHeight = 0;
    uint32_t m_dstWidth = 0;
    uint32_t m_dstHeight = 0;
};

} // namespace airscreen::media
#endif
#endif // AIRSCREEN_D3D11_VIDEO_PROCESSOR_H
