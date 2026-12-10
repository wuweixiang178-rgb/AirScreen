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
    int32_t     new_state,      // 0=Idle, 1=Connecting, 2=VideoStreaming, 3=Reconnecting, 4=Error, 5=MouseShareLocalReady, 6=MouseShareRemoteActive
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

// 统一三模式启动入口：work_mode 见 AirScreenWorkMode (0=拓展屏幕, 1=复制屏幕, 2=鼠标共享)
AS_API AirScreenError __stdcall AirScreen_HostStartSession(
    const char* target_ip_utf8,
    uint16_t    target_port,
    const AirScreenDisplayMode* desired_mode,
    uint32_t    target_bitrate_kbps,
    int32_t     work_mode);

// 在鼠标共享模式下，立即把远程控制权和光标召回主机屏幕
AS_API AirScreenError __stdcall AirScreen_HostRecallCursorFromRemote(void);

// 动态配置键鼠跨屏灵敏度 (0.3 ~ 3.0) 与边缘阻力阈值 (4 ~ 120 像素)
AS_API AirScreenError __stdcall AirScreen_HostConfigureKmShare(
    float   sensitivity,
    int32_t edge_threshold_px);

AS_API AirScreenError __stdcall AirScreen_HostUpdateDisplayMode(
    const AirScreenDisplayMode* new_mode,
    uint32_t    new_bitrate_kbps);

// 运行时切换桌面拓扑：extend_mode != 0 表示"扩展"，0 表示"复制"。
AS_API AirScreenError __stdcall AirScreen_HostSetTopology(int32_t extend_mode);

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
