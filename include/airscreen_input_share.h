#ifndef AIRSCREEN_INPUT_SHARE_H
#define AIRSCREEN_INPUT_SHARE_H

#include "airscreen_types.h"
#include "airscreen_protocol.h"
#include <stdint.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace airscreen::input {

struct DesktopRect {
    int32_t left = 0;
    int32_t top = 0;
    int32_t width = 1920;
    int32_t height = 1080;
};

// 64-bit sliding window deduplicator for redundant discrete UDP input events
class DiscreteSeqDeduplicator {
public:
    void Reset() noexcept {
        m_initialized = false;
        m_maxSeq = 0;
        m_windowMask = 0;
    }

    bool Accept(uint32_t seq) noexcept {
        if (!m_initialized) {
            m_initialized = true;
            m_maxSeq = seq;
            m_windowMask = 1ULL;
            return true;
        }
        const int32_t diff = static_cast<int32_t>(seq - m_maxSeq);
        if (diff > 0) {
            const uint32_t shift = static_cast<uint32_t>(diff);
            m_windowMask = (shift < 64u) ? ((m_windowMask << shift) | 1ULL) : 1ULL;
            m_maxSeq = seq;
            return true;
        }
        const uint32_t age = static_cast<uint32_t>(-diff);
        if (age >= 64u) {
            return false;
        }
        const uint64_t bit = 1ULL << age;
        if ((m_windowMask & bit) != 0ULL) {
            return false;
        }
        m_windowMask |= bit;
        return true;
    }

private:
    bool m_initialized = false;
    uint32_t m_maxSeq = 0;
    uint64_t m_windowMask = 0;
};

inline int32_t ScaleDeltaWithRemainder(int32_t rawDelta, float sensitivity, float* fracCarry) noexcept {
    if (rawDelta == 0) return 0;
    const float clamped = (sensitivity < 0.3f) ? 0.3f : ((sensitivity > 3.0f) ? 3.0f : sensitivity);
    const float carry = fracCarry ? *fracCarry : 0.0f;
    const float total = static_cast<float>(rawDelta) * clamped + carry;
    const int32_t whole = static_cast<int32_t>(std::trunc(total));
    if (fracCarry) {
        *fracCarry = total - static_cast<float>(whole);
    }
    return whole;
}

inline uint32_t ComputeEdgeNormQ16(
    AirScreenDisplayPosition edge,
    int32_t x,
    int32_t y,
    const DesktopRect& rect) noexcept
{
    if (edge == AS_POS_RIGHT || edge == AS_POS_LEFT) {
        const int32_t span = (rect.height > 1) ? (rect.height - 1) : 1;
        int32_t rel = y - rect.top;
        if (rel < 0) rel = 0;
        if (rel > span) rel = span;
        return static_cast<uint32_t>((static_cast<int64_t>(rel) * 65535LL) / span);
    }
    const int32_t span = (rect.width > 1) ? (rect.width - 1) : 1;
    int32_t rel = x - rect.left;
    if (rel < 0) rel = 0;
    if (rel > span) rel = span;
    return static_cast<uint32_t>((static_cast<int64_t>(rel) * 65535LL) / span);
}

inline void ComputeRemoteEntryPoint(
    AirScreenDisplayPosition hostRemoteEdge,
    uint32_t normQ16,
    const DesktopRect& clientRect,
    int32_t* outX,
    int32_t* outY) noexcept
{
    if (!outX || !outY) return;
    const uint32_t q = (normQ16 <= 65535u) ? normQ16 : 65535u;
    const int32_t spanX = (clientRect.width > 1) ? (clientRect.width - 1) : 1;
    const int32_t spanY = (clientRect.height > 1) ? (clientRect.height - 1) : 1;

    switch (hostRemoteEdge) {
        case AS_POS_RIGHT:
            *outX = clientRect.left + (clientRect.width > 8 ? 4 : 0);
            *outY = clientRect.top + static_cast<int32_t>((static_cast<int64_t>(q) * spanY) / 65535LL);
            break;
        case AS_POS_LEFT:
            *outX = clientRect.left + (clientRect.width > 8 ? (clientRect.width - 5) : spanX);
            *outY = clientRect.top + static_cast<int32_t>((static_cast<int64_t>(q) * spanY) / 65535LL);
            break;
        case AS_POS_TOP:
            *outX = clientRect.left + static_cast<int32_t>((static_cast<int64_t>(q) * spanX) / 65535LL);
            *outY = clientRect.top + (clientRect.height > 8 ? (clientRect.height - 5) : spanY);
            break;
        case AS_POS_BOTTOM:
            *outX = clientRect.left + static_cast<int32_t>((static_cast<int64_t>(q) * spanX) / 65535LL);
            *outY = clientRect.top + (clientRect.height > 8 ? 4 : 0);
            break;
        default:
            *outX = clientRect.left + clientRect.width / 2;
            *outY = clientRect.top + clientRect.height / 2;
            break;
    }
}

inline void ComputeHostReturnPoint(
    AirScreenDisplayPosition hostRemoteEdge,
    uint32_t normQ16,
    const DesktopRect& hostRect,
    int32_t* outX,
    int32_t* outY) noexcept
{
    if (!outX || !outY) return;
    const uint32_t q = (normQ16 <= 65535u) ? normQ16 : 65535u;
    const int32_t spanX = (hostRect.width > 1) ? (hostRect.width - 1) : 1;
    const int32_t spanY = (hostRect.height > 1) ? (hostRect.height - 1) : 1;

    switch (hostRemoteEdge) {
        case AS_POS_RIGHT:
            *outX = hostRect.left + (hostRect.width > 16 ? (hostRect.width - 9) : spanX);
            *outY = hostRect.top + static_cast<int32_t>((static_cast<int64_t>(q) * spanY) / 65535LL);
            break;
        case AS_POS_LEFT:
            *outX = hostRect.left + (hostRect.width > 16 ? 8 : 0);
            *outY = hostRect.top + static_cast<int32_t>((static_cast<int64_t>(q) * spanY) / 65535LL);
            break;
        case AS_POS_TOP:
            *outX = hostRect.left + static_cast<int32_t>((static_cast<int64_t>(q) * spanX) / 65535LL);
            *outY = hostRect.top + (hostRect.height > 16 ? 8 : 0);
            break;
        case AS_POS_BOTTOM:
            *outX = hostRect.left + static_cast<int32_t>((static_cast<int64_t>(q) * spanX) / 65535LL);
            *outY = hostRect.top + (hostRect.height > 16 ? (hostRect.height - 9) : spanY);
            break;
        default:
            *outX = hostRect.left + hostRect.width / 2;
            *outY = hostRect.top + hostRect.height / 2;
            break;
    }
}

#ifdef _WIN32

using InputSendCallback = std::function<void(const AirScreenInputPacket& pkt, bool redundant)>;
using FocusChangedCallback = std::function<void(bool remoteActive)>;

// Host-side Mouse without Borders engine:
// Low-level WH_MOUSE_LL / WH_KEYBOARD_LL hooks -> lock-free SPSC ring -> high-priority UDP sender + watchdog
class KmShareHostEngine {
public:
    KmShareHostEngine();
    ~KmShareHostEngine();

    bool Start(
        AirScreenDisplayPosition remote_edge,
        InputSendCallback send_cb,
        FocusChangedCallback focus_cb);
    void Stop();

    void ConfigureTuning(float sensitivity, int32_t edge_threshold_px) noexcept;
    void UpdateRemoteEdge(AirScreenDisplayPosition new_edge) noexcept;
    void ForceReturnToLocal(bool notify_remote = true);
    void OnPacketFromClient(const AirScreenInputPacket& pkt);
    bool IsRemoteActive() const noexcept { return m_remoteActive.load(std::memory_order_acquire); }

private:
    struct OutboundItem {
        AirScreenInputPacket pkt = {};
        bool redundant = false;
    };

    static constexpr size_t kRingSize = 256;

    static LRESULT CALLBACK LowLevelMouseProc(int nCode, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam);

    LRESULT HandleMouseHook(WPARAM wParam, const MSLLHOOKSTRUCT* ms);
    LRESULT HandleKeyboardHook(WPARAM wParam, const KBDLLHOOKSTRUCT* kb);
    void HookThreadMain();
    void SenderThreadMain();
    bool EnqueuePacket(const AirScreenInputPacket& pkt, bool redundant) noexcept;
    void TransitionToRemote(uint32_t normQ16);
    void TransitionToLocal(bool sendLeavePacket, bool repositionCursor, uint32_t returnNormQ16);
    void UpdateDesktopBounds();

    InputSendCallback m_sendCb;
    FocusChangedCallback m_focusCb;
    std::atomic<AirScreenDisplayPosition> m_remoteEdge{AS_POS_RIGHT};

    std::atomic<bool> m_running{false};
    std::atomic<bool> m_remoteActive{false};
    std::atomic<uint32_t> m_seqGen{1};

    // Anchor coordinates on Host primary screen while remote control is active
    int32_t m_anchorX = 0;
    int32_t m_anchorY = 0;
    DesktopRect m_hostDesktop{};
    DesktopRect m_primaryRect{};

    int32_t m_edgePushCount = 0;
    std::atomic<int32_t> m_sensitivityX100{100};
    std::atomic<int32_t> m_edgeThresholdPx{24};
    float m_fracDx = 0.0f;
    float m_fracDy = 0.0f;
    uint64_t m_lastReturnMs = 0;
    uint64_t m_lastAnchorResetMs = 0;
    std::atomic<uint64_t> m_lastHeartbeatPongMs{0};
    uint64_t m_lastHeartbeatSentMs = 0;

    bool m_localDownKeys[256] = {};
    bool m_remoteDownKeys[256] = {};

    DiscreteSeqDeduplicator m_returnDedup;

    // Lock-free SPSC ring from hook thread -> sender thread
    OutboundItem m_ring[kRingSize] = {};
    std::atomic<size_t> m_head{0};
    std::atomic<size_t> m_tail{0};
    HANDLE m_txEvent = nullptr;

    DWORD m_hookThreadId = 0;
    HHOOK m_mouseHook = nullptr;
    HHOOK m_keyHook = nullptr;
    std::thread m_hookThread;
    std::thread m_senderThread;
    std::mutex m_stateMutex;
};

// Client-side Mouse without Borders receiver:
// Receives UDP input packets -> deduplicates -> injects SendInput -> detects return-edge crossing
class KmShareClientEngine {
public:
    KmShareClientEngine() = default;
    ~KmShareClientEngine();

    void Configure(InputSendCallback send_cb);
    void OnPacketFromHost(const AirScreenInputPacket& pkt);
    void Shutdown();
    bool IsRemoteActive() const noexcept { return m_remoteActive.load(std::memory_order_acquire); }

private:
    void InjectMouseMoveAbsolute(int32_t x, int32_t y);
    void InjectMouseButton(uint32_t flags);
    void InjectMouseWheel(int32_t delta, bool horizontal);
    void InjectKey(uint16_t vk, uint16_t scan, uint32_t flags);
    void ReleaseAllInjectedInputs();
    static DesktopRect QueryVirtualDesktop();

    std::mutex m_mutex;
    InputSendCallback m_sendCb;
    std::atomic<bool> m_remoteActive{false};
    AirScreenDisplayPosition m_hostRemoteEdge = AS_POS_RIGHT;
    int32_t m_curX = 0;
    int32_t m_curY = 0;
    int32_t m_edgePushAccum = 0;
    uint64_t m_enterTimeMs = 0;
    uint32_t m_seqGen = 1;
    uint32_t m_heldMouseMask = 0;
    bool m_heldKeys[256] = {};
    bool m_heldKeysExt[256] = {};

    DiscreteSeqDeduplicator m_enterDedup;
    DiscreteSeqDeduplicator m_leaveDedup;
    DiscreteSeqDeduplicator m_buttonDedup;
    DiscreteSeqDeduplicator m_keyDedup;
};

#endif // _WIN32

} // namespace airscreen::input

#endif // AIRSCREEN_INPUT_SHARE_H
