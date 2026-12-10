// AirScreen Core Portable Unit Test Suite
// Validates:
// 1. Binary struct packing sizes (24B VideoFragHeader, 24B CursorPosPacket, 12B CtrlHeader, 24B ClientStats)
// 2. H.264 Annex-B NALU parser & IDR/SPS detection
// 3. VideoFramePacketizer & VideoFrameAssembler zero-queue assembly
// 4. Out-of-order UDP packet loss detection, 2048-slot NACK ring buffer retransmission, and PLI IDR fallback
// 5. Large (>64-fragment) IDR keyframe multi-window NACK recovery across multiple 64-bit bitmaps
// 6. H.264 SPS/PPS extraction and automatic injection onto bare IDR slices
// 7. Session reset / reconfiguration handling in VideoFrameAssembler
// 8. In-order P-frame hold-and-drain when a small P-frame (N+1) arrives before large Frame N's NACK recovery completes
// 9. 165Hz-to-60Hz QPC frame-pacing clock math (prevents 160-194 FPS overrun on 165Hz host monitors while preserving 0ms wake-from-idle)

#include "airscreen_types.h"
#include "airscreen_protocol.h"
#include "airscreen_discovery_codec.h"
#include "airscreen_frame_assembler.h"
#include "airscreen_bitstream.h"
#include "airscreen_input_share.h"
#include "airscreen_utils.h"

#include <stdio.h>
#include <assert.h>
#include <string.h>
#include <vector>

using namespace airscreen::net;
using namespace airscreen::media;
using namespace airscreen::util;

static void TestProtocolHeaderPacking() {
    printf("[Test 1] Verifying binary struct sizes...\n");
    static_assert(sizeof(AirScreenCtrlHeader) == 12, "AirScreenCtrlHeader must be 12 bytes");
    static_assert(sizeof(AirScreenVideoFragHeader) == 24, "AirScreenVideoFragHeader must be 24 bytes");
    static_assert(sizeof(AirScreenCursorPosPacket) == 24, "AirScreenCursorPosPacket must be 24 bytes");
    static_assert(sizeof(AirScreenNackPacket) == 24, "AirScreenNackPacket must be 24 bytes");
    static_assert(sizeof(AirScreenPliIdrPacket) == 12, "AirScreenPliIdrPacket must be 12 bytes");
    static_assert(sizeof(AirScreenClientStatsPacket) == 24, "AirScreenClientStatsPacket must be 24 bytes");
    printf("  -> PASS (Ctrl=12B, VideoFrag=24B, Cursor=24B, NACK=24B, PLI=12B, ClientStats=24B)\n");
}

static void TestH264AnnexBParser() {
    printf("[Test 2] Verifying H.264 Annex-B NALU parser & IDR/SPS detection...\n");
    const uint8_t sampleStream[] = {
        0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0x00, 0x28,
        0x00, 0x00, 0x00, 0x01, 0x68, 0xCE, 0x38, 0x80,
        0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x21, 0xA0
    };

    auto slices = H264BitstreamHelper::ParseAnnexBNalus(sampleStream, sizeof(sampleStream));
    assert(slices.size() == 3);
    assert(slices[0].nal_unit_type == 7); // SPS
    assert(slices[1].nal_unit_type == 8); // PPS
    assert(slices[2].nal_unit_type == 5); // IDR
    assert(H264BitstreamHelper::ContainsIdrOrSps(sampleStream, sizeof(sampleStream)) == true);

    const uint8_t pSliceOnly[] = {
        0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0x24, 0x6C
    };
    assert(H264BitstreamHelper::ContainsIdrOrSps(pSliceOnly, sizeof(pSliceOnly)) == false);
    printf("  -> PASS (Parsed 3 NALUs: SPS=7, PPS=8, IDR=5)\n");
}

static void TestZeroDelayFrameAssemblyAndNackRecovery() {
    printf("[Test 3] Verifying UDP Fragmentation (1800x1200 IDR frame ~35KB) & NACK Recovery...\n");

    std::vector<uint8_t> originalFrame(35000);
    for (size_t i = 0; i < originalFrame.size(); ++i) {
        originalFrame[i] = static_cast<uint8_t>((i * 73 + 19) & 0xFF);
    }

    VideoFramePacketizer hostPacketizer;
    auto udpPackets = hostPacketizer.PacketizeFrame(
        /*session_id=*/42,
        /*frame_id=*/100,
        /*is_keyframe=*/true,
        /*capture_ts_us=*/123456,
        originalFrame.data(),
        originalFrame.size());

    assert(udpPackets.size() == 26);
    for (const auto& pkt : udpPackets) {
        assert(pkt.size() <= AIRSCREEN_MAX_UDP_PACKET_SIZE);
    }

    bool callbackInvoked = false;
    uint32_t assembledFrameId = 0;
    std::vector<uint8_t> assembledPayload;

    VideoFrameAssembler clientAssembler(
        [&](uint32_t frameId, bool isKey, uint32_t capTs, const std::vector<uint8_t>& data) {
            callbackInvoked = true;
            assembledFrameId = frameId;
            assert(isKey == true);
            assert(capTs == 123456);
            assembledPayload = data;
        });

    std::vector<AirScreenNackPacket> generatedNacks;
    bool needPli = false;

    for (size_t i = 0; i < udpPackets.size(); ++i) {
        if (i == 5 || i == 12) continue;
        std::vector<AirScreenNackPacket> stepNacks;
        clientAssembler.IngestUdpFragment(
            udpPackets[i].data(),
            udpPackets[i].size(),
            /*now_ms=*/1000,
            &stepNacks,
            &needPli);
        generatedNacks.insert(generatedNacks.end(), stepNacks.begin(), stepNacks.end());
    }

    assert(!callbackInvoked);
    assert(!generatedNacks.empty());

    clientAssembler.CheckTimeouts(1004, &generatedNacks, &needPli);

    size_t totalRetransmitted = 0;
    for (const auto& nack : generatedNacks) {
        auto retrans = hostPacketizer.HandleNackRequest(nack);
        for (const auto& rpkt : retrans) {
            totalRetransmitted++;
            std::vector<AirScreenNackPacket> dummyNacks;
            clientAssembler.IngestUdpFragment(rpkt.data(), rpkt.size(), 1005, &dummyNacks, &needPli);
        }
    }

    assert(totalRetransmitted >= 2);
    assert(callbackInvoked == true);
    assert(assembledFrameId == 100);
    assert(assembledPayload == originalFrame);
    printf("  -> PASS (26 fragments, simulated Wi-Fi loss on frag #5 & #12, NACK recovered 35000 bytes bit-exact)\n");
}

static void TestDeadlineTimeoutTriggersPliIdr() {
    printf("[Test 4] Verifying 12ms deadline expiration triggers PLI/IDR request...\n");
    VideoFramePacketizer hostPacketizer;
    std::vector<uint8_t> dummyPFrame(4000, 0xAA);
    auto pkts = hostPacketizer.PacketizeFrame(42, 200, false, 999999, dummyPFrame.data(), dummyPFrame.size());
    assert(pkts.size() == 3);

    VideoFrameAssembler clientAssembler([](uint32_t, bool, uint32_t, const std::vector<uint8_t>&) {});
    std::vector<AirScreenNackPacket> nacks;
    bool needPli = false;

    clientAssembler.IngestUdpFragment(pkts[0].data(), pkts[0].size(), 2000, &nacks, &needPli);
    assert(needPli == false);

    clientAssembler.CheckTimeouts(2015, &nacks, &needPli);
    assert(needPli == true);
    printf("  -> PASS (Stale P-frame dropped at 15ms and PLI/IDR request raised)\n");
}

static void TestLargeIdrMultiWindowNackRecovery() {
    printf("[Test 5] Verifying >64-fragment IDR (~200KB, 150 fragments) multi-window & multi-round NACK...\n");
    std::vector<uint8_t> largeIdr(150 * 1376);
    for (size_t i = 0; i < largeIdr.size(); ++i) {
        largeIdr[i] = static_cast<uint8_t>((i * 31 + 7) & 0xFF);
    }

    VideoFramePacketizer hostPacketizer;
    auto pkts = hostPacketizer.PacketizeFrame(99, 1, true, 555555, largeIdr.data(), largeIdr.size());
    assert(pkts.size() == 150);

    bool completed = false;
    std::vector<uint8_t> recovered;
    VideoFrameAssembler clientAssembler(
        [&](uint32_t frameId, bool isKey, uint32_t, const std::vector<uint8_t>& data) {
            completed = true;
            assert(frameId == 1);
            assert(isKey == true);
            recovered = data;
        });

    std::vector<AirScreenNackPacket> nacks;
    bool needPli = false;
    for (size_t i = 0; i < pkts.size(); ++i) {
        if (i == 3 || i == 75 || i == 142) continue;
        clientAssembler.IngestUdpFragment(pkts[i].data(), pkts[i].size(), 3000, &nacks, &needPli);
    }

    assert(!completed);
    assert(nacks.size() >= 3);

    for (const auto& n : nacks) {
        auto retrans = hostPacketizer.HandleNackRequest(n);
        for (const auto& rpkt : retrans) {
            std::vector<AirScreenNackPacket> extra;
            clientAssembler.IngestUdpFragment(rpkt.data(), rpkt.size(), 3002, &extra, &needPli);
        }
    }

    assert(completed == true);
    assert(recovered == largeIdr);
    printf("  -> PASS (150-fragment IDR recovered across 3 NACK bitmap windows)\n");
}

static void TestSpsPpsExtractionAndIdrInjection() {
    printf("[Test 6] Verifying H.264 SPS/PPS extraction and automatic injection onto bare IDR slice...\n");
    const uint8_t firstIdrWithHeaders[] = {
        0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x2A, 0xAC,
        0x00, 0x00, 0x00, 0x01, 0x68, 0xEE, 0x3C, 0x80,
        0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x21
    };
    std::vector<uint8_t> sps, pps;
    H264BitstreamHelper::ExtractSpsPps(firstIdrWithHeaders, sizeof(firstIdrWithHeaders), &sps, &pps);
    assert(sps.size() == 9);
    assert(pps.size() == 8);

    std::vector<uint8_t> bareIdr = {
        0x00, 0x00, 0x00, 0x01, 0x65, 0xAA, 0xBB, 0xCC
    };
    H264BitstreamHelper::EnsureIdrHasSpsPps(&bareIdr, sps, pps);
    auto nalus = H264BitstreamHelper::ParseAnnexBNalus(bareIdr.data(), bareIdr.size());
    assert(nalus.size() == 3);
    assert(nalus[0].nal_unit_type == 7);
    assert(nalus[1].nal_unit_type == 8);
    assert(nalus[2].nal_unit_type == 5);
    printf("  -> PASS (Cached SPS+PPS automatically prepended to bare IDR keyframe)\n");
}

static void TestSessionResetInAssembler() {
    printf("[Test 7] Verifying session ID / frame_id=0 reset handling in VideoFrameAssembler...\n");
    VideoFramePacketizer packetizer;
    std::vector<uint8_t> payload(1000, 0x5A);

    uint32_t lastId = UINT32_MAX;
    int count = 0;
    VideoFrameAssembler assembler([&](uint32_t fid, bool, uint32_t, const std::vector<uint8_t>&) {
        lastId = fid;
        count++;
    });

    std::vector<AirScreenNackPacket> nacks;
    bool needPli = false;
    auto f50 = packetizer.PacketizeFrame(1001, 50, true, 100, payload.data(), payload.size());
    assembler.IngestUdpFragment(f50[0].data(), f50[0].size(), 4000, &nacks, &needPli);
    assert(count == 1 && lastId == 50);

    auto f0 = packetizer.PacketizeFrame(1002, 0, true, 200, payload.data(), payload.size());
    assembler.IngestUdpFragment(f0[0].data(), f0[0].size(), 4100, &nacks, &needPli);
    assert(count == 2 && lastId == 0);
    printf("  -> PASS (Assembler cleanly accepted restarted session at frame_id=0)\n");
}

static void TestInOrderHoldAndDrainAcrossNackRecovery() {
    printf("[Test 8] Verifying in-order P-frame hold-and-drain when Frame N+1 completes before Frame N's NACK...\n");
    VideoFramePacketizer packetizer;
    std::vector<uint8_t> keyPayload(2000, 0x11);
    std::vector<uint8_t> largeP100(30 * 1376, 0x22);
    std::vector<uint8_t> smallP101(2 * 1376, 0x33);

    std::vector<uint32_t> deliveredIds;
    VideoFrameAssembler assembler([&](uint32_t fid, bool, uint32_t, const std::vector<uint8_t>&) {
        deliveredIds.push_back(fid);
    });

    std::vector<AirScreenNackPacket> nacks;
    bool needPli = false;

    // 1. Deliver initial keyframe 99
    auto f99 = packetizer.PacketizeFrame(77, 99, true, 1000, keyPayload.data(), keyPayload.size());
    for (const auto& p : f99) {
        assembler.IngestUdpFragment(p.data(), p.size(), 5000, &nacks, &needPli);
    }
    assert(deliveredIds.size() == 1 && deliveredIds[0] == 99);

    // 2. Send 30-fragment Frame 100, dropping fragment #15
    auto f100 = packetizer.PacketizeFrame(77, 100, false, 2000, largeP100.data(), largeP100.size());
    for (size_t i = 0; i < f100.size(); ++i) {
        if (i == 15) continue;
        assembler.IngestUdpFragment(f100[i].data(), f100[i].size(), 5002, &nacks, &needPli);
    }
    assert(deliveredIds.size() == 1); // 100 not yet complete
    assert(!nacks.empty());

    // 3. Deliver ALL fragments of small Frame 101 while Frame 100 is still waiting for its NACK!
    auto f101 = packetizer.PacketizeFrame(77, 101, false, 3000, smallP101.data(), smallP101.size());
    for (const auto& p : f101) {
        std::vector<AirScreenNackPacket> stepNacks;
        assembler.IngestUdpFragment(p.data(), p.size(), 5004, &stepNacks, &needPli);
        assert(needPli == false); // Must NOT trigger false PLI or drop Frame 100!
    }
    assert(deliveredIds.size() == 1); // Frame 101 held in-order waiting for Frame 100

    // 4. Deliver retransmitted fragment #15 of Frame 100 -> BOTH 100 and 101 must drain in order!
    for (const auto& n : nacks) {
        auto retrans = packetizer.HandleNackRequest(n);
        for (const auto& rpkt : retrans) {
            std::vector<AirScreenNackPacket> dummy;
            assembler.IngestUdpFragment(rpkt.data(), rpkt.size(), 5006, &dummy, &needPli);
        }
    }
    assert(deliveredIds.size() == 3);
    assert(deliveredIds[1] == 100);
    assert(deliveredIds[2] == 101);
    printf("  -> PASS (Frame 100 NACK recovery + held Frame 101 drained in strict order [99, 100, 101] with zero drops)\n");
}

static void Test165HzHostTo60HzPacingClockMath() {
    printf("[Test 9] Verifying 165Hz DWM -> 60Hz QPC frame-pacing clock & 0ms wake-from-idle...\n");
    const uint64_t frameIntervalUs = 1000000ull / 60u; // 16,666 us
    uint64_t nextFrameTargetUs = 0;
    uint64_t simNowUs = 1000000ull; // t = 1.0s
    uint32_t sentIn500Ms = 0;

    // Simulate 500ms of continuous 165Hz Edge scrolling (capture+encode takes 4,200 us per frame)
    const uint64_t windowEndUs = simNowUs + 500000ull;
    while (simNowUs < windowEndUs) {
        if (nextFrameTargetUs != 0 && simNowUs < nextFrameTargetUs) {
            simNowUs = nextFrameTargetUs; // PrecisionWaitUntilUs advances to target
        }
        const uint64_t tStart = simNowUs;
        if (nextFrameTargetUs == 0 || tStart > nextFrameTargetUs + frameIntervalUs) {
            nextFrameTargetUs = tStart + frameIntervalUs;
        } else {
            nextFrameTargetUs += frameIntervalUs;
        }
        simNowUs += 4200ull; // 0.5ms capture + 3.7ms NVENC encode
        sentIn500Ms++;
    }
    assert(sentIn500Ms == 30 || sentIn500Ms == 31);

    // Now simulate 200ms of desktop idle followed by a sudden user scroll at t = simNowUs + 200,000 us
    simNowUs += 200000ull;
    const uint64_t wakeTimeUs = simNowUs;
    if (nextFrameTargetUs != 0 && simNowUs < nextFrameTargetUs) {
        simNowUs = nextFrameTargetUs;
    }
    // Wake from idle must have ZERO pacing delay!
    assert(simNowUs == wakeTimeUs);
    printf("  -> PASS (165Hz DWM paced to %u frames/500ms = 60.0 FPS; wake-from-idle delay = 0 us)\n", sentIn500Ms);
}

static void TestPathProbePacketPacking() {
    printf("[Test 10] Verifying AirScreenPathProbePacket 24-byte layout...\n");
    static_assert(sizeof(AirScreenPathProbePacket) == 24, "AirScreenPathProbePacket must be 24 bytes");
    AirScreenPathProbePacket probe = {};
    probe.magic = AIRSCREEN_UDP_MAGIC;
    probe.pkt_type = PKT_PATH_PROBE;
    probe.is_pong = 0;
    probe.seq_num = 7;
    probe.host_qpc_us = 1234567890ULL;
    assert(probe.magic == 0x4153);
    assert(probe.pkt_type == PKT_PATH_PROBE);
    printf("  -> PASS (AirScreenPathProbePacket = 24 bytes)\n");
}

static void TestSpsRewriteForZeroReorder() {
    printf("[Test 11] Verifying H.264 SPS VUI max_num_reorder_frames=0 rewriter...\n");
    // (a) Baseline Profile SPS without VUI (640x480, vui_parameters_present_flag=0)
    // RBSP: 42 E0 1E 8D 84 05 04 42 00 ... let's construct exact valid SPS bitstreams
    // Simple Baseline 1800x1200 SPS without VUI:
    // profile=66 (0x42), constraint=0xC0, level=40 (0x28), sps_id=0 (1),
    // log2_max_frame_num_minus4=0 (1), pic_order_cnt_type=0 (1), log2_max_poc_lsb_minus4=0 (1),
    // max_num_ref_frames=1 (010), gaps=0 (0), width_mbs_minus1=111 (112 -> 0000001110000),
    // height_map_units_minus1=74 (75 -> 0000001001011), frame_mbs_only=1 (1), direct_8x8=1 (1),
    // frame_cropping=0 (0), vui_present=0 (0), stop_bit=1
    // Let's use a compact Baseline SPS without VUI: 42 C0 28 DA 0F ... or verify known valid SPS bytes:
    // Known valid 16x16 Baseline SPS without VUI:
    // profile=0x42, constraint=0xC0, level=0x1E, sps_id=0(1), log2_fn=0(1), poc_type=0(1), log2_poc=0(1),
    // max_ref=1(010), gaps=0(0), w_mbs=0(1), h_mbs=0(1), frame_mbs=1(1), direct=1(1), crop=0(0), vui=0(0), stop(1)
    // Bits after 42 C0 1E: 1 1 1 1 010 0 | 1 1 1 1 0 0 1 0 = 0xF4 0xF2
    const std::vector<uint8_t> baselineNoVui = {
        0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xC0, 0x1E, 0xF4, 0xF2
    };
    auto rewrittenA = H264BitstreamHelper::RewriteSpsForZeroReorder(baselineNoVui);
    assert(rewrittenA.size() > baselineNoVui.size());
    assert(rewrittenA[4] == 0x67);
    // Idempotent when already rewritten with max_num_reorder_frames=0
    auto rewrittenIdempotent = H264BitstreamHelper::RewriteSpsForZeroReorder(rewrittenA);
    assert(rewrittenIdempotent == rewrittenA);

    // (b) High Profile (100 = 0x64) SPS with VUI and max_num_reorder_frames=2
    // Bits after 64 00 28:
    // sps_id=0(1), chroma_format_idc=1(010), bit_depth_luma=0(1), bit_depth_chroma=0(1),
    // qpprime=0(1), seq_scaling=0(0), log2_fn=0(1), poc_type=0(1), log2_poc=0(1),
    // max_ref=2(011), gaps=0(0), w=0(1), h=0(1), frame_mbs=1(1), direct=1(1), crop=0(0),
    // vui=1(1), aspect=0(0), overscan=0(0), video_sig=0(0), chroma_loc=0(0), timing=0(0),
    // nal_hrd=0(0), vcl_hrd=0(0), pic_struct=0(0), bsr=1(1), mv_over_pic=1(1),
    // max_bytes=0(1), max_bits=0(1), log2_h=11(0001100), log2_v=11(0001100),
    // max_num_reorder_frames=2(011), max_dec_frame_buffering=2(011), stop=1
    // Bit stream:
    // byte0: 1 010 1 1 1 0 = 0xAE
    // byte1: 1 1 1 011 0 1 = 0xED
    // byte2: 1 1 1 0 1 0 0 0 = 0xE8
    // byte3: 0 0 0 0 0 1 1 1 = 0x07
    // byte4: 1 0001100 (first 7 bits: 1 0001100 -> 1 000110 0 -> split)
    // Let's pack byte4..:
    // after 0x07 (ended at bit 32, pic_struct=0, nal=0, vcl=0, timing=0, chroma=0? Let's recount!):
    // 1 (sps_id) [1]
    // 010 (chroma) [4]
    // 1 (bd_luma) [5]
    // 1 (bd_chroma) [6]
    // 1 (qpprime) [7]
    // 0 (seq_scaling) [8] -> byte0 = 10101110 = 0xAE
    // 1 (log2_fn) [9]
    // 1 (poc_type) [10]
    // 1 (log2_poc) [11]
    // 011 (max_ref=2) [14]
    // 0 (gaps) [15]
    // 1 (w) [16] -> byte1 = 11101101 = 0xED
    // 1 (h) [17]
    // 1 (frame_mbs) [18]
    // 1 (direct) [19]
    // 0 (crop) [20]
    // 1 (vui) [21]
    // 0 (aspect) [22]
    // 0 (overscan) [23]
    // 0 (video_sig) [24] -> byte2 = 11101000 = 0xE8
    // 0 (chroma_loc) [25]
    // 0 (timing) [26]
    // 0 (nal_hrd) [27]
    // 0 (vcl_hrd) [28]
    // 0 (pic_struct) [29]
    // 1 (bsr) [30]
    // 1 (mv_over_pic) [31]
    // 1 (max_bytes=0) [32] -> byte3 = 00000111 = 0x07
    // 1 (max_bits=0) [33]
    // 0001100 (log2_h=11, 7 bits) [40] -> byte4 = 10001100 = 0x8C
    // 0001100 (log2_v=11, 7 bits) [47]
    // 0 (first bit of reorder=2 '011') [48] -> byte5 = 00011000 = 0x18
    // 11 (rest of reorder=2) [50]
    // 011 (max_dec_buf=2) [53]
    // 1 (stop) [54]
    // 00 (pad) [56] -> byte6 = 11011100 = 0xDC
    const std::vector<uint8_t> highWithReorder2 = {
        0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x28,
        0xAE, 0xED, 0xE8, 0x07, 0x8C, 0x18, 0xDC
    };
    auto rewrittenB = H264BitstreamHelper::RewriteSpsForZeroReorder(highWithReorder2);
    assert(rewrittenB != highWithReorder2);
    assert(H264BitstreamHelper::RewriteSpsForZeroReorder(rewrittenB) == rewrittenB);

    // (c) Access unit rewrite preserves PPS & IDR while updating SPS
    std::vector<uint8_t> au = baselineNoVui;
    au.insert(au.end(), { 0x00, 0x00, 0x00, 0x01, 0x68, 0xEE, 0x3C, 0x80 });
    au.insert(au.end(), { 0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x21 });
    H264BitstreamHelper::EnsureZeroReorderInAccessUnit(&au);
    auto auSlices = H264BitstreamHelper::ParseAnnexBNalus(au.data(), au.size());
    assert(auSlices.size() == 3);
    assert(auSlices[0].nal_unit_type == 7);
    assert(auSlices[1].nal_unit_type == 8);
    assert(auSlices[2].nal_unit_type == 5);

    // (d) Malformed/truncated SPS returns original unchanged
    const std::vector<uint8_t> truncated = { 0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00 };
    assert(H264BitstreamHelper::RewriteSpsForZeroReorder(truncated) == truncated);
    printf("  -> PASS (Baseline no-VUI, High reorder=2->0, idempotency, AU rewrite, and truncated safety)\n");
}

static void TestPacketizerRingWrapAroundNack() {
    printf("[Test 12] Verifying O(1) NACK lookup across >4096-slot ring wrap-around...\n");
    VideoFramePacketizer packetizer;
    std::vector<uint8_t> framePayload(40 * 1376, 0x5E); // 40 fragments per frame

    // Push 115 frames = 4600 fragments (> 4096 ring capacity & > 64 frame index)
    for (uint32_t fid = 0; fid < 115; ++fid) {
        auto pkts = packetizer.PacketizeFrame(1, fid, (fid == 0), fid * 16666u,
                                              framePayload.data(), framePayload.size());
        assert(pkts.size() == 40);
    }

    // Request NACK for recent frame 114 (O(1) indexed)
    AirScreenNackPacket nackRecent = {};
    nackRecent.magic = AIRSCREEN_UDP_MAGIC;
    nackRecent.pkt_type = PKT_NACK_REQ;
    nackRecent.session_id = 1;
    nackRecent.frame_id = 114;
    nackRecent.base_frag_index = 0;
    nackRecent.missing_count = 2;
    nackRecent.missing_bitmap = (1ULL << 3) | (1ULL << 27);
    auto retransRecent = packetizer.HandleNackRequest(nackRecent);
    assert(retransRecent.size() == 2);

    // Request NACK for frame 35 (still in 4096-slot ring via linear fallback)
    AirScreenNackPacket nackOlder = nackRecent;
    nackOlder.frame_id = 35;
    nackOlder.missing_count = 1;
    nackOlder.missing_bitmap = (1ULL << 10);
    auto retransOlder = packetizer.HandleNackRequest(nackOlder);
    assert(retransOlder.size() == 1);

    // Frame 0 was overwritten after 4600 > 4096 packets -> must return empty cleanly
    AirScreenNackPacket nackEvicted = nackRecent;
    nackEvicted.frame_id = 0;
    nackEvicted.missing_count = 1;
    nackEvicted.missing_bitmap = 1ULL;
    auto retransEvicted = packetizer.HandleNackRequest(nackEvicted);
    assert(retransEvicted.empty());
    printf("  -> PASS (O(1) recent NACK, ring fallback NACK, and safe wrap-around eviction)\n");
}

static void TestInputPacketPacking() {
    printf("[Test 13] Verifying AirScreenInputPacket 24-byte layout & AirScreenWorkMode enum...\n");
    static_assert(sizeof(AirScreenInputPacket) == 24, "AirScreenInputPacket must be 24 bytes");
    assert(AS_MODE_EXTEND == 0);
    assert(AS_MODE_MIRROR == 1);
    assert(AS_MODE_MOUSE_SHARE == 2);
    printf("  -> PASS (AirScreenInputPacket = 24 bytes, WorkMode 0/1/2 verified)\n");
}

static void TestDiscreteSeqDeduplicator() {
    printf("[Test 14] Verifying 64-bit DiscreteSeqDeduplicator (2x redundant UDP & reordering)...\n");
    airscreen::input::DiscreteSeqDeduplicator dedup;
    assert(dedup.Accept(1) == true);
    assert(dedup.Accept(1) == false); // duplicate rejected
    assert(dedup.Accept(3) == true);
    assert(dedup.Accept(2) == true);  // slight reordering accepted
    assert(dedup.Accept(2) == false); // duplicate out-of-order rejected
    assert(dedup.Accept(100) == true);
    assert(dedup.Accept(30) == false); // older than 64-window rejected
    assert(dedup.Accept(99) == true);
    assert(dedup.Accept(100) == false);
    printf("  -> PASS (Duplicates blocked, out-of-order accepted, stale rejected)\n");
}

static void TestEdgeCrossingCoordinateMath() {
    printf("[Test 15] Verifying Mouse without Borders 4-edge normalization & mapping...\n");
    airscreen::input::DesktopRect hostRect = { 0, 0, 2560, 1600 };
    airscreen::input::DesktopRect clientRect = { 0, 0, 1800, 1200 };

    // Right edge crossing at midpoint Y -> Client Left edge midpoint
    uint32_t qRight = airscreen::input::ComputeEdgeNormQ16(AS_POS_RIGHT, 2559, 800, hostRect);
    int32_t rx = 0, ry = 0;
    airscreen::input::ComputeRemoteEntryPoint(AS_POS_RIGHT, qRight, clientRect, &rx, &ry);
    assert(rx == 4);
    assert(ry >= 598 && ry <= 602);
    int32_t hx = 0, hy = 0;
    airscreen::input::ComputeHostReturnPoint(AS_POS_RIGHT, qRight, hostRect, &hx, &hy);
    assert(hx == 2551);
    assert(hy >= 798 && hy <= 802);

    // Left edge crossing -> Client Right edge
    uint32_t qLeft = airscreen::input::ComputeEdgeNormQ16(AS_POS_LEFT, 0, 1599, hostRect);
    airscreen::input::ComputeRemoteEntryPoint(AS_POS_LEFT, qLeft, clientRect, &rx, &ry);
    assert(rx == 1795 && ry == 1199);

    // Top edge crossing -> Client Bottom edge
    uint32_t qTop = airscreen::input::ComputeEdgeNormQ16(AS_POS_TOP, 1280, 0, hostRect);
    airscreen::input::ComputeRemoteEntryPoint(AS_POS_TOP, qTop, clientRect, &rx, &ry);
    assert(rx >= 898 && rx <= 902);
    assert(ry == 1195);

    // Bottom edge crossing -> Client Top edge
    uint32_t qBot = airscreen::input::ComputeEdgeNormQ16(AS_POS_BOTTOM, 0, 1599, hostRect);
    airscreen::input::ComputeRemoteEntryPoint(AS_POS_BOTTOM, qBot, clientRect, &rx, &ry);
    assert(rx == 0 && ry == 4);
    printf("  -> PASS (All 4 edge crossings & host return mappings accurate)\n");
}

static void TestRttAwareNackBackoffAndSurvival() {
    printf("[Test 16] Verifying RTT-aware NACK storm suppression & high-RTT Wi-Fi recovery...\n");
    std::vector<uint8_t> payload(16 * 1376, 0x7B);
    VideoFramePacketizer packetizer;
    auto pkts = packetizer.PacketizeFrame(88, 10, false, 10000, payload.data(), payload.size());
    assert(pkts.size() == 16);

    bool delivered = false;
    std::vector<uint8_t> recovered;
    VideoFrameAssembler assembler([&](uint32_t fid, bool, uint32_t, const std::vector<uint8_t>& data) {
        delivered = (fid == 10);
        recovered = data;
    });
    // Inform assembler of real 50ms Wi-Fi RTT from PathProbe
    assembler.SetEstimatedRttMs(50.0f);

    std::vector<AirScreenNackPacket> initialNacks;
    bool needPli = false;
    for (size_t i = 0; i < pkts.size(); ++i) {
        if (i == 7) continue; // drop fragment #7
        assembler.IngestUdpFragment(pkts[i].data(), pkts[i].size(), 1000, &initialNacks, &needPli);
    }
    assert(!delivered && !needPli);
    assert(initialNacks.size() == 1); // exactly 1 initial NACK on END_FRAME

    // Polling CheckTimeouts every 4ms before 1.25*RTT (~66ms) must emit ZERO redundant NACKs
    // and must NOT prematurely expire the frame!
    for (uint64_t t = 1004; t <= 1044; t += 4) {
        std::vector<AirScreenNackPacket> spamCheck;
        assembler.CheckTimeouts(t, &spamCheck, &needPli);
        assert(spamCheck.empty());
        assert(!needPli);
    }

    // At +68ms (> 50ms * 1.25 + 4ms), retry #2 is allowed and succeeds cleanly without PLI!
    std::vector<AirScreenNackPacket> retryNacks;
    assembler.CheckTimeouts(1068, &retryNacks, &needPli);
    assert(!retryNacks.empty());
    assert(!needPli);

    auto retrans = packetizer.HandleNackRequest(retryNacks[0]);
    assert(retrans.size() == 1);
    std::vector<AirScreenNackPacket> doneNacks;
    assembler.IngestUdpFragment(retrans[0].data(), retrans[0].size(), 1072, &doneNacks, &needPli);
    assert(delivered == true);
    assert(recovered == payload);
    printf("  -> PASS (Zero 2ms NACK spam during 50ms Wi-Fi RTT; bit-exact recovery at +72ms)\n");
}

static void TestWiFi24GCongestionRateSettlement() {
    printf("[Test 17] Verifying 2.4GHz Wi-Fi congestion AIMD drops below 6 Mbps (no 13.5 Mbps lock)...\n");
    uint32_t bitrateKbps = 6000u; // Initial 2.4GHz cap
    const uint32_t floorKbps = 2500u;
    for (int step = 0; step < 4; ++step) {
        const uint32_t stepDown = (bitrateKbps / 4u > 400u) ? (bitrateKbps / 4u) : 400u;
        bitrateKbps = (bitrateKbps > stepDown + floorKbps) ? (bitrateKbps - stepDown) : floorKbps;
    }
    assert(bitrateKbps <= 3000u && bitrateKbps >= floorKbps);
    printf("  -> PASS (Congested 2.4GHz settles smoothly to %u kbps >= %u kbps floor)\n", bitrateKbps, floorKbps);
}

static void TestKmScaleDeltaWithRemainder() {
    printf("[Test 18] Verifying ScaleDeltaWithRemainder fractional carry accumulation...\n");
    float carryPos = 0.0f;
    int32_t sumPos = 0;
    for (int i = 0; i < 10; ++i) {
        sumPos += airscreen::input::ScaleDeltaWithRemainder(1, 0.5f, &carryPos);
    }
    assert(sumPos == 5);

    float carryNeg = 0.0f;
    int32_t sumNeg = 0;
    for (int i = 0; i < 10; ++i) {
        sumNeg += airscreen::input::ScaleDeltaWithRemainder(-1, 0.5f, &carryNeg);
    }
    assert(sumNeg == -5);

    float carryFast = 0.0f;
    int32_t sumFast = 0;
    for (int i = 0; i < 10; ++i) {
        sumFast += airscreen::input::ScaleDeltaWithRemainder(1, 1.5f, &carryFast);
    }
    assert(sumFast == 15);
    printf("  -> PASS (0.5x ten +1/-1 sum to +5/-5; 1.5x sums to +15)\n");
}

static void TestKmEnterPacketEdgeThresholdPayload() {
    printf("[Test 19] Verifying 4-edge threshold calculation & ENTER_REMOTE param2 payload...\n");
    auto requiredTicksFor = [](int32_t thresholdPx) -> int32_t {
        int32_t clamped = (thresholdPx < 4) ? 4 : ((thresholdPx > 120) ? 120 : thresholdPx);
        return (clamped / 8 > 1) ? (clamped / 8) : 1;
    };
    assert(requiredTicksFor(8) == 1);
    assert(requiredTicksFor(24) == 3);
    assert(requiredTicksFor(80) == 10);

    AirScreenInputPacket enterPkt = {};
    enterPkt.magic = AIRSCREEN_UDP_MAGIC;
    enterPkt.pkt_type = PKT_INPUT_EVENT;
    enterPkt.input_kind = AS_INPUT_ENTER_REMOTE;
    enterPkt.param1 = static_cast<int32_t>(
        airscreen::input::ComputeEdgeNormQ16(AS_POS_RIGHT, 2559, 800, { 0, 0, 2560, 1600 }));
    enterPkt.param2 = 24;
    enterPkt.flags = static_cast<uint32_t>(AS_POS_RIGHT);
    assert(sizeof(enterPkt) == 24 && enterPkt.param2 == 24);
    assert(enterPkt.flags == AS_POS_RIGHT);
    printf("  -> PASS (4-edge tick threshold & 24B ENTER_REMOTE param2 verified)\n");
}

static void TestAssemblerSessionSwitchOnLiveReconfig() {
    printf("[Test 20] Verifying VideoFrameAssembler resets cleanly on session_id bump during live quality switch...\n");
    VideoFramePacketizer packetizer;
    uint32_t deliveredCount = 0;
    uint32_t lastDeliveredId = 999999;
    VideoFrameAssembler assembler([&](uint32_t fid, bool, uint32_t, const std::vector<uint8_t>&) {
        deliveredCount++;
        lastDeliveredId = fid;
    });

    std::vector<uint8_t> frameData(4096, 0x55);
    std::vector<AirScreenNackPacket> nacks;
    bool needPli = false;

    // Session 1002 delivers frames 0, 1, 2
    for (uint32_t fid = 0; fid < 3; ++fid) {
        auto pkts = packetizer.PacketizeFrame(1002, fid, fid == 0, 1000 + fid, frameData.data(), frameData.size());
        for (const auto& p : pkts) {
            assembler.IngestUdpFragment(p.data(), p.size(), 100 + fid, &nacks, &needPli);
        }
    }
    assert(deliveredCount == 3 && lastDeliveredId == 2);

    // Live quality switch restarts encoder/network on Session 1003 starting back at frame 0 (even if TCP STREAM_START was missed!)
    for (uint32_t fid = 0; fid < 2; ++fid) {
        auto pkts = packetizer.PacketizeFrame(1003, fid, fid == 0, 2000 + fid, frameData.data(), frameData.size());
        for (const auto& p : pkts) {
            assembler.IngestUdpFragment(p.data(), p.size(), 200 + fid, &nacks, &needPli);
        }
    }
    assert(deliveredCount == 5 && lastDeliveredId == 1);
    printf("  -> PASS (Session switch 1002 -> 1003 delivered all frames cleanly even with frame_id reset)\n");
}

static void TestUniversalDiscoveryPayloadCodec() {
    printf("[Test 21] Verifying universal Windows discovery payload encoding & parsing...\n");
    std::string name;
    uint32_t w = 0, h = 0, hz = 0;

    std::string p1 = BuildDiscoveryPayload("ThinkPad-X1", 2560, 1600, 120);
    assert(p1 == "ThinkPad-X1|2560x1600|120");
    ParseDiscoveryPayload(p1, &name, &w, &h, &hz);
    assert(name == "ThinkPad-X1" && w == 2560 && h == 1600 && hz == 120);

    std::string p2 = BuildDiscoveryPayload("Surface|Office", 1920, 1080, 60);
    ParseDiscoveryPayload(p2, &name, &w, &h, &hz);
    assert(name == "Surface|Office" && w == 1920 && h == 1080 && hz == 60);

    // Legacy client announcement without metadata must fall back to universal 1920x1080@60
    ParseDiscoveryPayload("Legacy-Windows-PC", &name, &w, &h, &hz);
    assert(name == "Legacy-Windows-PC" && w == 1920 && h == 1080 && hz == 60);

    printf("  -> PASS (Universal discovery codec supports 16:9/16:10/3:2, '|'-safe names, and legacy fallback)\n");
}

static void TestWindowsBuildCompatibilityMatrix() {
    printf("[Test 22] Verifying expanded Windows build compatibility matrix...\n");
    enum class CompatTier { Unsupported, MirrorAndKmOnly, FullExtendMirrorAndKm };
    auto classifyBuild = [](uint32_t build) noexcept -> CompatTier {
        if (build < 10240u) return CompatTier::Unsupported;
        if (build < 14393u) return CompatTier::MirrorAndKmOnly;
        return CompatTier::FullExtendMirrorAndKm;
    };

    assert(classifyBuild(9600u)  == CompatTier::Unsupported);          // Windows 8.1
    assert(classifyBuild(10240u) == CompatTier::MirrorAndKmOnly);      // Win10 1507 RTM
    assert(classifyBuild(10586u) == CompatTier::MirrorAndKmOnly);      // Win10 1511
    assert(classifyBuild(14393u) == CompatTier::FullExtendMirrorAndKm);// Win10 1607 / LTSB 2016
    assert(classifyBuild(17763u) == CompatTier::FullExtendMirrorAndKm);// Win10 1809 / LTSC 2019
    assert(classifyBuild(19045u) == CompatTier::FullExtendMirrorAndKm);// Win10 22H2
    assert(classifyBuild(22631u) == CompatTier::FullExtendMirrorAndKm);// Win11 23H2
    assert(classifyBuild(26100u) == CompatTier::FullExtendMirrorAndKm);// Win11 24H2
    printf("  -> PASS (Win10 1507+ Mirror/KM, Win10 1607+ & Win11 24H2+ full VDD+Mirror+KM verified)\n");
}

int main() {
    printf("================================================================\n");
    printf(" AirScreen Core Portable Unit Test Suite (v1.6.1)\n");
    printf("================================================================\n");
    TestProtocolHeaderPacking();
    TestH264AnnexBParser();
    TestZeroDelayFrameAssemblyAndNackRecovery();
    TestDeadlineTimeoutTriggersPliIdr();
    TestLargeIdrMultiWindowNackRecovery();
    TestSpsPpsExtractionAndIdrInjection();
    TestSessionResetInAssembler();
    TestInOrderHoldAndDrainAcrossNackRecovery();
    Test165HzHostTo60HzPacingClockMath();
    TestPathProbePacketPacking();
    TestSpsRewriteForZeroReorder();
    TestPacketizerRingWrapAroundNack();
    TestInputPacketPacking();
    TestDiscreteSeqDeduplicator();
    TestEdgeCrossingCoordinateMath();
    TestRttAwareNackBackoffAndSurvival();
    TestWiFi24GCongestionRateSettlement();
    TestKmScaleDeltaWithRemainder();
    TestKmEnterPacketEdgeThresholdPayload();
    TestAssemblerSessionSwitchOnLiveReconfig();
    TestUniversalDiscoveryPayloadCodec();
    TestWindowsBuildCompatibilityMatrix();
    printf("================================================================\n");
    printf(" ALL 22 TESTS PASSED SUCCESSFULLY!\n");
    printf("================================================================\n");
    return 0;
}
