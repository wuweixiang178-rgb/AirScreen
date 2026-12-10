#include "airscreen_driver.h"
#include "airscreen_utils.h"
#include "display_topology.h"

#ifdef _WIN32
#include <windows.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <thread>
#include <atomic>
#include <mutex>
#include <algorithm>

namespace airscreen::driver {

namespace {

// Constants from MIT-licensed nomi-san/parsec-vdd (core/parsec-vdd.h)
const GUID kParsecVddAdapterGuid = { 0x00b41627, 0x04c4, 0x429e, { 0xa2, 0x6e, 0x02, 0x65, 0xcf, 0x50, 0xc8, 0xfa } };
const GUID kDisplayClassGuid     = { 0x4d36e968, 0xe325, 0x11ce, { 0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18 } };
constexpr const char* kParsecHardwareId = "Root\\Parsec\\VDA";

// AirScreen IddCx custom driver constants (compatible IOCTL interface)
const GUID kAirScreenAdapterGuid = { 0x89c45210, 0x71a2, 0x4b99, { 0x9c, 0x31, 0x55, 0x12, 0xa8, 0xb0, 0x18, 0x09 } };
constexpr const char* kAirScreenHardwareId = "Root\\AirScreen\\VDD";

enum VddIoCtlCode : DWORD {
    VDD_IOCTL_ADD     = 0x0022e004,
    VDD_IOCTL_REMOVE  = 0x0022a008,
    VDD_IOCTL_UPDATE  = 0x0022a00c,
    VDD_IOCTL_VERSION = 0x0022e010
};

AirScreenError QueryDevNodeStatusByHwId(const GUID* classGuid, const char* hardwareId) {
    HDEVINFO devInfo = SetupDiGetClassDevsA(classGuid, nullptr, nullptr, DIGCF_PRESENT);
    if (devInfo == INVALID_HANDLE_VALUE) {
        return AS_ERR_DRV_NOT_INSTALLED;
    }

    SP_DEVINFO_DATA devInfoData = {};
    devInfoData.cbSize = sizeof(SP_DEVINFO_DATA);
    AirScreenError result = AS_ERR_DRV_NOT_INSTALLED;

    for (DWORD idx = 0; SetupDiEnumDeviceInfo(devInfo, idx, &devInfoData); ++idx) {
        DWORD reqSize = 0;
        SetupDiGetDeviceRegistryPropertyA(devInfo, &devInfoData, SPDRP_HARDWAREID, nullptr, nullptr, 0, &reqSize);
        if (reqSize == 0) continue;

        std::vector<BYTE> propBuf(reqSize + 2, 0);
        DWORD regType = 0;
        if (SetupDiGetDeviceRegistryPropertyA(devInfo, &devInfoData, SPDRP_HARDWAREID, &regType, propBuf.data(), reqSize, &reqSize)) {
            bool matched = false;
            for (LPCSTR cp = reinterpret_cast<LPCSTR>(propBuf.data()); *cp != 0; cp += lstrlenA(cp) + 1) {
                if (_stricmp(cp, hardwareId) == 0) {
                    matched = true;
                    break;
                }
            }
            if (matched) {
                ULONG devStatus = 0, devProblem = 0;
                if (CM_Get_DevNode_Status(&devStatus, &devProblem, devInfoData.DevInst, 0) == CR_SUCCESS) {
                    if ((devStatus & (DN_DRIVER_LOADED | DN_STARTED)) != 0) {
                        result = AS_OK;
                    } else if ((devStatus & DN_HAS_PROBLEM) != 0) {
                        if (devProblem == CM_PROB_NEED_RESTART) result = AS_ERR_DRV_RESTART_REQUIRED;
                        else if (devProblem == CM_PROB_DISABLED || devProblem == CM_PROB_HARDWARE_DISABLED) result = AS_ERR_DRV_DISABLED;
                        else result = AS_ERR_DRV_NOT_INSTALLED;
                    }
                }
                break;
            }
        }
    }

    SetupDiDestroyDeviceInfoList(devInfo);
    return result;
}

HANDLE OpenAdapterInterfaceHandle(const GUID* interfaceGuid) {
    HDEVINFO devInfo = SetupDiGetClassDevsA(interfaceGuid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (devInfo == INVALID_HANDLE_VALUE) {
        return INVALID_HANDLE_VALUE;
    }

    HANDLE hDev = INVALID_HANDLE_VALUE;
    SP_DEVICE_INTERFACE_DATA ifData = {};
    ifData.cbSize = sizeof(SP_DEVICE_INTERFACE_DATA);

    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(devInfo, nullptr, interfaceGuid, i, &ifData); ++i) {
        DWORD detailSize = 0;
        SetupDiGetDeviceInterfaceDetailA(devInfo, &ifData, nullptr, 0, &detailSize, nullptr);
        if (detailSize == 0) continue;

        std::vector<BYTE> detailBuf(detailSize, 0);
        auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_A*>(detailBuf.data());
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_A);

        if (SetupDiGetDeviceInterfaceDetailA(devInfo, &ifData, detail, detailSize, &detailSize, nullptr)) {
            hDev = CreateFileA(
                detail->DevicePath,
                GENERIC_READ | GENERIC_WRITE,
                FILE_SHARE_READ | FILE_SHARE_WRITE,
                nullptr,
                OPEN_EXISTING,
                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_NO_BUFFERING | FILE_FLAG_OVERLAPPED | FILE_FLAG_WRITE_THROUGH,
                nullptr);
            if (hDev != INVALID_HANDLE_VALUE && hDev != nullptr) {
                break;
            }
        }
    }

    SetupDiDestroyDeviceInfoList(devInfo);
    return hDev;
}

// VDD_IOCTL_REMOVE takes the monitor index as a 32-bit value at byte offset 1 of the input
// buffer (the documentation also describes a 16-bit big-endian index at offset 0, which is
// byte-compatible for indexes < 256 as long as byte 0 stays zero).
uint32_t RemovePayload(int32_t index) {
    return static_cast<uint32_t>(index & 0xFFFF) << 8;
}

bool ExecuteVddIoControl(HANDLE hVdd, VddIoCtlCode code, const void* inData, size_t inSize, DWORD* outResult, DWORD timeoutMs = 500) {
    if (hVdd == nullptr || hVdd == INVALID_HANDLE_VALUE) return false;

    BYTE inBuffer[32] = {};
    if (inData && inSize > 0) {
        memcpy(inBuffer, inData, (std::min)(inSize, sizeof(inBuffer)));
    }

    OVERLAPPED ov = {};
    ov.hEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!ov.hEvent) return false;

    DWORD outBuf = 0;
    DWORD bytesTransferred = 0;
    BOOL ok = DeviceIoControl(hVdd, static_cast<DWORD>(code), inBuffer, sizeof(inBuffer), &outBuf, sizeof(DWORD), nullptr, &ov);
    if (!ok && GetLastError() == ERROR_IO_PENDING) {
        if (WaitForSingleObject(ov.hEvent, timeoutMs) == WAIT_OBJECT_0) {
            ok = GetOverlappedResult(hVdd, &ov, &bytesTransferred, FALSE);
        } else {
            CancelIoEx(hVdd, &ov);
        }
    }

    CloseHandle(ov.hEvent);
    if (outResult) *outResult = outBuf;
    if (!ok) {
        AS_LOG_WARN("Driver", "DeviceIoControl(0x%08lX) failed, err=%lu", static_cast<DWORD>(code), GetLastError());
    }
    return ok != FALSE;
}

} // namespace

// Shared implementation for both ParsecVDD and AirScreenIddCx IOCTL-compatible drivers
class IoCtlVirtualDisplayDriver : public IVirtualDisplayDriver {
public:
    explicit IoCtlVirtualDisplayDriver(DriverBackendType mode)
        : m_preferredMode(mode) {}

    ~IoCtlVirtualDisplayDriver() override {
        EmergencyUnplugAll();
    }

    AirScreenError QueryStatus(DriverBackendType* out_active_backend) override {
        if (m_preferredMode == DriverBackendType::AutoSelect || m_preferredMode == DriverBackendType::AirScreenIdd) {
            if (QueryDevNodeStatusByHwId(&kDisplayClassGuid, kAirScreenHardwareId) == AS_OK) {
                m_activeBackend = DriverBackendType::AirScreenIdd;
                if (out_active_backend) *out_active_backend = m_activeBackend;
                return AS_OK;
            }
        }
        if (m_preferredMode == DriverBackendType::AutoSelect || m_preferredMode == DriverBackendType::ParsecVdd) {
            AirScreenError st = QueryDevNodeStatusByHwId(&kDisplayClassGuid, kParsecHardwareId);
            if (st == AS_OK) {
                m_activeBackend = DriverBackendType::ParsecVdd;
                if (out_active_backend) *out_active_backend = m_activeBackend;
                return AS_OK;
            }
            return st;
        }
        return AS_ERR_DRV_NOT_INSTALLED;
    }

    AirScreenError InstallDriver(const std::wstring& driver_pkg_dir) override {
        // Uses MIT-licensed nefconw.exe to create device node and install INF silently
        std::wstring nefconPath = driver_pkg_dir + L"\\nefconw.exe";
        std::wstring infPath = driver_pkg_dir + L"\\driver\\AirScreenVDD.inf";
        std::wstring hwId = L"Root\\AirScreen\\VDD";

        if (GetFileAttributesW(infPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
            // Check Parsec VDD fallback directory layout
            infPath = driver_pkg_dir + L"\\driver\\mm.inf";
            hwId = L"Root\\Parsec\\VDA";
        }

        auto runCmd = [](const std::wstring& cmdLine) -> DWORD {
            STARTUPINFOW si = {};
            si.cb = sizeof(si);
            si.dwFlags = STARTF_USESHOWWINDOW;
            si.wShowWindow = SW_HIDE;
            PROCESS_INFORMATION pi = {};
            std::wstring mutableCmd = cmdLine;
            if (!CreateProcessW(nullptr, mutableCmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
                return GetLastError();
            }
            WaitForSingleObject(pi.hProcess, 30000);
            DWORD exitCode = 0;
            GetExitCodeProcess(pi.hProcess, &exitCode);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            return exitCode;
        };

        std::wstring cmdRemove = L"\"" + nefconPath + L"\" --remove-device-node --hardware-id " + hwId + L" --class-guid \"4D36E968-E325-11CE-BFC1-08002BE10318\"";
        std::wstring cmdCreate = L"\"" + nefconPath + L"\" --create-device-node --class-name Display --class-guid \"4D36E968-E325-11CE-BFC1-08002BE10318\" --hardware-id " + hwId;
        std::wstring cmdInstall = L"\"" + nefconPath + L"\" --install-driver --inf-path \"" + infPath + L"\"";

        runCmd(cmdRemove);
        DWORD rc1 = runCmd(cmdCreate);
        DWORD rc2 = runCmd(cmdInstall);
        if (rc1 != 0 || rc2 != 0) {
            AS_LOG_ERROR("Driver", "nefconw driver install failed (create=%lu, install=%lu)", rc1, rc2);
            return AS_ERR_DRV_NOT_INSTALLED;
        }

        // Pre-populate universal Windows custom display resolutions (16:9 / 16:10 / 3:2)
        std::vector<AirScreenDisplayMode> defaultModes = {
            { 1920, 1080, 60, 100, AS_POS_RIGHT }, // Universal 1080p 16:9
            { 2560, 1440, 60, 125, AS_POS_RIGHT }, // Universal 2K 16:9
            { 2560, 1600, 60, 150, AS_POS_RIGHT }, // Universal 2.5K 16:10
            { 1920, 1200, 60, 125, AS_POS_RIGHT }, // Universal WUXGA 16:10
            { 1800, 1200, 60, 150, AS_POS_RIGHT }  // 3:2 Tablet (Surface Go)
        };
        RegisterCustomModes(defaultModes);
        return AS_OK;
    }

    AirScreenError UninstallDriver() override {
        EmergencyUnplugAll();
        return AS_OK;
    }

    AirScreenError RegisterCustomModes(const std::vector<AirScreenDisplayMode>& modes) override {
        // Write up to 5 custom preset modes to both Parsec\vdd and AirScreen\vdd registry keys
        const wchar_t* regPaths[] = {
            L"SOFTWARE\\Parsec\\vdd",
            L"SOFTWARE\\AirScreen\\vdd"
        };

        for (const wchar_t* baseKey : regPaths) {
            for (size_t i = 0; i < modes.size() && i < 5; ++i) {
                wchar_t subKey[128];
                swprintf_s(subKey, L"%ls\\%zu", baseKey, i);
                HKEY hKey = nullptr;
                if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, subKey, 0, nullptr, REG_OPTION_NON_VOLATILE, KEY_WRITE, nullptr, &hKey, nullptr) == ERROR_SUCCESS) {
                    DWORD w = modes[i].width;
                    DWORD h = modes[i].height;
                    DWORD hz = modes[i].refresh_hz > 0 ? modes[i].refresh_hz : 60;
                    RegSetValueExW(hKey, L"width", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&w), sizeof(DWORD));
                    RegSetValueExW(hKey, L"height", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&h), sizeof(DWORD));
                    RegSetValueExW(hKey, L"hz", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&hz), sizeof(DWORD));
                    RegCloseKey(hKey);
                }
            }
        }
        return AS_OK;
    }

    AirScreenError PlugAndConfigureDisplay(
        const AirScreenDisplayMode& target_mode,
        VirtualDisplayHandle* out_handle) override
    {
        std::lock_guard<std::mutex> lock(m_mutex);

        // Ensure custom resolution is in registry before plugging (deduplicated up to 5 slots)
        std::vector<AirScreenDisplayMode> customModes = { target_mode };
        const AirScreenDisplayMode builtins[] = {
            { 1920, 1080, 60, 100, AS_POS_RIGHT },
            { 2560, 1440, 60, 125, AS_POS_RIGHT },
            { 2560, 1600, 60, 150, AS_POS_RIGHT },
            { 1920, 1200, 60, 125, AS_POS_RIGHT },
            { 1800, 1200, 60, 150, AS_POS_RIGHT }
        };
        for (const auto& bm : builtins) {
            if (customModes.size() >= 5) break;
            bool dup = false;
            for (const auto& ex : customModes) {
                if (ex.width == bm.width && ex.height == bm.height) {
                    dup = true;
                    break;
                }
            }
            if (!dup) customModes.push_back(bm);
        }
        RegisterCustomModes(customModes);

        if (m_hDevice == INVALID_HANDLE_VALUE) {
            DriverBackendType detected = DriverBackendType::AutoSelect;
            AirScreenError st = QueryStatus(&detected);
            if (st != AS_OK) return st;

            const GUID* ifaceGuid = (detected == DriverBackendType::AirScreenIdd)
                ? &kAirScreenAdapterGuid
                : &kParsecVddAdapterGuid;

            m_hDevice = OpenAdapterInterfaceHandle(ifaceGuid);
            if (m_hDevice == INVALID_HANDLE_VALUE) {
                return AS_ERR_DRV_HANDLE_OPEN_FAILED;
            }
        }

        DWORD addedIdx = 0;
        bool added = false;
        // The driver rejects ADD for a short window right after a previous monitor was removed
        // (ERROR_GEN_FAILURE) and can also report "no free slot". Clear stale slots and retry
        // before surfacing the failure.
        for (int attempt = 0; attempt < 10; ++attempt) {
            addedIdx = 0;
            added = ExecuteVddIoControl(m_hDevice, VDD_IOCTL_ADD, nullptr, 0, &addedIdx) && addedIdx < 16;
            if (added) break;
            for (int32_t slot = 0; slot < 16; ++slot) {
                uint32_t removePayload = RemovePayload(slot);
                ExecuteVddIoControl(m_hDevice, VDD_IOCTL_REMOVE, &removePayload, sizeof(removePayload), nullptr);
            }
            ExecuteVddIoControl(m_hDevice, VDD_IOCTL_UPDATE, nullptr, 0, nullptr);
            Sleep(500);
        }
        if (!added) {
            AS_LOG_ERROR("Driver", "VDD_IOCTL_ADD failed after %d attempts", 10);
            return AS_ERR_DRV_IOCTL_TIMEOUT;
        }
        ExecuteVddIoControl(m_hDevice, VDD_IOCTL_UPDATE, nullptr, 0, nullptr);

        int32_t vddIdx = static_cast<int32_t>(addedIdx);
        m_pluggedIndices.push_back(vddIdx);

        // Start 80ms watchdog keep-alive thread if not running
        StartWatchdogThreadLocked();

        // Wait for Windows PnP / DWM to enumerate the newly arrived monitor. Monitor arrival
        // through IddCx is asynchronous and can take well over a second on a loaded system.
        std::wstring gdiName;
        uint32_t luidLow = 0;
        int32_t luidHigh = 0;

        // 1. Wait for the freshly added monitor to appear as a GDI device. Windows enumerates the
        //    source immediately but only attaches the monitor after PnP/DWM have processed it.
        for (int attempt = 0; attempt < 15; ++attempt) {
            std::wstring candidate;
            if (DisplayTopologyHelper::FindVirtualDisplayGdiName(nullptr, vddIdx, &candidate, &luidLow, &luidHigh) &&
                !candidate.empty()) {
                gdiName = candidate;
                if (DisplayTopologyHelper::IsDisplayAttached(gdiName)) break;
            }
            Sleep(200);
        }

        // 2. A GDI device alone is not enough: an IddCx monitor that arrived inactive rejects
        //    ChangeDisplaySettingsExW until it owns a desktop path. Activate it first (this is also
        //    where the DisplaySwitch fallback kicks in for sessions that refuse display settings).
        bool attached = !gdiName.empty() && DisplayTopologyHelper::IsDisplayAttached(gdiName);
        if (!attached && !gdiName.empty()) {
            attached = DisplayTopologyHelper::ActivateVirtualDisplay(gdiName);
        }

        AirScreenError topoErr = AS_ERR_DRV_TOPOLOGY_FAILED;
        if (attached) {
            topoErr = DisplayTopologyHelper::ConfigureExtendedDisplay(gdiName, target_mode);
            if (topoErr != AS_OK && DisplayTopologyHelper::IsDisplayAttached(gdiName)) {
                // The desktop did grow onto the new monitor but refused the exact mode. This is
                // still a real extension, so stream at whatever resolution Windows settled on
                // instead of degrading to a mirrored primary display.
                AS_LOG_WARN("Driver",
                            "Virtual display %d (%ls) is attached but the exact mode was refused (err=%d); streaming at the desktop mode",
                            vddIdx, gdiName.c_str(), static_cast<int>(topoErr));
                topoErr = AS_OK;
            }
        }

        if (topoErr != AS_OK && !gdiName.empty()) {
            // 热插瞬间 DISPLAY_DEVICE_ATTACHED_TO_DESKTOP / 活动拓扑会"抢跑"，于是上面的
            // ConfigureExtendedDisplay 其实打在一个还没真正进桌面的显示器上（必然 -1 / 5）。
            // 这里强制走一次 DisplaySwitch /extend：它经显示设置代理改拓扑，在受限会话里也能成功。
            if (DisplayTopologyHelper::ActivateVirtualDisplay(gdiName, /*force=*/true)) {
                AS_LOG_WARN("Driver",
                            "Virtual display %d (%ls) was brought into the desktop by DisplaySwitch; streaming at the desktop mode (configure err=%d)",
                            vddIdx, gdiName.c_str(), static_cast<int>(topoErr));
                topoErr = AS_OK;
            }
        }

        if (gdiName.empty() || topoErr != AS_OK) {
            // Never silently capture the physical primary display: report the failure so the
            // host session can fall back to its explicit loopback mirror path.
            AS_LOG_ERROR("Driver", "Virtual display %d (%ls) could not be extended (err=%d, attached=%d)",
                         vddIdx, gdiName.empty() ? L"<no gdi device>" : gdiName.c_str(),
                         static_cast<int>(topoErr), DisplayTopologyHelper::IsDisplayAttached(gdiName) ? 1 : 0);
            uint32_t removePayload = RemovePayload(vddIdx);
            ExecuteVddIoControl(m_hDevice, VDD_IOCTL_REMOVE, &removePayload, sizeof(removePayload), nullptr);
            ExecuteVddIoControl(m_hDevice, VDD_IOCTL_UPDATE, nullptr, 0, nullptr);
            m_pluggedIndices.erase(
                std::remove(m_pluggedIndices.begin(), m_pluggedIndices.end(), vddIdx),
                m_pluggedIndices.end());
            if (m_pluggedIndices.empty()) StopWatchdogThreadLocked();
            return (topoErr != AS_OK) ? topoErr : AS_ERR_DRV_TOPOLOGY_FAILED;
        }

        // Report the mode Windows actually scans out. When the exact mode was refused the desktop
        // keeps its own resolution, and the capture/encode pipeline must follow that size.
        AirScreenDisplayMode actualMode = target_mode;
        if (!DisplayTopologyHelper::QueryDisplayMode(gdiName, &actualMode)) {
            actualMode = target_mode;
        }

        if (out_handle) {
            out_handle->vdd_index = vddIdx;
            out_handle->gdi_device_name = gdiName;
            out_handle->adapter_luid_low = luidLow;
            out_handle->adapter_luid_high = luidHigh;
            out_handle->actual_mode = actualMode;
        DisplayTopologyHelper::QueryDisplayRect(gdiName, &out_handle->desktop_x, &out_handle->desktop_y,
                                                nullptr, nullptr);
        }

        AS_LOG_INFO("Driver", "Plugged virtual display index=%d (%ls) at %ux%u@%uHz (requested %ux%u@%uHz)",
                    vddIdx, gdiName.c_str(), actualMode.width, actualMode.height, actualMode.refresh_hz,
                    target_mode.width, target_mode.height, target_mode.refresh_hz);
        return AS_OK;
    }

    AirScreenError UpdateDisplayMode(
        const VirtualDisplayHandle& handle,
        const AirScreenDisplayMode& new_mode) override
    {
        return DisplayTopologyHelper::ConfigureExtendedDisplay(handle.gdi_device_name, new_mode);
    }

    AirScreenError UnplugDisplay(const VirtualDisplayHandle& handle) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_hDevice == INVALID_HANDLE_VALUE || handle.vdd_index < 0) {
            return AS_OK;
        }

        // 16-bit Big-Endian index payload as required by VDD_IOCTL_REMOVE
        uint32_t removePayload = RemovePayload(handle.vdd_index);
        ExecuteVddIoControl(m_hDevice, VDD_IOCTL_REMOVE, &removePayload, sizeof(removePayload), nullptr);
        ExecuteVddIoControl(m_hDevice, VDD_IOCTL_UPDATE, nullptr, 0, nullptr);

        m_pluggedIndices.erase(
            std::remove(m_pluggedIndices.begin(), m_pluggedIndices.end(), handle.vdd_index),
            m_pluggedIndices.end());

        if (m_pluggedIndices.empty()) {
            StopWatchdogThreadLocked();
        }
        DisplayTopologyHelper::RefreshDesktopTopology();
        AS_LOG_INFO("Driver", "Unplugged virtual display index=%d", handle.vdd_index);
        return AS_OK;
    }

    void EmergencyUnplugAll() noexcept override {
        std::lock_guard<std::mutex> lock(m_mutex);
        StopWatchdogThreadLocked();

        if (m_hDevice != INVALID_HANDLE_VALUE) {
            // Unplug in reverse order (Right-to-Left) to prevent Windows 10 Connectivity registry bug
            std::sort(m_pluggedIndices.rbegin(), m_pluggedIndices.rend());
            for (int32_t idx : m_pluggedIndices) {
                uint32_t removePayload = RemovePayload(idx);
                ExecuteVddIoControl(m_hDevice, VDD_IOCTL_REMOVE, &removePayload, sizeof(removePayload), nullptr, 200);
                ExecuteVddIoControl(m_hDevice, VDD_IOCTL_UPDATE, nullptr, 0, nullptr, 200);
            }
            m_pluggedIndices.clear();
            CloseHandle(m_hDevice);
            m_hDevice = INVALID_HANDLE_VALUE;
        }
    }

    // Extend / duplicate switch for the floating toolbar. SetDisplayConfig is frequently refused
    // on remote or restricted sessions, but the shell's own DisplaySwitch.exe works there, so we
    // drive that and then read back the resulting topology.
    AirScreenError ApplyDesktopTopology(bool extend) override {
        wchar_t winDir[MAX_PATH] = {};
        if (GetWindowsDirectoryW(winDir, MAX_PATH) == 0) return AS_ERR_DRV_TOPOLOGY_FAILED;
        std::wstring exe = std::wstring(winDir) + L"\\System32\\DisplaySwitch.exe";

        std::wstring cmdLine = L"\"" + exe + L"\" " + (extend ? L"/extend" : L"/clone");
        STARTUPINFOW si = {};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi = {};
        std::vector<wchar_t> mutableCmd(cmdLine.begin(), cmdLine.end());
        mutableCmd.push_back(L'\0');

        if (!CreateProcessW(exe.c_str(), mutableCmd.data(), nullptr, nullptr, FALSE,
                            CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
            const DWORD err = GetLastError();
            AS_LOG_ERROR("Topology", "Failed to launch DisplaySwitch.exe (err=%lu)", err);
            return AS_ERR_DRV_TOPOLOGY_FAILED;
        }
        WaitForSingleObject(pi.hProcess, 8000);
        DWORD exitCode = 0;
        GetExitCodeProcess(pi.hProcess, &exitCode);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);

        // Let the shell apply the topology, then count attached displays as verification.
        AirScreenError result = AS_ERR_DRV_TOPOLOGY_FAILED;
        for (int attempt = 0; attempt < 30; ++attempt) {
            Sleep(150);
            DISPLAY_DEVICEW dev = {};
            dev.cb = sizeof(dev);
            int attachedCount = 0;
            for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &dev, 0); ++i) {
                if (dev.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) ++attachedCount;
                dev = {};
                dev.cb = sizeof(dev);
            }
            const bool satisfied = extend ? (attachedCount >= 2) : (attachedCount >= 1);
            if (satisfied) {
                result = AS_OK;
                break;
            }
        }

        AS_LOG_INFO("Topology", "Requested %s via DisplaySwitch.exe (exit=%lu) -> %s",
                    extend ? "EXTEND" : "CLONE", exitCode,
                    result == AS_OK ? "applied" : "not observed");
        return result;
    }

private:
    void StartWatchdogThreadLocked() {
        if (m_watchdogRunning.load()) return;
        m_watchdogRunning.store(true);
        m_watchdogThread = std::thread([this]() {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
            while (m_watchdogRunning.load()) {
                if (m_hDevice != INVALID_HANDLE_VALUE) {
                    ExecuteVddIoControl(m_hDevice, VDD_IOCTL_UPDATE, nullptr, 0, nullptr, 150);
                }
                Sleep(80); // Ping every 80ms (< 100ms requirement; driver auto-unplugs at 1000ms timeout)
            }
        });
    }

    void StopWatchdogThreadLocked() {
        m_watchdogRunning.store(false);
        if (m_watchdogThread.joinable()) {
            m_watchdogThread.join();
        }
    }

    DriverBackendType m_preferredMode = DriverBackendType::AutoSelect;
    DriverBackendType m_activeBackend = DriverBackendType::ParsecVdd;
    std::mutex m_mutex;
    HANDLE m_hDevice = INVALID_HANDLE_VALUE;
    std::vector<int32_t> m_pluggedIndices;
    std::atomic<bool> m_watchdogRunning{false};
    std::thread m_watchdogThread;
};

// Mock Loopback driver backend for single-machine development without installing kernel/UMDF driver
class MockLoopbackDisplayDriver : public IVirtualDisplayDriver {
public:
    AirScreenError QueryStatus(DriverBackendType* out_active_backend) override {
        if (out_active_backend) *out_active_backend = DriverBackendType::MockLoopback;
        return AS_OK;
    }
    AirScreenError InstallDriver(const std::wstring&) override { return AS_OK; }
    AirScreenError UninstallDriver() override { return AS_OK; }
    AirScreenError RegisterCustomModes(const std::vector<AirScreenDisplayMode>&) override { return AS_OK; }
    AirScreenError PlugAndConfigureDisplay(const AirScreenDisplayMode&, VirtualDisplayHandle* out_handle) override {
        if (out_handle) {
            out_handle->vdd_index = 0;
            out_handle->gdi_device_name = L"\\\\.\\DISPLAY1"; // Capture primary monitor in mock mode
            out_handle->adapter_luid_low = 0;
            out_handle->adapter_luid_high = 0;
        }
        return AS_OK;
    }
    AirScreenError UpdateDisplayMode(const VirtualDisplayHandle&, const AirScreenDisplayMode&) override { return AS_OK; }
    AirScreenError UnplugDisplay(const VirtualDisplayHandle&) override { return AS_OK; }
    void EmergencyUnplugAll() noexcept override {}
};

std::unique_ptr<IVirtualDisplayDriver> CreateVirtualDisplayDriver(DriverBackendType preferred) {
    if (preferred == DriverBackendType::MockLoopback) {
        return std::make_unique<MockLoopbackDisplayDriver>();
    }
    return std::make_unique<IoCtlVirtualDisplayDriver>(preferred);
}

} // namespace airscreen::driver
#endif
