#ifndef AIRSCREEN_BITSTREAM_H
#define AIRSCREEN_BITSTREAM_H

#include <stdint.h>
#include <stddef.h>
#include <vector>

namespace airscreen::media {

struct H264NaluSlice {
    uint8_t        nal_unit_type = 0; // 5=IDR, 7=SPS, 8=PPS, 1=Non-IDR Slice
    const uint8_t* data = nullptr;    // Points to start code (00 00 00 01 or 00 00 01)
    size_t         size = 0;
};

class H264BitstreamHelper {
public:
    // Parse an Annex-B bitstream buffer into individual NALU slices
    static std::vector<H264NaluSlice> ParseAnnexBNalus(const uint8_t* data, size_t size);

    // Check if an Annex-B buffer contains an IDR keyframe (type 5) or SPS (type 7)
    static bool ContainsIdrOrSps(const uint8_t* data, size_t size);

    // Extract SPS (type 7) and PPS (type 8) NALUs if present in the buffer
    static void ExtractSpsPps(
        const uint8_t* data,
        size_t size,
        std::vector<uint8_t>* io_sps,
        std::vector<uint8_t>* io_pps);

    // Ensure an IDR access unit starts with SPS + PPS so mid-stream / PLI recovery never fails
    static void EnsureIdrHasSpsPps(
        std::vector<uint8_t>* io_nalu_data,
        const std::vector<uint8_t>& cached_sps,
        const std::vector<uint8_t>& cached_pps);

    // Rewrite an H.264 SPS NALU's VUI to force max_num_reorder_frames=0 so hardware decoders
    // (such as Intel HD 615 D3D11VA) emit frames with 0-frame DPB reordering delay.
    static std::vector<uint8_t> RewriteSpsForZeroReorder(const std::vector<uint8_t>& sps_nalu);

    // Rewrite any SPS NALU inside an Annex-B access unit in-place for zero reorder delay.
    static void EnsureZeroReorderInAccessUnit(std::vector<uint8_t>* io_nalu_data);
};

} // namespace airscreen::media

#endif // AIRSCREEN_BITSTREAM_H
