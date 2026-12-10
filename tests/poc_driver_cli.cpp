// Phase 0 PoC 1: Virtual Display Driver Dynamic Hotplug & 100ms Watchdog Verification CLI
// Usage:
//   poc-driver-cli.exe --status
//   poc-driver-cli.exe --plug 1800 1200 60
//   (Press Ctrl+C or kill process in Task Manager to verify < 1.0s auto-unplug watchdog)

#include "airscreen_driver.h"
#include "airscreen_utils.h"
#include <stdio.h>
#include <stdlib.h>

#ifdef _WIN32
#include <windows.h>

static std::unique_ptr<airscreen::driver::IVirtualDisplayDriver> g_driver;

BOOL WINAPI ConsoleCtrlHandler(DWORD ctrlType) {
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_CLOSE_EVENT) {
        printf("\n[Signal] Caught exit signal, unplugging virtual display cleanly...\n");
        if (g_driver) g_driver->EmergencyUnplugAll();
        return FALSE;
    }
    return FALSE;
}

int main(int argc, char** argv) {
    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);
    g_driver = airscreen::driver::CreateVirtualDisplayDriver(airscreen::driver::DriverBackendType::AutoSelect);

    airscreen::driver::DriverBackendType backend = airscreen::driver::DriverBackendType::AutoSelect;
    AirScreenError st = g_driver->QueryStatus(&backend);
    printf("[Driver Status] code=%d, active_backend=%d\n", st, static_cast<int>(backend));

    if (argc >= 2 && strcmp(argv[1], "--status") == 0) {
        return (st == AS_OK) ? 0 : 1;
    }

    uint32_t w = (argc >= 3) ? static_cast<uint32_t>(atoi(argv[2])) : 1800;
    uint32_t h = (argc >= 4) ? static_cast<uint32_t>(atoi(argv[3])) : 1200;
    uint32_t hz = (argc >= 5) ? static_cast<uint32_t>(atoi(argv[4])) : 60;

    AirScreenDisplayMode mode = { w, h, hz, 150, AS_POS_RIGHT };
    airscreen::driver::VirtualDisplayHandle handle = {};

    printf("[Action] Plugging virtual display %ux%u@%uHz (80ms watchdog active)...\n", w, h, hz);
    AirScreenError err = g_driver->PlugAndConfigureDisplay(mode, &handle);
    if (err != AS_OK) {
        printf("[Error] PlugAndConfigureDisplay failed with code %d\n", err);
        return 1;
    }

    printf("[Success] Virtual display plugged at slot=%d (%ls).\n", handle.vdd_index, handle.gdi_device_name.c_str());
    printf("Press Enter to unplug cleanly, or kill this process in Task Manager to test the 1-second hardware watchdog...\n");
    getchar();

    g_driver->UnplugDisplay(handle);
    printf("[Done] Virtual display unplugged.\n");
    return 0;
}
#else
int main() { return 0; }
#endif
