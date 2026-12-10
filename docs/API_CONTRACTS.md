# AirScreen 模块接口契约定义 (API_CONTRACTS.md)

本文档定义 AirScreen 各大核心模块之间的**编译期契约（Compile-Time C++ Interfaces & C ABI Header）**。后续多个 AI Agent 在并行开发各自负责的模块时，**必须严格遵循本头文件契约，不得擅自修改函数签名、结构体内存布局或枚举值**。

## 1. 通用错误码与基础类型定义 (`include/airscreen_types.h`)

```cpp
#ifndef AIRSCREEN_TYPES_H
#define AIRSCREEN_TYPES_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// 统一错误码定义 (0 表示成功，负数表示具体模块错误)
typedef enum AirScreenError {
    AS_OK                           = 0,
    AS_ERR_INVALID_ARG              = -1,
    AS_ERR_NOT_INITIALIZED          = -2,
    AS_ERR_OUT_OF_MEMORY            = -3,
    AS_ERR_UNSUPPORTED_OS           = -4,   // 低于 Windows 10 1809 (Build 17763)

    // 虚拟显示驱动错误段 (-100 ~ -199)
    AS_ERR_DRV_NOT_INSTALLED        = -100, // 虚拟驱动未安装
    AS_ERR_DRV_DISABLED             = -101, // 驱动在设备管理器中被禁用
    AS_ERR_DRV_RESTART_REQUIRED     = -102, // 系统要求重启以生效
    AS_ERR_DRV_HANDLE_OPEN_FAILED   = -103, // 打开设备接口句柄失败
    AS_ERR_DRV_IOCTL_TIMEOUT        = -104, // IOCTL 调用超时
    AS_ERR_DRV_TOPOLOGY_FAILED      = -105, // SetDisplayConfig / ChangeDisplaySettingsEx 失败

    // 视频采集与 GPU 管线错误段 (-200 ~ -299)
    AS_ERR_CAP_OUTPUT_NOT_FOUND     = -200, // 未找到目标虚拟显示器的 IDXGIOutput
    AS_ERR_CAP_ACCESS_LOST          = -201, // DXGI_ERROR_ACCESS_LOST (需重建 Duplication)
    AS_ERR_CAP_ACCESS_DENIED        = -202, // 处于 UAC 安全桌面或锁屏界面
    AS_ERR_CAP_WAIT_TIMEOUT         = -203, // 桌面无新帧变化 (DXGI_ERROR_WAIT_TIMEOUT)
    AS_ERR_GPU_DEVICE_REMOVED       = -204, // 显卡驱动重置 (TDR)

    // 硬件编解码与渲染错误段 (-300 ~ -399)
    AS_ERR_CODEC_HW_NOT_AVAILABLE   = -300, // 硬件 MFT 不可用 (已触发软件 MFT 回退)
    AS_ERR_CODEC_INIT_FAILED        = -301, // Media Foundation 初始化或媒体类型协商失败
    AS_ERR_CODEC_NEED_MORE_INPUT    = -302, // MF_E_TRANSFORM_NEED_MORE_INPUT
    AS_ERR_RENDER_SWAPCHAIN_FAILED  = -303, // DXGI Flip SwapChain 创建或 Present 失败

    // 网络与发现错误段 (-400 ~ -499)
    AS_ERR_NET_BIND_FAILED          = -400, // 端口绑定失败
    AS_ERR_NET_CONNECT_TIMEOUT      = -401, // TCP 控制连接超时
    AS_ERR_NET_HANDSHAKE_REJECTED   = -402, // 协议版本不兼容或配对码错误
    AS_ERR_NET_DISCONNECTED         = -403  // 对端断开或心跳超时
} AirScreenError;

// 显示器相对方位枚举
typedef enum AirScreenDisplayPosition {
    AS_POS_RIGHT  = 0, // 扩展副屏位于主屏右侧 (默认)
    AS_POS_LEFT   = 1, // 扩展副屏位于主屏左侧
    AS_POS_TOP    = 2, // 扩展副屏位于主屏上方
    AS_POS_BOTTOM = 3  // 扩展副屏位于主屏下方
} AirScreenDisplayPosition;

// 网络接口介质类型枚举
typedef enum AirScreenNetMedium {
    AS_NET_UNKNOWN      = 0,
    AS_NET_USB4_P2P     = 1, // USB4 / Thunderbolt 点对点虚拟网卡 (最高优先级)
    AS_NET_ETHERNET     = 2, // 千兆/2.5G 有线以太网 或 USB-C 有线网卡 (高优先级)
    AS_NET_WIFI_5G      = 3, // 5GHz / 6GHz 无线局域网
    AS_NET_WIFI_24G     = 4, // 2.4GHz 无线局域网
    AS_NET_LOOPBACK     = 5  // 本机环回测试 (127.0.0.1)
} AirScreenNetMedium;

// 显示模式描述结构体
typedef struct AirScreenDisplayMode {
    uint32_t width;                 // 如 1800 (Surface Go 1) 或 1920 (Surface Go 2/3/4)
    uint32_t height;                // 如 1200 或 1280
    uint32_t refresh_hz;            // 如 60
    uint32_t dpi_scale_percent;     // 如 150 (150% 缩放)
    AirScreenDisplayPosition pos;   // 相对于主屏的位置
} AirScreenDisplayMode;

// 端到端实时性能遥测结构体 (供 UI 每 500ms 刷新展示)
typedef struct AirScreenTelemetry {
    uint32_t active_width;
    uint32_t active_height;
    float    capture_fps;           // 实际采集帧率
    float    encode_fps;            // 实际编码帧率 (静态画面时可低于 capture_fps)
    float    render_fps;            // 接收端实际呈现帧率
    float    capture_time_ms;       // GPU 采集+NV12转换耗时 (ms)
    float    encode_time_ms;        // H.264 硬件编码耗时 (ms)
    float    network_rtt_ms;        // 局域网往返延迟 RTT (ms)
    float    decode_time_ms;        // Surface Go 硬件解码耗时 (ms)
    float    render_time_ms;        // SwapChain Present 耗时 (ms)
    float    estimated_e2e_ms;      // 估算端到端总延迟 (ms)
    uint32_t bitrate_kbps;          // 当前实时视频码率 (Kbps)
    uint32_t nack_sent_count;       // 累计触发的 NACK 分片重传数
    uint32_t pli_idr_count;         // 累计触发的 IDR 关键帧请求数
    AirScreenNetMedium active_medium; // 当前活动传输介质 (有线 / Wi-Fi)
    char     active_peer_ip[64];    // 当前对端活动 IP 地址
    char     gpu_encoder_name[128]; // 当前使用的硬件编码器/解码器名称
} AirScreenTelemetry;

#ifdef __cplusplus
}
#endif

#endif // AIRSCREEN_TYPES_H
```

---

## 2. 虚拟显示驱动控制模块契约 (`include/airscreen_driver.h`)

本接口由 **Agent 1 (驱动与显示拓扑工程师)** 负责实现，并提供两个实现类：`ParsecVddDriverImpl`（复用 [`nomi-san/parsec-vdd` `core/parsec-vdd.h`](https://github.com/HaliComing/parsec-vdd-cli/blob/main/parsec-vdd.h) IOCTL 协议）与 `AirScreenIddDriverImpl`（自研兼容 IddCx 1.3/1.4 驱动后端），以及一个供单元测试使用的 `MockVirtualDisplayDriver`。

```cpp
#ifndef AIRSCREEN_DRIVER_H
#define AIRSCREEN_DRIVER_H

#include "airscreen_types.h"
#include <string>
#include <vector>

namespace airscreen::driver {

enum class DriverBackendType {
    AutoSelect = 0,     // 优先检测已安装的 AirScreenIddCx 或 ParsecVDD
    ParsecVdd  = 1,     // Hardware ID: Root\Parsec\VDA (IOCTL 0x0022e004)
    AirScreenIdd = 2,   // Hardware ID: Root\AirScreen\VDD (IddCx 1.4 with Minimum 1.3)
    MockLoopback = 3    // 无需驱动，直接返回主物理显示器供开发调试
};

struct VirtualDisplayHandle {
    int32_t      vdd_index = -1;            // 驱动返回的显示器槽位索引 (0..15)
    std::wstring gdi_device_name;           // 如 L"\\\\.\\DISPLAY2"
    uint32_t     adapter_luid_low = 0;      // 所属 DXGI Adapter LUID LowPart
    int32_t      adapter_luid_high = 0;     // 所属 DXGI Adapter LUID HighPart
};

class IVirtualDisplayDriver {
public:
    virtual ~IVirtualDisplayDriver() = default;

    // 1. 查询当前驱动安装与运行状态 (非阻塞, 无需管理员权限)
    virtual AirScreenError QueryStatus(DriverBackendType* out_active_backend) = 0;

    // 2. 静默安装或升级虚拟驱动 (内部调用 nefconw.exe, 需管理员权限)
    virtual AirScreenError InstallDriver(const std::wstring& driver_pkg_dir) = 0;

    // 3. 干净卸载虚拟驱动并移除设备节点
    virtual AirScreenError UninstallDriver() = 0;

    // 4. 预设自定义分辨率表至注册表 (包含 1800x1200@60, 1920x1280@60 等最多 5 个自定义模式)
    virtual AirScreenError RegisterCustomModes(const std::vector<AirScreenDisplayMode>& modes) = 0;

    // 5. 动态插入一块虚拟扩展显示器，自动启动 80ms 后台看门狗保活线程，
    //    并调用 SetDisplayConfig + ChangeDisplaySettingsExW 将其配置为指定分辨率和扩展方位
    virtual AirScreenError PlugAndConfigureDisplay(
        const AirScreenDisplayMode& target_mode,
        VirtualDisplayHandle* out_handle) = 0;

    // 6. 动态修改已插入虚拟显示器的分辨率、刷新率或相对主屏位置
    virtual AirScreenError UpdateDisplayMode(
        const VirtualDisplayHandle& handle,
        const AirScreenDisplayMode& new_mode) = 0;

    // 7. 拔出指定虚拟显示器并停止看门狗 (若存在多个虚拟屏，内部严格按 index 逆序拔出)
    virtual AirScreenError UnplugDisplay(const VirtualDisplayHandle& handle) = 0;

    // 8. 紧急拔出所有虚拟显示器 (用于程序退出或崩溃信号处理函数)
    virtual void EmergencyUnplugAll() noexcept = 0;
};

// 工厂函数
std::unique_ptr<IVirtualDisplayDriver> CreateVirtualDisplayDriver(DriverBackendType preferred);

} // namespace airscreen::driver
#endif // AIRSCREEN_DRIVER_H
```

---

## 3. 视频采集、硬件编解码与渲染契约 (`include/airscreen_media.h`)

本接口由 **Agent 2 (图形采集与编解码渲染工程师)** 负责实现。

```cpp
#ifndef AIRSCREEN_MEDIA_H
#define AIRSCREEN_MEDIA_H

#include "airscreen_types.h"
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <functional>
#include <memory>
#include <vector>

namespace airscreen::media {

using Microsoft::WRL::ComPtr;

// 桌面帧 GPU 纹理包 (全程驻留 GPU VRAM, 零 CPU 像素拷贝)
struct GpuFramePacket {
    ComPtr<ID3D11Texture2D> nv12_texture;   // 已由 ID3D11VideoProcessor 转换为 NV12 的纹理
    uint32_t                width = 0;
    uint32_t                height = 0;
    uint64_t                capture_qpc_us = 0; // QueryPerformanceCounter 微秒时间戳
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
    std::vector<uint8_t>    nalu_data;      // H.264 字节流
};

// 3.1 主机端桌面采集与 GPU 色彩转换接口
class IDesktopCapturer {
public:
    virtual ~IDesktopCapturer() = default;

    // 绑定至指定虚拟显示器的 GDI 名称 (如 L"\\\\.\\DISPLAY2")
    // 内部自动创建同一 Adapter 的 ID3D11Device 与 ID3D11VideoProcessor
    virtual AirScreenError Initialize(
        const std::wstring& target_gdi_device_name,
        uint32_t target_encode_width,
        uint32_t target_encode_height) = 0;

    // 获取内部创建的 D3D11Device (供硬件编码器零拷贝共享 IMFDXGIDeviceManager)
    virtual ID3D11Device* GetD3D11Device() const = 0;

    // 采集下一帧 (内部处理脏矩形合并与 VideoProcessorBlt BGRA->NV12)
    virtual AirScreenError CaptureNextFrame(
        uint32_t timeout_ms,
        GpuFramePacket* out_gpu_frame,
        CursorPacket* out_cursor) = 0;

    virtual void Shutdown() = 0;
};

// 3.2 主机端硬件 H.264 编码器接口 (Media Foundation MFT)
struct VideoEncoderConfig {
    uint32_t width = 1800;
    uint32_t height = 1200;
    uint32_t fps = 60;
    uint32_t target_bitrate_kbps = 15000;
    uint32_t max_bitrate_kbps = 25000;
    uint32_t gop_size_frames = 120;         // 2 秒 GOP, 配合按需 PLI IDR
};

class IVideoEncoder {
public:
    virtual ~IVideoEncoder() = default;

    // 传入与采集器相同的 ID3D11Device 实现 VRAM 零拷贝编码
    virtual AirScreenError Initialize(
        ID3D11Device* shared_d3d_device,
        const VideoEncoderConfig& config,
        std::string* out_encoder_name) = 0;

    // 编码一帧 NV12 纹理并同步/异步输出 H.264 字节流
    virtual AirScreenError EncodeFrame(
        const GpuFramePacket& input_frame,
        bool force_idr_keyframe,
        EncodedFramePacket* out_encoded) = 0;

    // 网络拥塞或切换有线/无线时动态调整码率 (无需重建编码器)
    virtual AirScreenError SetDynamicBitrate(uint32_t new_bitrate_kbps) = 0;

    virtual void Shutdown() = 0;
};

// 3.3 接收端 (Surface Go) 硬件 H.264 解码与低延迟 Flip 渲染一体化接口
class IClientVideoPipeline {
public:
    virtual ~IClientVideoPipeline() = default;

    // 绑定到接收端原生 Win32 渲染窗口 HWND
    virtual AirScreenError Initialize(
         void* target_hwnd,
         uint32_t stream_width,
         uint32_t stream_height,
         std::string* out_decoder_name) = 0;

    // 输入一帧重组完成的 H.264 NALU，立即硬解并通过 Flip SwapChain Present 上屏
    virtual AirScreenError DecodeAndPresentFrame(
        const uint8_t* nalu_data,
        size_t nalu_size,
        uint64_t capture_ts_us,
        float* out_decode_ms,
        float* out_render_ms) = 0;

    // 独立更新高频硬件光标位置与形状 (不阻塞视频帧管线)
    virtual AirScreenError UpdateHardwareCursor(const CursorPacket& cursor) = 0;

    // 窗口尺寸变化时调整 SwapChain 视口 (保持 3:2 比例无黑边或等比居中)
    virtual AirScreenError OnWindowResize(uint32_t window_width, uint32_t window_height) = 0;

    virtual void Shutdown() = 0;
};

} // namespace airscreen::media
#endif // AIRSCREEN_MEDIA_H
```

---

## 4. 网络传输与发现模块契约 (`include/airscreen_network.h`)

本接口由 **Agent 3 (网络协议与传输工程师)** 负责实现。

```cpp
#ifndef AIRSCREEN_NETWORK_H
#define AIRSCREEN_NETWORK_H

#include "airscreen_types.h"
#include "airscreen_media.h"
#include <string>
#include <vector>
#include <functional>

namespace airscreen::net {

struct DiscoveredPeer {
    std::string         device_id;
    std::string         device_name;        // 如 "Surface-Go-副屏"
    std::string         device_model;
    uint32_t            native_width = 1800;
    uint32_t            native_height = 1200;
    uint32_t            native_refresh_hz = 60;
    uint32_t            recommended_dpi = 150;
    std::string         best_ip;            // 自动优选出的最佳可达 IP (有线优先)
    uint16_t            control_port = 47890;
    AirScreenNetMedium  best_medium = AS_NET_WIFI_5G;
    uint64_t            last_seen_ms = 0;
};

// 主机端网络回调接口
class IHostNetworkCallbacks {
public:
    virtual ~IHostNetworkCallbacks() = default;
    virtual void OnPeerDiscovered(const DiscoveredPeer& peer) = 0;
    virtual void OnClientHandshakeSuccess(const DiscoveredPeer& client_info) = 0;
    virtual void OnClientRequestKeyFrame() = 0; // 收到 PLI/IDR 请求，通知编码器下一帧强制编 IDR
    virtual void OnNetworkPathChanged(const std::string& new_ip, AirScreenNetMedium new_medium, float rtt_ms) = 0;
    virtual void OnClientDisconnected(AirScreenError reason) = 0;
};

// 接收端网络回调接口
class IClientNetworkCallbacks {
public:
    virtual ~IClientNetworkCallbacks() = default;
    virtual void OnHostConnected(const std::string& host_name, const AirScreenDisplayMode& stream_mode) = 0;
    // 收齐一帧完整 H.264 码流后立即回调交给解码器
    virtual void OnVideoFrameAssembled(uint32_t frame_id, bool is_keyframe, uint64_t capture_ts_us, const uint8_t* data, size_t size) = 0;
    // 收到独立高频光标包后立即回调
    virtual void OnCursorPacketReceived(const media::CursorPacket& cursor) = 0;
    virtual void OnHostDisconnected(AirScreenError reason) = 0;
};

class INetworkEngine {
public:
    virtual ~INetworkEngine() = default;

    // 启动主机端网络服务 (开启设备发现监听 + TCP/UDP 发送栈)
    virtual AirScreenError StartHostEngine(uint16_t base_port, IHostNetworkCallbacks* callbacks) = 0;

    // 主机主动发起连接到指定接收端 (支持从发现列表连接或手动输入 IP 连接)
    virtual AirScreenError ConnectToClient(const std::string& client_ip, uint16_t control_port, const AirScreenDisplayMode& mode) = 0;

    // 主机发送一帧编码后的 H.264 视频 (内部自动切分为 ≤1400B UDP 分片并存入 512 槽位 NACK 环形缓存)
    virtual AirScreenError SendEncodedVideoFrame(const media::EncodedFramePacket& frame) = 0;

    // 主机发送高频硬件光标更新
    virtual AirScreenError SendCursorUpdate(const media::CursorPacket& cursor) = 0;

    // 启动接收端 (Surface Go) 网络服务 (周期性广播本机能力并等待主机连接)
    virtual AirScreenError StartClientEngine(
        const DiscoveredPeer& self_announce_info,
        IClientNetworkCallbacks* callbacks) = 0;

    // 接收端主动请求主机立即发送 IDR 关键帧 (当解码器报错或分片超时丢弃时调用)
    virtual void RequestKeyFrameFromHost() = 0;

    virtual void Stop() = 0;
};

} // namespace airscreen::net
#endif // AIRSCREEN_NETWORK_H
```

---

## 5. 面向 C# WPF UI 的 C ABI 导出契约 (`include/airscreen_core_capi.h`)

为使 **Agent 4 (中文 UI 与系统集成工程师)** 在 C# (.NET 8) 中通过 `P/Invoke` (`[LibraryImport("airscreen-core.dll")]`) 零摩擦调用底层核心引擎，所有导出函数严格采用 `extern "C"` 与 `__stdcall` / `__cdecl` 标准布局：

```c
#ifndef AIRSCREEN_CORE_CAPI_H
#define AIRSCREEN_CORE_CAPI_H

#include "airscreen_types.h"

#ifdef _WIN32
  #ifdef AIRSCREEN_CORE_EXPORTS
    #define AS_API __declspec(dllexport)
  #else
    #define AS_API __declspec(dllimport)
  #endif
#else
  #define AS_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

// 事件回调类型定义 (供 C# Delegate 绑定)
typedef void (__stdcall *AsOnDeviceDiscoveredCallback)(
    const char* device_id,
    const char* device_name,
    const char* best_ip,
    int32_t     medium_type,
    uint32_t    native_width,
    uint32_t    native_height);

typedef void (__stdcall *AsOnSessionStateChangedCallback)(
    int32_t     new_state,      // 0=Idle, 1=Connecting, 2=Streaming, 3=Reconnecting, 4=Error
    int32_t     error_code,
    const char* status_message_utf8);

typedef void (__stdcall *AsOnTelemetryUpdatedCallback)(
    const AirScreenTelemetry* telemetry);

// 1. 全局生命周期与日志初始化
AS_API AirScreenError __stdcall AirScreen_Initialize(const char* log_file_path_utf8);
AS_API void           __stdcall AirScreen_Shutdown(void);

// 2. 驱动管理接口 (Host 端调用)
AS_API AirScreenError __stdcall AirScreen_CheckDriverStatus(int32_t* out_backend_type);
AS_API AirScreenError __stdcall AirScreen_InstallDriver(const char* driver_dir_utf8);
AS_API AirScreenError __stdcall AirScreen_UninstallDriver(void);

// 3. 主机端 (Host Mode) 控制接口
AS_API AirScreenError __stdcall AirScreen_HostStartDiscovery(
    AsOnDeviceDiscoveredCallback on_discovered,
    AsOnSessionStateChangedCallback on_state_changed,
    AsOnTelemetryUpdatedCallback on_telemetry);

AS_API AirScreenError __stdcall AirScreen_HostStartExtendSession(
    const char* target_ip_utf8,
    uint16_t    target_port,
    const AirScreenDisplayMode* desired_mode,
    uint32_t    target_bitrate_kbps);

AS_API AirScreenError __stdcall AirScreen_HostUpdateDisplayMode(
    const AirScreenDisplayMode* new_mode,
    uint32_t    new_bitrate_kbps);

AS_API AirScreenError __stdcall AirScreen_HostStopSession(void);

// 4. 接收端 (Client Mode - Surface Go) 控制接口
AS_API AirScreenError __stdcall AirScreen_ClientStartListening(
    const char* custom_device_name_utf8,
    uint16_t    listen_port,
    void*       render_hwnd,    // 若传 NULL 则由底层自动创建原生全屏 Flip 渲染窗口
    AsOnSessionStateChangedCallback on_state_changed,
    AsOnTelemetryUpdatedCallback on_telemetry);

AS_API AirScreenError __stdcall AirScreen_ClientSetFullscreen(bool fullscreen);
AS_API AirScreenError __stdcall AirScreen_ClientToggleStatsOverlay(bool show_overlay);
AS_API AirScreenError __stdcall AirScreen_ClientStopListening(void);

#ifdef __cplusplus
}
#endif

#endif // AIRSCREEN_CORE_CAPI_H
```
