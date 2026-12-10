#ifndef AIRSCREEN_NETWORK_H
#define AIRSCREEN_NETWORK_H

#include "airscreen_types.h"
#include "airscreen_media.h"
#include "airscreen_protocol.h"
#include <string>
#include <vector>
#include <functional>

namespace airscreen::net {

struct DiscoveredPeer {
    std::string         device_id;
    std::string         device_name;        // 如 "Surface-Go-副屏"
    std::string         device_model;
    uint32_t            native_width = 1800;
    uint32_t            native_height = 1200;
    uint32_t            native_refresh_hz = 60;
    uint32_t            recommended_dpi = 150;
    std::string         best_ip;            // 自动优选出的最佳可达 IP (有线优先)
    uint16_t            control_port = 47890;
    AirScreenNetMedium  best_medium = AS_NET_WIFI_5G;
    uint64_t            last_seen_ms = 0;
};

// 主机端网络回调接口
class IHostNetworkCallbacks {
public:
    virtual ~IHostNetworkCallbacks() = default;
    virtual void OnPeerDiscovered(const DiscoveredPeer& peer) = 0;
    virtual void OnClientHandshakeSuccess(const DiscoveredPeer& client_info) = 0;
    virtual void OnClientRequestKeyFrame() = 0; // 收到 PLI/IDR 请求，通知编码器下一帧强制编 IDR
    virtual void OnNetworkPathChanged(const std::string& new_ip, AirScreenNetMedium new_medium, float rtt_ms) = 0;
    virtual void OnClientDisconnected(AirScreenError reason) = 0;
    // 接收端回传的流水线计时（解码/渲染/丢帧/队列深度），用于真实延迟显示与自适应码率
    virtual void OnClientStatsReceived(uint32_t render_fps_x10, uint32_t decode_us,
                                       uint32_t render_us, uint32_t dropped_frames,
                                       uint32_t queue_depth) = 0;
    virtual void OnPathProbePong(float rtt_ms) { (void)rtt_ms; }
    virtual void OnInputPacketFromClient(const AirScreenInputPacket& pkt) { (void)pkt; }
};

// 接收端网络回调接口
class IClientNetworkCallbacks {
public:
    virtual ~IClientNetworkCallbacks() = default;
    virtual void OnHostConnected(const std::string& host_name, const AirScreenDisplayMode& stream_mode) = 0;
    virtual void OnHostConnectedWithMode(const std::string& host_name,
                                         const AirScreenDisplayMode& stream_mode,
                                         AirScreenWorkMode work_mode) {
        (void)work_mode;
        OnHostConnected(host_name, stream_mode);
    }
    // 收齐一帧完整 H.264 码流后立即回调交给解码器
    virtual void OnVideoFrameAssembled(uint32_t frame_id, bool is_keyframe, uint64_t capture_ts_us, const uint8_t* data, size_t size) = 0;
    // 收到独立高频光标包后立即回调
    virtual void OnCursorPacketReceived(const media::CursorPacket& cursor) = 0;
    virtual void OnInputPacketFromHost(const AirScreenInputPacket& pkt) { (void)pkt; }
    virtual void OnHostDisconnected(AirScreenError reason) = 0;
};

class INetworkEngine {
public:
    virtual ~INetworkEngine() = default;

    // 启动主机端网络服务 (开启设备发现监听 + TCP/UDP 发送栈)
    virtual AirScreenError StartHostEngine(uint16_t base_port, IHostNetworkCallbacks* callbacks) = 0;

    // 主机主动发起连接到指定接收端 (支持从发现列表连接或手动输入 IP 连接)
    virtual AirScreenError ConnectToClient(const std::string& client_ip, uint16_t control_port, const AirScreenDisplayMode& mode) = 0;
    virtual AirScreenError ConnectToClient(const std::string& client_ip, uint16_t control_port,
                                           const AirScreenDisplayMode& mode, AirScreenWorkMode work_mode) {
        (void)work_mode;
        return ConnectToClient(client_ip, control_port, mode);
    }

    // 主机发送一帧编码后的 H.264 视频 (内部自动切分为 ≤1400B UDP 分片并存入 512 槽位 NACK 环形缓存)
    virtual AirScreenError SendEncodedVideoFrame(const media::EncodedFramePacket& frame) = 0;

    // 主机发送高频硬件光标更新
    virtual AirScreenError SendCursorUpdate(const media::CursorPacket& cursor) = 0;

    // 跨屏键鼠共享 UDP 输入包发送 (redundant=true 时双发防丢包)
    virtual AirScreenError SendInputPacket(const AirScreenInputPacket& pkt, bool redundant = false) {
        (void)pkt;
        (void)redundant;
        return AS_OK;
    }

    // 启动接收端 (Surface Go) 网络服务 (周期性广播本机能力并等待主机连接)
    virtual AirScreenError StartClientEngine(
        const DiscoveredPeer& self_announce_info,
        IClientNetworkCallbacks* callbacks) = 0;

    // 接收端主动请求主机立即发送 IDR 关键帧 (当解码器报错或分片超时丢弃时调用)
    virtual void RequestKeyFrameFromHost() = 0;

    // 接收端回传本机流水线计时，让主机能显示真实解码/渲染延迟并做自适应码率
    virtual void SendClientStats(uint32_t render_fps_x10, uint32_t decode_us,
                                 uint32_t render_us, uint32_t dropped_frames,
                                 uint32_t queue_depth) = 0;

    virtual void SendPathProbe(uint64_t host_qpc_us) { (void)host_qpc_us; }
    virtual AirScreenNetMedium GetActiveMedium() const { return AS_NET_WIFI_5G; }
    virtual uint32_t GetNackRetransmitCount() const { return 0; }
    virtual uint32_t GetTxCongestionCount() const { return 0; }
    virtual float GetMeasuredRttMs() const { return 0.0f; }

    virtual void Stop() = 0;
};

} // namespace airscreen::net
#endif // AIRSCREEN_NETWORK_H
