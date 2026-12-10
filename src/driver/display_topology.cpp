#include "display_topology.h"
#include "airscreen_utils.h"

#ifdef _WIN32
#include <windows.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <algorithm>
#include <cwctype>
#include <string>
#include <vector>

namespace airscreen::driver {

using Microsoft::WRL::ComPtr;

namespace {

// Virtual display adapters we are willing to drive, matched against the adapter
// DeviceString reported by EnumDisplayDevicesW.
//   2 = a driver family we speak IOCTLs to (Parsec VDD / AirScreen VDD / MuMu VDD)
//   1 = some other vendor's virtual display (usable fallback, but never preferred)
int VirtualDisplayScore(const std::wstring& desc) {
    static const wchar_t* kPrimaryMarkers[] = { L"Parsec", L"PSCCDD", L"AirScreen", L"MttVDD" };
    for (const wchar_t* marker : kPrimaryMarkers) {
        if (desc.find(marker) != std::wstring::npos) return 2;
    }
    if (desc.find(L"Virtual Display") != std::wstring::npos ||
        desc.find(L"虚拟显示") != std::wstring::npos) {
        return 1;
    }
    return 0;
}

bool IsVirtualDisplayAdapterName(const std::wstring& desc) {
    return VirtualDisplayScore(desc) > 0;
}

bool IsVirtualMonitorPath(const std::wstring& path) {
    return path.find(L"PSCCDD") != std::wstring::npos ||
           path.find(L"Parsec") != std::wstring::npos ||
           path.find(L"AirScreen") != std::wstring::npos ||
           path.find(L"MttVDD") != std::wstring::npos;
}

// Numeric suffix of a GDI device name such as L"\\\\.\\DISPLAY75" -> 75.
int TrailingNumber(const std::wstring& name) {
    int value = 0;
    size_t i = name.size();
    while (i > 0 && iswdigit(name[i - 1])) --i;
    if (i == name.size()) return -1;
    value = _wtoi(name.c_str() + i);
    return value;
}

} // namespace

bool DisplayTopologyHelper::FindVirtualDisplayGdiName(
    const wchar_t* target_monitor_prefix,
    int32_t vdd_index,
    std::wstring* out_gdi_name,
    uint32_t* out_luid_low,
    int32_t* out_luid_high)
{
    if (out_gdi_name == nullptr) return false;
    out_gdi_name->clear();
    if (out_luid_low) *out_luid_low = 0;
    if (out_luid_high) *out_luid_high = 0;

    // 1. EnumDisplayDevices: preferred source of truth. A virtual adapter that is already
    //    attached to the desktop is the best candidate; it always wins so we never end up
    //    capturing the physical primary display by mistake.
    std::wstring attachedCandidate;
    std::vector<std::wstring> preferredDetached;   // score 2: driver families we drive ourselves
    std::vector<std::wstring> otherDetached;       // score 1: other vendors' virtual displays
    DISPLAY_DEVICEW dispDev = {};
    dispDev.cb = sizeof(dispDev);
    for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &dispDev, 0); ++i) {
        std::wstring desc(dispDev.DeviceString);
        int score = VirtualDisplayScore(desc);
        if (score == 0 && target_monitor_prefix && desc.find(target_monitor_prefix) != std::wstring::npos) {
            score = 2;
        }
        if (score > 0) {
            const bool attached = (dispDev.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0;
            if (attached && score >= 2) {
                attachedCandidate = dispDev.DeviceName;
                break;
            }
            if (attached && attachedCandidate.empty()) attachedCandidate = dispDev.DeviceName;
            (score >= 2 ? preferredDetached : otherDetached).push_back(dispDev.DeviceName);
        }
        ZeroMemory(&dispDev, sizeof(dispDev));
        dispDev.cb = sizeof(dispDev);
    }

    if (!attachedCandidate.empty()) {
        *out_gdi_name = attachedCandidate;
    } else if (!preferredDetached.empty() || !otherDetached.empty()) {
        // IddCx exposes one GDI device per monitor slot (e.g. Parsec PSCCDD0..15 ->
        // \\.\DISPLAY7x..9x). Windows creates these entries up-front, so the slot index
        // determines which one belongs to the monitor we just added.
        std::vector<std::wstring>& list = preferredDetached.empty() ? otherDetached : preferredDetached;
        std::sort(list.begin(), list.end(), [](const std::wstring& a, const std::wstring& b) {
            return TrailingNumber(a) < TrailingNumber(b);
        });
        const size_t idx = (vdd_index >= 0) ? static_cast<size_t>(vdd_index) : 0;
        *out_gdi_name = list[idx < list.size() ? idx : 0];
    }

    // 2. QueryDisplayConfig provides the adapter LUID (needed by DXGI) and validates the match.
    UINT32 numPaths = 0, numModes = 0;
    if (GetDisplayConfigBufferSizes(QDC_ALL_PATHS, &numPaths, &numModes) == ERROR_SUCCESS &&
        numPaths > 0 && numModes > 0) {
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(numPaths);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(numModes);
        if (QueryDisplayConfig(QDC_ALL_PATHS, &numPaths, paths.data(), &numModes, modes.data(), nullptr) == ERROR_SUCCESS) {
            for (UINT32 i = 0; i < numPaths; ++i) {
                const auto& path = paths[i];
                std::wstring sourceName;
                DISPLAYCONFIG_SOURCE_DEVICE_NAME sourceDevice = {};
                sourceDevice.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
                sourceDevice.header.size = sizeof(sourceDevice);
                sourceDevice.header.adapterId = path.sourceInfo.adapterId;
                sourceDevice.header.id = path.sourceInfo.id;
                if (DisplayConfigGetDeviceInfo(&sourceDevice.header) == ERROR_SUCCESS) {
                    sourceName = sourceDevice.viewGdiDeviceName;
                }

                bool matched = false;
                DISPLAYCONFIG_TARGET_DEVICE_NAME targetName = {};
                targetName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
                targetName.header.size = sizeof(targetName);
                targetName.header.adapterId = path.targetInfo.adapterId;
                targetName.header.id = path.targetInfo.id;
                if (DisplayConfigGetDeviceInfo(&targetName.header) == ERROR_SUCCESS) {
                    std::wstring devPath(targetName.monitorDevicePath);
                    std::wstring friendly(targetName.monitorFriendlyDeviceName);
                    matched = IsVirtualMonitorPath(devPath) ||
                              IsVirtualMonitorPath(friendly) ||
                              (target_monitor_prefix && (devPath.find(target_monitor_prefix) != std::wstring::npos ||
                                                          friendly.find(target_monitor_prefix) != std::wstring::npos));
                }
                if (!matched && !sourceName.empty() && !out_gdi_name->empty() && sourceName == *out_gdi_name) {
                    matched = true;
                }
                if (matched) {
                    if (out_luid_low) *out_luid_low = path.sourceInfo.adapterId.LowPart;
                    if (out_luid_high) *out_luid_high = path.sourceInfo.adapterId.HighPart;
                    if (out_gdi_name->empty() && !sourceName.empty()) *out_gdi_name = sourceName;
                    if (!out_gdi_name->empty()) return true;
                }
            }
        }
    }

    return !out_gdi_name->empty();
}

AirScreenError DisplayTopologyHelper::ConfigureExtendedDisplay(
    const std::wstring& gdi_device_name,
    const AirScreenDisplayMode& mode)
{
    if (gdi_device_name.empty()) return AS_ERR_DRV_TOPOLOGY_FAILED;

    // Placement relative to the primary desktop, in physical pixels.
    const int primaryWidth = GetSystemMetrics(SM_CXSCREEN);
    const int primaryHeight = GetSystemMetrics(SM_CYSCREEN);

    POINTL targetPos = { 0, 0 };
    switch (mode.pos) {
        case AS_POS_RIGHT:  targetPos.x = primaryWidth;  targetPos.y = 0; break;
        case AS_POS_LEFT:   targetPos.x = -static_cast<LONG>(mode.width); targetPos.y = 0; break;
        case AS_POS_TOP:    targetPos.x = 0; targetPos.y = -static_cast<LONG>(mode.height); break;
        case AS_POS_BOTTOM: targetPos.x = 0; targetPos.y = primaryHeight; break;
        default:            targetPos.x = primaryWidth;  targetPos.y = 0; break;
    }

    DEVMODEW devMode = {};
    devMode.dmSize = sizeof(devMode);
    if (!EnumDisplaySettingsExW(gdi_device_name.c_str(), ENUM_CURRENT_SETTINGS, &devMode, 0)) {
        EnumDisplaySettingsExW(gdi_device_name.c_str(), ENUM_REGISTRY_SETTINGS, &devMode, 0);
    }
    devMode.dmPelsWidth = mode.width;
    devMode.dmPelsHeight = mode.height;
    devMode.dmDisplayFrequency = mode.refresh_hz > 0 ? mode.refresh_hz : 60;
    devMode.dmBitsPerPel = 32;
    devMode.dmPosition = targetPos;
    devMode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_BITSPERPEL | DM_POSITION;

    // Step 1: the primary path. Applying a mode directly on a virtual display source is what
    // actually activates an IddCx monitor that arrived in the "inactive" state.
    LONG cdsRes = ChangeDisplaySettingsExW(gdi_device_name.c_str(), &devMode, nullptr,
                                           CDS_UPDATEREGISTRY | CDS_NORESET, nullptr);
    if (cdsRes == DISP_CHANGE_SUCCESSFUL) {
        LONG commit = ChangeDisplaySettingsExW(nullptr, nullptr, nullptr, 0, nullptr);
        if (commit == DISP_CHANGE_SUCCESSFUL) {
            AS_LOG_INFO("Topology", "Configured extended display %ls to %ux%u@%uHz at pos (%ld, %ld)",
                        gdi_device_name.c_str(), mode.width, mode.height, mode.refresh_hz, targetPos.x, targetPos.y);
            return AS_OK;
        }
        AS_LOG_WARN("Topology", "ChangeDisplaySettingsExW commit returned %ld", commit);
        // Fall through: retry through the display-config API below.
    } else {
        AS_LOG_WARN("Topology", "ChangeDisplaySettingsExW(CDS_NORESET) on %ls returned %ld",
                    gdi_device_name.c_str(), cdsRes);
    }

    // If the virtual display is already attached and refused the exact mode (typically a GPU-scaled
    // sub-resolution such as 1440x960 or 80% scale not listed in the virtual EDID), avoid resetting
    // the desktop topology via SetDisplayConfig; HostSession will smoothly scale on the GPU instead.
    if (cdsRes == DISP_CHANGE_BADMODE && IsDisplayAttached(gdi_device_name)) {
        AS_LOG_INFO("Topology", "Virtual display %ls is already attached; mode %ux%u not in EDID (BADMODE), keeping desktop for GPU scaling",
                    gdi_device_name.c_str(), mode.width, mode.height);
        return AS_ERR_DRV_TOPOLOGY_FAILED;
    }

    // Step 2: let Windows grow the desktop to the new monitor (extend topology), then re-apply.
    LONG sdcRes = SetDisplayConfig(0, nullptr, 0, nullptr, SDC_TOPOLOGY_EXTEND | SDC_APPLY);
    if (sdcRes != ERROR_SUCCESS) {
        AS_LOG_WARN("Topology", "SetDisplayConfig(SDC_TOPOLOGY_EXTEND|SDC_APPLY) returned %ld", sdcRes);
    }

    cdsRes = ChangeDisplaySettingsExW(gdi_device_name.c_str(), &devMode, nullptr, 0, nullptr);
    if (cdsRes == DISP_CHANGE_SUCCESSFUL) {
        AS_LOG_INFO("Topology", "Configured extended display %ls to %ux%u@%uHz at pos (%ld, %ld) via direct apply",
                    gdi_device_name.c_str(), mode.width, mode.height, mode.refresh_hz, targetPos.x, targetPos.y);
        return AS_OK;
    }

    AS_LOG_ERROR("Topology", "Failed to apply display mode %ux%u@%uHz on %ls (ChangeDisplaySettingsExW=%ld, SetDisplayConfig=%ld)",
                 mode.width, mode.height, mode.refresh_hz, gdi_device_name.c_str(), cdsRes, sdcRes);
    return AS_ERR_DRV_TOPOLOGY_FAILED;
}

bool DisplayTopologyHelper::IsDisplayAttached(const std::wstring& gdi_device_name) {
    if (gdi_device_name.empty()) return false;

    // EnumDisplayDevices 的 ATTACHED 标志会"抢跑"：设备节点刚建好、桌面还没真正接管时它就已经置位，
    // 此时显示器既不能被光标进入（SetCursorPos 被钳回主屏），改模式也必然失败。
    // 因此以活动拓扑为准：只有 QueryDisplayConfig 把它列进 active path，才算真的扩展到位。
    UINT32 pathCount = 0;
    UINT32 modeCount = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) == ERROR_SUCCESS) {
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
        LONG qdc = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount,
                                      modes.data(), nullptr);
        if (qdc == ERROR_SUCCESS) {
            for (UINT32 i = 0; i < pathCount; ++i) {
                DISPLAYCONFIG_SOURCE_DEVICE_NAME src = {};
                src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
                src.header.size = sizeof(src);
                src.header.adapterId = paths[i].sourceInfo.adapterId;
                src.header.id = paths[i].sourceInfo.id;
                if (DisplayConfigGetDeviceInfo(&src.header) == ERROR_SUCCESS &&
                    gdi_device_name == src.viewGdiDeviceName) {
                    return true;
                }
            }
            return false;   // 拓扑已知且里面没有它
        }
    }

    DISPLAY_DEVICEW dispDev = {};
    dispDev.cb = sizeof(dispDev);
    for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &dispDev, 0); ++i) {
        const bool match = gdi_device_name == dispDev.DeviceName;
        const bool attached = (dispDev.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0;
        ZeroMemory(&dispDev, sizeof(dispDev));
        dispDev.cb = sizeof(dispDev);
        if (match) return attached;
    }
    return false;
}

bool DisplayTopologyHelper::ActivateVirtualDisplay(const std::wstring& gdi_device_name, bool force) {
    if (!force && IsDisplayAttached(gdi_device_name)) return true;

    // ChangeDisplaySettingsExW / SetDisplayConfig answer ERROR_ACCESS_DENIED (5) in sessions where
    // the process cannot own the display configuration - a restricted token, or a session without a
    // live console. The shell's DisplaySwitch utility drives the same topology change through the
    // display-settings broker and does succeed there, so use it as the activation fallback.
    wchar_t windir[MAX_PATH] = {};
    if (GetWindowsDirectoryW(windir, MAX_PATH) == 0) return false;
    const std::wstring exePath = std::wstring(windir) + L"\\System32\\DisplaySwitch.exe";

    wchar_t probePath[MAX_PATH] = {};
    if (GetFileAttributesW(exePath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        AS_LOG_WARN("Topology", "DisplaySwitch.exe not found at %ls", exePath.c_str());
    }
    (void)probePath;

    std::wstring commandLine = L"\"" + exePath + L"\" /extend";
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    if (CreateProcessW(nullptr, commandLine.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        WaitForSingleObject(pi.hProcess, 8000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        AS_LOG_INFO("Topology", "Requested DisplaySwitch /extend to bring %ls into the desktop",
                    gdi_device_name.c_str());
    } else {
        AS_LOG_WARN("Topology", "Failed to launch DisplaySwitch.exe (err=%lu)", GetLastError());
    }

    for (int i = 0; i < 25; ++i) {
        if (!force && IsDisplayAttached(gdi_device_name)) return true;
        Sleep(200);
    }
    (void)probePath;
    return IsDisplayAttached(gdi_device_name);
}

bool DisplayTopologyHelper::QueryDisplayMode(const std::wstring& gdi_device_name, AirScreenDisplayMode* out_mode) {
    if (out_mode == nullptr || gdi_device_name.empty()) return false;
    DEVMODEW devMode = {};
    devMode.dmSize = sizeof(devMode);
    if (!EnumDisplaySettingsExW(gdi_device_name.c_str(), ENUM_CURRENT_SETTINGS, &devMode, 0)) {
        return false;
    }
    if (devMode.dmPelsWidth == 0 || devMode.dmPelsHeight == 0) return false;
    out_mode->width = devMode.dmPelsWidth;
    out_mode->height = devMode.dmPelsHeight;
    out_mode->refresh_hz = devMode.dmDisplayFrequency > 1 ? devMode.dmDisplayFrequency : 60;
    if (out_mode->dpi_scale_percent <= 0) out_mode->dpi_scale_percent = 100;
    if (devMode.dmPosition.x > 0) out_mode->pos = AS_POS_RIGHT;
    else if (devMode.dmPosition.x < 0) out_mode->pos = AS_POS_LEFT;
    else if (devMode.dmPosition.y > 0) out_mode->pos = AS_POS_BOTTOM;
    else if (devMode.dmPosition.y < 0) out_mode->pos = AS_POS_TOP;
    return true;
}

bool DisplayTopologyHelper::QueryDisplayRect(const std::wstring& gdi_device_name, int32_t* out_x,
                                             int32_t* out_y, uint32_t* out_width, uint32_t* out_height) {
    if (gdi_device_name.empty()) return false;
    DEVMODEW devMode = {};
    devMode.dmSize = sizeof(devMode);
    if (!EnumDisplaySettingsExW(gdi_device_name.c_str(), ENUM_CURRENT_SETTINGS, &devMode, 0)) {
        return false;
    }
    if (devMode.dmPelsWidth == 0 || devMode.dmPelsHeight == 0) return false;
    if (out_x) *out_x = devMode.dmPosition.x;
    if (out_y) *out_y = devMode.dmPosition.y;
    if (out_width) *out_width = devMode.dmPelsWidth;
    if (out_height) *out_height = devMode.dmPelsHeight;
    return true;
}

void DisplayTopologyHelper::RefreshDesktopTopology() {
    ChangeDisplaySettingsExW(nullptr, nullptr, nullptr, 0, nullptr);
}

} // namespace airscreen::driver
#endif