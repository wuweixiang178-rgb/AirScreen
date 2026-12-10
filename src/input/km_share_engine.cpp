#include "airscreen_input_share.h"
#include "airscreen_utils.h"

#ifdef _WIN32
#include <algorithm>
#include <cstring>

namespace airscreen::input {

namespace {

std::atomic<KmShareHostEngine*> g_activeHostHookOwner{nullptr};

uint32_t MapMouseDownFlag(WPARAM wParam, const MSLLHOOKSTRUCT* ms) noexcept {
    switch (wParam) {
        case WM_LBUTTONDOWN: return AS_BTN_LEFT_DOWN;
        case WM_LBUTTONUP:   return AS_BTN_LEFT_UP;
        case WM_RBUTTONDOWN: return AS_BTN_RIGHT_DOWN;
        case WM_RBUTTONUP:   return AS_BTN_RIGHT_UP;
        case WM_MBUTTONDOWN: return AS_BTN_MIDDLE_DOWN;
        case WM_MBUTTONUP:   return AS_BTN_MIDDLE_UP;
        case WM_XBUTTONDOWN: {
            const WORD xb = HIWORD(ms->mouseData);
            if (xb == XBUTTON1) return AS_BTN_X1_DOWN;
            if (xb == XBUTTON2) return AS_BTN_X2_DOWN;
            return 0;
        }
        case WM_XBUTTONUP: {
            const WORD xb = HIWORD(ms->mouseData);
            if (xb == XBUTTON1) return AS_BTN_X1_UP;
            if (xb == XBUTTON2) return AS_BTN_X2_UP;
            return 0;
        }
        default: return 0;
    }
}

} // namespace

// ============================================================================
// KmShareHostEngine
// ============================================================================

KmShareHostEngine::KmShareHostEngine() = default;

KmShareHostEngine::~KmShareHostEngine() {
    Stop();
}

bool KmShareHostEngine::Start(
    AirScreenDisplayPosition remote_edge,
    InputSendCallback send_cb,
    FocusChangedCallback focus_cb)
{
    Stop();
    m_sendCb = std::move(send_cb);
    m_focusCb = std::move(focus_cb);
    m_remoteEdge.store(remote_edge, std::memory_order_release);
    m_remoteActive.store(false, std::memory_order_release);
    m_edgePushCount = 0;
    m_fracDx = 0.0f;
    m_fracDy = 0.0f;
    m_lastReturnMs = 0;
    m_lastAnchorResetMs = 0;
    m_lastHeartbeatPongMs.store(0, std::memory_order_release);
    m_lastHeartbeatSentMs = 0;
    m_returnDedup.Reset();
    std::memset(m_localDownKeys, 0, sizeof(m_localDownKeys));
    std::memset(m_remoteDownKeys, 0, sizeof(m_remoteDownKeys));
    m_head.store(0, std::memory_order_release);
    m_tail.store(0, std::memory_order_release);

    UpdateDesktopBounds();

    m_txEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    m_running.store(true, std::memory_order_release);
    m_senderThread = std::thread([this]() { SenderThreadMain(); });
    m_hookThread = std::thread([this]() { HookThreadMain(); });

    AS_LOG_INFO("KmShareHost", "Mouse without Borders host started (edge=%d, desktop=(%d,%d) %dx%d)",
                static_cast<int>(remote_edge),
                m_hostDesktop.left, m_hostDesktop.top,
                m_hostDesktop.width, m_hostDesktop.height);
    return true;
}

void KmShareHostEngine::Stop() {
    if (!m_running.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    if (m_remoteActive.load(std::memory_order_acquire)) {
        TransitionToLocal(/*sendLeavePacket=*/true, /*repositionCursor=*/false, 0);
    }

    if (m_hookThreadId != 0) {
        PostThreadMessageW(m_hookThreadId, WM_QUIT, 0, 0);
    }
    if (m_txEvent) {
        SetEvent(m_txEvent);
    }
    if (m_hookThread.joinable()) {
        m_hookThread.join();
    }
    if (m_senderThread.joinable()) {
        m_senderThread.join();
    }
    if (m_txEvent) {
        CloseHandle(m_txEvent);
        m_txEvent = nullptr;
    }
    m_hookThreadId = 0;
}

void KmShareHostEngine::ConfigureTuning(float sensitivity, int32_t edge_threshold_px) noexcept {
    if (sensitivity < 0.3f) sensitivity = 0.3f;
    if (sensitivity > 3.0f) sensitivity = 3.0f;
    if (edge_threshold_px < 4) edge_threshold_px = 4;
    if (edge_threshold_px > 120) edge_threshold_px = 120;
    m_sensitivityX100.store(static_cast<int32_t>(sensitivity * 100.0f + 0.5f), std::memory_order_release);
    m_edgeThresholdPx.store(edge_threshold_px, std::memory_order_release);
}

void KmShareHostEngine::UpdateRemoteEdge(AirScreenDisplayPosition new_edge) noexcept {
    m_remoteEdge.store(new_edge, std::memory_order_release);
}

void KmShareHostEngine::ForceReturnToLocal(bool notify_remote) {
    if (!m_remoteActive.load(std::memory_order_acquire)) return;
    TransitionToLocal(notify_remote, /*repositionCursor=*/true, 32768u);
}

void KmShareHostEngine::UpdateDesktopBounds() {
    m_hostDesktop.left = GetSystemMetrics(SM_XVIRTUALSCREEN);
    m_hostDesktop.top = GetSystemMetrics(SM_YVIRTUALSCREEN);
    m_hostDesktop.width = (std::max)(1, GetSystemMetrics(SM_CXVIRTUALSCREEN));
    m_hostDesktop.height = (std::max)(1, GetSystemMetrics(SM_CYVIRTUALSCREEN));

    POINT origin = { 0, 0 };
    HMONITOR mon = MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    if (mon && GetMonitorInfoW(mon, &mi)) {
        m_primaryRect.left = mi.rcMonitor.left;
        m_primaryRect.top = mi.rcMonitor.top;
        m_primaryRect.width = (std::max)(1L, mi.rcMonitor.right - mi.rcMonitor.left);
        m_primaryRect.height = (std::max)(1L, mi.rcMonitor.bottom - mi.rcMonitor.top);
    } else {
        m_primaryRect = m_hostDesktop;
    }
    m_anchorX = m_primaryRect.left + m_primaryRect.width / 2;
    m_anchorY = m_primaryRect.top + m_primaryRect.height / 2;
}

bool KmShareHostEngine::EnqueuePacket(const AirScreenInputPacket& pkt, bool redundant) noexcept {
    const size_t head = m_head.load(std::memory_order_relaxed);
    const size_t next = (head + 1) % kRingSize;
    if (next == m_tail.load(std::memory_order_acquire)) {
        return false;
    }
    m_ring[head].pkt = pkt;
    m_ring[head].redundant = redundant;
    m_head.store(next, std::memory_order_release);
    if (m_txEvent) {
        SetEvent(m_txEvent);
    }
    return true;
}

void KmShareHostEngine::TransitionToRemote(uint32_t normQ16) {
    std::lock_guard<std::mutex> lock(m_stateMutex);
    if (m_remoteActive.load(std::memory_order_acquire)) return;

    UpdateDesktopBounds();
    m_edgePushCount = 0;
    m_fracDx = 0.0f;
    m_fracDy = 0.0f;
    m_lastAnchorResetMs = util::NowMillis();
    m_lastHeartbeatPongMs.store(m_lastAnchorResetMs, std::memory_order_release);
    m_lastHeartbeatSentMs = m_lastAnchorResetMs;
    m_remoteActive.store(true, std::memory_order_release);

    SetCursorPos(m_anchorX, m_anchorY);

    AirScreenInputPacket enterPkt = {};
    enterPkt.magic = AIRSCREEN_UDP_MAGIC;
    enterPkt.pkt_type = PKT_INPUT_EVENT;
    enterPkt.input_kind = AS_INPUT_ENTER_REMOTE;
    enterPkt.seq_num = m_seqGen.fetch_add(1, std::memory_order_relaxed);
    enterPkt.param1 = static_cast<int32_t>(normQ16);
    enterPkt.param2 = m_edgeThresholdPx.load(std::memory_order_acquire);
    enterPkt.flags = static_cast<uint32_t>(m_remoteEdge.load(std::memory_order_acquire));
    enterPkt.timestamp_us = static_cast<uint32_t>(util::NowMicros() & 0xFFFFFFFFULL);
    EnqueuePacket(enterPkt, /*redundant=*/true);

    if (m_focusCb) {
        m_focusCb(true);
    }
}

void KmShareHostEngine::TransitionToLocal(bool sendLeavePacket, bool repositionCursor, uint32_t returnNormQ16) {
    std::lock_guard<std::mutex> lock(m_stateMutex);
    if (!m_remoteActive.exchange(false, std::memory_order_acq_rel)) return;

    m_edgePushCount = 0;
    m_fracDx = 0.0f;
    m_fracDy = 0.0f;
    m_lastReturnMs = util::NowMillis();
    std::memset(m_remoteDownKeys, 0, sizeof(m_remoteDownKeys));

    if (sendLeavePacket) {
        AirScreenInputPacket leavePkt = {};
        leavePkt.magic = AIRSCREEN_UDP_MAGIC;
        leavePkt.pkt_type = PKT_INPUT_EVENT;
        leavePkt.input_kind = AS_INPUT_LEAVE_REMOTE;
        leavePkt.seq_num = m_seqGen.fetch_add(1, std::memory_order_relaxed);
        leavePkt.timestamp_us = static_cast<uint32_t>(util::NowMicros() & 0xFFFFFFFFULL);
        EnqueuePacket(leavePkt, /*redundant=*/true);
    }

    if (repositionCursor) {
        UpdateDesktopBounds();
        int32_t retX = m_anchorX;
        int32_t retY = m_anchorY;
        ComputeHostReturnPoint(
            m_remoteEdge.load(std::memory_order_acquire),
            returnNormQ16,
            m_hostDesktop,
            &retX,
            &retY);
        SetCursorPos(retX, retY);
    }

    if (m_focusCb) {
        m_focusCb(false);
    }
}

void KmShareHostEngine::OnPacketFromClient(const AirScreenInputPacket& pkt) {
    if (pkt.magic != AIRSCREEN_UDP_MAGIC || pkt.pkt_type != PKT_INPUT_EVENT) return;

    if (pkt.input_kind == AS_INPUT_HEARTBEAT && pkt.flags == 1) {
        m_lastHeartbeatPongMs.store(util::NowMillis(), std::memory_order_release);
        return;
    }

    if (pkt.input_kind == AS_INPUT_RETURN_HOST) {
        if (!m_returnDedup.Accept(pkt.seq_num)) return;
        TransitionToLocal(/*sendLeavePacket=*/false, /*repositionCursor=*/true,
                          static_cast<uint32_t>(pkt.param1));
    }
}

LRESULT CALLBACK KmShareHostEngine::LowLevelMouseProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION) {
        KmShareHostEngine* owner = g_activeHostHookOwner.load(std::memory_order_acquire);
        if (owner && lParam != 0) {
            return owner->HandleMouseHook(wParam, reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam));
        }
    }
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

LRESULT CALLBACK KmShareHostEngine::LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION) {
        KmShareHostEngine* owner = g_activeHostHookOwner.load(std::memory_order_acquire);
        if (owner && lParam != 0) {
            return owner->HandleKeyboardHook(wParam, reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam));
        }
    }
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

LRESULT KmShareHostEngine::HandleMouseHook(WPARAM wParam, const MSLLHOOKSTRUCT* ms) {
    if (!m_running.load(std::memory_order_acquire)) {
        return CallNextHookEx(nullptr, HC_ACTION, wParam, reinterpret_cast<LPARAM>(ms));
    }

    if ((ms->flags & LLMHF_INJECTED) != 0) {
        return CallNextHookEx(nullptr, HC_ACTION, wParam, reinterpret_cast<LPARAM>(ms));
    }

    if (!m_remoteActive.load(std::memory_order_acquire)) {
        if (wParam == WM_MOUSEMOVE) {
            const uint64_t nowMs = util::NowMillis();
            if (nowMs - m_lastReturnMs < 150ull) {
                return CallNextHookEx(nullptr, HC_ACTION, wParam, reinterpret_cast<LPARAM>(ms));
            }
            UpdateDesktopBounds();
            const AirScreenDisplayPosition edge = m_remoteEdge.load(std::memory_order_acquire);
            bool atEdge = false;
            switch (edge) {
                case AS_POS_RIGHT:
                    atEdge = (ms->pt.x >= m_hostDesktop.left + m_hostDesktop.width - 1);
                    break;
                case AS_POS_LEFT:
                    atEdge = (ms->pt.x <= m_hostDesktop.left);
                    break;
                case AS_POS_TOP:
                    atEdge = (ms->pt.y <= m_hostDesktop.top);
                    break;
                case AS_POS_BOTTOM:
                    atEdge = (ms->pt.y >= m_hostDesktop.top + m_hostDesktop.height - 1);
                    break;
            }
            if (atEdge) {
                m_edgePushCount++;
                const int32_t requiredTicks = (std::max)(1, m_edgeThresholdPx.load(std::memory_order_relaxed) / 8);
                if (m_edgePushCount >= requiredTicks) {
                    const uint32_t normQ16 = ComputeEdgeNormQ16(edge, ms->pt.x, ms->pt.y, m_hostDesktop);
                    TransitionToRemote(normQ16);
                    return 1;
                }
            } else {
                m_edgePushCount = 0;
            }
        }
        return CallNextHookEx(nullptr, HC_ACTION, wParam, reinterpret_cast<LPARAM>(ms));
    }

    // Remote mode active: swallow Host input and dispatch over UDP
    if (wParam == WM_MOUSEMOVE) {
        const int32_t rawDx = ms->pt.x - m_anchorX;
        const int32_t rawDy = ms->pt.y - m_anchorY;
        const uint64_t nowMs = util::NowMillis();

        // Suppress synthetic transition jump right after anchoring cursor
        if ((nowMs - m_lastAnchorResetMs < 35ull && (abs(rawDx) > 250 || abs(rawDy) > 250)) ||
            abs(rawDx) > 800 || abs(rawDy) > 800) {
            SetCursorPos(m_anchorX, m_anchorY);
            return 1;
        }

        const float sens = static_cast<float>(m_sensitivityX100.load(std::memory_order_relaxed)) / 100.0f;
        const int32_t dx = ScaleDeltaWithRemainder(rawDx, sens, &m_fracDx);
        const int32_t dy = ScaleDeltaWithRemainder(rawDy, sens, &m_fracDy);

        if (dx != 0 || dy != 0) {
            AirScreenInputPacket pkt = {};
            pkt.magic = AIRSCREEN_UDP_MAGIC;
            pkt.pkt_type = PKT_INPUT_EVENT;
            pkt.input_kind = AS_INPUT_MOUSE_MOVE;
            pkt.seq_num = m_seqGen.fetch_add(1, std::memory_order_relaxed);
            pkt.param1 = dx;
            pkt.param2 = dy;
            pkt.timestamp_us = static_cast<uint32_t>(util::NowMicros() & 0xFFFFFFFFULL);
            EnqueuePacket(pkt, /*redundant=*/false);
        }
        return 1;
    }

    if (wParam == WM_MOUSEWHEEL || wParam == WM_MOUSEHWHEEL) {
        const int32_t delta = static_cast<int32_t>(static_cast<int16_t>(HIWORD(ms->mouseData)));
        AirScreenInputPacket pkt = {};
        pkt.magic = AIRSCREEN_UDP_MAGIC;
        pkt.pkt_type = PKT_INPUT_EVENT;
        pkt.input_kind = AS_INPUT_MOUSE_WHEEL;
        pkt.seq_num = m_seqGen.fetch_add(1, std::memory_order_relaxed);
        pkt.param1 = delta;
        pkt.flags = (wParam == WM_MOUSEHWHEEL) ? 1u : 0u;
        pkt.timestamp_us = static_cast<uint32_t>(util::NowMicros() & 0xFFFFFFFFULL);
        EnqueuePacket(pkt, /*redundant=*/false);
        return 1;
    }

    const uint32_t btnFlag = MapMouseDownFlag(wParam, ms);
    if (btnFlag != 0) {
        AirScreenInputPacket pkt = {};
        pkt.magic = AIRSCREEN_UDP_MAGIC;
        pkt.pkt_type = PKT_INPUT_EVENT;
        pkt.input_kind = AS_INPUT_MOUSE_BUTTON;
        pkt.seq_num = m_seqGen.fetch_add(1, std::memory_order_relaxed);
        pkt.flags = btnFlag;
        pkt.timestamp_us = static_cast<uint32_t>(util::NowMicros() & 0xFFFFFFFFULL);
        EnqueuePacket(pkt, /*redundant=*/true);
        return 1;
    }

    return CallNextHookEx(nullptr, HC_ACTION, wParam, reinterpret_cast<LPARAM>(ms));
}

LRESULT KmShareHostEngine::HandleKeyboardHook(WPARAM wParam, const KBDLLHOOKSTRUCT* kb) {
    if (!m_running.load(std::memory_order_acquire) || (kb->flags & LLKHF_INJECTED) != 0) {
        return CallNextHookEx(nullptr, HC_ACTION, wParam, reinterpret_cast<LPARAM>(kb));
    }

    const uint8_t vk = static_cast<uint8_t>(kb->vkCode & 0xFF);
    const bool isKeyUp = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP);
    const bool isExtended = (kb->flags & LLKHF_EXTENDED) != 0;

    if (!m_remoteActive.load(std::memory_order_acquire)) {
        m_localDownKeys[vk] = !isKeyUp;
        return CallNextHookEx(nullptr, HC_ACTION, wParam, reinterpret_cast<LPARAM>(kb));
    }

    // Emergency recall hotkeys: Ctrl + Alt + M or Ctrl + Alt + Esc returns focus to Host immediately
    if (!isKeyUp && (vk == 'M' || vk == VK_ESCAPE) &&
        (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0 &&
        (GetAsyncKeyState(VK_MENU) & 0x8000) != 0) {
        ForceReturnToLocal(/*notify_remote=*/true);
        return 1;
    }

    // If a modifier/key was pressed before crossing into remote, let Host receive its KEYUP
    if (isKeyUp && m_localDownKeys[vk] && !m_remoteDownKeys[vk]) {
        m_localDownKeys[vk] = false;
        return CallNextHookEx(nullptr, HC_ACTION, wParam, reinterpret_cast<LPARAM>(kb));
    }

    m_remoteDownKeys[vk] = !isKeyUp;

    AirScreenInputPacket pkt = {};
    pkt.magic = AIRSCREEN_UDP_MAGIC;
    pkt.pkt_type = PKT_INPUT_EVENT;
    pkt.input_kind = AS_INPUT_KEY_EVENT;
    pkt.seq_num = m_seqGen.fetch_add(1, std::memory_order_relaxed);
    pkt.param1 = static_cast<int32_t>(kb->vkCode);
    pkt.param2 = static_cast<int32_t>(kb->scanCode);
    pkt.flags = (isKeyUp ? AS_KEY_FLAG_UP : 0u) | (isExtended ? AS_KEY_FLAG_EXTENDED : 0u);
    pkt.timestamp_us = static_cast<uint32_t>(util::NowMicros() & 0xFFFFFFFFULL);
    EnqueuePacket(pkt, /*redundant=*/true);
    return 1;
}

void KmShareHostEngine::HookThreadMain() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    m_hookThreadId = GetCurrentThreadId();
    g_activeHostHookOwner.store(this, std::memory_order_release);

    HINSTANCE hInst = GetModuleHandleW(nullptr);
    m_mouseHook = SetWindowsHookExW(WH_MOUSE_LL, LowLevelMouseProc, hInst, 0);
    m_keyHook = SetWindowsHookExW(WH_KEYBOARD_LL, LowLevelKeyboardProc, hInst, 0);

    if (!m_mouseHook || !m_keyHook) {
        AS_LOG_ERROR("KmShareHost", "Failed to install LL hooks (mouse=%p key=%p err=%lu)",
                     m_mouseHook, m_keyHook, GetLastError());
    }

    MSG msg = {};
    while (m_running.load(std::memory_order_acquire) && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    g_activeHostHookOwner.store(nullptr, std::memory_order_release);
    if (m_mouseHook) {
        UnhookWindowsHookEx(m_mouseHook);
        m_mouseHook = nullptr;
    }
    if (m_keyHook) {
        UnhookWindowsHookEx(m_keyHook);
        m_keyHook = nullptr;
    }
}

void KmShareHostEngine::SenderThreadMain() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    while (m_running.load(std::memory_order_acquire)) {
        if (m_txEvent) {
            WaitForSingleObject(m_txEvent, 100);
        } else {
            Sleep(2);
        }

        while (m_running.load(std::memory_order_acquire)) {
            const size_t tail = m_tail.load(std::memory_order_relaxed);
            if (tail == m_head.load(std::memory_order_acquire)) break;

            const OutboundItem item = m_ring[tail];
            m_tail.store((tail + 1) % kRingSize, std::memory_order_release);

            if (m_sendCb) {
                m_sendCb(item.pkt, item.redundant);
            }
        }

        // Watchdog: heartbeat ping every 300ms while remote is active; auto-recall if Client silent > 1500ms
        if (m_remoteActive.load(std::memory_order_acquire)) {
            const uint64_t nowMs = util::NowMillis();
            if (nowMs - m_lastHeartbeatSentMs >= 300ull) {
                m_lastHeartbeatSentMs = nowMs;
                AirScreenInputPacket hb = {};
                hb.magic = AIRSCREEN_UDP_MAGIC;
                hb.pkt_type = PKT_INPUT_EVENT;
                hb.input_kind = AS_INPUT_HEARTBEAT;
                hb.seq_num = m_seqGen.fetch_add(1, std::memory_order_relaxed);
                hb.flags = 0;
                hb.timestamp_us = static_cast<uint32_t>(util::NowMicros() & 0xFFFFFFFFULL);
                if (m_sendCb) {
                    m_sendCb(hb, false);
                }
            }
            const uint64_t lastPong = m_lastHeartbeatPongMs.load(std::memory_order_acquire);
            if (lastPong != 0 && nowMs > lastPong && (nowMs - lastPong) > 1500ull) {
                AS_LOG_WARN("KmShareHost", "Remote heartbeat timeout (>1500ms); recalling cursor to Host");
                ForceReturnToLocal(/*notify_remote=*/true);
            }
        }
    }
}

// ============================================================================
// KmShareClientEngine
// ============================================================================

KmShareClientEngine::~KmShareClientEngine() {
    Shutdown();
}

void KmShareClientEngine::Configure(InputSendCallback send_cb) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_sendCb = std::move(send_cb);
    m_remoteActive.store(false, std::memory_order_release);
    m_edgePushAccum = 0;
    m_heldMouseMask = 0;
    std::memset(m_heldKeys, 0, sizeof(m_heldKeys));
    std::memset(m_heldKeysExt, 0, sizeof(m_heldKeysExt));
    m_enterDedup.Reset();
    m_leaveDedup.Reset();
    m_buttonDedup.Reset();
    m_keyDedup.Reset();
}

void KmShareClientEngine::Shutdown() {
    std::lock_guard<std::mutex> lock(m_mutex);
    ReleaseAllInjectedInputs();
    m_remoteActive.store(false, std::memory_order_release);
}

DesktopRect KmShareClientEngine::QueryVirtualDesktop() {
    DesktopRect r = {};
    r.left = GetSystemMetrics(SM_XVIRTUALSCREEN);
    r.top = GetSystemMetrics(SM_YVIRTUALSCREEN);
    r.width = (std::max)(1, GetSystemMetrics(SM_CXVIRTUALSCREEN));
    r.height = (std::max)(1, GetSystemMetrics(SM_CYVIRTUALSCREEN));
    return r;
}

void KmShareClientEngine::InjectMouseMoveAbsolute(int32_t x, int32_t y) {
    const DesktopRect vdesk = QueryVirtualDesktop();
    const int32_t maxX = vdesk.left + vdesk.width - 1;
    const int32_t maxY = vdesk.top + vdesk.height - 1;
    x = (std::max)(vdesk.left, (std::min)(x, maxX));
    y = (std::max)(vdesk.top, (std::min)(y, maxY));
    m_curX = x;
    m_curY = y;

    const int32_t spanX = (vdesk.width > 1) ? (vdesk.width - 1) : 1;
    const int32_t spanY = (vdesk.height > 1) ? (vdesk.height - 1) : 1;

    INPUT in = {};
    in.type = INPUT_MOUSE;
    in.mi.dx = static_cast<LONG>(((static_cast<int64_t>(x - vdesk.left) * 65535LL) + spanX / 2) / spanX);
    in.mi.dy = static_cast<LONG>(((static_cast<int64_t>(y - vdesk.top) * 65535LL) + spanY / 2) / spanY);
    in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    SendInput(1, &in, sizeof(in));
}

void KmShareClientEngine::InjectMouseButton(uint32_t flags) {
    INPUT in = {};
    in.type = INPUT_MOUSE;
    if (flags & AS_BTN_LEFT_DOWN)   { in.mi.dwFlags = MOUSEEVENTF_LEFTDOWN;   m_heldMouseMask |= AS_BTN_LEFT_DOWN; }
    else if (flags & AS_BTN_LEFT_UP){ in.mi.dwFlags = MOUSEEVENTF_LEFTUP;     m_heldMouseMask &= ~AS_BTN_LEFT_DOWN; }
    else if (flags & AS_BTN_RIGHT_DOWN)  { in.mi.dwFlags = MOUSEEVENTF_RIGHTDOWN;  m_heldMouseMask |= AS_BTN_RIGHT_DOWN; }
    else if (flags & AS_BTN_RIGHT_UP)    { in.mi.dwFlags = MOUSEEVENTF_RIGHTUP;    m_heldMouseMask &= ~AS_BTN_RIGHT_DOWN; }
    else if (flags & AS_BTN_MIDDLE_DOWN) { in.mi.dwFlags = MOUSEEVENTF_MIDDLEDOWN; m_heldMouseMask |= AS_BTN_MIDDLE_DOWN; }
    else if (flags & AS_BTN_MIDDLE_UP)   { in.mi.dwFlags = MOUSEEVENTF_MIDDLEUP;   m_heldMouseMask &= ~AS_BTN_MIDDLE_DOWN; }
    else if (flags & AS_BTN_X1_DOWN)     { in.mi.dwFlags = MOUSEEVENTF_XDOWN; in.mi.mouseData = XBUTTON1; m_heldMouseMask |= AS_BTN_X1_DOWN; }
    else if (flags & AS_BTN_X1_UP)       { in.mi.dwFlags = MOUSEEVENTF_XUP;   in.mi.mouseData = XBUTTON1; m_heldMouseMask &= ~AS_BTN_X1_DOWN; }
    else if (flags & AS_BTN_X2_DOWN)     { in.mi.dwFlags = MOUSEEVENTF_XDOWN; in.mi.mouseData = XBUTTON2; m_heldMouseMask |= AS_BTN_X2_DOWN; }
    else if (flags & AS_BTN_X2_UP)       { in.mi.dwFlags = MOUSEEVENTF_XUP;   in.mi.mouseData = XBUTTON2; m_heldMouseMask &= ~AS_BTN_X2_DOWN; }

    if (in.mi.dwFlags != 0) {
        SendInput(1, &in, sizeof(in));
    }
}

void KmShareClientEngine::InjectMouseWheel(int32_t delta, bool horizontal) {
    INPUT in = {};
    in.type = INPUT_MOUSE;
    in.mi.dwFlags = horizontal ? MOUSEEVENTF_HWHEEL : MOUSEEVENTF_WHEEL;
    in.mi.mouseData = static_cast<DWORD>(delta);
    SendInput(1, &in, sizeof(in));
}

void KmShareClientEngine::InjectKey(uint16_t vk, uint16_t scan, uint32_t flags) {
    const bool isUp = (flags & AS_KEY_FLAG_UP) != 0;
    const bool isExt = (flags & AS_KEY_FLAG_EXTENDED) != 0;

    INPUT in = {};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.wScan = scan;
    in.ki.dwFlags = (isUp ? KEYEVENTF_KEYUP : 0u) | (isExt ? KEYEVENTF_EXTENDEDKEY : 0u);
    SendInput(1, &in, sizeof(in));

    const uint8_t idx = static_cast<uint8_t>(vk & 0xFF);
    if (isExt) m_heldKeysExt[idx] = !isUp;
    else       m_heldKeys[idx] = !isUp;
}

void KmShareClientEngine::ReleaseAllInjectedInputs() {
    if (m_heldMouseMask & AS_BTN_LEFT_DOWN)   InjectMouseButton(AS_BTN_LEFT_UP);
    if (m_heldMouseMask & AS_BTN_RIGHT_DOWN)  InjectMouseButton(AS_BTN_RIGHT_UP);
    if (m_heldMouseMask & AS_BTN_MIDDLE_DOWN) InjectMouseButton(AS_BTN_MIDDLE_UP);
    if (m_heldMouseMask & AS_BTN_X1_DOWN)     InjectMouseButton(AS_BTN_X1_UP);
    if (m_heldMouseMask & AS_BTN_X2_DOWN)     InjectMouseButton(AS_BTN_X2_UP);

    for (uint16_t vk = 0; vk < 256; ++vk) {
        if (m_heldKeys[vk]) {
            InjectKey(vk, 0, AS_KEY_FLAG_UP);
        }
        if (m_heldKeysExt[vk]) {
            InjectKey(vk, 0, AS_KEY_FLAG_UP | AS_KEY_FLAG_EXTENDED);
        }
    }
}

void KmShareClientEngine::OnPacketFromHost(const AirScreenInputPacket& pkt) {
    if (pkt.magic != AIRSCREEN_UDP_MAGIC || pkt.pkt_type != PKT_INPUT_EVENT) return;

    std::lock_guard<std::mutex> lock(m_mutex);

    if (pkt.input_kind == AS_INPUT_HEARTBEAT && pkt.flags == 0) {
        if (m_sendCb) {
            AirScreenInputPacket pong = pkt;
            pong.flags = 1;
            m_sendCb(pong, false);
        }
        return;
    }

    switch (pkt.input_kind) {
        case AS_INPUT_ENTER_REMOTE: {
            if (!m_enterDedup.Accept(pkt.seq_num)) return;
            m_hostRemoteEdge = static_cast<AirScreenDisplayPosition>(pkt.flags <= 3 ? pkt.flags : 0);
            const DesktopRect vdesk = QueryVirtualDesktop();
            int32_t entryX = vdesk.left + vdesk.width / 2;
            int32_t entryY = vdesk.top + vdesk.height / 2;
            ComputeRemoteEntryPoint(m_hostRemoteEdge, static_cast<uint32_t>(pkt.param1), vdesk, &entryX, &entryY);
            m_curX = entryX;
            m_curY = entryY;
            m_edgePushAccum = 0;
            m_enterTimeMs = util::NowMillis();
            m_remoteActive.store(true, std::memory_order_release);
            SetCursorPos(entryX, entryY);
            InjectMouseMoveAbsolute(entryX, entryY);
            break;
        }
        case AS_INPUT_LEAVE_REMOTE: {
            if (!m_leaveDedup.Accept(pkt.seq_num)) return;
            ReleaseAllInjectedInputs();
            m_remoteActive.store(false, std::memory_order_release);
            break;
        }
        case AS_INPUT_MOUSE_MOVE: {
            if (!m_remoteActive.load(std::memory_order_acquire)) return;
            const DesktopRect vdesk = QueryVirtualDesktop();
            const int32_t maxX = vdesk.left + vdesk.width - 1;
            const int32_t maxY = vdesk.top + vdesk.height - 1;
            const int32_t rawX = m_curX + pkt.param1;
            const int32_t rawY = m_curY + pkt.param2;

            // Check return-edge crossing back to Host after 150ms grace window
            const uint64_t nowMs = util::NowMillis();
            if (nowMs - m_enterTimeMs >= 150ull) {
                int32_t overshoot = 0;
                AirScreenDisplayPosition returnEdge = AS_POS_LEFT;
                switch (m_hostRemoteEdge) {
                    case AS_POS_RIGHT:
                        returnEdge = AS_POS_LEFT;
                        if (rawX <= vdesk.left) overshoot = (vdesk.left - rawX) + 1;
                        break;
                    case AS_POS_LEFT:
                        returnEdge = AS_POS_RIGHT;
                        if (rawX >= maxX) overshoot = (rawX - maxX) + 1;
                        break;
                    case AS_POS_TOP:
                        returnEdge = AS_POS_BOTTOM;
                        if (rawY >= maxY) overshoot = (rawY - maxY) + 1;
                        break;
                    case AS_POS_BOTTOM:
                        returnEdge = AS_POS_TOP;
                        if (rawY <= vdesk.top) overshoot = (vdesk.top - rawY) + 1;
                        break;
                }
                if (overshoot > 0) {
                    m_edgePushAccum += overshoot;
                    if (m_edgePushAccum >= 4) {
                        const uint32_t normQ16 = ComputeEdgeNormQ16(returnEdge, rawX, rawY, vdesk);
                        ReleaseAllInjectedInputs();
                        m_remoteActive.store(false, std::memory_order_release);
                        m_edgePushAccum = 0;
                        if (m_sendCb) {
                            AirScreenInputPacket retPkt = {};
                            retPkt.magic = AIRSCREEN_UDP_MAGIC;
                            retPkt.pkt_type = PKT_INPUT_EVENT;
                            retPkt.input_kind = AS_INPUT_RETURN_HOST;
                            retPkt.seq_num = m_seqGen++;
                            retPkt.param1 = static_cast<int32_t>(normQ16);
                            retPkt.flags = static_cast<uint32_t>(m_hostRemoteEdge);
                            retPkt.timestamp_us = static_cast<uint32_t>(util::NowMicros() & 0xFFFFFFFFULL);
                            m_sendCb(retPkt, /*redundant=*/true);
                        }
                        return;
                    }
                } else {
                    m_edgePushAccum = 0;
                }
            }

            InjectMouseMoveAbsolute(rawX, rawY);
            break;
        }
        case AS_INPUT_MOUSE_BUTTON: {
            if (!m_remoteActive.load(std::memory_order_acquire)) return;
            if (!m_buttonDedup.Accept(pkt.seq_num)) return;
            InjectMouseButton(pkt.flags);
            break;
        }
        case AS_INPUT_MOUSE_WHEEL: {
            if (!m_remoteActive.load(std::memory_order_acquire)) return;
            InjectMouseWheel(pkt.param1, pkt.flags != 0);
            break;
        }
        case AS_INPUT_KEY_EVENT: {
            if (!m_remoteActive.load(std::memory_order_acquire)) return;
            if (!m_keyDedup.Accept(pkt.seq_num)) return;
            InjectKey(static_cast<uint16_t>(pkt.param1 & 0xFFFF),
                      static_cast<uint16_t>(pkt.param2 & 0xFFFF),
                      pkt.flags);
            break;
        }
        default:
            break;
    }
}

} // namespace airscreen::input
#endif
