#ifndef AIRSCREEN_MEDIA_H
#define AIRSCREEN_MEDIA_H

#include "airscreen_types.h"
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace airscreen::media {

using Microsoft::WRL::ComPtr;

// 桌面帧 GPU 纹理包 (全程驻留 GPU VRAM, 零 CPU 像素拷贝)
struct GpuFramePacket {
    ComPtr<ID3D11Texture2D> nv12_texture;   // 已由 ID3D11VideoProcessor 转换为 NV12 的纹理
    uint32_t                width = 0;
    uint32_t                height = 0;
    uint64_t                capture_qpc_us = 0; // QueryPerformanceCounter 微秒时间戳
    uint64_t                convert_done_qpc_us = 0; // GPU 采集+NV12 转换完成时间戳
    bool                    has_desktop_update = true; // 若为 false 表示仅光标移动
};

// 独立硬件光标状态包
struct CursorPacket {
    bool                    visible = true;
    int32_t                 x = 0;          // 相对于虚拟显示器左上角的 X 坐标
    int32_t                 y = 0;          // 相对于虚拟显示器左上角的 Y 坐标
    uint32_t                shape_hash = 0; // FNV-1a 64->32 哈希值
    bool                    shape_updated = false; // 本帧光标形状是否发生改变
    uint32_t                shape_type = 0; // DXGI_OUTDUPL_POINTER_SHAPE_TYPE
    uint16_t                width = 0;
    uint16_t                height = 0;
    uint16_t                pitch = 0;
    uint16_t                hotspot_x = 0;
    uint16_t                hotspot_y = 0;
    std::vector<uint8_t>    shape_rgba_data;// 统一转换后的 BGRA32 光标位图 (仅 shape_updated 时非空)
    uint64_t                capture_qpc_us = 0;
};

// 编码后输出的 H.264 压缩帧 (Annex-B NALU 字节流)
struct EncodedFramePacket {
    uint32_t                frame_id = 0;
    bool                    is_keyframe = false; // 是否包含 IDR + SPS/PPS
    uint64_t                capture_qpc_us = 0;
    uint64_t                encode_done_qpc_us = 0;
    uint32_t                target_bitrate_kbps = 0;
    std::vector<uint8_t>    nalu_data;      // H.264 字节流
};

// 3.1 主机端桌面采集与 GPU 色彩转换接口
class IDesktopCapturer {
public:
    virtual ~IDesktopCapturer() = default;

    virtual AirScreenError Initialize(
        const std::wstring& target_gdi_device_name,
        uint32_t target_encode_width,
        uint32_t target_encode_height) = 0;

    virtual ID3D11Device* GetD3D11Device() const = 0;

    virtual AirScreenError CaptureNextFrame(
        uint32_t timeout_ms,
        GpuFramePacket* out_gpu_frame,
        CursorPacket* out_cursor,
        bool force_frame = false) = 0;

    virtual void Shutdown() = 0;
};

// 3.2 主机端硬件 H.264 编码器接口 (Media Foundation MFT)
struct VideoEncoderConfig {
    uint32_t width = 1800;
    uint32_t height = 1200;
    uint32_t fps = 60;
    uint32_t target_bitrate_kbps = 15000;
    uint32_t max_bitrate_kbps = 24000;
    uint32_t gop_size_frames = 300;         // 5 秒 GOP, 配合按需 PLI IDR 与 NACK 恢复
};

class IVideoEncoder {
public:
    virtual ~IVideoEncoder() = default;

    virtual AirScreenError Initialize(
        ID3D11Device* shared_d3d_device,
        const VideoEncoderConfig& config,
        std::string* out_encoder_name) = 0;

    virtual AirScreenError EncodeFrame(
        const GpuFramePacket& input_frame,
        bool force_idr_keyframe,
        EncodedFramePacket* out_encoded) = 0;

    virtual AirScreenError DrainPendingFrame(EncodedFramePacket* out_encoded) {
        (void)out_encoded;
        return AS_ERR_CODEC_NEED_MORE_INPUT;
    }

    virtual AirScreenError SetDynamicBitrate(uint32_t new_bitrate_kbps) = 0;

    virtual void Shutdown() = 0;
};

// 3.3 接收端 (Surface Go) 硬件 H.264 解码与低延迟 Flip 渲染一体化接口
class IClientVideoPipeline {
public:
    virtual ~IClientVideoPipeline() = default;

    virtual AirScreenError Initialize(
         void* target_hwnd,
         uint32_t stream_width,
         uint32_t stream_height,
         std::string* out_decoder_name) = 0;

    // Reconfigures the decoder & VideoProcessor cleanly when stream resolution changes mid-session
    // while keeping the existing DXGI SwapChain & cursor thread alive.
    virtual AirScreenError ReconfigureStream(
        uint32_t stream_width,
        uint32_t stream_height) {
        (void)stream_width;
        (void)stream_height;
        return AS_OK;
    }

    // 输入一帧重组完成的 H.264 NALU，立即硬解并通过 Flip SwapChain Present 上屏；
    // 当 skip_present=true 时仅执行硬解更新 H.264 DPB 参考帧 (~0.7ms)，跳过 VideoProcessorBlt/Present，
    // 用于解码队列存在更新帧时极速追帧而不破坏参考帧链。
    virtual AirScreenError DecodeAndPresentFrame(
        const uint8_t* nalu_data,
        size_t nalu_size,
        uint64_t capture_ts_us,
        float* out_decode_ms,
        float* out_render_ms,
        bool skip_present = false) = 0;

    virtual AirScreenError UpdateHardwareCursor(const CursorPacket& cursor) = 0;

    virtual AirScreenError OnWindowResize(uint32_t window_width, uint32_t window_height) = 0;

    virtual void Shutdown() = 0;
};

} // namespace airscreen::media
#endif // AIRSCREEN_MEDIA_H
