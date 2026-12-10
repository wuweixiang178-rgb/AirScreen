#ifndef AIRSCREEN_DRIVER_H
#define AIRSCREEN_DRIVER_H

#include "airscreen_types.h"
#include <memory>
#include <string>
#include <vector>

// Export macro for the C++ driver factory consumed by the PoC CLI tools
// (kept out of the C ABI surface declared in airscreen_core_capi.h)
#if defined(_WIN32) && defined(AIRSCREEN_CORE_EXPORTS)
#define AS_DRIVER_API __declspec(dllexport)
#elif defined(_WIN32)
#define AS_DRIVER_API __declspec(dllimport)
#else
#define AS_DRIVER_API
#endif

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
    // The mode Windows actually ended up scanning out on this display. The host captures and
    // encodes at this size, so it can differ from the requested mode when the desktop topology
    // layer refuses an exact mode change (restricted token / remote session).
    AirScreenDisplayMode actual_mode{};
    int32_t desktop_x = 0;
    int32_t desktop_y = 0;     // width == 0 表示未知，沿用请求的模式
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

    // 9. 运行时切换桌面拓扑：extend=true 扩展，false 复制。悬浮工具栏用。
    virtual AirScreenError ApplyDesktopTopology(bool extend) {
        (void)extend;
        return AS_ERR_NOT_SUPPORTED;
    }
};

// 工厂函数
AS_DRIVER_API std::unique_ptr<IVirtualDisplayDriver> CreateVirtualDisplayDriver(DriverBackendType preferred);

} // namespace airscreen::driver
#endif // AIRSCREEN_DRIVER_H
