#include "airscreen_core_capi.h"
#include "airscreen_driver.h"
#include "airscreen_utils.h"

#ifdef _WIN32
#include <windows.h>
#include <objbase.h>

namespace airscreen::core {
class HostSessionController;
class ClientSessionController;
extern HostSessionController& GetHostController();
extern ClientSessionController& GetClientController();
}

namespace {

void SetHighResolutionMultimediaTimer(bool enable) noexcept {
    static HMODULE sWinMm = LoadLibraryW(L"winmm.dll");
    if (!sWinMm) return;
    using TimePeriodFn = UINT(WINAPI*)(UINT);
    auto fn = reinterpret_cast<TimePeriodFn>(
        GetProcAddress(sWinMm, enable ? "timeBeginPeriod" : "timeEndPeriod"));
    if (fn) {
        fn(1);
    }
}

} // namespace

extern "C" {

AS_API AirScreenError __stdcall AirScreen_Initialize(const char* log_file_path_utf8) {
    const uint32_t osBuild = airscreen::util::GetWindowsBuildNumber();
    if (osBuild < 10240) {
        return AS_ERR_UNSUPPORTED_OS;
    }
    if (log_file_path_utf8 && *log_file_path_utf8) {
        airscreen::util::Logger::Instance().SetLogFile(log_file_path_utf8);
    }
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    // Raise Windows system timer resolution to 1ms so Sleep(1), wait_for(8ms), and the 80ms
    // hardware watchdog ping do not suffer from the default 15.625ms scheduler quantum.
    SetHighResolutionMultimediaTimer(true);

    // --- DPI 感知（虚拟副屏光标定位的关键）---
    // 优先尝试 Per-Monitor V2 (Win10 1703+)，若为更早 Win10 (1507-1607) 则自动退回到
    // shcore.dll!SetProcessDpiAwareness(PROCESS_PER_MONITOR_DPI_AWARE) 或 SetProcessDPIAware()，
    // 保证所有 Windows 10/11 版本的光标物理坐标一致性。
    bool dpiApplied = false;
    if (HMODULE user32 = GetModuleHandleW(L"user32.dll")) {
        using SetDpiAwarenessContextFn = BOOL(WINAPI*)(HANDLE);
        auto set_ctx = reinterpret_cast<SetDpiAwarenessContextFn>(
            GetProcAddress(user32, "SetProcessDpiAwarenessContext"));
        const HANDLE k_per_monitor_v2 = reinterpret_cast<HANDLE>(static_cast<INT_PTR>(-4));
        if (set_ctx && set_ctx(k_per_monitor_v2)) {
            dpiApplied = true;
        }
    }
    if (!dpiApplied) {
        if (HMODULE shcore = LoadLibraryW(L"shcore.dll")) {
            using SetProcessDpiAwarenessFn = HRESULT(WINAPI*)(int);
            auto set_pm = reinterpret_cast<SetProcessDpiAwarenessFn>(
                GetProcAddress(shcore, "SetProcessDpiAwareness"));
            if (set_pm && SUCCEEDED(set_pm(2 /* PROCESS_PER_MONITOR_DPI_AWARE */))) {
                dpiApplied = true;
            }
        }
    }
    if (!dpiApplied) {
        if (HMODULE user32 = GetModuleHandleW(L"user32.dll")) {
            using SetDPIAwareFn = BOOL(WINAPI*)(void);
            auto set_legacy = reinterpret_cast<SetDPIAwareFn>(
                GetProcAddress(user32, "SetProcessDPIAware"));
            if (set_legacy) {
                set_legacy();
            }
        }
    }
    if (osBuild < 14393) {
        AS_LOG_WARN("Core", "Windows Build %u detected (< 14393): Mirror & Mouse Share supported; IddCx virtual display requires Win10 1607+", osBuild);
    }
    AS_LOG_INFO("Core", "AirScreen Core Engine initialized (OS Build %u)", osBuild);
    return AS_OK;
}

AS_API void __stdcall AirScreen_Shutdown(void) {
    AirScreen_HostStopSession();
    AirScreen_ClientStopListening();
    SetHighResolutionMultimediaTimer(false);
    CoUninitialize();
}

AS_API AirScreenError __stdcall AirScreen_CheckDriverStatus(int32_t* out_backend_type) {
    auto drv = airscreen::driver::CreateVirtualDisplayDriver(airscreen::driver::DriverBackendType::AutoSelect);
    airscreen::driver::DriverBackendType backend = airscreen::driver::DriverBackendType::AutoSelect;
    AirScreenError err = drv->QueryStatus(&backend);
    if (out_backend_type) *out_backend_type = static_cast<int32_t>(backend);
    return err;
}

AS_API AirScreenError __stdcall AirScreen_InstallDriver(const char* driver_dir_utf8) {
    if (!driver_dir_utf8) return AS_ERR_INVALID_ARG;
    auto drv = airscreen::driver::CreateVirtualDisplayDriver(airscreen::driver::DriverBackendType::AutoSelect);
    return drv->InstallDriver(airscreen::util::Utf8ToWide(driver_dir_utf8));
}

AS_API AirScreenError __stdcall AirScreen_UninstallDriver(void) {
    auto drv = airscreen::driver::CreateVirtualDisplayDriver(airscreen::driver::DriverBackendType::AutoSelect);
    return drv->UninstallDriver();
}

} // extern "C"
#endif
