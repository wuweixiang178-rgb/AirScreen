#include "airscreen_network.h"
#include "airscreen_discovery_codec.h"
#include "airscreen_frame_assembler.h"
#include "airscreen_utils.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <avrt.h>
#include <thread>
#include <atomic>
#include <mutex>
#include <condition_variable>
#include <chrono>
#include <deque>
#include <memory>
#include <sstream>

#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif

namespace airscreen::net {

struct LocalInterfaceEndpoint {
    std::string ip;
    std::string broadcast_ip;
    AirScreenNetMedium medium = AS_NET_WIFI_5G;
    int metric_score = 60;
};

extern std::vector<LocalInterfaceEndpoint> EnumerateScoredInterfaces();

namespace {

AirScreenNetMedium DetectActiveMediumForPeer(const std::string& clientIp) {
    if (clientIp.rfind("127.", 0) == 0 || clientIp == "localhost") {
        return AS_NET_LOOPBACK;
    }
    in_addr targetAddr = {};
    if (inet_pton(AF_INET, clientIp.c_str(), &targetAddr) != 1) {
        return AS_NET_WIFI_5G;
    }
    const uint32_t targetHost = ntohl(targetAddr.s_addr);
    const auto endpoints = EnumerateScoredInterfaces();
    for (const auto& ep : endpoints) {
        in_addr epAddr = {}, bcastAddr = {};
        if (inet_pton(AF_INET, ep.ip.c_str(), &epAddr) == 1 &&
            inet_pton(AF_INET, ep.broadcast_ip.c_str(), &bcastAddr) == 1) {
            const uint32_t epHost = ntohl(epAddr.s_addr);
            const uint32_t bcastHost = ntohl(bcastAddr.s_addr);
            const uint32_t mask = ~(epHost ^ bcastHost);
            if ((targetHost & mask) == (epHost & mask)) {
                return ep.medium;
            }
        }
    }
    if (!endpoints.empty()) {
        return endpoints.front().medium;
    }
    return AS_NET_WIFI_5G;
}

void ConfigureLowLatencyUdpSocket(SOCKET sock) {
    if (sock == INVALID_SOCKET) return;

    // 1. Disable WSAECONNRESET (10054) on ICMP Port Unreachable so UDP recvfrom never stalls
    BOOL newBehavior = FALSE;
    DWORD bytesReturned = 0;
    WSAIoctl(sock, SIO_UDP_CONNRESET, &newBehavior, sizeof(newBehavior),
             nullptr, 0, &bytesReturned, nullptr, nullptr);

    // 2. Tag UDP packets with DSCP AF41 / WMM Video Access Category (AC_VI = 0x88)
    // so 5GHz Wi-Fi routers prioritize AirScreen video/cursor packets ahead of bulk traffic
    int tos = 0x88;
    setsockopt(sock, IPPROTO_IP, IP_TOS, reinterpret_cast<const char*>(&tos), sizeof(tos));
}

} // namespace

class WinsockNetworkEngine : public INetworkEngine {
public:
    WinsockNetworkEngine() {
        WSADATA wsa = {};
        WSAStartup(MAKEWORD(2, 2), &wsa);
    }

    ~WinsockNetworkEngine() override {
        Stop();
        WSACleanup();
    }

    AirScreenError StartHostEngine(uint16_t base_port, IHostNetworkCallbacks* callbacks) override {
        Stop();
        m_basePort = base_port > 0 ? base_port : AIRSCREEN_DEFAULT_CONTROL_PORT;
        m_hostCallbacks = callbacks;
        m_running.store(true);

        m_udpSock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (m_udpSock == INVALID_SOCKET) return AS_ERR_NET_BIND_FAILED;

        BOOL optTrue = TRUE;
        setsockopt(m_udpSock, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&optTrue), sizeof(optTrue));
        setsockopt(m_udpSock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&optTrue), sizeof(optTrue));
        int sndBuf = 4 * 1024 * 1024;
        int rcvBuf = 4 * 1024 * 1024;
        setsockopt(m_udpSock, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&sndBuf), sizeof(sndBuf));
        setsockopt(m_udpSock, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcvBuf), sizeof(rcvBuf));
        ConfigureLowLatencyUdpSocket(m_udpSock);

        sockaddr_in bindAddr = {};
        bindAddr.sin_family = AF_INET;
        bindAddr.sin_addr.s_addr = INADDR_ANY;
        bindAddr.sin_port = htons(m_basePort);
        bind(m_udpSock, reinterpret_cast<sockaddr*>(&bindAddr), sizeof(bindAddr));

        m_hostRecvThread = std::thread([this]() { HostUdpLoop(); });

        u_long nonBlocking = 1;
        ioctlsocket(m_udpSock, FIONBIO, &nonBlocking);
        m_sendStop.store(false);
        if (!m_sendThread.joinable()) {
            m_sendThread = std::thread([this]() { SendFramesLoop(); });
        }

        AS_LOG_INFO("Network", "Host network engine started on UDP port %u (WMM AC_VI + MMCSS active)", m_basePort);
        return AS_OK;
    }

    AirScreenError ConnectToClient(const std::string& client_ip, uint16_t control_port, const AirScreenDisplayMode& mode) override {
        return ConnectToClient(client_ip, control_port, mode, AS_MODE_EXTEND);
    }

    AirScreenError ConnectToClient(const std::string& client_ip, uint16_t control_port,
                                   const AirScreenDisplayMode& mode, AirScreenWorkMode work_mode) override {
        const AirScreenNetMedium detectedMedium = DetectActiveMediumForPeer(client_ip);
        m_activeMedium.store(detectedMedium);
        m_measuredRttX100.store(0);
        m_nackRetransCount.store(0);
        m_lastNackRxMs.store(0);
        {
            std::lock_guard<std::mutex> lock(m_peerMutex);
            m_peerAddr = {};
            m_peerAddr.sin_family = AF_INET;
            inet_pton(AF_INET, client_ip.c_str(), &m_peerAddr.sin_addr);
            m_peerAddr.sin_port = htons(control_port > 0 ? (control_port + 1) : AIRSCREEN_DEFAULT_MEDIA_PORT);
            m_hasActivePeer = true;
            m_sessionId++;
        }
        {
            std::lock_guard<std::mutex> lock(m_sendMutex);
            m_sendQueue.clear();
        }

        if (m_tcpCtrlSock != INVALID_SOCKET) {
            closesocket(m_tcpCtrlSock);
            m_tcpCtrlSock = INVALID_SOCKET;
        }

        SOCKET tcpSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (tcpSock != INVALID_SOCKET) {
            BOOL noDelay = TRUE;
            setsockopt(tcpSock, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay), sizeof(noDelay));

            sockaddr_in ctrlAddr = {};
            ctrlAddr.sin_family = AF_INET;
            inet_pton(AF_INET, client_ip.c_str(), &ctrlAddr.sin_addr);
            ctrlAddr.sin_port = htons(control_port > 0 ? control_port : AIRSCREEN_DEFAULT_CONTROL_PORT);

            u_long nonBlock = 1;
            ioctlsocket(tcpSock, FIONBIO, &nonBlock);
            connect(tcpSock, reinterpret_cast<sockaddr*>(&ctrlAddr), sizeof(ctrlAddr));

            fd_set writeSet, exceptSet;
            FD_ZERO(&writeSet);
            FD_ZERO(&exceptSet);
            FD_SET(tcpSock, &writeSet);
            FD_SET(tcpSock, &exceptSet);
            timeval tv = { 0, 800000 };
            if (select(0, nullptr, &writeSet, &exceptSet, &tv) > 0 &&
                FD_ISSET(tcpSock, &writeSet) && !FD_ISSET(tcpSock, &exceptSet)) {
                nonBlock = 0;
                ioctlsocket(tcpSock, FIONBIO, &nonBlock);

                char jsonBuf[512];
                snprintf(jsonBuf, sizeof(jsonBuf),
                         "{\"cmd\":\"STREAM_START\",\"width\":%u,\"height\":%u,\"fps\":%u,\"dpi\":%u,\"work_mode\":%d,\"edge\":%d}",
                         mode.width, mode.height, mode.refresh_hz, mode.dpi_scale_percent,
                         static_cast<int>(work_mode), static_cast<int>(mode.pos));
                AirScreenCtrlHeader hdr = {
                    AIRSCREEN_CTRL_MAGIC,
                    CTRL_STREAM_START,
                    0,
                    static_cast<uint32_t>(strlen(jsonBuf))
                };
                send(tcpSock, reinterpret_cast<const char*>(&hdr), sizeof(hdr), 0);
                send(tcpSock, jsonBuf, static_cast<int>(hdr.payload_len), 0);
                m_tcpCtrlSock = tcpSock;
            } else {
                AS_LOG_WARN("Network", "TCP control connect to %s:%u timed out; client will detect stream metadata from bitstream",
                            client_ip.c_str(), control_port > 0 ? control_port : AIRSCREEN_DEFAULT_CONTROL_PORT);
                closesocket(tcpSock);
            }
        }

        if (m_hostCallbacks) {
            DiscoveredPeer info = {};
            info.device_name = "AirScreen-Client";
            info.best_ip = client_ip;
            info.native_width = mode.width;
            info.native_height = mode.height;
            info.native_refresh_hz = mode.refresh_hz;
            m_hostCallbacks->OnClientHandshakeSuccess(info);
        }

        AS_LOG_INFO("Network", "Connected to client %s (media UDP port %u, session=%u)",
                    client_ip.c_str(), ntohs(m_peerAddr.sin_port), m_sessionId);
        return AS_OK;
    }

    AirScreenError SendEncodedVideoFrame(const media::EncodedFramePacket& frame) override {
        if (m_udpSock == INVALID_SOCKET || !m_hasActivePeer) return AS_ERR_NET_DISCONNECTED;

        bool droppedReference = false;
        {
            std::lock_guard<std::mutex> lock(m_sendMutex);
            if (frame.is_keyframe) {
                m_sendQueue.clear();
                m_sendQueue.push_back(frame);
            } else if (m_sendQueue.size() >= kMaxTxQueueFrames) {
                m_sendQueue.clear();
                m_txDropped.fetch_add(1);
                droppedReference = true;
            } else {
                m_sendQueue.push_back(frame);
            }
        }
        if (droppedReference && m_hostCallbacks) {
            m_hostCallbacks->OnClientRequestKeyFrame();
            return AS_OK;
        }
        m_sendCv.notify_one();
        return AS_OK;
    }

    void TransmitFrame(const media::EncodedFramePacket& frame) {
        auto packets = m_packetizer.PacketizeFrame(
            m_sessionId,
            frame.frame_id,
            frame.is_keyframe,
            static_cast<uint32_t>(frame.capture_qpc_us & 0xFFFFFFFFULL),
            frame.nalu_data.data(),
            frame.nalu_data.size());

        sockaddr_in dst = {};
        {
            std::lock_guard<std::mutex> lock(m_peerMutex);
            dst = m_peerAddr;
        }

        const size_t total = packets.size();
        const AirScreenNetMedium medium = m_activeMedium.load();
        const bool isWiredOrLoopback = (medium == AS_NET_LOOPBACK ||
                                        medium == AS_NET_USB4_P2P ||
                                        medium == AS_NET_ETHERNET);
        const uint64_t nowMs = util::NowMillis();
        const uint64_t lastNackMs = m_lastNackRxMs.load();
        const bool recentNack = (lastNackMs != 0) && (nowMs - lastNackMs < 2000ull);
        const float rttMs = static_cast<float>(m_measuredRttX100.load()) / 100.0f;

        uint64_t budgetUs = 0;
        size_t paceInterval = 4;
        if (isWiredOrLoopback) {
            if (total > 64) {
                size_t totalBytes = 0;
                for (size_t i = 0; i < total; ++i) totalBytes += packets[i].size();
                budgetUs = (static_cast<uint64_t>(totalBytes) * 8ull * 1000ull) / 400000ull;
                if (budgetUs > 1500ull) budgetUs = 1500ull;
            }
        } else if (medium == AS_NET_WIFI_24G && total > 4) {
            // 2.4 GHz half-duplex Wi-Fi / phone hotspot: avoid 80 Mbps bursts that saturate AP queues
            const uint32_t bitrateKbps = frame.target_bitrate_kbps > 0 ? frame.target_bitrate_kbps : 6000u;
            const uint32_t wirePaceKbps = (std::max)(10000u, (bitrateKbps * 3u) / 2u);
            size_t totalBytes = 0;
            for (size_t i = 0; i < total; ++i) totalBytes += packets[i].size();
            budgetUs = (static_cast<uint64_t>(totalBytes) * 8ull * 1000ull) / static_cast<uint64_t>(wirePaceKbps);
            const uint64_t maxBudgetUs = frame.is_keyframe ? 22000ull : 12000ull;
            if (budgetUs > maxBudgetUs) budgetUs = maxBudgetUs;
            paceInterval = 2;
        } else if (total > 8) {
            const uint32_t bitrateKbps = frame.target_bitrate_kbps > 0 ? frame.target_bitrate_kbps : 15000u;
            const bool congested5G = recentNack || (rttMs > 40.0f);
            const uint32_t wirePaceKbps = congested5G
                ? (std::max)(24000u, bitrateKbps * 2u)
                : (std::max)(45000u, (bitrateKbps * 5u) / 2u);
            size_t totalBytes = 0;
            for (size_t i = 0; i < total; ++i) totalBytes += packets[i].size();
            budgetUs = (static_cast<uint64_t>(totalBytes) * 8ull * 1000ull) / static_cast<uint64_t>(wirePaceKbps);
            const uint64_t maxBudgetUs = congested5G
                ? (frame.is_keyframe ? 14000ull : 8000ull)
                : (frame.is_keyframe ? 6000ull : 3500ull);
            if (budgetUs > maxBudgetUs) budgetUs = maxBudgetUs;
            paceInterval = 3;
        }

        const uint64_t startUs = util::NowMicros();
        size_t sentCount = 0;
        for (size_t i = 0; i < total; ++i) {
            const auto& pkt = packets[i];
            int sent = sendto(m_udpSock, reinterpret_cast<const char*>(pkt.data()),
                              static_cast<int>(pkt.size()), 0,
                              reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
            if (sent == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK) {
                fd_set writeSet;
                FD_ZERO(&writeSet);
                FD_SET(m_udpSock, &writeSet);
                timeval tv = { 0, 1000 };
                if (select(0, nullptr, &writeSet, nullptr, &tv) > 0) {
                    sent = sendto(m_udpSock, reinterpret_cast<const char*>(pkt.data()),
                                  static_cast<int>(pkt.size()), 0,
                                  reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
                }
            }
            if (sent == SOCKET_ERROR) {
                const uint32_t dropped = m_txDropped.fetch_add(1) + 1;
                const uint64_t dropNowMs = util::NowMillis();
                if (dropNowMs - m_lastTxDropLogMs > 1000) {
                    m_lastTxDropLogMs = dropNowMs;
                    AS_LOG_WARN("Network", "Send buffer full (%u frames dropped so far), skipping the rest of frame %u",
                                dropped, frame.frame_id);
                }
                break;
            }
            sentCount++;

            // Micro-pace every few fragments so large frames never overrun Wi-Fi AP TX/RX rings
            if (budgetUs != 0 && ((i + 1) % paceInterval == 0) && (i + 1 < total)) {
                const uint64_t targetUs = startUs + (budgetUs * (i + 1)) / total;
                while (util::NowMicros() < targetUs) { YieldProcessor(); }
            }
        }
        if (sentCount < total) {
            // Track TX saturation so HostSession lowers bitrate & FPS rather than dumping another huge IDR
            // keyframe into an already saturated TX socket buffer!
            m_partialFrameDrops.fetch_add(1);
        }
    }

    void SendFramesLoop() {
        DWORD taskIdx = 0;
        HANDLE hMmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIdx);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

        while (!m_sendStop.load()) {
            media::EncodedFramePacket frame;
            bool haveFrame = false;
            {
                std::unique_lock<std::mutex> lock(m_sendMutex);
                m_sendCv.wait_for(lock, std::chrono::milliseconds(16), [this] {
                    return m_sendStop.load() || !m_sendQueue.empty();
                });
                if (m_sendStop.load()) break;
                if (!m_sendQueue.empty()) {
                    frame = std::move(m_sendQueue.front());
                    m_sendQueue.pop_front();
                    haveFrame = true;
                }
            }
            if (!haveFrame) continue;
            if (m_udpSock == INVALID_SOCKET) break;
            TransmitFrame(frame);
        }

        if (hMmcss) AvRevertMmThreadCharacteristics(hMmcss);
    }

    AirScreenError SendCursorUpdate(const media::CursorPacket& cursor) override {
        if (m_udpSock == INVALID_SOCKET || !m_hasActivePeer) return AS_ERR_NET_DISCONNECTED;

        AirScreenCursorPosPacket pkt = {};
        pkt.magic = AIRSCREEN_UDP_MAGIC;
        pkt.pkt_type = PKT_CURSOR_POS;
        pkt.visible = cursor.visible ? 1 : 0;
        pkt.seq_num = ++m_cursorSeq;
        pkt.x = cursor.x;
        pkt.y = cursor.y;
        pkt.shape_hash = cursor.shape_hash;
        pkt.capture_ts_us = static_cast<uint32_t>(cursor.capture_qpc_us & 0xFFFFFFFFULL);

        sockaddr_in dst = {};
        {
            std::lock_guard<std::mutex> lock(m_peerMutex);
            dst = m_peerAddr;
        }

        sendto(m_udpSock, reinterpret_cast<const char*>(&pkt), sizeof(pkt), 0,
               reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
        return AS_OK;
    }

    AirScreenError SendInputPacket(const AirScreenInputPacket& pkt, bool redundant) override {
        if (m_udpSock == INVALID_SOCKET || !m_hasActivePeer) return AS_ERR_NET_DISCONNECTED;

        sockaddr_in dst = {};
        {
            std::lock_guard<std::mutex> lock(m_peerMutex);
            dst = m_peerAddr;
        }

        sendto(m_udpSock, reinterpret_cast<const char*>(&pkt), sizeof(pkt), 0,
               reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
        if (redundant) {
            sendto(m_udpSock, reinterpret_cast<const char*>(&pkt), sizeof(pkt), 0,
                   reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
        }
        return AS_OK;
    }

    AirScreenError StartClientEngine(
        const DiscoveredPeer& self_announce_info,
        IClientNetworkCallbacks* callbacks) override
    {
        Stop();
        m_selfInfo = self_announce_info;
        m_clientCallbacks = callbacks;
        m_basePort = self_announce_info.control_port > 0 ? self_announce_info.control_port : AIRSCREEN_DEFAULT_CONTROL_PORT;
        m_running.store(true);

        m_assembler = std::make_unique<VideoFrameAssembler>(
            [this](uint32_t frameId, bool isKey, uint32_t capTs, const std::vector<uint8_t>& nalu) {
                if (m_clientCallbacks) {
                    m_clientCallbacks->OnVideoFrameAssembled(frameId, isKey, capTs, nalu.data(), nalu.size());
                }
            });

        m_udpSock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (m_udpSock == INVALID_SOCKET) return AS_ERR_NET_BIND_FAILED;

        BOOL optTrue = TRUE;
        setsockopt(m_udpSock, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&optTrue), sizeof(optTrue));
        setsockopt(m_udpSock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&optTrue), sizeof(optTrue));
        int rcvBuf = 4 * 1024 * 1024;
        setsockopt(m_udpSock, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcvBuf), sizeof(rcvBuf));
        ConfigureLowLatencyUdpSocket(m_udpSock);

        sockaddr_in mediaBind = {};
        mediaBind.sin_family = AF_INET;
        mediaBind.sin_addr.s_addr = INADDR_ANY;
        mediaBind.sin_port = htons(m_basePort + 1);
        if (bind(m_udpSock, reinterpret_cast<sockaddr*>(&mediaBind), sizeof(mediaBind)) == SOCKET_ERROR) {
            closesocket(m_udpSock);
            m_udpSock = INVALID_SOCKET;
            return AS_ERR_NET_BIND_FAILED;
        }

        m_tcpListenSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (m_tcpListenSock != INVALID_SOCKET) {
            setsockopt(m_tcpListenSock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&optTrue), sizeof(optTrue));
            u_long nb = 1;
            ioctlsocket(m_tcpListenSock, FIONBIO, &nb);
            sockaddr_in ctrlBind = {};
            ctrlBind.sin_family = AF_INET;
            ctrlBind.sin_addr.s_addr = INADDR_ANY;
            ctrlBind.sin_port = htons(m_basePort);
            if (bind(m_tcpListenSock, reinterpret_cast<sockaddr*>(&ctrlBind), sizeof(ctrlBind)) == SOCKET_ERROR ||
                listen(m_tcpListenSock, 4) == SOCKET_ERROR) {
                closesocket(m_tcpListenSock);
                m_tcpListenSock = INVALID_SOCKET;
            }
        }

        m_clientRecvThread = std::thread([this]() { ClientUdpAndAnnounceLoop(); });
        AS_LOG_INFO("Network", "AirScreen Client listening on TCP control %u & UDP media port %u",
                    m_basePort, m_basePort + 1);
        return AS_OK;
    }

    void RequestKeyFrameFromHost() override {
        if (m_udpSock == INVALID_SOCKET || !m_hasActivePeer) return;
        const uint64_t nowMs = util::NowMillis();
        uint64_t lastMs = m_lastPliSentMs.load();
        if (nowMs - lastMs < 80) return;
        m_lastPliSentMs.store(nowMs);

        AirScreenPliIdrPacket pli = {
            AIRSCREEN_UDP_MAGIC,
            PKT_PLI_IDR_REQ,
            1,
            m_sessionId,
            0
        };
        sockaddr_in dst = {};
        {
            std::lock_guard<std::mutex> lock(m_peerMutex);
            dst = m_peerAddr;
        }
        sendto(m_udpSock, reinterpret_cast<const char*>(&pli), sizeof(pli), 0,
               reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
    }

    void SendClientStats(uint32_t render_fps_x10, uint32_t decode_us, uint32_t render_us,
                         uint32_t dropped_frames, uint32_t queue_depth) override {
        if (m_udpSock == INVALID_SOCKET || !m_hasActivePeer) return;
        AirScreenClientStatsPacket stats = {};
        stats.magic = AIRSCREEN_UDP_MAGIC;
        stats.pkt_type = PKT_CLIENT_STATS;
        stats.render_fps_x10 = render_fps_x10;
        stats.decode_us = decode_us;
        stats.render_us = render_us;
        stats.dropped_frames = dropped_frames;
        stats.queue_depth = queue_depth;
        sockaddr_in dst = {};
        {
            std::lock_guard<std::mutex> lock(m_peerMutex);
            dst = m_peerAddr;
        }
        const int sentBytes = sendto(m_udpSock, reinterpret_cast<const char*>(&stats), sizeof(stats), 0,
               reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
        static std::atomic<uint32_t> sStatsLogCount{0};
        if (sStatsLogCount.fetch_add(1) < 4) {
            char dstIp[INET_ADDRSTRLEN] = {};
            inet_ntop(AF_INET, &dst.sin_addr, dstIp, sizeof(dstIp));
            AS_LOG_INFO("Network", "Client stats -> %s:%u bytes=%d fps_x10=%u dec_us=%u ren_us=%u q=%u",
                        dstIp, ntohs(dst.sin_port), sentBytes,
                        render_fps_x10, decode_us, render_us, queue_depth);
        }
    }

    void SendPathProbe(uint64_t host_qpc_us) override {
        if (m_udpSock == INVALID_SOCKET || !m_hasActivePeer) return;
        AirScreenPathProbePacket probe = {};
        probe.magic = AIRSCREEN_UDP_MAGIC;
        probe.pkt_type = PKT_PATH_PROBE;
        probe.is_pong = 0;
        probe.seq_num = ++m_probeSeq;
        probe.host_qpc_us = host_qpc_us;
        probe.reserved = static_cast<uint64_t>(m_measuredRttX100.load());
        sockaddr_in dst = {};
        {
            std::lock_guard<std::mutex> lock(m_peerMutex);
            dst = m_peerAddr;
        }
        sendto(m_udpSock, reinterpret_cast<const char*>(&probe), sizeof(probe), 0,
               reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
    }

    AirScreenNetMedium GetActiveMedium() const override {
        return m_activeMedium.load();
    }

    uint32_t GetNackRetransmitCount() const override {
        return m_nackRetransCount.load();
    }

    uint32_t GetTxCongestionCount() const override {
        return m_txDropped.load() + m_partialFrameDrops.load();
    }

    float GetMeasuredRttMs() const override {
        return static_cast<float>(m_measuredRttX100.load()) / 100.0f;
    }

    void Stop() override {
        m_running.store(false);
        m_sendStop.store(true);
        m_sendCv.notify_all();
        if (m_sendThread.joinable()) m_sendThread.join();
        {
            std::lock_guard<std::mutex> lock(m_sendMutex);
            m_sendQueue.clear();
        }
        if (m_udpSock != INVALID_SOCKET) {
            closesocket(m_udpSock);
            m_udpSock = INVALID_SOCKET;
        }
        if (m_tcpCtrlSock != INVALID_SOCKET) {
            closesocket(m_tcpCtrlSock);
            m_tcpCtrlSock = INVALID_SOCKET;
        }
        if (m_tcpListenSock != INVALID_SOCKET) {
            closesocket(m_tcpListenSock);
            m_tcpListenSock = INVALID_SOCKET;
        }
        if (m_hostRecvThread.joinable()) m_hostRecvThread.join();
        if (m_clientRecvThread.joinable()) m_clientRecvThread.join();
    }

private:
    static constexpr size_t kMaxTxQueueFrames = 2;

    static uint32_t ExtractJsonUint(const std::string& json, const char* key, uint32_t fallback) {
        std::string pattern = std::string("\"") + key + "\":";
        size_t pos = json.find(pattern);
        if (pos == std::string::npos) return fallback;
        pos += pattern.size();
        while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) ++pos;
        uint32_t val = static_cast<uint32_t>(strtoul(json.c_str() + pos, nullptr, 10));
        return val > 0 ? val : fallback;
    }

    static uint32_t ExtractJsonUintAllowZero(const std::string& json, const char* key, uint32_t fallback) {
        std::string pattern = std::string("\"") + key + "\":";
        size_t pos = json.find(pattern);
        if (pos == std::string::npos) return fallback;
        pos += pattern.size();
        while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) ++pos;
        if (pos >= json.size() || json[pos] < '0' || json[pos] > '9') return fallback;
        return static_cast<uint32_t>(strtoul(json.c_str() + pos, nullptr, 10));
    }

    void PollClientTcpControl() {
        if (m_tcpListenSock == INVALID_SOCKET) return;
        sockaddr_in peer = {};
        int peerLen = sizeof(peer);
        SOCKET clientSock = accept(m_tcpListenSock, reinterpret_cast<sockaddr*>(&peer), &peerLen);
        if (clientSock == INVALID_SOCKET) return;

        DWORD timeoutMs = 50;
        setsockopt(clientSock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
        AirScreenCtrlHeader hdr = {};
        int r = recv(clientSock, reinterpret_cast<char*>(&hdr), sizeof(hdr), 0);
        if (r == sizeof(hdr) && hdr.magic == AIRSCREEN_CTRL_MAGIC &&
            hdr.msg_type == CTRL_STREAM_START && hdr.payload_len > 0 && hdr.payload_len <= 4096) {
            std::string json(hdr.payload_len, '\0');
            int jr = recv(clientSock, json.data(), static_cast<int>(hdr.payload_len), 0);
            if (jr > 0) {
                AirScreenDisplayMode mode = {};
                mode.width = ExtractJsonUint(json, "width", 1800);
                mode.height = ExtractJsonUint(json, "height", 1200);
                mode.refresh_hz = ExtractJsonUint(json, "fps", 60);
                mode.dpi_scale_percent = ExtractJsonUint(json, "dpi", 150);
                const uint32_t edgeVal = ExtractJsonUintAllowZero(json, "edge", 0);
                mode.pos = static_cast<AirScreenDisplayPosition>(edgeVal <= 3 ? edgeVal : 0);
                const uint32_t wmVal = ExtractJsonUintAllowZero(json, "work_mode", 0);
                const AirScreenWorkMode workMode = static_cast<AirScreenWorkMode>(wmVal <= 2 ? wmVal : 0);
                if (m_assembler) {
                    m_assembler->Reset();
                }
                if (m_clientCallbacks) {
                    char hostIp[INET_ADDRSTRLEN] = {};
                    inet_ntop(AF_INET, &peer.sin_addr, hostIp, sizeof(hostIp));
                    m_clientCallbacks->OnHostConnectedWithMode(hostIp, mode, workMode);
                }
            }
        }
        closesocket(clientSock);
    }

    void HostUdpLoop() {
        DWORD taskIdx = 0;
        HANDLE hMmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIdx);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        std::vector<uint8_t> buf(2048);

        while (m_running.load()) {
            fd_set readSet;
            FD_ZERO(&readSet);
            FD_SET(m_udpSock, &readSet);
            timeval tv = { 0, 10000 }; // 10ms poll interval (wakes immediately on NACK/PLI arrival)
            int sel = select(0, &readSet, nullptr, nullptr, &tv);
            if (sel <= 0) continue;

            for (int drain = 0; drain < 64 && m_running.load(); ++drain) {
                sockaddr_in fromAddr = {};
                int fromLen = sizeof(fromAddr);
                int recvd = recvfrom(m_udpSock, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0,
                                     reinterpret_cast<sockaddr*>(&fromAddr), &fromLen);
                if (recvd < 4) break;

                uint32_t magic32 = *reinterpret_cast<const uint32_t*>(buf.data());
                uint16_t magic16 = *reinterpret_cast<const uint16_t*>(buf.data());

                if (magic32 == AIRSCREEN_DISCOVERY_MAGIC && recvd > 8 && m_hostCallbacks) {
                    std::string payload(reinterpret_cast<const char*>(buf.data() + 4), recvd - 4);
                    char ipStr[INET_ADDRSTRLEN] = {};
                    inet_ntop(AF_INET, &fromAddr.sin_addr, ipStr, sizeof(ipStr));

                    std::string parsedName;
                    uint32_t nativeW = 1920, nativeH = 1080, nativeHz = 60;
                    ParseDiscoveryPayload(payload, &parsedName, &nativeW, &nativeH, &nativeHz);

                    DiscoveredPeer peer = {};
                    peer.device_id = ipStr;
                    peer.device_name = parsedName;
                    peer.best_ip = ipStr;
                    peer.control_port = m_basePort;
                    peer.native_width = nativeW;
                    peer.native_height = nativeH;
                    peer.native_refresh_hz = nativeHz;
                    peer.recommended_dpi = (nativeW >= 2400u) ? 150u : 100u;
                    peer.last_seen_ms = util::NowMillis();
                    m_hostCallbacks->OnPeerDiscovered(peer);
                }
                else if (magic16 == AIRSCREEN_UDP_MAGIC) {
                    uint8_t pktType = buf[2];
                    if (pktType == PKT_NACK_REQ && recvd >= static_cast<int>(sizeof(AirScreenNackPacket))) {
                        AirScreenNackPacket nack = {};
                        memcpy(&nack, buf.data(), sizeof(nack));
                        const uint64_t nackNowMs = util::NowMillis();
                        m_lastNackRxMs.store(nackNowMs);
                        if (nackNowMs - m_retransWindowStartMs >= 5ull) {
                            m_retransWindowStartMs = nackNowMs;
                            m_retransWindowCount = 0;
                        }
                        const AirScreenNetMedium curMedium = m_activeMedium.load();
                        const bool wireless = (curMedium == AS_NET_WIFI_24G || curMedium == AS_NET_WIFI_5G);
                        const uint32_t maxBurst = (curMedium == AS_NET_WIFI_24G) ? 24u : 48u;
                        auto retransList = m_packetizer.HandleNackRequest(nack);
                        for (const auto& rpkt : retransList) {
                            if (wireless && m_retransWindowCount >= maxBurst) {
                                break;
                            }
                            int s = sendto(m_udpSock, reinterpret_cast<const char*>(rpkt.data()), static_cast<int>(rpkt.size()), 0,
                                           reinterpret_cast<const sockaddr*>(&fromAddr), fromLen);
                            if (s == SOCKET_ERROR) break;
                            m_nackRetransCount.fetch_add(1);
                            m_retransWindowCount++;
                        }
                    } else if (pktType == PKT_PLI_IDR_REQ && m_hostCallbacks) {
                        m_hostCallbacks->OnClientRequestKeyFrame();
                    } else if (pktType == PKT_PATH_PROBE && recvd >= static_cast<int>(sizeof(AirScreenPathProbePacket))) {
                        AirScreenPathProbePacket pong = {};
                        memcpy(&pong, buf.data(), sizeof(pong));
                        if (pong.is_pong == 1 && pong.host_qpc_us > 0) {
                            const uint64_t nowUs = util::NowMicros();
                            if (nowUs >= pong.host_qpc_us) {
                                float rttMs = static_cast<float>(nowUs - pong.host_qpc_us) / 1000.0f;
                                if (rttMs < 0.05f) rttMs = 0.05f;
                                if (rttMs > 500.0f) rttMs = 500.0f;
                                uint32_t prevX100 = m_measuredRttX100.load();
                                float smoothed = (prevX100 == 0)
                                    ? rttMs
                                    : (0.7f * (static_cast<float>(prevX100) / 100.0f) + 0.3f * rttMs);
                                m_measuredRttX100.store(static_cast<uint32_t>(smoothed * 100.0f + 0.5f));
                                if (m_hostCallbacks) {
                                    m_hostCallbacks->OnPathProbePong(smoothed);
                                }
                            }
                        }
                    } else if (pktType == PKT_CLIENT_STATS && m_hostCallbacks &&
                               recvd >= static_cast<int>(sizeof(AirScreenClientStatsPacket))) {
                        AirScreenClientStatsPacket stats = {};
                        memcpy(&stats, buf.data(), sizeof(stats));
                        m_hostCallbacks->OnClientStatsReceived(stats.render_fps_x10, stats.decode_us,
                                                              stats.render_us, stats.dropped_frames,
                                                              stats.queue_depth);
                    } else if (pktType == PKT_INPUT_EVENT && m_hostCallbacks &&
                               recvd >= static_cast<int>(sizeof(AirScreenInputPacket))) {
                        AirScreenInputPacket inp = {};
                        memcpy(&inp, buf.data(), sizeof(inp));
                        m_hostCallbacks->OnInputPacketFromClient(inp);
                    }
                }
            }
        }

        if (hMmcss) AvRevertMmThreadCharacteristics(hMmcss);
    }

    void ClientUdpAndAnnounceLoop() {
        DWORD taskIdx = 0;
        HANDLE hMmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIdx);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        std::vector<uint8_t> buf(2048);
        uint64_t lastAnnounceMs = 0;
        u_long nonBlock = 1;
        ioctlsocket(m_udpSock, FIONBIO, &nonBlock);

        while (m_running.load()) {
            uint64_t nowMs = util::NowMillis();

            PollClientTcpControl();

            if (nowMs - lastAnnounceMs >= 1500) {
                lastAnnounceMs = nowMs;
                const std::string announce = BuildDiscoveryPayload(
                    m_selfInfo.device_name,
                    m_selfInfo.native_width,
                    m_selfInfo.native_height,
                    m_selfInfo.native_refresh_hz);
                std::vector<uint8_t> pkt(4 + announce.size());
                uint32_t magic = AIRSCREEN_DISCOVERY_MAGIC;
                memcpy(pkt.data(), &magic, 4);
                memcpy(pkt.data() + 4, announce.data(), announce.size());

                sockaddr_in bcastAddr = {};
                bcastAddr.sin_family = AF_INET;
                bcastAddr.sin_addr.s_addr = INADDR_BROADCAST;
                bcastAddr.sin_port = htons(m_basePort);
                sendto(m_udpSock, reinterpret_cast<const char*>(pkt.data()), static_cast<int>(pkt.size()), 0,
                       reinterpret_cast<const sockaddr*>(&bcastAddr), sizeof(bcastAddr));
            }

            fd_set readSet;
            FD_ZERO(&readSet);
            FD_SET(m_udpSock, &readSet);
            const long waitUs = (m_assembler && m_assembler->HasIncompleteFrames()) ? 1000 : 4000;
            timeval tv = { 0, waitUs }; // 1ms fast NACK check during recovery, 4ms idle
            int sel = select(0, &readSet, nullptr, nullptr, &tv);

            if (sel > 0) {
                // Drain all arrived UDP fragments in one pass so a 40-packet burst is assembled
                // within microseconds instead of taking 40 select() iterations!
                for (int drain = 0; drain < 128 && m_running.load(); ++drain) {
                    sockaddr_in fromAddr = {};
                    int fromLen = sizeof(fromAddr);
                    int recvd = recvfrom(m_udpSock, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0,
                                         reinterpret_cast<sockaddr*>(&fromAddr), &fromLen);
                    if (recvd < 4) break;

                    {
                        std::lock_guard<std::mutex> lock(m_peerMutex);
                        m_peerAddr = fromAddr;
                        m_hasActivePeer = true;
                    }

                    uint16_t magic16 = *reinterpret_cast<const uint16_t*>(buf.data());
                    if (magic16 == AIRSCREEN_UDP_MAGIC) {
                        uint8_t pktType = buf[2];
                        if (pktType == PKT_VIDEO_FRAG && m_assembler) {
                            std::vector<AirScreenNackPacket> nacks;
                            bool needPli = false;
                            m_assembler->IngestUdpFragment(buf.data(), recvd, util::NowMillis(), &nacks, &needPli);
                            for (const auto& n : nacks) {
                                sendto(m_udpSock, reinterpret_cast<const char*>(&n), sizeof(n), 0,
                                       reinterpret_cast<const sockaddr*>(&fromAddr), fromLen);
                            }
                            if (needPli) {
                                RequestKeyFrameFromHost();
                            }
                        } else if (pktType == PKT_CURSOR_POS && recvd >= static_cast<int>(sizeof(AirScreenCursorPosPacket))) {
                            AirScreenCursorPosPacket cpkt = {};
                            memcpy(&cpkt, buf.data(), sizeof(cpkt));
                            if (m_clientCallbacks) {
                                media::CursorPacket cur = {};
                                cur.visible = (cpkt.visible != 0);
                                cur.x = cpkt.x;
                                cur.y = cpkt.y;
                                cur.shape_hash = cpkt.shape_hash;
                                cur.capture_qpc_us = cpkt.capture_ts_us;
                                m_clientCallbacks->OnCursorPacketReceived(cur);
                            }
                        } else if (pktType == PKT_PATH_PROBE && recvd >= static_cast<int>(sizeof(AirScreenPathProbePacket))) {
                            AirScreenPathProbePacket probe = {};
                            memcpy(&probe, buf.data(), sizeof(probe));
                            if (probe.is_pong == 0) {
                                const float hostRttMs = static_cast<float>(static_cast<uint32_t>(probe.reserved & 0xFFFFFFFFULL)) / 100.0f;
                                if (m_assembler && hostRttMs > 0.0f) {
                                    m_assembler->SetEstimatedRttMs(hostRttMs);
                                }
                                probe.is_pong = 1;
                                sendto(m_udpSock, reinterpret_cast<const char*>(&probe), sizeof(probe), 0,
                                       reinterpret_cast<const sockaddr*>(&fromAddr), fromLen);
                            }
                        } else if (pktType == PKT_INPUT_EVENT && m_clientCallbacks &&
                                   recvd >= static_cast<int>(sizeof(AirScreenInputPacket))) {
                            AirScreenInputPacket inp = {};
                            memcpy(&inp, buf.data(), sizeof(inp));
                            m_clientCallbacks->OnInputPacketFromHost(inp);
                        }
                    }
                }
            }

            if (m_assembler && m_hasActivePeer) {
                std::vector<AirScreenNackPacket> nacks;
                bool needPli = false;
                m_assembler->CheckTimeouts(util::NowMillis(), &nacks, &needPli);
                sockaddr_in dst = {};
                {
                    std::lock_guard<std::mutex> lock(m_peerMutex);
                    dst = m_peerAddr;
                }
                for (const auto& n : nacks) {
                    sendto(m_udpSock, reinterpret_cast<const char*>(&n), sizeof(n), 0,
                           reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
                }
                if (needPli) {
                    RequestKeyFrameFromHost();
                }
            }
        }

        if (hMmcss) AvRevertMmThreadCharacteristics(hMmcss);
    }

    uint16_t m_basePort = AIRSCREEN_DEFAULT_CONTROL_PORT;
    uint32_t m_sessionId = 1001;
    uint32_t m_cursorSeq = 0;
    uint32_t m_probeSeq = 0;
    std::atomic<bool> m_running{false};
    std::atomic<AirScreenNetMedium> m_activeMedium{AS_NET_WIFI_5G};
    std::atomic<uint32_t> m_measuredRttX100{0};
    std::atomic<uint32_t> m_nackRetransCount{0};
    std::atomic<uint64_t> m_lastNackRxMs{0};

    SOCKET m_udpSock = INVALID_SOCKET;
    SOCKET m_tcpCtrlSock = INVALID_SOCKET;
    SOCKET m_tcpListenSock = INVALID_SOCKET;

    std::mutex m_peerMutex;
    sockaddr_in m_peerAddr = {};
    bool m_hasActivePeer = false;

    IHostNetworkCallbacks* m_hostCallbacks = nullptr;
    IClientNetworkCallbacks* m_clientCallbacks = nullptr;
    DiscoveredPeer m_selfInfo;

    VideoFramePacketizer m_packetizer;
    std::unique_ptr<VideoFrameAssembler> m_assembler;

    std::thread m_hostRecvThread;
    std::thread m_clientRecvThread;

    std::mutex m_sendMutex;
    std::condition_variable m_sendCv;
    std::deque<media::EncodedFramePacket> m_sendQueue;
    std::atomic<bool> m_sendStop{true};
    std::thread m_sendThread;
    std::atomic<uint32_t> m_txDropped{0};
    std::atomic<uint32_t> m_partialFrameDrops{0};
    uint64_t m_lastTxDropLogMs = 0;
    uint64_t m_retransWindowStartMs = 0;
    uint32_t m_retransWindowCount = 0;
    std::atomic<uint64_t> m_lastPliSentMs{0};
};

std::unique_ptr<INetworkEngine> CreateWinsockNetworkEngine() {
    return std::make_unique<WinsockNetworkEngine>();
}

} // namespace airscreen::net
#endif
