#ifndef AIRSCREEN_FRAME_ASSEMBLER_H
#define AIRSCREEN_FRAME_ASSEMBLER_H

#include "airscreen_protocol.h"
#include <stdint.h>
#include <stddef.h>
#include <vector>
#include <map>
#include <mutex>
#include <atomic>
#include <functional>

namespace airscreen::net {

#pragma pack(push, 1)
// NACK Retransmission Request Packet (Client -> Host, 24 bytes)
struct AirScreenNackPacket {
    uint16_t magic;            // AIRSCREEN_UDP_MAGIC (0x4153)
    uint8_t  pkt_type;         // PKT_NACK_REQ (0x04)
    uint8_t  reserved;
    uint32_t session_id;
    uint32_t frame_id;         // Frame that is missing fragments
    uint16_t base_frag_index;  // Starting fragment index of the 64-bit missing bitmap
    uint16_t missing_count;
    uint64_t missing_bitmap;   // Bit i == 1 means fragment (base_frag_index + i) is missing
};

// Picture Loss Indication / IDR Keyframe Request Packet (Client -> Host, 12 bytes)
struct AirScreenPliIdrPacket {
    uint16_t magic;            // AIRSCREEN_UDP_MAGIC (0x4153)
    uint8_t  pkt_type;         // PKT_PLI_IDR_REQ (0x05)
    uint8_t  reason_code;      // 1=Timeout, 2=DecodeError, 3=FirstFrame
    uint32_t session_id;
    uint32_t last_good_frame_id;
};
#pragma pack(pop)

// Host-side UDP Video Fragmenter & 4096-slot NACK Retransmission Ring Buffer
class VideoFramePacketizer {
public:
    static constexpr size_t kRingCapacity = 4096;

    VideoFramePacketizer() : m_ring(kRingCapacity) {}

    // Splits an H.264 access unit into <= 1400-byte UDP packets (24B header + <=1376B payload)
    // and stores each packet in the 2048-slot NACK ring buffer.
    std::vector<std::vector<uint8_t>> PacketizeFrame(
        uint32_t session_id,
        uint32_t frame_id,
        bool is_keyframe,
        uint32_t capture_ts_us,
        const uint8_t* nalu_data,
        size_t nalu_size);

    // Looks up requested missing fragments from the ring buffer and marks them with FRAME_FLAG_RETRANS
    std::vector<std::vector<uint8_t>> HandleNackRequest(const AirScreenNackPacket& nack);

private:
    static constexpr size_t kFrameIndexCapacity = 64;

    struct RingEntry {
        uint32_t frame_id = UINT32_MAX;
        uint16_t frag_index = UINT16_MAX;
        uint16_t packet_len = 0;
        uint8_t  raw_packet[AIRSCREEN_MAX_UDP_PACKET_SIZE] = {};
    };

    struct FrameIndexEntry {
        uint32_t frame_id = UINT32_MAX;
        size_t   base_cursor = 0;
        uint16_t frag_count = 0;
        bool     valid = false;
    };

    std::mutex m_mutex;
    std::vector<RingEntry> m_ring;
    size_t m_writeCursor = 0;
    FrameIndexEntry m_frameIndex[kFrameIndexCapacity] = {};
    size_t m_frameIndexCursor = 0;
};

// Client-side (Surface Go) In-Order Zero-Delay Depacketizer & NACK / PLI Generator
class VideoFrameAssembler {
public:
    using FrameReadyCallback = std::function<void(
        uint32_t frame_id,
        bool is_keyframe,
        uint32_t capture_ts_us,
        const std::vector<uint8_t>& assembled_nalu)>;

    explicit VideoFrameAssembler(FrameReadyCallback on_frame_ready)
        : m_onFrameReady(std::move(on_frame_ready)) {}

    // Ingests a single UDP fragment packet. Emits completed frames in strict frame_id order so a
    // tiny P-frame arriving ahead of a NACKed large frame never destroys the NACKed frame.
    bool IngestUdpFragment(
        const uint8_t* udp_pkt,
        size_t pkt_len,
        uint64_t now_ms,
        std::vector<AirScreenNackPacket>* out_nacks_to_send,
        bool* out_need_pli_idr);

    // Periodic housekeeping (e.g. every 4ms) to check if an incomplete frame needs re-NACK or exceeded deadline
    void CheckTimeouts(
        uint64_t now_ms,
        std::vector<AirScreenNackPacket>* out_nacks_to_send,
        bool* out_need_pli_idr);

    bool HasIncompleteFrames() const noexcept {
        return m_hasIncomplete.load(std::memory_order_relaxed);
    }

    void SetEstimatedRttMs(float rtt_ms) noexcept {
        if (rtt_ms < 0.0f) rtt_ms = 0.0f;
        if (rtt_ms > 500.0f) rtt_ms = 500.0f;
        m_estimatedRttX100.store(static_cast<uint32_t>(rtt_ms * 100.0f + 0.5f), std::memory_order_relaxed);
    }

    float GetEstimatedRttMs() const noexcept {
        return static_cast<float>(m_estimatedRttX100.load(std::memory_order_relaxed)) / 100.0f;
    }

    void Reset();

private:
    struct PartialFrame {
        uint32_t session_id = 0;
        uint32_t frame_id = 0;
        uint16_t frag_count = 0;
        uint16_t received_count = 0;
        bool     is_keyframe = false;
        uint32_t capture_ts_us = 0;
        uint64_t first_arrival_ms = 0;
        uint64_t last_nack_ms = 0;
        uint8_t  nack_rounds = 0;
        uint16_t highest_frag_seen = 0;
        std::vector<bool> received_mask;
        std::vector<std::vector<uint8_t>> fragments;
    };

    void BuildNacksForFrame(const PartialFrame& pf, uint16_t upToFrag,
                            std::vector<AirScreenNackPacket>* out_nacks) const;

    bool DrainCompletedFramesLocked(bool* out_need_pli_idr);
    void UpdateHasIncompleteLocked() noexcept;

    std::mutex m_mutex;
    FrameReadyCallback m_onFrameReady;
    std::map<uint32_t, PartialFrame> m_partialFrames;
    std::atomic<bool> m_hasIncomplete{false};
    std::atomic<uint32_t> m_estimatedRttX100{0};
    uint32_t m_lastCompletedFrameId = 0;
    uint32_t m_lastKnownSessionId = 0;
    bool m_hasCompletedAnyFrame = false;
};

} // namespace airscreen::net

#endif // AIRSCREEN_FRAME_ASSEMBLER_H
