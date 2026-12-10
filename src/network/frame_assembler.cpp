#include "airscreen_frame_assembler.h"
#include <string.h>
#include <algorithm>

namespace airscreen::net {

std::vector<std::vector<uint8_t>> VideoFramePacketizer::PacketizeFrame(
    uint32_t session_id,
    uint32_t frame_id,
    bool is_keyframe,
    uint32_t capture_ts_us,
    const uint8_t* nalu_data,
    size_t nalu_size)
{
    std::vector<std::vector<uint8_t>> packets;
    if (!nalu_data || nalu_size == 0) return packets;

    const size_t maxPayload = AIRSCREEN_MAX_VIDEO_FRAG_PAYLOAD; // 1376 bytes
    uint16_t fragCount = static_cast<uint16_t>((nalu_size + maxPayload - 1) / maxPayload);
    packets.reserve(fragCount);

    std::lock_guard<std::mutex> lock(m_mutex);

    const size_t baseCursor = m_writeCursor;
    for (uint16_t idx = 0; idx < fragCount; ++idx) {
        size_t offset = static_cast<size_t>(idx) * maxPayload;
        uint16_t chunkLen = static_cast<uint16_t>((std::min)(maxPayload, nalu_size - offset));

        AirScreenVideoFragHeader hdr = {};
        hdr.magic = AIRSCREEN_UDP_MAGIC;
        hdr.pkt_type = PKT_VIDEO_FRAG;
        hdr.frame_flags = (is_keyframe ? FRAME_FLAG_KEYFRAME : 0) |
                          ((idx + 1 == fragCount) ? FRAME_FLAG_END_FRAME : 0);
        hdr.session_id = session_id;
        hdr.frame_id = frame_id;
        hdr.frag_index = idx;
        hdr.frag_count = fragCount;
        hdr.payload_size = chunkLen;
        hdr.reserved = 0;
        hdr.capture_ts_us = capture_ts_us;

        const size_t pktLen = sizeof(AirScreenVideoFragHeader) + chunkLen;
        std::vector<uint8_t> pkt(pktLen);
        memcpy(pkt.data(), &hdr, sizeof(hdr));
        memcpy(pkt.data() + sizeof(hdr), nalu_data + offset, chunkLen);

        // Save in 2048-slot zero-alloc ring buffer for O(1) NACK retransmission
        RingEntry& slot = m_ring[m_writeCursor];
        slot.frame_id = frame_id;
        slot.frag_index = idx;
        slot.packet_len = static_cast<uint16_t>(pktLen);
        memcpy(slot.raw_packet, pkt.data(), pktLen);
        m_writeCursor = (m_writeCursor + 1) % kRingCapacity;

        packets.push_back(std::move(pkt));
    }

    m_frameIndex[m_frameIndexCursor] = { frame_id, baseCursor, fragCount, true };
    m_frameIndexCursor = (m_frameIndexCursor + 1) % kFrameIndexCapacity;

    return packets;
}

std::vector<std::vector<uint8_t>> VideoFramePacketizer::HandleNackRequest(const AirScreenNackPacket& nack) {
    std::vector<std::vector<uint8_t>> retransPackets;
    std::lock_guard<std::mutex> lock(m_mutex);

    const FrameIndexEntry* indexed = nullptr;
    for (size_t k = 0; k < kFrameIndexCapacity; ++k) {
        if (m_frameIndex[k].valid && m_frameIndex[k].frame_id == nack.frame_id) {
            indexed = &m_frameIndex[k];
            break;
        }
    }

    for (uint16_t bit = 0; bit < 64; ++bit) {
        if ((nack.missing_bitmap & (1ULL << bit)) == 0) continue;
        uint16_t targetFrag = nack.base_frag_index + bit;

        // O(1) fast path when the frame is still in the 32-frame index
        if (indexed && targetFrag < indexed->frag_count) {
            const size_t slotIdx = (indexed->base_cursor + targetFrag) % kRingCapacity;
            const RingEntry& entry = m_ring[slotIdx];
            if (entry.frame_id == nack.frame_id && entry.frag_index == targetFrag &&
                entry.packet_len >= sizeof(AirScreenVideoFragHeader)) {
                std::vector<uint8_t> copyPkt(entry.raw_packet, entry.raw_packet + entry.packet_len);
                auto* hdr = reinterpret_cast<AirScreenVideoFragHeader*>(copyPkt.data());
                hdr->frame_flags |= FRAME_FLAG_RETRANS;
                retransPackets.push_back(std::move(copyPkt));
                continue;
            }
        }

        // Linear fallback in case frame index wrapped while entry still lives in 2048-slot ring
        for (const auto& entry : m_ring) {
            if (entry.frame_id == nack.frame_id && entry.frag_index == targetFrag &&
                entry.packet_len >= sizeof(AirScreenVideoFragHeader)) {
                std::vector<uint8_t> copyPkt(entry.raw_packet, entry.raw_packet + entry.packet_len);
                auto* hdr = reinterpret_cast<AirScreenVideoFragHeader*>(copyPkt.data());
                hdr->frame_flags |= FRAME_FLAG_RETRANS;
                retransPackets.push_back(std::move(copyPkt));
                break;
            }
        }
    }
    return retransPackets;
}

void VideoFrameAssembler::Reset() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_partialFrames.clear();
    m_lastCompletedFrameId = 0;
    m_hasCompletedAnyFrame = false;
    m_hasIncomplete.store(false, std::memory_order_relaxed);
}

void VideoFrameAssembler::UpdateHasIncompleteLocked() noexcept {
    bool incomplete = false;
    for (const auto& kv : m_partialFrames) {
        if (kv.second.frag_count > 0 && kv.second.received_count < kv.second.frag_count) {
            incomplete = true;
            break;
        }
    }
    m_hasIncomplete.store(incomplete, std::memory_order_relaxed);
}

void VideoFrameAssembler::BuildNacksForFrame(
    const PartialFrame& pf,
    uint16_t upToFrag,
    std::vector<AirScreenNackPacket>* out_nacks) const
{
    if (!out_nacks || pf.frag_count == 0) return;
    const uint16_t endFrag = (std::min)(pf.frag_count, static_cast<uint16_t>(upToFrag + 1));

    uint16_t cursor = 0;
    while (cursor < endFrag) {
        while (cursor < endFrag && pf.received_mask[cursor]) {
            ++cursor;
        }
        if (cursor >= endFrag) break;

        uint16_t baseFrag = cursor;
        uint16_t windowLimit = (std::min)(endFrag, static_cast<uint16_t>(baseFrag + 64));
        uint64_t bitmap = 0;
        uint16_t count = 0;

        for (uint16_t f = baseFrag; f < windowLimit; ++f) {
            if (!pf.received_mask[f]) {
                bitmap |= (1ULL << (f - baseFrag));
                ++count;
            }
        }

        if (count > 0) {
            AirScreenNackPacket nack = {};
            nack.magic = AIRSCREEN_UDP_MAGIC;
            nack.pkt_type = PKT_NACK_REQ;
            nack.session_id = pf.session_id;
            nack.frame_id = pf.frame_id;
            nack.base_frag_index = baseFrag;
            nack.missing_count = count;
            nack.missing_bitmap = bitmap;
            out_nacks->push_back(nack);
        }

        cursor = windowLimit;
    }
}

// Drains completed frames from m_partialFrames in strict sequential order:
// - If a newer IDR keyframe is 100% complete anywhere in m_partialFrames, it resets the H.264
//   reference chain, so any older incomplete frames before that IDR are purged immediately.
// - Otherwise, completed P-frames are emitted ONLY from the front (m_partialFrames.begin())
//   when no older incomplete frame is still waiting for NACK retransmission! Previously,
//   completing small Frame N+1 while large Frame N was waiting 5ms for 1 NACKed packet erased
//   Frame N and delivered Frame N+1 out-of-order, causing both frames to be lost and triggering
//   frequent micro-stutters in 25 Mbps mode and during window resize/fullscreen!
bool VideoFrameAssembler::DrainCompletedFramesLocked(bool* out_need_pli_idr) {
    bool emittedAny = false;

    // 1. Check if any completed keyframe exists; if so, purge all frames older than the newest completed keyframe
    uint32_t newestCompletedKeyId = 0;
    bool hasCompletedKey = false;
    for (const auto& kv : m_partialFrames) {
        const auto& candidate = kv.second;
        if (candidate.is_keyframe && candidate.frag_count > 0 &&
            candidate.received_count == candidate.frag_count) {
            newestCompletedKeyId = candidate.frame_id;
            hasCompletedKey = true;
        }
    }
    if (hasCompletedKey) {
        for (auto it = m_partialFrames.begin(); it != m_partialFrames.end(); ) {
            if (static_cast<int32_t>(it->first - newestCompletedKeyId) < 0) {
                it = m_partialFrames.erase(it);
            } else {
                ++it;
            }
        }
    }

    // 2. Drain completed frames strictly from the head of m_partialFrames
    while (!m_partialFrames.empty()) {
        auto it = m_partialFrames.begin();
        auto& pf = it->second;
        if (pf.frag_count == 0 || pf.received_count < pf.frag_count) {
            // Head frame is still waiting for NACK retransmission; hold any completed younger P-frames
            // behind it until either the NACK arrives or CheckTimeouts drops the head frame.
            break;
        }

        if (!pf.is_keyframe && m_hasCompletedAnyFrame && pf.frame_id != m_lastCompletedFrameId + 1) {
            // A prior frame already timed out and was erased: request PLI/IDR and do not emit
            // a P-frame with a missing reference frame.
            if (out_need_pli_idr) *out_need_pli_idr = true;
            m_partialFrames.erase(it);
            continue;
        }

        size_t totalBytes = 0;
        for (const auto& frag : pf.fragments) totalBytes += frag.size();

        std::vector<uint8_t> assembled;
        assembled.reserve(totalBytes);
        for (const auto& frag : pf.fragments) {
            assembled.insert(assembled.end(), frag.begin(), frag.end());
        }

        uint32_t doneId = pf.frame_id;
        bool isKey = pf.is_keyframe;
        uint32_t capTs = pf.capture_ts_us;

        m_lastCompletedFrameId = doneId;
        m_hasCompletedAnyFrame = true;
        m_partialFrames.erase(it);

        if (m_onFrameReady) {
            m_onFrameReady(doneId, isKey, capTs, assembled);
        }
        emittedAny = true;
    }

    return emittedAny;
}

bool VideoFrameAssembler::IngestUdpFragment(
    const uint8_t* udp_pkt,
    size_t pkt_len,
    uint64_t now_ms,
    std::vector<AirScreenNackPacket>* out_nacks_to_send,
    bool* out_need_pli_idr)
{
    if (out_need_pli_idr) *out_need_pli_idr = false;
    if (!udp_pkt || pkt_len < sizeof(AirScreenVideoFragHeader)) return false;

    AirScreenVideoFragHeader hdr = {};
    memcpy(&hdr, udp_pkt, sizeof(hdr));

    if (hdr.magic != AIRSCREEN_UDP_MAGIC || hdr.pkt_type != PKT_VIDEO_FRAG) return false;
    if (hdr.frag_count == 0 || hdr.frag_index >= hdr.frag_count) return false;
    if (sizeof(AirScreenVideoFragHeader) + hdr.payload_size > pkt_len) return false;

    std::lock_guard<std::mutex> lock(m_mutex);

    const bool isKeyFrag = (hdr.frame_flags & FRAME_FLAG_KEYFRAME) != 0;
    if (m_hasCompletedAnyFrame) {
        if ((m_lastKnownSessionId != 0 && hdr.session_id != m_lastKnownSessionId) ||
            (isKeyFrag && hdr.frame_id == 0 && m_lastCompletedFrameId > 0)) {
            m_partialFrames.clear();
            m_hasCompletedAnyFrame = false;
            m_lastCompletedFrameId = 0;
        }
    }
    m_lastKnownSessionId = hdr.session_id;

    // Ignore obsolete frames already decoded
    if (m_hasCompletedAnyFrame && static_cast<int32_t>(hdr.frame_id - m_lastCompletedFrameId) <= 0) {
        return false;
    }

    // If a fragment of a newer frame arrives while an older frame in m_partialFrames is still
    // incomplete and hasn't sent its first NACK yet (which happens when the older frame lost its
    // tail END_FRAME fragment!), trigger NACK for the older frame immediately!
    for (auto& kv : m_partialFrames) {
        auto& older = kv.second;
        if (static_cast<int32_t>(older.frame_id - hdr.frame_id) < 0 &&
            older.frag_count > 0 && older.received_count < older.frag_count &&
            older.nack_rounds == 0) {
            BuildNacksForFrame(older, older.frag_count - 1, out_nacks_to_send);
            older.nack_rounds = 1;
            older.last_nack_ms = now_ms;
        }
    }

    auto& pf = m_partialFrames[hdr.frame_id];
    if (pf.frag_count == 0) {
        pf.session_id = hdr.session_id;
        pf.frame_id = hdr.frame_id;
        pf.frag_count = hdr.frag_count;
        pf.is_keyframe = isKeyFrag;
        pf.capture_ts_us = hdr.capture_ts_us;
        pf.first_arrival_ms = now_ms;
        pf.last_nack_ms = now_ms;
        pf.nack_rounds = 0;
        pf.received_mask.assign(hdr.frag_count, false);
        pf.fragments.resize(hdr.frag_count);
    }

    if (!pf.received_mask[hdr.frag_index]) {
        pf.received_mask[hdr.frag_index] = true;
        const uint8_t* payloadPtr = udp_pkt + sizeof(AirScreenVideoFragHeader);
        pf.fragments[hdr.frag_index].assign(payloadPtr, payloadPtr + hdr.payload_size);
        pf.received_count++;
    }

    if (hdr.frag_index > pf.highest_frag_seen) {
        pf.highest_frag_seen = hdr.frag_index;
    }

    // Immediate NACK detection when END_FRAME arrives (or out-of-order gap >= 3 fragments inside a large frame)
    if (pf.nack_rounds == 0 && pf.received_count < pf.frag_count) {
        if (hdr.frame_flags & FRAME_FLAG_END_FRAME) {
            BuildNacksForFrame(pf, pf.frag_count - 1, out_nacks_to_send);
            pf.nack_rounds = 1;
            pf.last_nack_ms = now_ms;
        } else if (pf.highest_frag_seen >= pf.received_count + 2) {
            BuildNacksForFrame(pf, pf.highest_frag_seen, out_nacks_to_send);
            pf.nack_rounds = 1;
            pf.last_nack_ms = now_ms;
        }
    }

    if (pf.received_count == pf.frag_count) {
        bool emitted = DrainCompletedFramesLocked(out_need_pli_idr);
        UpdateHasIncompleteLocked();
        return emitted;
    }

    UpdateHasIncompleteLocked();
    return false;
}

void VideoFrameAssembler::CheckTimeouts(
    uint64_t now_ms,
    std::vector<AirScreenNackPacket>* out_nacks_to_send,
    bool* out_need_pli_idr)
{
    if (out_need_pli_idr) *out_need_pli_idr = false;
    std::lock_guard<std::mutex> lock(m_mutex);

    bool erasedAny = false;
    for (auto it = m_partialFrames.begin(); it != m_partialFrames.end(); ) {
        auto& pf = it->second;
        if (pf.frag_count > 0 && pf.received_count == pf.frag_count) {
            ++it;
            continue;
        }

        uint64_t ageMs = (now_ms >= pf.first_arrival_ms) ? (now_ms - pf.first_arrival_ms) : 0;
        uint64_t sinceLastNackMs = (now_ms >= pf.last_nack_ms) ? (now_ms - pf.last_nack_ms) : 0;
        const float rttMs = static_cast<float>(m_estimatedRttX100.load(std::memory_order_relaxed)) / 100.0f;

        const uint64_t initialWaitMs = (rttMs > 10.0f) ? 4ull : 2ull;
        uint64_t reWaitMs = (rttMs > 6.0f)
            ? static_cast<uint64_t>(rttMs * 1.25f + 4.0f)
            : 8ull;
        if (reWaitMs < 8ull) reWaitMs = 8ull;
        if (pf.nack_rounds >= 2) {
            reWaitMs <<= 1;
        }
        if (reWaitMs > 140ull) reWaitMs = 140ull;

        const bool needInitialNack = (pf.nack_rounds == 0) && (ageMs >= initialWaitMs);
        const bool needRetryNack = (pf.nack_rounds >= 1) && (pf.nack_rounds < 3) && (sinceLastNackMs >= reWaitMs);
        if (needInitialNack || needRetryNack) {
            BuildNacksForFrame(pf, pf.frag_count - 1, out_nacks_to_send);
            pf.nack_rounds++;
            pf.last_nack_ms = now_ms;
        }

        const uint64_t rttGraceMs = (rttMs > 5.0f)
            ? (std::min<uint64_t>)(120ull, static_cast<uint64_t>(rttMs * 1.6f))
            : 0ull;
        const uint64_t baseDeadlineMs = pf.is_keyframe
            ? (60ull + static_cast<uint64_t>(pf.frag_count))
            : (12ull + static_cast<uint64_t>(pf.frag_count) / 3ull);
        const uint64_t deadlineMs = baseDeadlineMs + rttGraceMs;
        if (ageMs > deadlineMs) {
            if (out_need_pli_idr) *out_need_pli_idr = true;
            it = m_partialFrames.erase(it);
            erasedAny = true;
        } else {
            ++it;
        }
    }

    if (erasedAny && !m_partialFrames.empty()) {
        DrainCompletedFramesLocked(out_need_pli_idr);
    }
    UpdateHasIncompleteLocked();
}

} // namespace airscreen::net
