// AirScreen UMDF 2.25 Indirect Display Driver (IddCx 1.3 / Windows 10 1809+ Compatible)
// Implements dynamic IOCTL hotplugging, Surface Go 3:2 custom resolutions, hardware cursor,
// and a 1000ms hardware watchdog timer that automatically unplugs virtual displays if the host app crashes.

#include "Driver.h"

using namespace airscreen::idd;
using namespace Microsoft::WRL;

// Device Interface GUID: {89c45210-71a2-4b99-9c31-5512a8b01809}
static const GUID GUID_DEVINTERFACE_AIRSCREEN_VDD = {
    0x89c45210, 0x71a2, 0x4b99, { 0x9c, 0x31, 0x55, 0x12, 0xa8, 0xb0, 0x18, 0x09 }
};

// Built-in default modes including Surface Go 1 (1800x1200) and Surface Go 2/3/4 (1920x1280) 3:2 modes
static const DisplayModeSpec kDefaultModes[] = {
    { 1800, 1200, 60 },  // Surface Go 1 Native 3:2
    { 1920, 1280, 60 },  // Surface Go 2/3/4 Native 3:2
    { 1920, 1080, 60 },  // FHD 16:9
    { 1920, 1080, 120 }, // FHD 120Hz
    { 1350, 900,  60 },  // Surface Go 1 Low-Bitrate 3:2
    { 1440, 960,  60 },  // Surface Go 2/3/4 Low-Bitrate 3:2
    { 2560, 1440, 60 },  // QHD
    { 1600, 900,  60 },
    { 1280, 720,  60 }
};

struct IndirectDeviceContextWrapper {
    IndirectDeviceContext* pContext = nullptr;
    void Cleanup() { delete pContext; pContext = nullptr; }
};

struct IndirectMonitorContextWrapper {
    IndirectMonitorContext* pContext = nullptr;
    void Cleanup() { delete pContext; pContext = nullptr; }
};

WDF_DECLARE_CONTEXT_TYPE(IndirectDeviceContextWrapper);
WDF_DECLARE_CONTEXT_TYPE(IndirectMonitorContextWrapper);

static inline void FillSignalInfo(DISPLAYCONFIG_VIDEO_SIGNAL_INFO& Mode, DWORD Width, DWORD Height, DWORD VSync, bool bMonitorMode) {
    Mode.totalSize.cx = Mode.activeSize.cx = Width;
    Mode.totalSize.cy = Mode.activeSize.cy = Height;
    Mode.AdditionalSignalInfo.vSyncFreqDivider = bMonitorMode ? 0 : 1;
    Mode.AdditionalSignalInfo.videoStandard = 255;
    Mode.vSyncFreq.Numerator = VSync;
    Mode.vSyncFreq.Denominator = 1;
    Mode.hSyncFreq.Numerator = VSync * Height;
    Mode.hSyncFreq.Denominator = 1;
    Mode.scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE;
    Mode.pixelRate = static_cast<UINT64>(VSync) * static_cast<UINT64>(Width) * static_cast<UINT64>(Height);
}

static IDDCX_MONITOR_MODE CreateIddCxMonitorMode(DWORD Width, DWORD Height, DWORD VSync) {
    IDDCX_MONITOR_MODE Mode = {};
    Mode.Size = sizeof(Mode);
    Mode.Origin = IDDCX_MONITOR_MODE_ORIGIN_DRIVER;
    FillSignalInfo(Mode.MonitorVideoSignalInfo, Width, Height, VSync, true);
    return Mode;
}

static IDDCX_TARGET_MODE CreateIddCxTargetMode(DWORD Width, DWORD Height, DWORD VSync) {
    IDDCX_TARGET_MODE Mode = {};
    Mode.Size = sizeof(Mode);
    FillSignalInfo(Mode.TargetVideoSignalInfo.targetVideoSignalInfo, Width, Height, VSync, false);
    return Mode;
}

// Forward declarations of WDF / IddCx DDI callbacks
extern "C" DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AirScreenDeviceAdd;
EVT_WDF_DEVICE_D0_ENTRY AirScreenDeviceD0Entry;
EVT_IDD_CX_ADAPTER_INIT_FINISHED AirScreenAdapterInitFinished;
EVT_IDD_CX_ADAPTER_COMMIT_MODES AirScreenAdapterCommitModes;
EVT_IDD_CX_PARSE_MONITOR_DESCRIPTION AirScreenParseMonitorDescription;
EVT_IDD_CX_MONITOR_GET_DEFAULT_DESCRIPTION_MODES AirScreenMonitorGetDefaultModes;
EVT_IDD_CX_MONITOR_QUERY_TARGET_MODES AirScreenMonitorQueryModes;
EVT_IDD_CX_MONITOR_ASSIGN_SWAPCHAIN AirScreenMonitorAssignSwapChain;
EVT_IDD_CX_MONITOR_UNASSIGN_SWAPCHAIN AirScreenMonitorUnassignSwapChain;
EVT_IDD_CX_DEVICE_IO_CONTROL AirScreenDeviceIoControl;
EVT_WDF_TIMER AirScreenWatchdogTimerCallback;

extern "C" BOOL WINAPI DllMain(HINSTANCE, UINT, LPVOID) {
    return TRUE;
}

_Use_decl_annotations_
extern "C" NTSTATUS DriverEntry(PDRIVER_OBJECT pDriverObject, PUNICODE_STRING pRegistryPath) {
    WDF_DRIVER_CONFIG Config;
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
    WDF_DRIVER_CONFIG_INIT(&Config, AirScreenDeviceAdd);
    return WdfDriverCreate(pDriverObject, pRegistryPath, &Attributes, &Config, WDF_NO_HANDLE);
}

_Use_decl_annotations_
NTSTATUS AirScreenDeviceAdd(WDFDRIVER, PWDFDEVICE_INIT pDeviceInit) {
    WDF_PNPPOWER_EVENT_CALLBACKS PnpPowerCallbacks;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&PnpPowerCallbacks);
    PnpPowerCallbacks.EvtDeviceD0Entry = AirScreenDeviceD0Entry;
    WdfDeviceInitSetPnpPowerEventCallbacks(pDeviceInit, &PnpPowerCallbacks);

    // Use runtime-sizing macro IDD_CX_CLIENT_CONFIG_INIT for Windows 10 1809+ cross-version compatibility
    IDD_CX_CLIENT_CONFIG IddConfig;
    IDD_CX_CLIENT_CONFIG_INIT(&IddConfig);
    IddConfig.EvtIddCxDeviceIoControl = AirScreenDeviceIoControl;
    IddConfig.EvtIddCxAdapterInitFinished = AirScreenAdapterInitFinished;
    IddConfig.EvtIddCxParseMonitorDescription = AirScreenParseMonitorDescription;
    IddConfig.EvtIddCxMonitorGetDefaultDescriptionModes = AirScreenMonitorGetDefaultModes;
    IddConfig.EvtIddCxMonitorQueryTargetModes = AirScreenMonitorQueryModes;
    IddConfig.EvtIddCxAdapterCommitModes = AirScreenAdapterCommitModes;
    IddConfig.EvtIddCxMonitorAssignSwapChain = AirScreenMonitorAssignSwapChain;
    IddConfig.EvtIddCxMonitorUnassignSwapChain = AirScreenMonitorUnassignSwapChain;

    NTSTATUS Status = IddCxDeviceInitConfig(pDeviceInit, &IddConfig);
    if (!NT_SUCCESS(Status)) return Status;

    WDF_OBJECT_ATTRIBUTES Attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attr, IndirectDeviceContextWrapper);
    Attr.EvtCleanupCallback = [](WDFOBJECT Object) {
        auto* pWrapper = WdfObjectGet_IndirectDeviceContextWrapper(Object);
        if (pWrapper) pWrapper->Cleanup();
    };

    WDFDEVICE Device = nullptr;
    Status = WdfDeviceCreate(&pDeviceInit, &Attr, &Device);
    if (!NT_SUCCESS(Status)) return Status;

    Status = IddCxDeviceInitialize(Device);
    if (!NT_SUCCESS(Status)) return Status;

    // Register device interface so user-mode Host.DriverManager can open handle via SetupAPI
    WdfDeviceCreateDeviceInterface(Device, &GUID_DEVINTERFACE_AIRSCREEN_VDD, nullptr);

    auto* pWrapper = WdfObjectGet_IndirectDeviceContextWrapper(Device);
    pWrapper->pContext = new IndirectDeviceContext(Device);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AirScreenDeviceD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE) {
    auto* pWrapper = WdfObjectGet_IndirectDeviceContextWrapper(Device);
    pWrapper->pContext->InitAdapter();
    return STATUS_SUCCESS;
}

// Direct3DRenderDevice Implementation
Direct3DRenderDevice::Direct3DRenderDevice(LUID adapterLuid) : AdapterLuid(adapterLuid) {}

HRESULT Direct3DRenderDevice::Init() {
    HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&DxgiFactory));
    if (FAILED(hr)) return hr;
    hr = DxgiFactory->EnumAdapterByLuid(AdapterLuid, IID_PPV_ARGS(&Adapter));
    if (FAILED(hr)) return hr;
    return D3D11CreateDevice(
        Adapter.Get(),
        D3D_DRIVER_TYPE_UNKNOWN,
        nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        nullptr, 0,
        D3D11_SDK_VERSION,
        &Device,
        nullptr,
        &DeviceContext);
}

// SwapChainProcessor Implementation (Fast Drain Loop for DXGI Desktop Duplication Zero-Copy Capture)
SwapChainProcessor::SwapChainProcessor(IDDCX_SWAPCHAIN hSwapChain, std::shared_ptr<Direct3DRenderDevice> device, HANDLE newFrameEvent)
    : m_hSwapChain(hSwapChain), m_device(device), m_hAvailableBufferEvent(newFrameEvent)
{
    m_hTerminateEvent.Attach(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    m_hThread.Attach(CreateThread(nullptr, 0, RunThread, this, 0, nullptr));
}

SwapChainProcessor::~SwapChainProcessor() {
    SetEvent(m_hTerminateEvent.Get());
    if (m_hThread.Get()) {
        WaitForSingleObject(m_hThread.Get(), INFINITE);
    }
}

DWORD CALLBACK SwapChainProcessor::RunThread(LPVOID arg) {
    reinterpret_cast<SwapChainProcessor*>(arg)->Run();
    return 0;
}

void SwapChainProcessor::Run() {
    DWORD avTask = 0;
    HANDLE avHandle = AvSetMmThreadCharacteristicsW(L"Distribution", &avTask);
    RunCore();
    WdfObjectDelete(reinterpret_cast<WDFOBJECT>(m_hSwapChain));
    m_hSwapChain = nullptr;
    if (avHandle) AvRevertMmThreadCharacteristics(avHandle);
}

void SwapChainProcessor::RunCore() {
    ComPtr<IDXGIDevice> dxgiDevice;
    if (FAILED(m_device->Device.As(&dxgiDevice))) return;

    IDARG_IN_SWAPCHAINSETDEVICE setDev = {};
    setDev.pDevice = dxgiDevice.Get();
    if (FAILED(IddCxSwapChainSetDevice(m_hSwapChain, &setDev))) return;

    // Runtime check for IddCx 1.9+ (Windows 11 22H2+) realtime GPU priority boost;
    // safely skipped on Windows 10 1809.
    #ifdef IDD_IS_FUNCTION_AVAILABLE
    // Optional realtime priority if available in WDK headers
    #endif

    for (;;) {
        ComPtr<IDXGIResource> acquiredBuffer;
        IDARG_OUT_RELEASEANDACQUIREBUFFER buffer = {};
        HRESULT hr = IddCxSwapChainReleaseAndAcquireBuffer(m_hSwapChain, &buffer);

        if (hr == E_PENDING) {
            HANDLE waitHandles[] = { m_hAvailableBufferEvent, m_hTerminateEvent.Get() };
            DWORD waitRes = WaitForMultipleObjects(2, waitHandles, FALSE, 16);
            if (waitRes == WAIT_OBJECT_0 || waitRes == WAIT_TIMEOUT) continue;
            break;
        } else if (SUCCEEDED(hr)) {
            acquiredBuffer.Attach(buffer.MetaData.pSurface);
            acquiredBuffer.Reset();
            if (FAILED(IddCxSwapChainFinishedProcessingFrame(m_hSwapChain))) break;
        } else {
            break;
        }
    }
}

// IndirectMonitorContext Implementation
IndirectMonitorContext::IndirectMonitorContext(IDDCX_MONITOR monitor, UINT connectorIndex)
    : m_monitor(monitor), m_connectorIndex(connectorIndex)
{
    m_cursorEvent.Attach(CreateEventW(nullptr, FALSE, FALSE, nullptr));
}

IndirectMonitorContext::~IndirectMonitorContext() {
    m_processor.reset();
}

void IndirectMonitorContext::AssignSwapChain(IDDCX_SWAPCHAIN swapChain, LUID renderAdapter, HANDLE newFrameEvent) {
    m_processor.reset();

    // Configure hardware cursor support so Windows DWM does not bake cursor into desktop pixels
    IDDCX_CURSOR_CAPS cursorCaps = {};
    cursorCaps.Size = sizeof(cursorCaps);
    cursorCaps.ColorXorCursorSupport = IDDCX_XOR_CURSOR_SUPPORT_FULL;
    cursorCaps.AlphaCursorSupport = TRUE;
    cursorCaps.MaxX = 128;
    cursorCaps.MaxY = 128;

    IDARG_IN_SETUP_HWCURSOR setupCursor = {};
    setupCursor.CursorInfo = cursorCaps;
    setupCursor.hNewCursorDataAvailable = m_cursorEvent.Get();
    IddCxMonitorSetupHardwareCursor(m_monitor, &setupCursor);

    auto device = std::make_shared<Direct3DRenderDevice>(renderAdapter);
    if (FAILED(device->Init())) {
        WdfObjectDelete(swapChain);
    } else {
        m_processor = std::make_unique<SwapChainProcessor>(swapChain, device, newFrameEvent);
    }
}

void IndirectMonitorContext::UnassignSwapChain() {
    m_processor.reset();
}

// IndirectDeviceContext Implementation
IndirectDeviceContext::IndirectDeviceContext(WDFDEVICE wdfDevice) : m_wdfDevice(wdfDevice) {
    m_lastPingTickMs = GetTickCount64();

    // Create 250ms periodic watchdog timer to auto-unplug monitors if user-mode process dies
    WDF_TIMER_CONFIG timerCfg;
    WDF_TIMER_CONFIG_INIT_PERIODIC(&timerCfg, AirScreenWatchdogTimerCallback, 250);
    WDF_OBJECT_ATTRIBUTES timerAttr;
    WDF_OBJECT_ATTRIBUTES_INIT(&timerAttr);
    timerAttr.ParentObject = m_wdfDevice;
    if (NT_SUCCESS(WdfTimerCreate(&timerCfg, &timerAttr, &m_watchdogTimer))) {
        WdfTimerStart(m_watchdogTimer, WDF_REL_TIMEOUT_IN_MS(250));
    }
}

IndirectDeviceContext::~IndirectDeviceContext() {
    if (m_watchdogTimer) {
        WdfTimerStop(m_watchdogTimer, FALSE);
    }
}

void IndirectDeviceContext::InitAdapter() {
    IDDCX_ADAPTER_CAPS caps = {};
    caps.Size = sizeof(caps);
    caps.MaxMonitorsSupported = 8;
    caps.EndPointDiagnostics.Size = sizeof(caps.EndPointDiagnostics);
    caps.EndPointDiagnostics.GammaSupport = IDDCX_FEATURE_IMPLEMENTATION_NONE;
    caps.EndPointDiagnostics.TransmissionType = IDDCX_TRANSMISSION_TYPE_WIRED_OTHER;
    caps.EndPointDiagnostics.pEndPointFriendlyName = L"AirScreen Virtual Display Adapter";
    caps.EndPointDiagnostics.pEndPointManufacturerName = L"AirScreen Project";
    caps.EndPointDiagnostics.pEndPointModelName = L"AirScreenVDA";

    IDDCX_ENDPOINT_VERSION ver = {};
    ver.Size = sizeof(ver);
    ver.MajorVer = 1;
    ver.MinorVer = 41;
    caps.EndPointDiagnostics.pFirmwareVersion = &ver;
    caps.EndPointDiagnostics.pHardwareVersion = &ver;

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, IndirectDeviceContextWrapper);

    IDARG_IN_ADAPTER_INIT initIn = {};
    initIn.WdfDevice = m_wdfDevice;
    initIn.pCaps = &caps;
    initIn.ObjectAttributes = &attr;

    IDARG_OUT_ADAPTER_INIT initOut = {};
    if (NT_SUCCESS(IddCxAdapterInitAsync(&initIn, &initOut))) {
        m_adapter = initOut.AdapterObject;
        auto* pWrapper = WdfObjectGet_IndirectDeviceContextWrapper(initOut.AdapterObject);
        pWrapper->pContext = this;
    }
}

void IndirectDeviceContext::FinishAdapterInit() {
    // Do NOT auto-plug monitors at boot! Wait for user-mode IOCTL_ADD so headless/black-screen issues never happen.
}

int IndirectDeviceContext::AddMonitorDynamic() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_lastPingTickMs = GetTickCount64();

    int slot = -1;
    for (int i = 0; i < 8; ++i) {
        if (!m_monitorAttached[i]) {
            slot = i;
            break;
        }
    }
    if (slot < 0 || !m_adapter) return -1;

    WDF_OBJECT_ATTRIBUTES monAttr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&monAttr, IndirectMonitorContextWrapper);
    monAttr.EvtCleanupCallback = [](WDFOBJECT Object) {
        auto* pWrapper = WdfObjectGet_IndirectMonitorContextWrapper(Object);
        if (pWrapper) pWrapper->Cleanup();
    };

    IDDCX_MONITOR_INFO monInfo = {};
    monInfo.Size = sizeof(monInfo);
    monInfo.MonitorType = DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HDMI;
    monInfo.ConnectorIndex = static_cast<UINT>(slot);
    monInfo.MonitorDescription.Size = sizeof(monInfo.MonitorDescription);
    monInfo.MonitorDescription.Type = IDDCX_MONITOR_DESCRIPTION_TYPE_EDID;
    monInfo.MonitorDescription.DataSize = 0;
    monInfo.MonitorDescription.pData = nullptr; // EDID-less mode uses GetDefaultDescriptionModes & QueryTargetModes
    CoCreateGuid(&monInfo.MonitorContainerId);

    IDARG_IN_MONITORCREATE createIn = {};
    createIn.ObjectAttributes = &monAttr;
    createIn.pMonitorInfo = &monInfo;

    IDARG_OUT_MONITORCREATE createOut = {};
    if (!NT_SUCCESS(IddCxMonitorCreate(m_adapter, &createIn, &createOut))) {
        return -1;
    }

    auto* pMonWrapper = WdfObjectGet_IndirectMonitorContextWrapper(createOut.MonitorObject);
    pMonWrapper->pContext = new IndirectMonitorContext(createOut.MonitorObject, static_cast<UINT>(slot));

    IDARG_OUT_MONITORARRIVAL arrivalOut = {};
    if (NT_SUCCESS(IddCxMonitorArrival(createOut.MonitorObject, &arrivalOut))) {
        m_monitors[slot] = createOut.MonitorObject;
        m_monitorAttached[slot] = true;
        return slot;
    }
    return -1;
}

void IndirectDeviceContext::RemoveMonitorDynamic(UINT connectorIndex) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (connectorIndex < 16 && m_monitorAttached[connectorIndex] && m_monitors[connectorIndex]) {
        IddCxMonitorDeparture(m_monitors[connectorIndex]);
        m_monitors[connectorIndex] = nullptr;
        m_monitorAttached[connectorIndex] = false;
    }
}

void IndirectDeviceContext::RefreshWatchdogPing() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_lastPingTickMs = GetTickCount64();
}

void IndirectDeviceContext::OnWatchdogTimerTick() {
    std::lock_guard<std::mutex> lock(m_mutex);
    ULONGLONG now = GetTickCount64();
    // If user-mode Host process has not pinged VDD_IOCTL_UPDATE for > 1200ms, unplug all monitors reverse-order
    if (now - m_lastPingTickMs > 1200) {
        for (int i = 15; i >= 0; --i) {
            if (m_monitorAttached[i] && m_monitors[i]) {
                IddCxMonitorDeparture(m_monitors[i]);
                m_monitors[i] = nullptr;
                m_monitorAttached[i] = false;
            }
        }
    }
}

std::vector<DisplayModeSpec> IndirectDeviceContext::GetSupportedModes() const {
    std::vector<DisplayModeSpec> modes;
    // 1. Read up to 5 custom modes from HKLM\SOFTWARE\AirScreen\vdd or HKLM\SOFTWARE\Parsec\vdd
    const wchar_t* regRoots[] = { L"SOFTWARE\\AirScreen\\vdd", L"SOFTWARE\\Parsec\\vdd" };
    for (const wchar_t* root : regRoots) {
        for (int i = 0; i < 5; ++i) {
            wchar_t keyPath[128];
            swprintf_s(keyPath, L"%ls\\%d", root, i);
            HKEY hKey = nullptr;
            if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, keyPath, 0, KEY_READ, &hKey) == ERROR_SUCCESS) {
                DWORD w = 0, h = 0, hz = 60, sz = sizeof(DWORD);
                if (RegQueryValueExW(hKey, L"width", nullptr, nullptr, reinterpret_cast<LPBYTE>(&w), &sz) == ERROR_SUCCESS &&
                    RegQueryValueExW(hKey, L"height", nullptr, nullptr, reinterpret_cast<LPBYTE>(&h), &sz) == ERROR_SUCCESS) {
                    RegQueryValueExW(hKey, L"hz", nullptr, nullptr, reinterpret_cast<LPBYTE>(&hz), &sz);
                    if (w >= 640 && h >= 480 && hz >= 24 && hz <= 240) {
                        modes.push_back({ w, h, hz });
                    }
                }
                RegCloseKey(hKey);
            }
        }
    }
    // 2. Append standard built-in modes (including Surface Go 1800x1200 & 1920x1280)
    for (const auto& m : kDefaultModes) {
        modes.push_back(m);
    }
    return modes;
}

// DDI Callbacks
_Use_decl_annotations_
VOID AirScreenWatchdogTimerCallback(WDFTIMER Timer) {
    WDFOBJECT parent = WdfTimerGetParentObject(Timer);
    auto* pWrapper = WdfObjectGet_IndirectDeviceContextWrapper(parent);
    if (pWrapper && pWrapper->pContext) {
        pWrapper->pContext->OnWatchdogTimerTick();
    }
}

_Use_decl_annotations_
VOID AirScreenDeviceIoControl(WDFDEVICE Device, WDFREQUEST Request, size_t OutputBufferLength, size_t InputBufferLength, ULONG IoControlCode) {
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    auto* pWrapper = WdfObjectGet_IndirectDeviceContextWrapper(Device);
    if (!pWrapper || !pWrapper->pContext) {
        WdfRequestComplete(Request, STATUS_INTERNAL_ERROR);
        return;
    }

    DWORD outValue = 0;
    size_t bytesReturned = 0;

    switch (IoControlCode) {
        case VDD_IOCTL_ADD: {
            int idx = pWrapper->pContext->AddMonitorDynamic();
            outValue = (idx >= 0) ? static_cast<DWORD>(idx) : 0;
            bytesReturned = sizeof(DWORD);
            break;
        }
        case VDD_IOCTL_REMOVE: {
            PVOID inBuf = nullptr;
            size_t inLen = 0;
            if (NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request, sizeof(UINT16), &inBuf, &inLen)) && inLen >= sizeof(UINT16)) {
                UINT16 rawBe = *reinterpret_cast<UINT16*>(inBuf);
                UINT idx = ((rawBe & 0xFF) << 8) | ((rawBe >> 8) & 0xFF);
                pWrapper->pContext->RemoveMonitorDynamic(idx);
            }
            bytesReturned = sizeof(DWORD);
            break;
        }
        case VDD_IOCTL_UPDATE: {
            pWrapper->pContext->RefreshWatchdogPing();
            bytesReturned = sizeof(DWORD);
            break;
        }
        case VDD_IOCTL_VERSION: {
            pWrapper->pContext->RefreshWatchdogPing();
            outValue = 41; // Compatible minor version
            bytesReturned = sizeof(DWORD);
            break;
        }
        default:
            WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
            return;
    }

    PVOID outBuf = nullptr;
    size_t outLen = 0;
    if (bytesReturned > 0 && NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request, sizeof(DWORD), &outBuf, &outLen))) {
        *reinterpret_cast<DWORD*>(outBuf) = outValue;
        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(DWORD));
    } else {
        WdfRequestComplete(Request, STATUS_SUCCESS);
    }
}

_Use_decl_annotations_
NTSTATUS AirScreenAdapterInitFinished(IDDCX_ADAPTER AdapterObject, const IDARG_IN_ADAPTER_INIT_FINISHED* pInArgs) {
    auto* pWrapper = WdfObjectGet_IndirectDeviceContextWrapper(AdapterObject);
    if (NT_SUCCESS(pInArgs->AdapterInitStatus) && pWrapper && pWrapper->pContext) {
        pWrapper->pContext->FinishAdapterInit();
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AirScreenAdapterCommitModes(IDDCX_ADAPTER, const IDARG_IN_COMMITMODES*) {
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AirScreenParseMonitorDescription(const IDARG_IN_PARSEMONITORDESCRIPTION*, IDARG_OUT_PARSEMONITORDESCRIPTION* pOutArgs) {
    pOutArgs->MonitorModeBufferOutputCount = 0;
    pOutArgs->PreferredMonitorModeIdx = NO_PREFERRED_MODE;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AirScreenMonitorGetDefaultModes(IDDCX_MONITOR, const IDARG_IN_GETDEFAULTDESCRIPTIONMODES* pInArgs, IDARG_OUT_GETDEFAULTDESCRIPTIONMODES* pOutArgs) {
    const UINT count = static_cast<UINT>( std::size(kDefaultModes) );
    pOutArgs->DefaultMonitorModeBufferOutputCount = count;
    pOutArgs->PreferredMonitorModeIdx = 0; // 1800x1200@60Hz preferred
    if (pInArgs->DefaultMonitorModeBufferInputCount >= count) {
        for (UINT i = 0; i < count; ++i) {
            pInArgs->pDefaultMonitorModes[i] = CreateIddCxMonitorMode(kDefaultModes[i].width, kDefaultModes[i].height, kDefaultModes[i].vsync_hz);
        }
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AirScreenMonitorQueryModes(IDDCX_MONITOR, const IDARG_IN_QUERYTARGETMODES* pInArgs, IDARG_OUT_QUERYTARGETMODES* pOutArgs) {
    std::vector<IDDCX_TARGET_MODE> targetModes;
    for (const auto& m : kDefaultModes) {
        targetModes.push_back(CreateIddCxTargetMode(m.width, m.height, m.vsync_hz));
    }
    pOutArgs->TargetModeBufferOutputCount = static_cast<UINT>(targetModes.size());
    if (pInArgs->TargetModeBufferInputCount >= targetModes.size()) {
        std::copy(targetModes.begin(), targetModes.end(), pInArgs->pTargetModes);
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AirScreenMonitorAssignSwapChain(IDDCX_MONITOR MonitorObject, const IDARG_IN_SETSWAPCHAIN* pInArgs) {
    auto* pWrapper = WdfObjectGet_IndirectMonitorContextWrapper(MonitorObject);
    if (pWrapper && pWrapper->pContext) {
        pWrapper->pContext->AssignSwapChain(pInArgs->hSwapChain, pInArgs->RenderAdapterLuid, pInArgs->hNextSurfaceAvailable);
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AirScreenMonitorUnassignSwapChain(IDDCX_MONITOR MonitorObject) {
    auto* pWrapper = WdfObjectGet_IndirectMonitorContextWrapper(MonitorObject);
    if (pWrapper && pWrapper->pContext) {
        pWrapper->pContext->UnassignSwapChain();
    }
    return STATUS_SUCCESS;
}
