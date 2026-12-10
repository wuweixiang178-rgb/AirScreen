#include "airscreen_core_capi.h"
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
#include <deque>
#include <vector>

namespace airscreen::media {
extern std::unique_ptr<IClientVideoPipeline> CreateSurfaceGoClientVideoPipeline();
}

namespace airscreen::net {
extern std::unique_ptr<INetworkEngine> CreateWinsockNetworkEngine();
}

namespace airscreen::core {

using namespace airscreen::media;
using namespace airscreen::net;

class ClientSessionController : public IClientNetworkCallbacks {
public:
    ClientSessionController() {
        m_network = CreateWinsockNetworkEngine();
    }

    ~ClientSessionController() override {
        StopListening();
    }

    AirScreenError StartListening(
        const std::string& custom_device_name,
        uint16_t listen_port,
        void* render_hwnd,
        AsOnSessionStateChangedCallback on_state_changed,
        AsOnTelemetryUpdatedCallback on_telemetry)
    {
        StopListening();
        m_onStateChanged = on_state_changed;
        m_onTelemetry = on_telemetry;
        m_renderHwnd = static_cast<HWND>(render_hwnd);

        SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);

        const uint32_t rawW = static_cast<uint32_t>(GetSystemMetrics(SM_CXSCREEN));
        const uint32_t rawH = static_cast<uint32_t>(GetSystemMetrics(SM_CYSCREEN));
        const uint32_t nativeW = (rawW >= 320u && rawW <= 7680u) ? rawW : 1920u;
        const uint32_t nativeH = (rawH >= 240u && rawH <= 4320u) ? rawH : 1080u;
        m_streamWidth = nativeW;
        m_streamHeight = nativeH;

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto pipe = std::shared_ptr<IClientVideoPipeline>(CreateSurfaceGoClientVideoPipeline());
            if (m_renderHwnd) {
                pipe->Initialize(m_renderHwnd, nativeW, nativeH, &m_decoderName);
            }
            std::lock_guard<std::mutex> ptrLock(m_pipelinePtrMutex);
            m_videoPipeline = std::move(pipe);
        }

        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            m_queue.clear();
            m_queueDepth.store(0);
            m_decodeStop.store(false);
            m_hasAcceptedFrame = false;
            m_lastAcceptedFrameId = 0;
        }
        m_awaitingKeyframe.store(true);
        m_reportedConnected.store(false);
        m_pendingReconfig.store(false);
        m_pendingReconfigW.store(0);
        m_pendingReconfigH.store(0);
        m_droppedFrames.store(0);
        m_droppedAwaitingKeyframe.store(0);
        m_assembledWindow.store(0);
        m_decodeThread = std::thread([this] { DecodeLoop(); });

        DiscoveredPeer selfInfo = {};
        selfInfo.device_name = custom_device_name.empty() ? "Windows-副屏" : custom_device_name;
        selfInfo.native_width = nativeW;
        selfInfo.native_height = nativeH;
        selfInfo.native_refresh_hz = 60;
        selfInfo.recommended_dpi = (nativeW >= 2400u) ? 150u : 100u;
        selfInfo.control_port = listen_port > 0 ? listen_port : 47890;

        m_lastStatMs = util::NowMillis();
        m_activeWorkMode.store(AS_MODE_EXTEND);
        m_kmClient.Configure([this](const AirScreenInputPacket& pkt, bool redundant) {
            m_network->SendInputPacket(pkt, redundant);
        });
        AirScreenError err = m_network->StartClientEngine(selfInfo, this);
        if (err == AS_OK && m_onStateChanged) {
            m_onStateChanged(1, 0, "正在广播副屏并等待主机连接...");
        }
        return err;
    }

    void SetRenderHwnd(HWND hwnd) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_renderHwnd = hwnd;
        if (m_videoPipeline && m_renderHwnd) {
            m_videoPipeline->Initialize(m_renderHwnd, m_streamWidth, m_streamHeight, &m_decoderName);
        }
    }

    void StopListening() {
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            m_decodeStop.store(true);
        }
        m_queueCv.notify_all();
        if (m_decodeThread.joinable()) m_decodeThread.join();
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            m_queue.clear();
            m_queueDepth.store(0);
            m_hasAcceptedFrame = false;
        }

        m_kmClient.Shutdown();
        m_network->Stop();
        std::shared_ptr<IClientVideoPipeline> oldPipe;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            std::lock_guard<std::mutex> ptrLock(m_pipelinePtrMutex);
            oldPipe = std::move(m_videoPipeline);
        }
        if (oldPipe) {
            oldPipe->Shutdown();
            oldPipe.reset();
        }
        SetThreadExecutionState(ES_CONTINUOUS);
        if (m_onStateChanged) {
            m_onStateChanged(0, 0, "接收端已停止监听");
        }
    }

    // IClientNetworkCallbacks
    void OnHostConnected(const std::string& host_name, const AirScreenDisplayMode& stream_mode) override {
        OnHostConnectedWithMode(host_name, stream_mode, AS_MODE_EXTEND);
    }

    void OnHostConnectedWithMode(const std::string& host_name,
                                 const AirScreenDisplayMode& stream_mode,
                                 AirScreenWorkMode work_mode) override
    {
        m_activeWorkMode.store(work_mode);
        if (work_mode != AS_MODE_MOUSE_SHARE) {
            m_kmClient.Shutdown();
        }
        {
            std::lock_guard<std::mutex> qLock(m_queueMutex);
            m_queue.clear();
            m_queueDepth.store(0);
            m_hasAcceptedFrame = false;
            m_lastAcceptedFrameId = 0;
            m_awaitingKeyframe.store(work_mode != AS_MODE_MOUSE_SHARE);
        }
        if (work_mode == AS_MODE_MOUSE_SHARE) {
            if (m_onStateChanged) {
                std::string msg = "已连接主机键鼠共享 (" + host_name + ") — 可直接使用本机桌面";
                m_onStateChanged(5, 0, msg.c_str());
            }
            return;
        }
        if (stream_mode.width > 0 && stream_mode.height > 0) {
            m_streamWidth = stream_mode.width;
            m_streamHeight = stream_mode.height;
            m_pendingReconfigW.store(stream_mode.width);
            m_pendingReconfigH.store(stream_mode.height);
            m_pendingReconfig.store(true);
            m_queueCv.notify_one();
        }
        if (m_onStateChanged) {
            std::string msg = "已连接至主机: " + host_name;
            m_onStateChanged(2, 0, msg.c_str());
        }
    }

    void OnVideoFrameAssembled(
        uint32_t frame_id,
        bool is_keyframe,
        uint64_t capture_ts_us,
        const uint8_t* data,
        size_t size) override
    {
        m_assembledWindow.fetch_add(1);

        bool needIdrRequest = false;
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            if (m_decodeStop.load()) return;

            if (is_keyframe) {
                m_queue.clear();
                m_awaitingKeyframe.store(false);
                m_hasAcceptedFrame = true;
                m_lastAcceptedFrameId = frame_id;
            } else {
                const bool hasGap = !m_hasAcceptedFrame || (frame_id != m_lastAcceptedFrameId + 1);
                if (m_awaitingKeyframe.load() || hasGap) {
                    m_awaitingKeyframe.store(true);
                    m_droppedAwaitingKeyframe.fetch_add(1);
                    needIdrRequest = true;
                } else if (m_queue.size() >= kMaxQueuedFrames) {
                    m_queue.clear();
                    m_queueDepth.store(0);
                    m_droppedFrames.fetch_add(1);
                    m_awaitingKeyframe.store(true);
                    needIdrRequest = true;
                } else {
                    m_lastAcceptedFrameId = frame_id;
                }
            }

            if (!needIdrRequest) {
                QueuedFrame qf;
                qf.data.assign(data, data + size);
                qf.frame_id = frame_id;
                qf.keyframe = is_keyframe;
                qf.ts_us = capture_ts_us;
                m_queue.push_back(std::move(qf));
                m_queueDepth.store(static_cast<uint32_t>(m_queue.size()));
            }
        }

        if (needIdrRequest) {
            m_network->RequestKeyFrameFromHost();
            return;
        }

        m_queueCv.notify_one();
    }

    void OnCursorPacketReceived(const CursorPacket& cursor) override {
        static int cursorLogCount = 0;
        static bool cursorVisibleLogged = false;
        cursorLogCount++;
        if (cursorLogCount <= 3 || (cursor.visible && !cursorVisibleLogged) ||
            (cursorLogCount % 240) == 0) {
            if (cursor.visible) cursorVisibleLogged = true;
            AS_LOG_INFO("ClientSession", "cursor packet #%d visible=%d x=%d y=%d",
                        cursorLogCount, cursor.visible ? 1 : 0, cursor.x, cursor.y);
        }
        std::shared_ptr<IClientVideoPipeline> pipe;
        {
            std::lock_guard<std::mutex> ptrLock(m_pipelinePtrMutex);
            pipe = m_videoPipeline;
        }
        if (pipe) {
            pipe->UpdateHardwareCursor(cursor);
        }
    }

    void OnHostDisconnected(AirScreenError reason) override {
        if (m_onStateChanged) {
            m_onStateChanged(3, static_cast<int32_t>(reason), "主机连接已断开，等待重新连接...");
        }
    }

    void OnInputPacketFromHost(const AirScreenInputPacket& pkt) override {
        if (m_activeWorkMode.load() != AS_MODE_MOUSE_SHARE) {
            m_activeWorkMode.store(AS_MODE_MOUSE_SHARE);
            m_awaitingKeyframe.store(false);
            if (m_onStateChanged) {
                m_onStateChanged(5, 0, "已连接主机键鼠共享 — 可直接使用本机桌面");
            }
        }
        m_kmClient.OnPacketFromHost(pkt);
    }

private:
    static constexpr size_t kMaxQueuedFrames = 6;

    struct QueuedFrame {
        std::vector<uint8_t> data;
        uint32_t frame_id = 0;
        bool     keyframe = false;
        uint64_t ts_us = 0;
    };

    void MaybePublishPeriodicStats() {
        const uint64_t nowMs = util::NowMillis();
        if (nowMs - m_lastStatMs < 500) return;

        if (m_awaitingKeyframe.load() && m_reportedConnected.load()) {
            m_network->RequestKeyFrameFromHost();
        }

        const float elapsedSec = static_cast<float>(nowMs - m_lastStatMs) / 1000.0f;
        const float fps = elapsedSec > 0.0f ? static_cast<float>(m_renderedFrames) / elapsedSec : 0.0f;
        const uint32_t qDepth = m_queueDepth.load();
        const uint32_t dropQ = m_droppedFrames.load();
        const uint32_t dropWaitIdr = m_droppedAwaitingKeyframe.load();
        const uint32_t assembled = m_assembledWindow.exchange(0);

        AirScreenTelemetry tel = {};
        tel.active_width = m_streamWidth;
        tel.active_height = m_streamHeight;
        tel.render_fps = fps;
        tel.decode_time_ms = m_avgDecodeMs;
        tel.render_time_ms = m_avgRenderMs;
        tel.estimated_e2e_ms = m_avgDecodeMs + m_avgRenderMs +
                               static_cast<float>(qDepth) * (1000.0f / 60.0f);
        tel.bitrate_kbps = elapsedSec > 0.0f
            ? static_cast<uint32_t>((m_receivedBytes * 8.0f) / (elapsedSec * 1000.0f))
            : 0u;
        strncpy_s(tel.gpu_encoder_name, m_decoderName.c_str(), _TRUNCATE);

        if (m_onTelemetry) {
            m_onTelemetry(&tel);
        }

        if (m_reportedConnected.load() || assembled > 0) {
            m_network->SendClientStats(
                static_cast<uint32_t>(fps * 10.0f + 0.5f),
                static_cast<uint32_t>(m_avgDecodeMs * 1000.0f + 0.5f),
                static_cast<uint32_t>(m_avgRenderMs * 1000.0f + 0.5f),
                dropQ + dropWaitIdr,
                qDepth);

            AS_LOG_INFO("ClientSession",
                        "client window: rx=%u rendered=%u fps=%.1f dec=%.2fms ren=%.2fms q=%u drop_q=%u drop_idr=%u wait_idr=%d",
                        assembled, m_renderedFrames, fps, m_avgDecodeMs, m_avgRenderMs,
                        qDepth, dropQ, dropWaitIdr, m_awaitingKeyframe.load() ? 1 : 0);
        }

        m_lastStatMs = nowMs;
        m_renderedFrames = 0;
        m_receivedBytes = 0;
    }

    void DecodeLoop() {
        DWORD taskIdx = 0;
        HANDLE hMmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIdx);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

        for (;;) {
            QueuedFrame f;
            bool haveFrame = false;
            bool skipPresent = false;
            {
                std::unique_lock<std::mutex> lock(m_queueMutex);
                m_queueCv.wait_for(lock, std::chrono::milliseconds(16), [this] {
                    return m_decodeStop.load() || m_pendingReconfig.load() || !m_queue.empty();
                });
                if (m_decodeStop.load()) break;
                if (!m_queue.empty()) {
                    f = std::move(m_queue.front());
                    m_queue.pop_front();
                    // If a newer frame has already arrived in m_queue, decode `f` into the H.264 DPB
                    // (~0.7ms) to preserve reference integrity without wasting 10-15ms on Present1!
                    skipPresent = !m_queue.empty();
                    m_queueDepth.store(static_cast<uint32_t>(m_queue.size()));
                    haveFrame = true;
                }
            }

            if (m_pendingReconfig.exchange(false)) {
                const uint32_t rw = m_pendingReconfigW.load();
                const uint32_t rh = m_pendingReconfigH.load();
                if (rw > 0 && rh > 0) {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (m_videoPipeline) {
                        m_videoPipeline->ReconfigureStream(rw, rh);
                    }
                }
            }

            if (!haveFrame) {
                MaybePublishPeriodicStats();
                continue;
            }

            float decMs = 0.0f, renMs = 0.0f;
            bool ok = false;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_videoPipeline) {
                    ok = m_videoPipeline->DecodeAndPresentFrame(
                             f.data.data(), f.data.size(), f.ts_us, &decMs, &renMs, skipPresent) == AS_OK;
                }
            }

            if (!ok) {
                m_awaitingKeyframe.store(true);
                m_network->RequestKeyFrameFromHost();
                MaybePublishPeriodicStats();
                continue;
            }

            if (!m_reportedConnected.exchange(true) && m_onStateChanged) {
                m_onStateChanged(2, 0, "已接收主机画面，正在硬件解码并渲染");
            }

            m_renderedFrames++;
            m_receivedBytes += f.data.size();
            m_avgDecodeMs = 0.8f * m_avgDecodeMs + 0.2f * decMs;
            if (!skipPresent) {
                m_avgRenderMs = 0.8f * m_avgRenderMs + 0.2f * renMs;
            }

            MaybePublishPeriodicStats();
        }

        if (hMmcss) AvRevertMmThreadCharacteristics(hMmcss);
    }

    std::mutex m_mutex;
    std::mutex m_pipelinePtrMutex;
    HWND m_renderHwnd = nullptr;
    uint32_t m_streamWidth = 1920;
    uint32_t m_streamHeight = 1080;
    std::string m_decoderName = "Hardware D3D11VA Decoder";

    std::shared_ptr<IClientVideoPipeline> m_videoPipeline;
    std::unique_ptr<INetworkEngine> m_network;
    airscreen::input::KmShareClientEngine m_kmClient;
    std::atomic<AirScreenWorkMode> m_activeWorkMode{AS_MODE_EXTEND};

    std::mutex m_queueMutex;
    std::condition_variable m_queueCv;
    std::deque<QueuedFrame> m_queue;
    std::atomic<bool> m_decodeStop{true};
    std::atomic<uint32_t> m_queueDepth{0};
    std::atomic<uint32_t> m_droppedFrames{0};
    std::thread m_decodeThread;

    std::atomic<bool> m_reportedConnected{false};
    std::atomic<bool> m_awaitingKeyframe{true};
    std::atomic<bool> m_pendingReconfig{false};
    std::atomic<uint32_t> m_pendingReconfigW{0};
    std::atomic<uint32_t> m_pendingReconfigH{0};
    uint32_t m_lastAcceptedFrameId = 0;
    bool m_hasAcceptedFrame = false;
    std::atomic<uint32_t> m_droppedAwaitingKeyframe{0};
    std::atomic<uint32_t> m_assembledWindow{0};

    uint64_t m_lastStatMs = 0;
    uint32_t m_renderedFrames = 0;
    uint64_t m_receivedBytes = 0;
    float m_avgDecodeMs = 1.9f;
    float m_avgRenderMs = 1.0f;

    AsOnSessionStateChangedCallback m_onStateChanged = nullptr;
    AsOnTelemetryUpdatedCallback m_onTelemetry = nullptr;
};

ClientSessionController& GetClientController() {
    static ClientSessionController instance;
    return instance;
}

} // namespace airscreen::core
#endif

#ifdef _WIN32
extern "C" {

AS_API AirScreenError __stdcall AirScreen_ClientStartListening(
    const char* custom_device_name_utf8,
    uint16_t listen_port,
    void* render_hwnd,
    AsOnSessionStateChangedCallback on_state_changed,
    AsOnTelemetryUpdatedCallback on_telemetry)
{
    return airscreen::core::GetClientController().StartListening(
        custom_device_name_utf8 ? custom_device_name_utf8 : "Windows-副屏",
        listen_port,
        render_hwnd,
        on_state_changed,
        on_telemetry);
}

AS_API AirScreenError __stdcall AirScreen_ClientSetFullscreen(bool /*fullscreen*/) {
    return AS_OK;
}

AS_API AirScreenError __stdcall AirScreen_ClientToggleStatsOverlay(bool /*show_overlay*/) {
    return AS_OK;
}

AS_API AirScreenError __stdcall AirScreen_ClientStopListening(void) {
    airscreen::core::GetClientController().StopListening();
    return AS_OK;
}

} // extern "C"
#endif
