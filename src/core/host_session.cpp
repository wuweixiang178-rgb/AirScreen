#include "airscreen_core_capi.h"
#include "airscreen_driver.h"
#include "airscreen_input_share.h"
#include "airscreen_media.h"
#include "airscreen_network.h"
#include "airscreen_utils.h"

#ifdef _WIN32
#include <windows.h>
#include <avrt.h>
#include <thread>
#include <atomic>
#include <mutex>
#include <condition_variable>
#include <algorithm>
#include <string>

namespace airscreen::core {

using namespace airscreen::driver;
using namespace airscreen::media;
using namespace airscreen::net;

namespace {

struct MonitorRectLookup {
    const std::wstring* device = nullptr;
    RECT rect = {};
    bool found = false;
};

BOOL CALLBACK MonitorRectProc(HMONITOR handle, HDC, LPRECT, LPARAM param) {
    auto* ctx = reinterpret_cast<MonitorRectLookup*>(param);
    MONITORINFOEXW info = {};
    info.cbSize = sizeof(info);
    if (GetMonitorInfoW(handle, &info) && ctx->device &&
        _wcsicmp(info.szDevice, ctx->device->c_str()) == 0) {
        ctx->rect = info.rcMonitor;
        ctx->found = true;
        return FALSE;
    }
    return TRUE;
}

bool LookupMonitorRect(const std::wstring& device, int32_t* x, int32_t* y, uint32_t* w, uint32_t* h) {
    MonitorRectLookup ctx;
    ctx.device = &device;
    EnumDisplayMonitors(nullptr, nullptr, MonitorRectProc, reinterpret_cast<LPARAM>(&ctx));
    if (!ctx.found) return false;
    *x = ctx.rect.left;
    *y = ctx.rect.top;
    *w = static_cast<uint32_t>(ctx.rect.right - ctx.rect.left);
    *h = static_cast<uint32_t>(ctx.rect.bottom - ctx.rect.top);
    return (*w > 0 && *h > 0);
}

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

// Uses high-resolution waitable timers on Windows 10 1803+ and falls back to standard waitable
// timers on older Windows 10 builds (1507-1709).
HANDLE CreateBestWaitableTimer() noexcept {
    HANDLE hTimer = CreateWaitableTimerExW(
        nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!hTimer) {
        hTimer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    }
    return hTimer;
}

// Precision microsecond sleep using Windows 10+ High-Resolution Waitable Timer + final spin
void PrecisionWaitUntilUs(HANDLE hHiResTimer, uint64_t targetUs) {
    for (;;) {
        const uint64_t nowUs = util::NowMicros();
        if (nowUs >= targetUs) break;
        const uint64_t remUs = targetUs - nowUs;
        if (remUs > 1500ull) {
            if (hHiResTimer) {
                LARGE_INTEGER due = {};
                // Negative 100-ns intervals = relative wait; leave 700us margin for spin
                due.QuadPart = -static_cast<LONGLONG>((remUs - 700ull) * 10ull);
                if (SetWaitableTimer(hHiResTimer, &due, 0, nullptr, nullptr, FALSE)) {
                    WaitForSingleObject(hHiResTimer, 16);
                    continue;
                }
            }
            if (remUs > 2500ull) {
                Sleep(1);
                continue;
            }
        }
        YieldProcessor();
    }
}

} // namespace

} // namespace airscreen::core

namespace airscreen::media {
extern std::unique_ptr<IDesktopCapturer> CreateDxgiDesktopCapturer();
extern std::unique_ptr<IVideoEncoder> CreateMfH264HardwareEncoder();
}

namespace airscreen::net {
extern std::unique_ptr<INetworkEngine> CreateWinsockNetworkEngine();
}

namespace airscreen::core {

class HostSessionController : public IHostNetworkCallbacks {
public:
    HostSessionController() {
        m_driver = CreateVirtualDisplayDriver(DriverBackendType::AutoSelect);
        m_network = CreateWinsockNetworkEngine();
    }

    ~HostSessionController() override {
        StopSession();
        m_network->Stop();
    }

    IVirtualDisplayDriver* GetDriver() const { return m_driver.get(); }

    AirScreenError StartDiscovery(
        AsOnDeviceDiscoveredCallback on_discovered,
        AsOnSessionStateChangedCallback on_state_changed,
        AsOnTelemetryUpdatedCallback on_telemetry)
    {
        m_onDiscovered = on_discovered;
        m_onStateChanged = on_state_changed;
        m_onTelemetry = on_telemetry;
        return m_network->StartHostEngine(47890, this);
    }

    AirScreenError StartExtendSession(
        const std::string& target_ip,
        uint16_t target_port,
        const AirScreenDisplayMode& desired_mode,
        uint32_t target_bitrate_kbps)
    {
        return StartSession(target_ip, target_port, desired_mode, target_bitrate_kbps, AS_MODE_EXTEND);
    }

    static AirScreenDisplayMode SanitizeDisplayMode(AirScreenDisplayMode mode) noexcept {
        auto clampEven = [](uint32_t v, uint32_t fallback) noexcept -> uint32_t {
            if (v == 0) v = fallback;
            if (v < 320u) v = 320u;
            if (v > 3840u) v = 3840u;
            return (v + 1u) & ~1u;
        };
        mode.width = clampEven(mode.width, 1800u);
        mode.height = clampEven(mode.height, 1200u);
        if (mode.refresh_hz == 0) mode.refresh_hz = 60;
        if (mode.dpi_scale_percent == 0) mode.dpi_scale_percent = 100;
        return mode;
    }

    AirScreenError StartSession(
        const std::string& target_ip,
        uint16_t target_port,
        const AirScreenDisplayMode& desired_mode,
        uint32_t target_bitrate_kbps,
        AirScreenWorkMode work_mode)
    {
        std::lock_guard<std::recursive_mutex> lifecycle(m_lifecycleMutex);
        StopSessionCore(/*unplugDisplay=*/true, /*notifyDisconnect=*/false);
        return BringUpSessionLocked(target_ip, target_port, desired_mode, target_bitrate_kbps,
                                    /*reusePluggedDisplay=*/false, work_mode, /*isManualReconfig=*/false);
    }

    AirScreenError RecallCursorFromRemote() {
        if (m_kmHost) {
            m_kmHost->ForceReturnToLocal(/*notify_remote=*/true);
        }
        return AS_OK;
    }

    AirScreenError ConfigureKmShare(float sensitivity, int32_t edge_threshold_px) {
        if (sensitivity < 0.3f) sensitivity = 0.3f;
        if (sensitivity > 3.0f) sensitivity = 3.0f;
        if (edge_threshold_px < 4) edge_threshold_px = 4;
        if (edge_threshold_px > 120) edge_threshold_px = 120;
        m_kmSensitivity = sensitivity;
        m_kmEdgeThresholdPx = edge_threshold_px;
        if (m_kmHost) {
            m_kmHost->ConfigureTuning(sensitivity, edge_threshold_px);
        }
        return AS_OK;
    }

    AirScreenError UpdateDisplayMode(const AirScreenDisplayMode& raw_mode, uint32_t new_bitrate_kbps) {
        const AirScreenDisplayMode new_mode = SanitizeDisplayMode(raw_mode);
        if (m_kmShareActive.load()) {
            m_activeMode.pos = new_mode.pos;
            if (m_kmHost) {
                m_kmHost->UpdateRemoteEdge(new_mode.pos);
                NotifyState(m_kmHost->IsRemoteActive() ? 6 : 5, AS_OK,
                            "已切换鼠标共享跨屏边缘");
            }
            return AS_OK;
        }
        if (!m_streaming.load()) return AS_ERR_NOT_INITIALIZED;

        const bool geometryChanged =
            (new_mode.width != m_activeMode.width ||
             new_mode.height != m_activeMode.height ||
             new_mode.pos != m_activeMode.pos);
        const bool bitrateRequested = (new_bitrate_kbps > 0);

        if (bitrateRequested) {
            m_targetBitrateKbps = new_bitrate_kbps;
            m_bitrateCeilingKbps = new_bitrate_kbps;
            m_congestedFps.store(false);
            m_goodWindows = 0;
        }

        if (!geometryChanged) {
            if (!bitrateRequested) {
                return AS_OK;
            }
            bool dynamicOk = false;
            {
                std::unique_lock<std::recursive_mutex> lk(m_lifecycleMutex, std::try_to_lock);
                if (lk.owns_lock() && m_encoder) {
                    dynamicOk = (m_encoder->SetDynamicBitrate(new_bitrate_kbps) == AS_OK);
                }
            }
            if (dynamicOk) {
                m_forceNextIdr.store(true);
                NotifyState(2, AS_OK,
                            "已更新画质 " + std::to_string(m_activeMode.width) + "x" +
                            std::to_string(m_activeMode.height) + " @ " +
                            std::to_string(new_bitrate_kbps / 1000u) + " Mbps");
                return AS_OK;
            }
            // MFT rejected live CBR bitrate adjustment; reconfig encoder cleanly in place
            {
                std::lock_guard<std::mutex> lock(m_reqMutex);
                m_pendingMode = m_activeMode;
                m_pendingBitrate = m_targetBitrateKbps;
                m_hasPending = true;
            }
            NotifyState(3, AS_OK,
                        "正在重配编码码率 " + std::to_string(m_targetBitrateKbps / 1000u) + " Mbps...");
            m_reqCv.notify_one();
            return AS_OK;
        }

        {
            std::lock_guard<std::mutex> lock(m_reqMutex);
            m_pendingMode = new_mode;
            m_pendingBitrate = m_targetBitrateKbps;
            m_hasPending = true;
        }
        NotifyState(3, AS_OK, "正在切换分辨率 " + std::to_string(new_mode.width) + "x" +
                                  std::to_string(new_mode.height) + "，请稍候...");
        m_reqCv.notify_one();
        return AS_OK;
    }

    AirScreenError SetDesktopTopology(bool extend) {
        if (!m_driver) return AS_ERR_NOT_INITIALIZED;
        return m_driver->ApplyDesktopTopology(extend);
    }

    void StopSession() {
        {
            std::lock_guard<std::mutex> lock(m_reqMutex);
            m_reconfigStop.store(true);
        }
        m_reqCv.notify_all();
        if (m_reconfigThread.joinable()) m_reconfigThread.join();
        StopSessionCore(/*unplugDisplay=*/true);
    }

    void StopSessionCore(bool unplugDisplay = true, bool notifyDisconnect = true) {
        std::lock_guard<std::recursive_mutex> lifecycle(m_lifecycleMutex);
        const bool wasKm = m_kmShareActive.exchange(false);
        const bool wasActive = (m_vddHandle.vdd_index >= 0) || m_streamThread.joinable() || wasKm;
        if (m_kmHost) {
            m_kmHost->Stop();
            m_kmHost.reset();
        }
        if (m_mouseShareTelemetryThread.joinable()) {
            m_mouseShareTelemetryThread.join();
        }
        m_streaming.store(false);
        if (m_cursorThread.joinable()) {
            m_cursorThread.join();
        }
        if (m_streamThread.joinable()) {
            m_streamThread.join();
        }
        if (m_encoder) {
            m_encoder->Shutdown();
            m_encoder.reset();
        }
        if (m_capturer) {
            m_capturer->Shutdown();
            m_capturer.reset();
        }
        if (unplugDisplay) {
            if (m_vddHandle.vdd_index >= 0 && !m_mockDriver) {
                m_driver->UnplugDisplay(m_vddHandle);
            }
            m_vddHandle.vdd_index = -1;
            m_mockDriver.reset();
            m_virtualRectX = 0;
            m_virtualRectY = 0;
            m_virtualRectW = 0;
            m_virtualRectH = 0;
            if (wasActive && notifyDisconnect) {
                NotifyState(0, AS_OK, wasKm ? "鼠标跨屏共享已断开" : "显示会话已断开，桌面已恢复");
            }
        }
    }

    // IHostNetworkCallbacks
    void OnPeerDiscovered(const DiscoveredPeer& peer) override {
        if (m_onDiscovered) {
            m_onDiscovered(
                peer.device_id.c_str(),
                peer.device_name.c_str(),
                peer.best_ip.c_str(),
                static_cast<int32_t>(peer.best_medium),
                peer.native_width,
                peer.native_height);
        }
    }

    void OnClientHandshakeSuccess(const DiscoveredPeer&) override {
        m_forceNextIdr.store(true);
    }

    void OnClientRequestKeyFrame() override {
        m_pliCount.fetch_add(1);
        const uint64_t now = util::NowMillis();
        uint64_t last = m_lastIdrRequestMs.load();
        if (now - last < 80 && m_forceNextIdr.load()) {
            return;
        }
        m_lastIdrRequestMs.store(now);
        m_forceNextIdr.store(true);
    }

    void OnNetworkPathChanged(const std::string& new_ip, AirScreenNetMedium, float) override {
        m_peerIp = new_ip;
    }

    void OnClientDisconnected(AirScreenError reason) override {
        NotifyState(3, reason, "接收端连接中断，正在保持连接等待重连...");
    }

    void OnInputPacketFromClient(const AirScreenInputPacket& pkt) override {
        if (m_kmHost) {
            m_kmHost->OnPacketFromClient(pkt);
        }
    }

    void OnClientStatsReceived(uint32_t render_fps_x10, uint32_t decode_us, uint32_t render_us,
                               uint32_t dropped_frames, uint32_t queue_depth) override {
        const uint32_t prevDropped = m_clientDropped.exchange(dropped_frames);
        m_clientFpsX10.store(render_fps_x10);
        m_clientDecodeUs.store(decode_us);
        m_clientRenderUs.store(render_us);
        m_clientQueueDepth.store(queue_depth);
        m_clientStatsAtMs.store(util::NowMillis());

        // Shed at most 1-2 frames on the next tick when the receiver queue builds up,
        // rather than locking out encoding for the entire 500ms stats interval!
        if (queue_depth >= 4) {
            m_skipFramesBudget.store(queue_depth >= 6 ? 2u : 1u);
        } else {
            m_skipFramesBudget.store(0u);
        }

        // Only trigger fallback IDR from periodic stats if the receiver is genuinely stalled
        // (0 FPS while dropping frames waiting for a keyframe); otherwise PKT_PLI_IDR_REQ has
        // already handled the drop and forcing a second IDR would waste VBV bits and cause blur!
        if (dropped_frames > prevDropped && render_fps_x10 == 0) {
            m_forceNextIdr.store(true);
        }

        const bool first = !m_clientStatsSeen.exchange(true);
        static std::atomic<uint32_t> sStatsCount{0};
        const uint32_t n = sStatsCount.fetch_add(1);
        if (first || n < 5 || (n % 20) == 0) {
            AS_LOG_INFO("HostSession", "client stats #%u fps=%.1f dec=%.2fms ren=%.2fms q=%u dropped=%u",
                        n, render_fps_x10 / 10.0f, decode_us / 1000.0f, render_us / 1000.0f,
                        queue_depth, dropped_frames);
        }
    }

private:
    AirScreenError BringUpSessionLocked(
        const std::string& target_ip,
        uint16_t target_port,
        const AirScreenDisplayMode& desired_mode,
        uint32_t target_bitrate_kbps,
        bool reusePluggedDisplay,
        AirScreenWorkMode work_mode,
        bool isManualReconfig = false)
    {
        m_workMode = work_mode;
        m_activeMode = SanitizeDisplayMode(desired_mode);
        m_targetBitrateKbps = target_bitrate_kbps > 0 ? target_bitrate_kbps : 15000;
        m_bitrateCeilingKbps = m_targetBitrateKbps;
        m_peerIp = target_ip;
        m_clientStatsSeen.store(false);
        m_skipFramesBudget.store(0);
        m_lastClientDropped = 0;
        m_badWindows = 0;
        m_goodWindows = 0;
        m_lastNackTotal = 0;
        m_lastTxCongestTotal = 0;
        m_baselineRttMs = 0.0f;
        m_congestedFps.store(false);

        if (work_mode == AS_MODE_MOUSE_SHARE) {
            NotifyState(1, AS_OK, "正在建立鼠标跨屏共享连接...");
            AirScreenError netErr = m_network->ConnectToClient(
                target_ip, target_port > 0 ? target_port : 47890, m_activeMode, AS_MODE_MOUSE_SHARE);
            if (netErr != AS_OK) {
                NotifyState(4, netErr, "连接接收端网络超时");
                return netErr;
            }
            m_encoderName = "Mouse without Borders";
            m_kmHost = std::make_unique<airscreen::input::KmShareHostEngine>();
            m_kmHost->ConfigureTuning(m_kmSensitivity, m_kmEdgeThresholdPx);
            const std::string peerCopy = target_ip;
            m_kmHost->Start(
                m_activeMode.pos,
                [this](const AirScreenInputPacket& pkt, bool redundant) {
                    m_network->SendInputPacket(pkt, redundant);
                },
                [this, peerCopy](bool remoteActive) {
                    NotifyState(
                        remoteActive ? 6 : 5,
                        AS_OK,
                        remoteActive
                            ? ("正在控制接收端 (" + peerCopy + ") — 按 Ctrl+Alt+M 或反向滑回边缘返回")
                            : ("鼠标已回到本机 — 滑过边缘即可控制 " + peerCopy));
                });
            m_kmShareActive.store(true);
            m_mouseShareTelemetryThread = std::thread([this]() { MouseShareTelemetryLoop(); });
            NotifyState(5, AS_OK, "鼠标跨屏共享已开启 — 滑过指定屏幕边缘即可控制 " + target_ip);
            return AS_OK;
        }

        if (work_mode == AS_MODE_MIRROR) {
            NotifyState(1, AS_OK, "正在初始化主屏幕直采镜像...");
            m_vddHandle = {};
            m_vddHandle.vdd_index = -1;
            m_virtualRectX = 0;
            m_virtualRectY = 0;
            m_virtualRectW = static_cast<uint32_t>(GetSystemMetrics(SM_CXSCREEN));
            m_virtualRectH = static_cast<uint32_t>(GetSystemMetrics(SM_CYSCREEN));

            POINT origin = { 0, 0 };
            HMONITOR mon = MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
            MONITORINFOEXW mi = {};
            mi.cbSize = sizeof(mi);
            if (mon && GetMonitorInfoW(mon, &mi)) {
                m_vddHandle.gdi_device_name = mi.szDevice;
                m_virtualRectX = mi.rcMonitor.left;
                m_virtualRectY = mi.rcMonitor.top;
                m_virtualRectW = static_cast<uint32_t>(mi.rcMonitor.right - mi.rcMonitor.left);
                m_virtualRectH = static_cast<uint32_t>(mi.rcMonitor.bottom - mi.rcMonitor.top);
            }
            AS_LOG_INFO("HostSession", "Mirror mode capturing primary '%ls' (%ux%u) -> stream %ux%u",
                        m_vddHandle.gdi_device_name.c_str(), m_virtualRectW, m_virtualRectH,
                        m_activeMode.width, m_activeMode.height);
        } else if (reusePluggedDisplay && m_vddHandle.vdd_index >= 0 && !m_mockDriver) {
            AirScreenError updErr = m_driver->UpdateDisplayMode(m_vddHandle, m_activeMode);
            if (updErr != AS_OK) {
                AS_LOG_INFO("HostSession",
                            "In-place desktop mode change to %ux%u returned %d; using GPU hardware scaling from desktop mode to %ux%u",
                            m_activeMode.width, m_activeMode.height, static_cast<int>(updErr),
                            m_activeMode.width, m_activeMode.height);
            } else {
                // Allow DWM to complete mode transition and refresh actual monitor dimensions
                Sleep(150);
                int32_t rx = 0, ry = 0;
                uint32_t rw = 0, rh = 0;
                if (LookupMonitorRect(m_vddHandle.gdi_device_name, &rx, &ry, &rw, &rh)) {
                    m_vddHandle.desktop_x = rx;
                    m_vddHandle.desktop_y = ry;
                    m_vddHandle.actual_mode.width = rw;
                    m_vddHandle.actual_mode.height = rh;
                }
            }
        } else {
            NotifyState(1, AS_OK, "正在创建虚拟扩展显示器并握手...");
            AirScreenError drvErr = m_driver->PlugAndConfigureDisplay(m_activeMode, &m_vddHandle);
            if (drvErr != AS_OK) {
                AS_LOG_WARN("HostSession", "Virtual display driver not active (err=%d), falling back to Primary Display Mock mode", drvErr);
                m_mockDriver = CreateVirtualDisplayDriver(DriverBackendType::MockLoopback);
                m_mockDriver->PlugAndConfigureDisplay(m_activeMode, &m_vddHandle);
            } else if (m_vddHandle.actual_mode.width > 0 && m_vddHandle.actual_mode.height > 0) {
                if (m_vddHandle.actual_mode.width != m_activeMode.width ||
                    m_vddHandle.actual_mode.height != m_activeMode.height) {
                    AS_LOG_INFO("HostSession",
                                "Virtual display desktop runs at %ux%u@%uHz; GPU VideoProcessor will scale to requested stream %ux%u@%uHz",
                                m_vddHandle.actual_mode.width, m_vddHandle.actual_mode.height, m_vddHandle.actual_mode.refresh_hz,
                                m_activeMode.width, m_activeMode.height, m_activeMode.refresh_hz);
                }
                if (m_vddHandle.actual_mode.refresh_hz > 0) {
                    m_activeMode.refresh_hz = m_vddHandle.actual_mode.refresh_hz;
                }
            }
        }

        if (work_mode == AS_MODE_EXTEND) {
            if (!m_mockDriver && m_vddHandle.actual_mode.width > 0) {
                m_virtualRectX = m_vddHandle.desktop_x;
                m_virtualRectY = m_vddHandle.desktop_y;
                m_virtualRectW = m_vddHandle.actual_mode.width;
                m_virtualRectH = m_vddHandle.actual_mode.height;
                int32_t mx = 0, my = 0;
                uint32_t mw = 0, mh = 0;
                if (LookupMonitorRect(m_vddHandle.gdi_device_name, &mx, &my, &mw, &mh)) {
                    m_virtualRectX = mx;
                    m_virtualRectY = my;
                    m_virtualRectW = mw;
                    m_virtualRectH = mh;
                }
                AS_LOG_INFO("HostSession", "Virtual display desktop rect (%d,%d) %ux%u -> stream %ux%u",
                            m_virtualRectX, m_virtualRectY, m_virtualRectW, m_virtualRectH,
                            m_activeMode.width, m_activeMode.height);
            } else {
                m_virtualRectX = 0;
                m_virtualRectY = 0;
                m_virtualRectW = m_activeMode.width;
                m_virtualRectH = m_activeMode.height;
                POINT origin = { 0, 0 };
                HMONITOR mon = MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
                MONITORINFO mi = {};
                mi.cbSize = sizeof(mi);
                if (mon && GetMonitorInfoW(mon, &mi)) {
                    m_virtualRectX = mi.rcMonitor.left;
                    m_virtualRectY = mi.rcMonitor.top;
                    m_virtualRectW = static_cast<uint32_t>(mi.rcMonitor.right - mi.rcMonitor.left);
                    m_virtualRectH = static_cast<uint32_t>(mi.rcMonitor.bottom - mi.rcMonitor.top);
                }
                AS_LOG_INFO("HostSession", "Loopback fallback: primary monitor rect (%d,%d) %ux%u -> stream %ux%u",
                            m_virtualRectX, m_virtualRectY, m_virtualRectW, m_virtualRectH,
                            m_activeMode.width, m_activeMode.height);
            }
        }
        m_lastCursorVisibleSent = false;
        m_lastCursorXSent = -1;
        m_lastCursorYSent = -1;

        m_capturer = CreateDxgiDesktopCapturer();
        AirScreenError capErr = AS_ERR_CAP_ACCESS_LOST;
        for (int capTry = 0; capTry < 6; ++capTry) {
            capErr = m_capturer->Initialize(
                m_vddHandle.gdi_device_name,
                m_activeMode.width,
                m_activeMode.height);
            if (capErr == AS_OK) break;
            if (capErr != AS_ERR_CAP_ACCESS_LOST &&
                capErr != AS_ERR_CAP_ACCESS_DENIED &&
                capErr != AS_ERR_CAP_OUTPUT_NOT_FOUND) {
                break;
            }
            AS_LOG_WARN("HostSession", "DXGI capturer init attempt %d/6 failed (err=%d); waiting for DWM mode settle",
                        capTry + 1, static_cast<int>(capErr));
            Sleep(150);
        }
        if (capErr != AS_OK) {
            NotifyState(4, capErr, "初始化 DXGI 桌面采集器失败");
            return capErr;
        }

        m_encoder = CreateMfH264HardwareEncoder();
        VideoEncoderConfig encCfg = {};
        encCfg.width = m_activeMode.width;
        encCfg.height = m_activeMode.height;
        encCfg.fps = (m_activeMode.refresh_hz > 0 && m_activeMode.refresh_hz <= 60)
            ? m_activeMode.refresh_hz : 60u;
        encCfg.target_bitrate_kbps = m_targetBitrateKbps;
        encCfg.max_bitrate_kbps = (m_targetBitrateKbps * 8) / 5;
        encCfg.gop_size_frames = encCfg.fps * 5; // 5-second GOP prevents periodic 1s IDR blur/stutter

        AirScreenError encErr = m_encoder->Initialize(
            m_capturer->GetD3D11Device(),
            encCfg,
            &m_encoderName);
        if (encErr != AS_OK) {
            NotifyState(4, encErr, "初始化 GPU H.264 硬件编码器失败");
            return encErr;
        }

        AirScreenError netErr = m_network->ConnectToClient(target_ip, target_port, m_activeMode, work_mode);
        if (netErr != AS_OK) {
            NotifyState(4, netErr, "连接接收端网络超时");
            return netErr;
        }

        const AirScreenNetMedium activeMedium = m_network->GetActiveMedium();
        if (!isManualReconfig && activeMedium == AS_NET_WIFI_24G && m_targetBitrateKbps > 6000u) {
            AS_LOG_INFO("HostSession",
                        "2.4GHz Wi-Fi detected: clamping initial bitrate from %u to 6000 kbps to prevent AP bufferbloat",
                        m_targetBitrateKbps);
            m_targetBitrateKbps = 6000u;
            m_encoder->SetDynamicBitrate(6000u);
        }
        m_network->SendPathProbe(util::NowMicros());

        if (!m_reconfigThread.joinable()) {
            m_reconfigStop.store(false);
            m_reconfigThread = std::thread([this]() { ReconfigLoop(); });
        }
        m_forceNextIdr.store(true);
        m_streaming.store(true);
        // Launch dedicated 500 Hz (2ms) hardware cursor thread so pointer movement is never
        // delayed by video capture or large fullscreen frame encoding!
        if (m_virtualRectW > 0 && m_virtualRectH > 0) {
            m_cursorThread = std::thread([this]() { CursorLoop(); });
        }
        m_streamThread = std::thread([this]() { StreamingLoop(); });

        const char* prefix = (work_mode == AS_MODE_MIRROR)
            ? "正在复制主屏幕 "
            : (m_mockDriver ? "已连接 " : "已扩展第二块屏幕 ");
        NotifyState(2, AS_OK, std::string(prefix) +
                                  std::to_string(m_activeMode.width) + "x" +
                                  std::to_string(m_activeMode.height) + " → " + target_ip);
        return AS_OK;
    }

    void NotifyState(int32_t state, AirScreenError err, const std::string& msg) {
        if (m_onStateChanged) {
            m_onStateChanged(state, static_cast<int32_t>(err), msg.c_str());
        }
    }

    void ReconfigLoop() {
        for (;;) {
            AirScreenDisplayMode mode = {};
            uint32_t bitrate = 0;
            {
                std::unique_lock<std::mutex> lock(m_reqMutex);
                m_reqCv.wait(lock, [this] { return m_reconfigStop.load() || m_hasPending; });
                if (m_reconfigStop.load()) break;
                mode = m_pendingMode;
                bitrate = m_pendingBitrate;
                m_hasPending = false;
            }
            const std::string ip = m_peerIp;
            std::lock_guard<std::recursive_mutex> lifecycle(m_lifecycleMutex);
            const AirScreenWorkMode activeMode = m_workMode;
            const bool canReuseDisplay = (activeMode == AS_MODE_EXTEND) &&
                                         (m_vddHandle.vdd_index >= 0) && !m_mockDriver &&
                                         (mode.pos == m_activeMode.pos);
            StopSessionCore(/*unplugDisplay=*/!canReuseDisplay, /*notifyDisconnect=*/false);
            if (m_reconfigStop.load()) break;
            AS_LOG_INFO("HostSession", "Applying stream mode %ux%u@%uHz (bitrate %u kbps, reuse_vdd=%d) off the UI thread",
                        mode.width, mode.height, mode.refresh_hz, bitrate, canReuseDisplay ? 1 : 0);
            BringUpSessionLocked(ip, 47890, mode, bitrate, canReuseDisplay, activeMode, /*isManualReconfig=*/true);
        }
    }

    void MouseShareTelemetryLoop() {
        while (m_kmShareActive.load()) {
            m_network->SendPathProbe(util::NowMicros());
            AirScreenTelemetry tel = {};
            tel.active_width = m_activeMode.width;
            tel.active_height = m_activeMode.height;
            tel.network_rtt_ms = m_network->GetMeasuredRttMs();
            tel.estimated_e2e_ms = tel.network_rtt_ms * 0.5f;
            tel.active_medium = m_network->GetActiveMedium();
            strncpy_s(tel.active_peer_ip, m_peerIp.c_str(), _TRUNCATE);
            strncpy_s(tel.gpu_encoder_name, "Mouse without Borders", _TRUNCATE);
            if (m_onTelemetry) {
                m_onTelemetry(&tel);
            }
            for (int i = 0; i < 10 && m_kmShareActive.load(); ++i) {
                Sleep(50);
            }
        }
    }

    // Dedicated 500 Hz (2 ms) cursor polling loop: completely decouples mouse pointer latency
    // from DXGI frame waits and H.264 encoding so moving the mouse feels like a wired monitor.
    void CursorLoop() {
        DWORD taskIdx = 0;
        HANDLE hMmcss = AvSetMmThreadCharacteristicsW(L"Games", &taskIdx);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        HANDLE hHiResTimer = CreateBestWaitableTimer();
        int cursorDebugCount = 0;
        uint64_t nextCursorUs = util::NowMicros();

        while (m_streaming.load()) {
            const uint32_t rectW = m_virtualRectW;
            const uint32_t rectH = m_virtualRectH;
            if (rectW > 0 && rectH > 0) {
                POINT pt = {};
                if (GetPhysicalCursorPos(&pt)) {
                    const int32_t relX = pt.x - m_virtualRectX;
                    const int32_t relY = pt.y - m_virtualRectY;
                    const bool inside = relX >= 0 && relY >= 0 &&
                        relX < static_cast<int32_t>(rectW) &&
                        relY < static_cast<int32_t>(rectH);

                    CursorPacket cursor = {};
                    cursor.visible = inside;
                    if (inside) {
                        cursor.x = static_cast<int32_t>(
                            (static_cast<int64_t>(relX) * m_activeMode.width) / rectW);
                        cursor.y = static_cast<int32_t>(
                            (static_cast<int64_t>(relY) * m_activeMode.height) / rectH);
                    }
                    cursor.capture_qpc_us = util::NowMicros();

                    if (cursorDebugCount < 3) {
                        cursorDebugCount++;
                        AS_LOG_INFO("HostSession", "cursor sample #%d pt=(%ld,%ld) rect=(%d,%d) rel=(%d,%d) inside=%d",
                                    cursorDebugCount, pt.x, pt.y, m_virtualRectX, m_virtualRectY,
                                    cursor.x, cursor.y, cursor.visible ? 1 : 0);
                    }

                    if (cursor.visible != m_lastCursorVisibleSent ||
                        cursor.x != m_lastCursorXSent ||
                        cursor.y != m_lastCursorYSent) {
                        m_lastCursorVisibleSent = cursor.visible;
                        m_lastCursorXSent = cursor.x;
                        m_lastCursorYSent = cursor.y;
                        m_network->SendCursorUpdate(cursor);
                    }
                }
            }
            nextCursorUs += 2000ull; // 500 Hz cursor update cadence
            const uint64_t nowUs = util::NowMicros();
            if (nextCursorUs < nowUs) {
                nextCursorUs = nowUs + 2000ull;
            }
            PrecisionWaitUntilUs(hHiResTimer, nextCursorUs);
        }

        if (hHiResTimer) CloseHandle(hHiResTimer);
        if (hMmcss) AvRevertMmThreadCharacteristics(hMmcss);
    }

    void StreamingLoop() {
        DWORD taskIdx = 0;
        HANDLE hMmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIdx);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        HANDLE hHiResTimer = CreateBestWaitableTimer();

        uint64_t lastStatTickMs = util::NowMillis();
        uint64_t lastProbeTickMs = lastStatTickMs;
        uint64_t lastQualityRefreshMs = 0;
        uint32_t capturedFrames = 0;
        uint32_t encodedFrames = 0;
        uint32_t capOkWindow = 0;
        uint32_t capMissWindow = 0;
        uint64_t encodedBytesWindow = 0;
        float avgCapMs = 0.6f;
        float avgEncMs = 2.0f;

        const uint32_t targetFps = (m_activeMode.refresh_hz > 0 && m_activeMode.refresh_hz < 60)
            ? m_activeMode.refresh_hz : 60u;
        uint64_t frameTick = 0;
        uint64_t nextFrameTargetUs = 0;
        uint64_t lastTickUs = 0;

        while (m_streaming.load()) {
            const uint64_t loopNowUs = util::NowMicros();
            if (lastTickUs != 0 && loopNowUs - lastTickUs > 400000ull) {
                AS_LOG_WARN("HostSession", "stream loop stalled for %.1f ms (receiver saw a freeze)",
                            static_cast<double>(loopNowUs - lastTickUs) / 1000.0);
            }
            lastTickUs = loopNowUs;

            // Drain any pending asynchronous MFT output immediately before pacing wait
            if (m_encoder) {
                EncodedFramePacket pending = {};
                while (m_encoder->DrainPendingFrame(&pending) == AS_OK && !pending.nalu_data.empty()) {
                    if (pending.is_keyframe) m_forceNextIdr.store(false);
                    pending.target_bitrate_kbps = m_targetBitrateKbps;
                    m_network->SendEncodedVideoFrame(pending);
                    encodedFrames++;
                    encodedBytesWindow += pending.nalu_data.size();
                    pending = {};
                }
            }

            // Strict 60.0 Hz QPC Frame-Pacing Clock:
            // When the Host's primary monitor runs at 165Hz/240Hz, Windows DWM composites at 165Hz
            // and Edge Browser scrolls at 165Hz, causing IDXGIOutputDuplication::AcquireNextFrame
            // to return in 0.4ms (160-194 FPS!). Pacing each active capture to nextFrameTargetUs
            // lets DXGI coalesce intermediate 165Hz frames into a rock-solid 60.0 Hz cadence while
            // still waking with 0ms delay when the desktop transitions from idle to active.
            if (nextFrameTargetUs != 0 && !m_forceNextIdr.load()) {
                const uint64_t nowBeforeWaitUs = util::NowMicros();
                if (nowBeforeWaitUs < nextFrameTargetUs) {
                    PrecisionWaitUntilUs(hHiResTimer, nextFrameTargetUs);
                }
            }

            uint64_t tStart = util::NowMicros();
            GpuFramePacket gpuFrame = {};
            CursorPacket cursor = {};
            const bool cursorOwned = (m_virtualRectW > 0 && m_virtualRectH > 0);

            const uint64_t preCapMs = util::NowMillis();
            const bool idrRequested = m_forceNextIdr.load();
            const bool wantKeepalive = idrRequested || (preCapMs - lastQualityRefreshMs >= 250);

            AirScreenError capErr = m_capturer->CaptureNextFrame(
                idrRequested ? 2 : 8, &gpuFrame, cursorOwned ? nullptr : &cursor, wantKeepalive);
            if (capErr == AS_ERR_CAP_ACCESS_LOST || capErr == AS_ERR_CAP_ACCESS_DENIED) {
                Sleep(2);
                continue;
            }

            if (capErr == AS_OK && gpuFrame.has_desktop_update) {
                capOkWindow++;
                if (!cursorOwned) {
                    m_network->SendCursorUpdate(cursor);
                }
                capturedFrames++;
            } else {
                capMissWindow++;
            }

            uint64_t nowMs = util::NowMillis();
            bool needPeriodicRefresh = (nowMs - lastQualityRefreshMs >= 250);
            const bool forceIdr = m_forceNextIdr.load();

            // Bounded 1-2 frame shedding when receiver reports queue >= 4 (never locks out for 500ms)
            bool skipForCongestion = false;
            if (!forceIdr && !needPeriodicRefresh) {
                uint32_t budget = m_skipFramesBudget.load();
                while (budget > 0) {
                    if (m_skipFramesBudget.compare_exchange_weak(budget, budget - 1)) {
                        skipForCongestion = true;
                        break;
                    }
                }
            }

            if (capErr == AS_OK && gpuFrame.nv12_texture && !skipForCongestion &&
                (gpuFrame.has_desktop_update || needPeriodicRefresh || forceIdr)) {

                const uint32_t activeFps = (m_congestedFps.load() && targetFps > 30u) ? 30u : targetFps;
                const uint64_t baseIntervalUs = 1000000ull / activeFps;
                const uint64_t frameIntervalUs = (activeFps == 60u && (frameTick % 3 == 0))
                    ? (baseIntervalUs + 1ull) : baseIntervalUs;
                frameTick++;

                // Advance the 60.000 Hz pacing clock anchored to tStart; reset cleanly if desktop was idle
                if (nextFrameTargetUs == 0 || tStart > nextFrameTargetUs + frameIntervalUs) {
                    nextFrameTargetUs = tStart + frameIntervalUs;
                } else {
                    nextFrameTargetUs += frameIntervalUs;
                }

                lastQualityRefreshMs = nowMs;
                uint64_t tCapDone = util::NowMicros();
                const uint64_t capElapsedUs = (gpuFrame.convert_done_qpc_us > gpuFrame.capture_qpc_us)
                    ? (gpuFrame.convert_done_qpc_us - gpuFrame.capture_qpc_us)
                    : (tCapDone - tStart);
                avgCapMs = 0.8f * avgCapMs + 0.2f * (static_cast<float>(capElapsedUs) / 1000.0f);

                EncodedFramePacket encoded = {};
                AirScreenError encRes = m_encoder->EncodeFrame(gpuFrame, forceIdr, &encoded);
                if (encRes != AS_OK && encRes != AS_ERR_CODEC_NEED_MORE_INPUT) {
                    if (m_encodeErrLogCount++ < 8) {
                        AS_LOG_WARN("HostSession", "EncodeFrame failed err=%d (logged %u times)",
                                    static_cast<int>(encRes), m_encodeErrLogCount);
                    }
                }
                if (encRes == AS_OK && !encoded.nalu_data.empty()) {
                    if (encoded.is_keyframe) {
                        m_forceNextIdr.store(false);
                    }

                    uint64_t tEncDone = util::NowMicros();
                    avgEncMs = 0.8f * avgEncMs + 0.2f * (static_cast<float>(tEncDone - tCapDone) / 1000.0f);

                    encoded.target_bitrate_kbps = m_targetBitrateKbps;
                    m_network->SendEncodedVideoFrame(encoded);
                    encodedFrames++;
                    encodedBytesWindow += encoded.nalu_data.size();

                    // Drain any extra queued sample from the async MFT FIFO so we never stay 1 frame behind
                    EncodedFramePacket extra = {};
                    while (m_encoder->DrainPendingFrame(&extra) == AS_OK && !extra.nalu_data.empty()) {
                        if (extra.is_keyframe) m_forceNextIdr.store(false);
                        extra.target_bitrate_kbps = m_targetBitrateKbps;
                        m_network->SendEncodedVideoFrame(extra);
                        encodedFrames++;
                        encodedBytesWindow += extra.nalu_data.size();
                        extra = {};
                    }
                }
            } else if (m_encoder) {
                // Even if the desktop was static on this tick (AS_ERR_CAP_WAIT_TIMEOUT), drain any
                // in-flight frame that finished 1ms after the previous tick so the final frame of
                // a click/scroll/drag is delivered immediately instead of waiting 250ms!
                EncodedFramePacket late = {};
                while (m_encoder->DrainPendingFrame(&late) == AS_OK && !late.nalu_data.empty()) {
                    if (late.is_keyframe) m_forceNextIdr.store(false);
                    late.target_bitrate_kbps = m_targetBitrateKbps;
                    m_network->SendEncodedVideoFrame(late);
                    encodedFrames++;
                    encodedBytesWindow += late.nalu_data.size();
                    late = {};
                }
            }

            if (nowMs - lastProbeTickMs >= 250) {
                lastProbeTickMs = nowMs;
                m_network->SendPathProbe(util::NowMicros());
            }

            // Publish telemetry & closed-loop congestion control every 500ms
            if (nowMs - lastStatTickMs >= 500) {
                float elapsedSec = static_cast<float>(nowMs - lastStatTickMs) / 1000.0f;

                const bool haveClientStats = m_clientStatsSeen.load() &&
                    (nowMs - m_clientStatsAtMs.load() <= 3000);
                const uint32_t queueDepth = haveClientStats ? m_clientQueueDepth.load() : 0;
                const float clientDecMs = haveClientStats
                    ? static_cast<float>(m_clientDecodeUs.load()) / 1000.0f : 0.0f;
                const float clientRenMs = haveClientStats
                    ? static_cast<float>(m_clientRenderUs.load()) / 1000.0f : 0.0f;

                const float rttMs = m_network->GetMeasuredRttMs();
                const uint32_t totalNacks = m_network->GetNackRetransmitCount();
                const uint32_t nacksDelta = (totalNacks >= m_lastNackTotal) ? (totalNacks - m_lastNackTotal) : 0u;
                m_lastNackTotal = totalNacks;

                const uint32_t totalTxCongest = m_network->GetTxCongestionCount();
                const uint32_t txCongestDelta = (totalTxCongest >= m_lastTxCongestTotal)
                    ? (totalTxCongest - m_lastTxCongestTotal) : 0u;
                m_lastTxCongestTotal = totalTxCongest;

                if (rttMs > 0.2f && (m_baselineRttMs <= 0.1f || rttMs < m_baselineRttMs)) {
                    m_baselineRttMs = rttMs;
                } else if (m_baselineRttMs > 0.1f && rttMs > m_baselineRttMs && nacksDelta <= 2u && txCongestDelta == 0u) {
                    m_baselineRttMs += 0.05f;
                }

                if (m_encoder) {
                    const uint32_t dropped = haveClientStats ? m_clientDropped.load() : m_lastClientDropped;
                    const uint32_t droppedDelta = (dropped >= m_lastClientDropped) ? (dropped - m_lastClientDropped) : 0u;
                    const float clientFps = haveClientStats ? (static_cast<float>(m_clientFpsX10.load()) / 10.0f) : 0.0f;
                    const float hostSendFps = encodedFrames / elapsedSec;
                    const AirScreenNetMedium curMedium = m_network->GetActiveMedium();

                    const bool rttSpiked = (rttMs > (std::max)(45.0f, m_baselineRttMs * 2.5f + 15.0f));
                    const bool severeCongestion = (txCongestDelta > 0u) ||
                        (rttMs > 85.0f) ||
                        (nacksDelta > 35u) ||
                        (haveClientStats && (droppedDelta >= 4u || queueDepth >= 4u));
                    const bool moderateCongestion = !severeCongestion && (
                        rttSpiked ||
                        (nacksDelta > 12u) ||
                        (haveClientStats && (droppedDelta >= 2u ||
                            (hostSendFps >= 30.0f && m_clientFpsX10.load() > 0 && clientFps < 22.0f))));

                    if (severeCongestion || moderateCongestion) {
                        m_goodWindows = 0;
                        m_badWindows++;
                        const uint64_t cooldownMs = severeCongestion ? 1000ull : 1500ull;
                        if (nowMs - m_lastAdaptMs >= cooldownMs && (severeCongestion || m_badWindows >= 2)) {
                            const uint32_t minFloor = (curMedium == AS_NET_WIFI_24G) ? 2500u : 4000u;
                            const uint32_t floorKbps = (std::min)(m_bitrateCeilingKbps, minFloor);
                            const uint32_t cutDiv = severeCongestion ? 4u : 6u; // -25% severe, -16% moderate
                            const uint32_t stepDown = (std::max)(400u, m_targetBitrateKbps / cutDiv);
                            const uint32_t reduced = (m_targetBitrateKbps > stepDown + floorKbps)
                                ? (m_targetBitrateKbps - stepDown)
                                : floorKbps;
                            if (reduced < m_targetBitrateKbps) {
                                m_targetBitrateKbps = reduced;
                                m_encoder->SetDynamicBitrate(reduced);
                                AS_LOG_WARN("HostSession",
                                            "Congestion control (rtt=%.1fms nacks=%u tx_stall=%u q=%u drop+=%u): bitrate -> %u kbps",
                                            rttMs, nacksDelta, txCongestDelta, queueDepth, droppedDelta, reduced);
                            }
                            m_lastAdaptMs = nowMs;
                            m_badWindows = 0;
                        }
                        if (rttMs > 80.0f || txCongestDelta > 0u || nacksDelta > 30u || m_targetBitrateKbps <= 4500u) {
                            if (!m_congestedFps.exchange(true)) {
                                AS_LOG_WARN("HostSession", "Enabling 30 FPS congestion relief to drain Wi-Fi AP bufferbloat (rtt=%.1fms)", rttMs);
                            }
                        }
                    } else {
                        m_badWindows = 0;
                        m_goodWindows++;
                        if (m_congestedFps.load() && m_goodWindows >= 4 && rttMs < 40.0f && m_targetBitrateKbps >= 4500u) {
                            m_congestedFps.store(false);
                            AS_LOG_INFO("HostSession", "Restoring 60 FPS target after Wi-Fi queue drained (rtt=%.1fms)", rttMs);
                        }
                        if (m_goodWindows >= 6 && m_targetBitrateKbps < m_bitrateCeilingKbps &&
                            nowMs - m_lastAdaptMs >= 3000 && rttMs <= 38.0f && nacksDelta <= 4u) {
                            const uint32_t stepUp = (std::max)(500u, m_targetBitrateKbps / 10u);
                            const uint32_t raised = (std::min)(m_bitrateCeilingKbps, m_targetBitrateKbps + stepUp);
                            if (raised > m_targetBitrateKbps) {
                                m_targetBitrateKbps = raised;
                                m_encoder->SetDynamicBitrate(raised);
                            }
                            m_lastAdaptMs = nowMs;
                        }
                    }
                    if (haveClientStats) {
                        m_lastClientDropped = dropped;
                    }
                }

                AirScreenTelemetry tel = {};
                tel.active_width = m_activeMode.width;
                tel.active_height = m_activeMode.height;
                tel.capture_fps = capturedFrames / elapsedSec;
                tel.encode_fps = encodedFrames / elapsedSec;
                tel.render_fps = haveClientStats
                    ? static_cast<float>(m_clientFpsX10.load()) / 10.0f : tel.encode_fps;
                tel.capture_time_ms = avgCapMs;
                tel.encode_time_ms = avgEncMs;
                tel.network_rtt_ms = rttMs;
                tel.decode_time_ms = clientDecMs;
                tel.render_time_ms = clientRenMs;
                tel.estimated_e2e_ms = tel.capture_time_ms + tel.encode_time_ms +
                    (tel.network_rtt_ms * 0.5f) + clientDecMs + clientRenMs +
                    static_cast<float>(queueDepth) * (1000.0f / static_cast<float>(targetFps));
                tel.bitrate_kbps = static_cast<uint32_t>((encodedBytesWindow * 8.0f) / (elapsedSec * 1000.0f));
                tel.nack_sent_count = totalNacks;
                tel.pli_idr_count = m_pliCount.load();
                tel.active_medium = m_network->GetActiveMedium();
                AS_LOG_INFO("HostSession", "stream window: cap_ok=%u cap_miss=%u sent=%u cap=%.1fms enc=%.1fms rtt=%.2fms nack=%u (+%u) kbps=%u fps=%u",
                            capOkWindow, capMissWindow, encodedFrames, tel.capture_time_ms, tel.encode_time_ms,
                            tel.network_rtt_ms, tel.nack_sent_count, nacksDelta, m_targetBitrateKbps,
                            m_congestedFps.load() ? 30u : targetFps);
                capOkWindow = 0;
                capMissWindow = 0;
                strncpy_s(tel.active_peer_ip, m_peerIp.c_str(), _TRUNCATE);
                strncpy_s(tel.gpu_encoder_name, m_encoderName.c_str(), _TRUNCATE);

                if (m_onTelemetry) {
                    m_onTelemetry(&tel);
                }

                lastStatTickMs = nowMs;
                capturedFrames = 0;
                encodedFrames = 0;
                encodedBytesWindow = 0;
            }
        }

        if (hHiResTimer) CloseHandle(hHiResTimer);
        if (hMmcss) AvRevertMmThreadCharacteristics(hMmcss);
    }

    std::unique_ptr<IVirtualDisplayDriver> m_driver;
    std::unique_ptr<IVirtualDisplayDriver> m_mockDriver;
    std::unique_ptr<IDesktopCapturer> m_capturer;
    std::unique_ptr<IVideoEncoder> m_encoder;
    std::unique_ptr<INetworkEngine> m_network;

    VirtualDisplayHandle m_vddHandle;
    int32_t m_virtualRectX = 0;
    int32_t m_virtualRectY = 0;
    uint32_t m_virtualRectW = 0;
    uint32_t m_virtualRectH = 0;
    bool m_lastCursorVisibleSent = false;
    int32_t m_lastCursorXSent = -1;
    int32_t m_lastCursorYSent = -1;
    AirScreenDisplayMode m_activeMode = { 1800, 1200, 60, 150, AS_POS_RIGHT };
    uint32_t m_targetBitrateKbps = 15000;
    std::string m_peerIp;
    std::string m_encoderName;

    std::atomic<bool> m_streaming{false};
    std::atomic<bool> m_kmShareActive{false};
    AirScreenWorkMode m_workMode = AS_MODE_EXTEND;
    std::unique_ptr<airscreen::input::KmShareHostEngine> m_kmHost;
    float m_kmSensitivity = 1.0f;
    int32_t m_kmEdgeThresholdPx = 24;
    std::thread m_mouseShareTelemetryThread;
    std::atomic<bool> m_forceNextIdr{true};
    std::atomic<uint32_t> m_pliCount{0};
    std::atomic<uint64_t> m_lastIdrRequestMs{0};
    uint32_t m_encodeErrLogCount = 0;
    std::thread m_streamThread;
    std::thread m_cursorThread;

    // Receiver feedback (PKT_CLIENT_STATS) -> real latency display + adaptive bitrate
    std::atomic<bool>     m_clientStatsSeen{false};
    std::atomic<uint64_t> m_clientStatsAtMs{0};
    std::atomic<uint32_t> m_clientFpsX10{0};
    std::atomic<uint32_t> m_clientDecodeUs{0};
    std::atomic<uint32_t> m_clientRenderUs{0};
    std::atomic<uint32_t> m_clientDropped{0};
    std::atomic<uint32_t> m_clientQueueDepth{0};
    std::atomic<uint32_t> m_skipFramesBudget{0};
    uint32_t m_lastClientDropped = 0;
    uint32_t m_badWindows = 0;
    uint32_t m_goodWindows = 0;
    uint32_t m_lastNackTotal = 0;
    uint32_t m_lastTxCongestTotal = 0;
    float m_baselineRttMs = 0.0f;
    std::atomic<bool> m_congestedFps{false};
    uint64_t m_lastAdaptMs = 0;
    uint32_t m_bitrateCeilingKbps = 15000;

    // Asynchronous display reconfiguration
    std::recursive_mutex   m_lifecycleMutex;
    std::mutex              m_reqMutex;
    std::condition_variable m_reqCv;
    bool                    m_hasPending = false;
    AirScreenDisplayMode    m_pendingMode = {};
    uint32_t                m_pendingBitrate = 0;
    std::atomic<bool>       m_reconfigStop{false};
    std::thread             m_reconfigThread;

    AsOnDeviceDiscoveredCallback m_onDiscovered = nullptr;
    AsOnSessionStateChangedCallback m_onStateChanged = nullptr;
    AsOnTelemetryUpdatedCallback m_onTelemetry = nullptr;
};

HostSessionController& GetHostController() {
    static HostSessionController instance;
    return instance;
}

} // namespace airscreen::core
#endif

#ifdef _WIN32
extern "C" {

AS_API AirScreenError __stdcall AirScreen_HostStartDiscovery(
    AsOnDeviceDiscoveredCallback on_discovered,
    AsOnSessionStateChangedCallback on_state_changed,
    AsOnTelemetryUpdatedCallback on_telemetry)
{
    return airscreen::core::GetHostController().StartDiscovery(on_discovered, on_state_changed, on_telemetry);
}

AS_API AirScreenError __stdcall AirScreen_HostStartExtendSession(
    const char* target_ip_utf8,
    uint16_t target_port,
    const AirScreenDisplayMode* desired_mode,
    uint32_t target_bitrate_kbps)
{
    if (!target_ip_utf8 || !desired_mode) return AS_ERR_INVALID_ARG;
    return airscreen::core::GetHostController().StartExtendSession(
        target_ip_utf8, target_port, *desired_mode, target_bitrate_kbps);
}

AS_API AirScreenError __stdcall AirScreen_HostStartSession(
    const char* target_ip_utf8,
    uint16_t target_port,
    const AirScreenDisplayMode* desired_mode,
    uint32_t target_bitrate_kbps,
    int32_t work_mode)
{
    if (!target_ip_utf8 || !desired_mode) return AS_ERR_INVALID_ARG;
    const AirScreenWorkMode wm = (work_mode >= 0 && work_mode <= 2)
        ? static_cast<AirScreenWorkMode>(work_mode)
        : AS_MODE_EXTEND;
    return airscreen::core::GetHostController().StartSession(
        target_ip_utf8, target_port, *desired_mode, target_bitrate_kbps, wm);
}

AS_API AirScreenError __stdcall AirScreen_HostRecallCursorFromRemote(void) {
    return airscreen::core::GetHostController().RecallCursorFromRemote();
}

AS_API AirScreenError __stdcall AirScreen_HostConfigureKmShare(float sensitivity, int32_t edge_threshold_px) {
    return airscreen::core::GetHostController().ConfigureKmShare(sensitivity, edge_threshold_px);
}

AS_API AirScreenError __stdcall AirScreen_HostUpdateDisplayMode(
    const AirScreenDisplayMode* new_mode,
    uint32_t new_bitrate_kbps)
{
    if (!new_mode) return AS_ERR_INVALID_ARG;
    return airscreen::core::GetHostController().UpdateDisplayMode(*new_mode, new_bitrate_kbps);
}

AS_API AirScreenError __stdcall AirScreen_HostSetTopology(int32_t extend_mode) {
    return airscreen::core::GetHostController().SetDesktopTopology(extend_mode != 0);
}

AS_API AirScreenError __stdcall AirScreen_HostStopSession(void) {
    airscreen::core::GetHostController().StopSession();
    return AS_OK;
}

} // extern "C"
#endif
