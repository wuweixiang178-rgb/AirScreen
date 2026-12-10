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
    AS_ERR_UNSUPPORTED_OS           = -4,   // 低于 Windows 10 (Build 10240)
    AS_ERR_NOT_SUPPORTED            = -5,   // 当前后端不支持该操作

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

// 工作模式枚举 (拓展屏幕 / 复制屏幕 / 鼠标共享)
typedef enum AirScreenWorkMode {
    AS_MODE_EXTEND      = 0, // 拓展屏幕（虚拟显示器独立桌面）
    AS_MODE_MIRROR      = 1, // 复制屏幕（零驱动直采主屏低延迟镜像）
    AS_MODE_MOUSE_SHARE = 2  // 鼠标共享（Mouse without Borders 跨屏键鼠无缝穿梭）
} AirScreenWorkMode;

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
