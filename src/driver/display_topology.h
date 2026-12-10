#ifndef AIRSCREEN_DISPLAY_TOPOLOGY_H
#define AIRSCREEN_DISPLAY_TOPOLOGY_H

#include "airscreen_driver.h"
#include <string>

namespace airscreen::driver {

class DisplayTopologyHelper {
public:
    // Find the GDI device name (e.g., L"\\\\.\\DISPLAY2") and Adapter LUID for a virtual display hardware ID/name
    static bool FindVirtualDisplayGdiName(
        const wchar_t* target_monitor_prefix,
        int32_t vdd_index,
        std::wstring* out_gdi_name,
        uint32_t* out_luid_low,
        int32_t* out_luid_high);

    // Ensure the desktop topology is set to Extend mode and configure target resolution, refresh rate, and position
    static AirScreenError ConfigureExtendedDisplay(
        const std::wstring& gdi_device_name,
        const AirScreenDisplayMode& mode);

    // True when Windows reports the display as part of the desktop (DISPLAY_DEVICE_ATTACHED_TO_DESKTOP)
    static bool IsDisplayAttached(const std::wstring& gdi_device_name);

    // Force a newly created virtual monitor into the desktop. Falls back to the shell's
    // DisplaySwitch utility because ChangeDisplaySettingsExW / SetDisplayConfig are refused
    // (ERROR_ACCESS_DENIED) in restricted-token and remote/console-less sessions.
    static bool ActivateVirtualDisplay(const std::wstring& gdi_device_name, bool force = false);

    // Current desktop mode of the given display (what the compositor is really scanning out)
    static bool QueryDisplayMode(const std::wstring& gdi_device_name, AirScreenDisplayMode* out_mode);

    // Absolute position of the display inside the desktop, in physical pixels.
    static bool QueryDisplayRect(const std::wstring& gdi_device_name, int32_t* out_x, int32_t* out_y,
                                 uint32_t* out_width, uint32_t* out_height);

    // Restore standard single/multi-monitor topology after unplugging virtual monitor
    static void RefreshDesktopTopology();
};

} // namespace airscreen::driver

#endif // AIRSCREEN_DISPLAY_TOPOLOGY_H
