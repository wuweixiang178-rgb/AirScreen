// Real GPU Hardware Pipeline Verification for AirScreen v1.5.1
// Exercises D3D11ColorConverter (BGRA->NV12 + GPU scaling) -> MfH264HardwareEncoder ->
// SurfaceGoClientVideoPipeline (CLSID_CMSH264DecoderMFT + D3D11VideoProcessor + DXGI Flip SwapChain)
// across ALL quality presets (both higher and lower than 1800x1200) and mid-stream resolution switches.

#include "airscreen_core_capi.h"
#include "airscreen_media.h"
#include "airscreen_utils.h"
#include "d3d11_video_processor.h"

#ifdef _WIN32
#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>

#define VERIFY(cond)                                                                      \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "VERIFY FAILED at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            std::fflush(stderr);                                                          \
            std::exit(1);                                                                 \
        }                                                                                 \
    } while (0)

namespace airscreen::media {
extern std::unique_ptr<IVideoEncoder> CreateMfH264HardwareEncoder();
extern std::unique_ptr<IClientVideoPipeline> CreateSurfaceGoClientVideoPipeline();
}

using namespace airscreen::media;
using Microsoft::WRL::ComPtr;

namespace {

ComPtr<ID3D11Device> CreateTestD3DDevice() {
    D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    D3D_FEATURE_LEVEL actual;
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    HRESULT hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
        levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
        &dev, &actual, &ctx);
    VERIFY(SUCCEEDED(hr) && dev);
    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(dev.As(&mt))) {
        mt->SetMultithreadProtected(TRUE);
    }
    return dev;
}

ComPtr<ID3D11Texture2D> CreateTestBgraPattern(ID3D11Device* dev, uint32_t w, uint32_t h, uint8_t seed) {
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = w;
    desc.Height = h;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    std::vector<uint8_t> pixels(static_cast<size_t>(w) * h * 4);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            size_t off = (static_cast<size_t>(y) * w + x) * 4;
            pixels[off + 0] = static_cast<uint8_t>((x + seed) & 0xFF);
            pixels[off + 1] = static_cast<uint8_t>((y + seed * 3) & 0xFF);
            pixels[off + 2] = static_cast<uint8_t>(((x ^ y) + seed * 7) & 0xFF);
            pixels[off + 3] = 255;
        }
    }

    D3D11_SUBRESOURCE_DATA initData = {};
    initData.pSysMem = pixels.data();
    initData.SysMemPitch = w * 4;

    ComPtr<ID3D11Texture2D> tex;
    HRESULT hr = dev->CreateTexture2D(&desc, &initData, &tex);
    VERIFY(SUCCEEDED(hr) && tex);
    return tex;
}

HWND CreateHiddenRenderWindow(uint32_t w, uint32_t h) {
    static const wchar_t kClassName[] = L"AirScreenQualityTestWnd";
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kClassName;
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(
        0, kClassName, L"AirScreen Quality Test",
        WS_OVERLAPPEDWINDOW, 0, 0, static_cast<int>(w), static_cast<int>(h),
        nullptr, nullptr, wc.hInstance, nullptr);
    VERIFY(hwnd != nullptr);
    return hwnd;
}

struct QualityCase {
    const char* label;
    uint32_t desktopW;
    uint32_t desktopH;
    uint32_t encodeW;
    uint32_t encodeH;
    uint32_t bitrateKbps;
};

void EncodeFrames(
    ID3D11Device* dev,
    const QualityCase& qc,
    bool testDynamicBitrate,
    std::vector<EncodedFramePacket>* outFrames)
{
    D3D11ColorConverter conv;
    AirScreenError ce = conv.Initialize(dev, qc.desktopW, qc.desktopH, qc.encodeW, qc.encodeH);
    VERIFY(ce == AS_OK);

    auto enc = CreateMfH264HardwareEncoder();
    VideoEncoderConfig cfg = {};
    cfg.width = qc.encodeW;
    cfg.height = qc.encodeH;
    cfg.fps = 60;
    cfg.target_bitrate_kbps = qc.bitrateKbps;
    cfg.max_bitrate_kbps = (qc.bitrateKbps * 8) / 5;
    cfg.gop_size_frames = 300;

    std::string encName;
    AirScreenError ee = enc->Initialize(dev, cfg, &encName);
    VERIFY(ee == AS_OK);
    printf("  [%s] Encoder='%s' desktop=%ux%u -> stream=%ux%u @ %u kbps\n",
           qc.label, encName.c_str(), qc.desktopW, qc.desktopH, qc.encodeW, qc.encodeH, qc.bitrateKbps);

    for (int f = 0; f < 5; ++f) {
        if (testDynamicBitrate && f == 2) {
            uint32_t dynKbps = (qc.bitrateKbps >= 20000u) ? 8000u : 25000u;
            AirScreenError dbe = enc->SetDynamicBitrate(dynKbps);
            printf("    SetDynamicBitrate(%u kbps) -> err=%d\n", dynKbps, static_cast<int>(dbe));
        }

        auto bgra = CreateTestBgraPattern(dev, qc.desktopW, qc.desktopH, static_cast<uint8_t>(f * 19 + 5));
        ComPtr<ID3D11Texture2D> nv12;
        AirScreenError cve = conv.ConvertBgraToNv12(bgra.Get(), &nv12, /*cacheInputView=*/false);
        VERIFY(cve == AS_OK && nv12);

        D3D11_TEXTURE2D_DESC nvDesc = {};
        nv12->GetDesc(&nvDesc);
        VERIFY(nvDesc.Width == qc.encodeW && nvDesc.Height == qc.encodeH);

        GpuFramePacket gpuFrame = {};
        gpuFrame.nv12_texture = nv12;
        gpuFrame.width = qc.encodeW;
        gpuFrame.height = qc.encodeH;
        gpuFrame.capture_qpc_us = 1000000ULL + static_cast<uint64_t>(f) * 16667ULL;
        gpuFrame.has_desktop_update = true;

        EncodedFramePacket pkt = {};
        AirScreenError r = enc->EncodeFrame(gpuFrame, f == 0, &pkt);
        if (r == AS_ERR_CODEC_NEED_MORE_INPUT) {
            for (int wait = 0; wait < 10; ++wait) {
                Sleep(2);
                if (enc->DrainPendingFrame(&pkt) == AS_OK && !pkt.nalu_data.empty()) {
                    r = AS_OK;
                    break;
                }
            }
        }
        VERIFY(r == AS_OK && !pkt.nalu_data.empty());
        outFrames->push_back(std::move(pkt));
    }

    enc->Shutdown();
}

void DecodeFramesIntoClient(
    IClientVideoPipeline* client,
    const std::vector<EncodedFramePacket>& frames,
    const char* tag)
{
    int decodedCount = 0;
    for (size_t i = 0; i < frames.size(); ++i) {
        float decMs = 0.0f, renMs = 0.0f;
        AirScreenError dr = client->DecodeAndPresentFrame(
            frames[i].nalu_data.data(),
            frames[i].nalu_data.size(),
            frames[i].capture_qpc_us,
            &decMs,
            &renMs,
            /*skip_present=*/false);
        if (dr == AS_OK) {
            decodedCount++;
        } else {
            printf("    [%s] frame %zu DecodeAndPresentFrame returned err=%d\n",
                   tag, i, static_cast<int>(dr));
        }
    }
    VERIFY(decodedCount >= 3);
    printf("    -> Client decoded & presented %d/%zu frames for [%s]\n",
           decodedCount, frames.size(), tag);
}

} // namespace

int main() {
    printf("================================================================\n");
    printf(" AirScreen v1.5.1 GPU Multi-Resolution & Bitrate Quality Verifier\n");
    printf("================================================================\n");

    AirScreen_Initialize("test_media_quality.log");
    ComPtr<ID3D11Device> dev = CreateTestD3DDevice();
    HWND hwnd = CreateHiddenRenderWindow(1800, 1200);

    // Covers native, higher (1920x1280 @ 45 Mbps), 16:9 (1920x1080 @ 25 Mbps),
    // and lower/scaled (1440x960 80%, 1350x900 @ 8 Mbps, 1280x720 @ 4 Mbps, 900x600 50%)
    const QualityCase cases[] = {
        { "Default 1920x1080 @ 15M",     1920, 1080, 1920, 1080, 15000 },
        { "Universal 2K 2560x1440 @ 35M",2560, 1440, 2560, 1440, 35000 },
        { "Universal 2.5K 2560x1600 @ 35M", 2560, 1600, 2560, 1600, 35000 },
        { "Higher 1920x1280 @ 45M",      1920, 1280, 1920, 1280, 45000 },
        { "Scaled-Up 1800->1920x1280",   1800, 1200, 1920, 1280, 35000 },
        { "Scaled-Down 1440x960 (80%)",  1800, 1200, 1440, 960,  15000 },
        { "Lower 1350x900 @ 8M",         1800, 1200, 1350, 900,  8000  },
        { "Lower 1280x720 @ 4M",         1920, 1080, 1280, 720,  4000  },
        { "16:10 Office 1920x1200 @ 25M",1920, 1200, 1920, 1200, 25000 },
        { "Min Scale 50% 900x600",       1800, 1200, 900,  600,  6000  }
    };

    std::vector<std::vector<EncodedFramePacket>> encodedStreams(std::size(cases));
    for (size_t i = 0; i < std::size(cases); ++i) {
        EncodeFrames(dev.Get(), cases[i], i == 0 || i == 4, &encodedStreams[i]);
    }

    // 1. Test live ReconfigureStream switching on a single persistent client pipeline (TCP handshake path)
    {
        printf("\n[Client Phase A] Persistent client with live ReconfigureStream switching:\n");
        auto client = CreateSurfaceGoClientVideoPipeline();
        std::string decName;
        VERIFY(client->Initialize(hwnd, 1800, 1200, &decName) == AS_OK);
        printf("  Client decoder: %s\n", decName.c_str());

        for (size_t i = 0; i < std::size(cases); ++i) {
            if (i > 0) {
                VERIFY(client->ReconfigureStream(cases[i].encodeW, cases[i].encodeH) == AS_OK);
            }
            DecodeFramesIntoClient(client.get(), encodedStreams[i], cases[i].label);
        }
        client->Shutdown();
    }

    // 2. Test implicit mid-stream resolution switching WITHOUT ReconfigureStream (UDP SPS change fallback)
    {
        printf("\n[Client Phase B] Persistent client WITHOUT ReconfigureStream (SPS stream-change fallback):\n");
        auto client = CreateSurfaceGoClientVideoPipeline();
        std::string decName;
        VERIFY(client->Initialize(hwnd, 1800, 1200, &decName) == AS_OK);

        const size_t order[] = { 0, 1, 4, 6, 3, 5, 0 };
        for (size_t idx : order) {
            DecodeFramesIntoClient(client.get(), encodedStreams[idx], cases[idx].label);
        }
        client->Shutdown();
    }

    DestroyWindow(hwnd);
    AirScreen_Shutdown();
    printf("\n================================================================\n");
    printf(" ALL GPU MULTI-RESOLUTION & BITRATE QUALITY TESTS PASSED!\n");
    printf("================================================================\n");
    return 0;
}
#endif
