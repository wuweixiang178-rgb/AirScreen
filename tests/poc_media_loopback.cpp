// Phase 0 PoC 2 & 3: Zero-Copy DXGI Capture -> D3D11 NV12 -> MFT H.264 Encode -> Surface Go D3D11VA Decode Benchmark
#include "airscreen_core_capi.h"
#include "airscreen_utils.h"
#include <stdio.h>

int main() {
    printf("AirScreen Media Pipeline Loopback Benchmark Utility\n");
#ifdef _WIN32
    AirScreen_Initialize("poc_media.log");
    printf("Initialized AirScreen Core Engine on Windows Build %u\n", airscreen::util::GetWindowsBuildNumber());
    AirScreen_Shutdown();
#endif
    return 0;
}
