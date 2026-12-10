#pragma once

#define NOMINMAX
#include <windows.h>
#include <bugcodes.h>
#include <wudfwdm.h>
#include <wdf.h>

// Crucial for Windows 10 1809 (Build 17763) Compatibility:
// Build against IddCx 1.4+ headers while declaring minimum required IddCx 1.3 (RS5 / 1809)
#ifndef IDDCX_MINIMUM_VERSION_REQUIRED
#define IDDCX_MINIMUM_VERSION_REQUIRED 3
#endif
#include <iddcx.h>

#include <dxgi1_5.h>
#include <d3d11_2.h>
#include <avrt.h>
#include <wrl.h>
#include <memory>
#include <vector>
#include <mutex>
#include <atomic>

namespace Microsoft::WRL {
    using ComPtr;
}

namespace airscreen::idd {

// IOCTL Control codes (100% binary compatible with Parsec VDD user-mode controller)
enum VddCtlCode : ULONG {
    VDD_IOCTL_ADD     = 0x0022e004,
    VDD_IOCTL_REMOVE  = 0x0022a008,
    VDD_IOCTL_UPDATE  = 0x0022a00c,
    VDD_IOCTL_VERSION = 0x0022e010
};

struct DisplayModeSpec {
    DWORD width;
    DWORD height;
    DWORD vsync_hz;
};

class Direct3DRenderDevice {
public:
    explicit Direct3DRenderDevice(LUID adapterLuid);
    HRESULT Init();

    LUID AdapterLuid{};
    Microsoft::WRL::ComPtr<IDXGIFactory5> DxgiFactory;
    Microsoft::WRL::ComPtr<IDXGIAdapter1> Adapter;
    Microsoft::WRL::ComPtr<ID3D11Device> Device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> DeviceContext;
};

class SwapChainProcessor {
public:
    SwapChainProcessor(IDDCX_SWAPCHAIN hSwapChain, std::shared_ptr<Direct3DRenderDevice> device, HANDLE newFrameEvent);
    ~SwapChainProcessor();

private:
    static DWORD CALLBACK RunThread(LPVOID arg);
    void Run();
    void RunCore();

    IDDCX_SWAPCHAIN m_hSwapChain = nullptr;
    std::shared_ptr<Direct3DRenderDevice> m_device;
    HANDLE m_hAvailableBufferEvent = nullptr;
    Microsoft::WRL::Wrappers::Event m_hTerminateEvent;
    Microsoft::WRL::Wrappers::Thread m_hThread;
};

class IndirectMonitorContext {
public:
    IndirectMonitorContext(IDDCX_MONITOR monitor, UINT connectorIndex);
    ~IndirectMonitorContext();

    void AssignSwapChain(IDDCX_SWAPCHAIN swapChain, LUID renderAdapter, HANDLE newFrameEvent);
    void UnassignSwapChain();
    IDDCX_MONITOR GetMonitorHandle() const { return m_monitor; }

private:
    IDDCX_MONITOR m_monitor = nullptr;
    UINT m_connectorIndex = 0;
    std::unique_ptr<SwapChainProcessor> m_processor;
    Microsoft::WRL::Wrappers::Event m_cursorEvent;
};

class IndirectDeviceContext {
public:
    explicit IndirectDeviceContext(WDFDEVICE wdfDevice);
    ~IndirectDeviceContext();

    void InitAdapter();
    void FinishAdapterInit();

    // Dynamic monitor hotplug & watchdog methods
    int AddMonitorDynamic();
    void RemoveMonitorDynamic(UINT connectorIndex);
    void RefreshWatchdogPing();
    void OnWatchdogTimerTick();
    std::vector<DisplayModeSpec> GetSupportedModes() const;

private:
    WDFDEVICE m_wdfDevice = nullptr;
    IDDCX_ADAPTER m_adapter = nullptr;
    WDFTIMER m_watchdogTimer = nullptr;
    mutable std::mutex m_mutex;
    ULONGLONG m_lastPingTickMs = 0;
    IDDCX_MONITOR m_monitors[16] = {};
    bool m_monitorAttached[16] = {};
};

} // namespace airscreen::idd
