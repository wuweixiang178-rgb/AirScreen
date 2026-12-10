#include "airscreen_bitstream.h"

namespace airscreen::media {

std::vector<H264NaluSlice> H264BitstreamHelper::ParseAnnexBNalus(const uint8_t* data, size_t size) {
    std::vector<H264NaluSlice> nalus;
    if (!data || size < 4) return nalus;

    size_t i = 0;
    size_t currentStart = SIZE_MAX;
    uint8_t currentType = 0;

    while (i + 3 <= size) {
        size_t scLen = 0;
        if (data[i] == 0x00 && data[i + 1] == 0x00 && data[i + 2] == 0x01) {
            scLen = 3;
        } else if (i + 4 <= size && data[i] == 0x00 && data[i + 1] == 0x00 && data[i + 2] == 0x00 && data[i + 3] == 0x01) {
            scLen = 4;
        }

        if (scLen > 0 && (i + scLen < size)) {
            if (currentStart != SIZE_MAX) {
                nalus.push_back({ currentType, data + currentStart, i - currentStart });
            }
            currentStart = i;
            currentType = data[i + scLen] & 0x1F;
            i += scLen + 1;
        } else {
            ++i;
        }
    }

    if (currentStart != SIZE_MAX && currentStart < size) {
        nalus.push_back({ currentType, data + currentStart, size - currentStart });
    }
    return nalus;
}

bool H264BitstreamHelper::ContainsIdrOrSps(const uint8_t* data, size_t size) {
    auto nalus = ParseAnnexBNalus(data, size);
    for (const auto& n : nalus) {
        if (n.nal_unit_type == 5 || n.nal_unit_type == 7) {
            return true;
        }
    }
    return false;
}

void H264BitstreamHelper::ExtractSpsPps(
    const uint8_t* data,
    size_t size,
    std::vector<uint8_t>* io_sps,
    std::vector<uint8_t>* io_pps)
{
    auto nalus = ParseAnnexBNalus(data, size);
    for (const auto& n : nalus) {
        if (n.nal_unit_type == 7 && io_sps && n.size > 0) {
            io_sps->assign(n.data, n.data + n.size);
        } else if (n.nal_unit_type == 8 && io_pps && n.size > 0) {
            io_pps->assign(n.data, n.data + n.size);
        }
    }
}

void H264BitstreamHelper::EnsureIdrHasSpsPps(
    std::vector<uint8_t>* io_nalu_data,
    const std::vector<uint8_t>& cached_sps,
    const std::vector<uint8_t>& cached_pps)
{
    if (!io_nalu_data || io_nalu_data->empty() || cached_sps.empty() || cached_pps.empty()) {
        return;
    }
    auto nalus = ParseAnnexBNalus(io_nalu_data->data(), io_nalu_data->size());
    bool hasSps = false;
    bool hasPps = false;
    for (const auto& n : nalus) {
        if (n.nal_unit_type == 7) hasSps = true;
        if (n.nal_unit_type == 8) hasPps = true;
    }
    if (hasSps && hasPps) return;

    std::vector<uint8_t> combined;
    combined.reserve(cached_sps.size() + cached_pps.size() + io_nalu_data->size());
    if (!hasSps) {
        combined.insert(combined.end(), cached_sps.begin(), cached_sps.end());
    }
    if (!hasPps) {
        combined.insert(combined.end(), cached_pps.begin(), cached_pps.end());
    }
    combined.insert(combined.end(), io_nalu_data->begin(), io_nalu_data->end());
    *io_nalu_data = std::move(combined);
}

namespace {

class RbspBitReader {
public:
    RbspBitReader(const uint8_t* data, size_t size)
        : m_data(data), m_totalBits(size * 8) {}

    bool Ok() const noexcept { return m_ok; }
    size_t BitPos() const noexcept { return m_bitPos; }

    uint32_t ReadBit() {
        if (!m_ok || m_bitPos >= m_totalBits) {
            m_ok = false;
            return 0;
        }
        uint32_t byteIdx = static_cast<uint32_t>(m_bitPos >> 3);
        uint32_t bitOffset = 7u - static_cast<uint32_t>(m_bitPos & 7u);
        ++m_bitPos;
        return (m_data[byteIdx] >> bitOffset) & 1u;
    }

    uint32_t ReadBits(uint32_t count) {
        if (count > 32) {
            m_ok = false;
            return 0;
        }
        uint32_t val = 0;
        for (uint32_t i = 0; i < count; ++i) {
            val = (val << 1) | ReadBit();
            if (!m_ok) return 0;
        }
        return val;
    }

    uint32_t ReadUE() {
        uint32_t leadingZeros = 0;
        while (leadingZeros < 32) {
            uint32_t b = ReadBit();
            if (!m_ok) return 0;
            if (b != 0) break;
            ++leadingZeros;
        }
        if (leadingZeros >= 32) {
            m_ok = false;
            return 0;
        }
        if (leadingZeros == 0) return 0;
        uint32_t suffix = ReadBits(leadingZeros);
        if (!m_ok) return 0;
        return ((1u << leadingZeros) - 1u) + suffix;
    }

private:
    const uint8_t* m_data = nullptr;
    size_t m_totalBits = 0;
    size_t m_bitPos = 0;
    bool m_ok = true;
};

class RbspBitWriter {
public:
    void WriteBit(uint32_t bit) {
        if (m_bitCount == 0) {
            m_bytes.push_back(0);
        } else if ((m_bitCount & 7u) == 0) {
            m_bytes.push_back(0);
        }
        if (bit & 1u) {
            m_bytes.back() |= static_cast<uint8_t>(1u << (7u - (m_bitCount & 7u)));
        }
        ++m_bitCount;
    }

    void WriteBits(uint32_t value, uint32_t count) {
        for (uint32_t i = count; i > 0; --i) {
            WriteBit((value >> (i - 1u)) & 1u);
        }
    }

    void WriteUE(uint32_t value) {
        uint32_t codeNum = value + 1u;
        uint32_t bits = 0;
        uint32_t tmp = codeNum;
        while (tmp > 1u) {
            tmp >>= 1u;
            ++bits;
        }
        for (uint32_t i = 0; i < bits; ++i) {
            WriteBit(0);
        }
        WriteBits(codeNum, bits + 1u);
    }

    void CopyPrefixBits(const std::vector<uint8_t>& rbsp, size_t bitCount) {
        for (size_t i = 0; i < bitCount; ++i) {
            uint32_t b = (rbsp[i >> 3] >> (7u - (i & 7u))) & 1u;
            WriteBit(b);
        }
    }

    void WriteRbspTrailingBits() {
        WriteBit(1);
        while ((m_bitCount & 7u) != 0) {
            WriteBit(0);
        }
    }

    std::vector<uint8_t> TakeBytes() {
        return std::move(m_bytes);
    }

private:
    std::vector<uint8_t> m_bytes;
    size_t m_bitCount = 0;
};

std::vector<uint8_t> RemoveEmulationPrevention(const uint8_t* data, size_t size) {
    std::vector<uint8_t> out;
    out.reserve(size);
    int zeroCount = 0;
    for (size_t i = 0; i < size; ++i) {
        uint8_t b = data[i];
        if (zeroCount == 2 && b == 0x03) {
            zeroCount = 0;
            continue;
        }
        out.push_back(b);
        zeroCount = (b == 0x00) ? (zeroCount + 1) : 0;
    }
    return out;
}

std::vector<uint8_t> AddEmulationPrevention(const std::vector<uint8_t>& rbsp) {
    std::vector<uint8_t> out;
    out.reserve(rbsp.size() + 8);
    int zeroCount = 0;
    for (uint8_t b : rbsp) {
        if (zeroCount == 2 && b <= 0x03) {
            out.push_back(0x03);
            zeroCount = 0;
        }
        out.push_back(b);
        zeroCount = (b == 0x00) ? (zeroCount + 1) : 0;
    }
    return out;
}

bool IsHighProfile(uint32_t profileIdc) noexcept {
    switch (profileIdc) {
        case 100: case 110: case 122: case 244: case 44:
        case 83:  case 86:  case 118: case 128: case 138:
        case 139: case 134: case 135:
            return true;
        default:
            return false;
    }
}

void SkipHrdParameters(RbspBitReader& r) {
    uint32_t cpbCntMinus1 = r.ReadUE();
    if (!r.Ok() || cpbCntMinus1 > 31) return;
    r.ReadBits(4); // bit_rate_scale
    r.ReadBits(4); // cpb_size_scale
    for (uint32_t i = 0; i <= cpbCntMinus1; ++i) {
        r.ReadUE(); // bit_rate_value_minus1
        r.ReadUE(); // cpb_size_value_minus1
        r.ReadBit(); // cbr_flag
        if (!r.Ok()) return;
    }
    r.ReadBits(5); // initial_cpb_removal_delay_length_minus1
    r.ReadBits(5); // cpb_removal_delay_length_minus1
    r.ReadBits(5); // dpb_output_delay_length_minus1
    r.ReadBits(5); // time_offset_length
}

} // namespace

std::vector<uint8_t> H264BitstreamHelper::RewriteSpsForZeroReorder(const std::vector<uint8_t>& sps_nalu) {
    if (sps_nalu.size() < 6) return sps_nalu;

    size_t scLen = 0;
    if (sps_nalu[0] == 0x00 && sps_nalu[1] == 0x00 && sps_nalu[2] == 0x01) {
        scLen = 3;
    } else if (sps_nalu[0] == 0x00 && sps_nalu[1] == 0x00 && sps_nalu[2] == 0x00 && sps_nalu[3] == 0x01) {
        scLen = 4;
    } else {
        return sps_nalu;
    }

    if (scLen + 2 >= sps_nalu.size()) return sps_nalu;
    const uint8_t nalHeader = sps_nalu[scLen];
    if ((nalHeader & 0x1F) != 7) return sps_nalu;

    const std::vector<uint8_t> rbsp = RemoveEmulationPrevention(
        sps_nalu.data() + scLen + 1,
        sps_nalu.size() - scLen - 1);
    if (rbsp.size() < 4) return sps_nalu;

    RbspBitReader r(rbsp.data(), rbsp.size());
    uint32_t profileIdc = r.ReadBits(8);
    r.ReadBits(8); // constraint_set_flags + reserved_zero_2bits
    r.ReadBits(8); // level_idc
    r.ReadUE();    // seq_parameter_set_id
    if (!r.Ok()) return sps_nalu;

    if (IsHighProfile(profileIdc)) {
        uint32_t chromaFormatIdc = r.ReadUE();
        if (chromaFormatIdc == 3) {
            r.ReadBit(); // separate_colour_plane_flag
        }
        r.ReadUE(); // bit_depth_luma_minus8
        r.ReadUE(); // bit_depth_chroma_minus8
        r.ReadBit(); // qpprime_y_zero_transform_bypass_flag
        uint32_t seqScalingMatrixPresent = r.ReadBit();
        if (!r.Ok() || seqScalingMatrixPresent != 0) {
            return sps_nalu;
        }
    }

    r.ReadUE(); // log2_max_frame_num_minus4
    uint32_t picOrderCntType = r.ReadUE();
    if (!r.Ok()) return sps_nalu;
    if (picOrderCntType == 0) {
        r.ReadUE(); // log2_max_pic_order_cnt_lsb_minus4
    } else if (picOrderCntType == 1) {
        return sps_nalu;
    }

    uint32_t maxNumRefFrames = r.ReadUE();
    r.ReadBit(); // gaps_in_frame_num_value_allowed_flag
    r.ReadUE();  // pic_width_in_mbs_minus1
    r.ReadUE();  // pic_height_in_map_units_minus1
    uint32_t frameMbsOnly = r.ReadBit();
    if (frameMbsOnly == 0) {
        r.ReadBit(); // mb_adaptive_frame_field_flag
    }
    r.ReadBit(); // direct_8x8_inference_flag
    uint32_t frameCropping = r.ReadBit();
    if (frameCropping != 0) {
        r.ReadUE(); r.ReadUE(); r.ReadUE(); r.ReadUE();
    }
    if (!r.Ok()) return sps_nalu;

    const size_t vuiFlagBitPos = r.BitPos();
    const uint32_t vuiPresent = r.ReadBit();
    if (!r.Ok()) return sps_nalu;

    const uint32_t targetDecBuffering = maxNumRefFrames > 0 ? maxNumRefFrames : 1u;
    RbspBitWriter w;

    if (vuiPresent == 0) {
        w.CopyPrefixBits(rbsp, vuiFlagBitPos);
        w.WriteBit(1); // vui_parameters_present_flag = 1
        w.WriteBit(0); // aspect_ratio_info_present_flag
        w.WriteBit(0); // overscan_info_present_flag
        w.WriteBit(0); // video_signal_type_present_flag
        w.WriteBit(0); // chroma_loc_info_present_flag
        w.WriteBit(0); // timing_info_present_flag
        w.WriteBit(0); // nal_hrd_parameters_present_flag
        w.WriteBit(0); // vcl_hrd_parameters_present_flag
        w.WriteBit(0); // pic_struct_present_flag
        w.WriteBit(1); // bitstream_restriction_flag = 1
        w.WriteBit(1); // motion_vectors_over_pic_boundaries_flag
        w.WriteUE(0);  // max_bytes_per_pic_denom
        w.WriteUE(0);  // max_bits_per_mb_denom
        w.WriteUE(11); // log2_max_mv_length_horizontal
        w.WriteUE(11); // log2_max_mv_length_vertical
        w.WriteUE(0);  // max_num_reorder_frames = 0
        w.WriteUE(targetDecBuffering); // max_dec_frame_buffering
        w.WriteRbspTrailingBits();
    } else {
        uint32_t aspectRatioPresent = r.ReadBit();
        if (aspectRatioPresent != 0) {
            uint32_t aspectIdc = r.ReadBits(8);
            if (aspectIdc == 255) {
                r.ReadBits(16);
                r.ReadBits(16);
            }
        }
        if (r.ReadBit() != 0) { // overscan_info_present_flag
            r.ReadBit();
        }
        if (r.ReadBit() != 0) { // video_signal_type_present_flag
            r.ReadBits(3);
            r.ReadBit();
            if (r.ReadBit() != 0) { // colour_description_present_flag
                r.ReadBits(24);
            }
        }
        if (r.ReadBit() != 0) { // chroma_loc_info_present_flag
            r.ReadUE();
            r.ReadUE();
        }
        if (r.ReadBit() != 0) { // timing_info_present_flag
            r.ReadBits(32);
            r.ReadBits(32);
            r.ReadBit();
        }
        uint32_t nalHrd = r.ReadBit();
        if (nalHrd != 0) {
            SkipHrdParameters(r);
        }
        uint32_t vclHrd = r.ReadBit();
        if (vclHrd != 0) {
            SkipHrdParameters(r);
        }
        if (nalHrd != 0 || vclHrd != 0) {
            r.ReadBit(); // low_delay_hrd_flag
        }
        r.ReadBit(); // pic_struct_present_flag
        if (!r.Ok()) return sps_nalu;

        const size_t bsrFlagBitPos = r.BitPos();
        const uint32_t bsrPresent = r.ReadBit();
        if (!r.Ok()) return sps_nalu;

        uint32_t mvOverPic = 1;
        uint32_t maxBytes = 0;
        uint32_t maxBits = 0;
        uint32_t log2H = 11;
        uint32_t log2V = 11;

        if (bsrPresent != 0) {
            mvOverPic = r.ReadBit();
            maxBytes = r.ReadUE();
            maxBits = r.ReadUE();
            log2H = r.ReadUE();
            log2V = r.ReadUE();
            uint32_t curReorder = r.ReadUE();
            uint32_t curDecBuf = r.ReadUE();
            if (!r.Ok()) return sps_nalu;
            if (curReorder == 0 && curDecBuf >= targetDecBuffering) {
                return sps_nalu;
            }
        }

        w.CopyPrefixBits(rbsp, bsrFlagBitPos);
        w.WriteBit(1); // bitstream_restriction_flag = 1
        w.WriteBit(mvOverPic);
        w.WriteUE(maxBytes);
        w.WriteUE(maxBits);
        w.WriteUE(log2H);
        w.WriteUE(log2V);
        w.WriteUE(0); // max_num_reorder_frames = 0
        w.WriteUE(targetDecBuffering); // max_dec_frame_buffering
        w.WriteRbspTrailingBits();
    }

    const std::vector<uint8_t> newRbsp = w.TakeBytes();
    const std::vector<uint8_t> escaped = AddEmulationPrevention(newRbsp);

    std::vector<uint8_t> out;
    out.reserve(scLen + 1 + escaped.size());
    out.insert(out.end(), sps_nalu.begin(), sps_nalu.begin() + static_cast<ptrdiff_t>(scLen + 1));
    out.insert(out.end(), escaped.begin(), escaped.end());
    return out;
}

void H264BitstreamHelper::EnsureZeroReorderInAccessUnit(std::vector<uint8_t>* io_nalu_data) {
    if (!io_nalu_data || io_nalu_data->size() < 6) return;
    auto slices = ParseAnnexBNalus(io_nalu_data->data(), io_nalu_data->size());
    bool anySps = false;
    for (const auto& s : slices) {
        if (s.nal_unit_type == 7) {
            anySps = true;
            break;
        }
    }
    if (!anySps) return;

    std::vector<uint8_t> rebuilt;
    rebuilt.reserve(io_nalu_data->size() + 16);
    bool changed = false;
    for (const auto& s : slices) {
        if (s.nal_unit_type == 7 && s.size > 0) {
            std::vector<uint8_t> orig(s.data, s.data + s.size);
            std::vector<uint8_t> rewritten = RewriteSpsForZeroReorder(orig);
            if (rewritten != orig) {
                changed = true;
            }
            rebuilt.insert(rebuilt.end(), rewritten.begin(), rewritten.end());
        } else {
            rebuilt.insert(rebuilt.end(), s.data, s.data + s.size);
        }
    }
    if (changed) {
        *io_nalu_data = std::move(rebuilt);
    }
}

} // namespace airscreen::media
