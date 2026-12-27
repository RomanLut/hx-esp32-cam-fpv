#include "openipc_sps.h"

#include <algorithm>

#include "openipc_access_unit.h"
#include "openipc_bit_reader.h"

namespace gs::openipc
{

namespace
{

// Larger than any H.264/H.265 level allows: such a size means a damaged SPS.
constexpr int64_t kMaxDimension = 16384;

//===================================================================================
//===================================================================================
// Applies the cropping and checks the result.
bool finishSize(const BitReader& reader, int64_t width, int64_t height, int64_t crop_x, int64_t crop_y, SpsPictureSize& out)
{
    if (!reader.ok() || width <= 0 || height <= 0 || width > kMaxDimension || height > kMaxDimension ||
        crop_x >= width || crop_y >= height)
    {
        return false;
    }
    out.width = static_cast<int>(width - crop_x);
    out.height = static_cast<int>(height - crop_y);
    return true;
}

//===================================================================================
//===================================================================================
// H.264 seq_parameter_set_data (7.3.2.1.1) up to the cropping.
bool readH264(BitReader& reader, SpsPictureSize& out)
{
    const uint32_t profile = reader.bits(8);
    reader.skip(16);  // constraint flags, level_idc
    reader.ue();      // seq_parameter_set_id
    uint32_t chroma_format = 1;
    bool separate_planes = false;
    switch (profile)
    {
    case 100:
    case 110:
    case 122:
    case 244:
    case 44:
    case 83:
    case 86:
    case 118:
    case 128:
    case 138:
    case 139:
    case 134:
    case 135:
    {
        chroma_format = reader.ue();
        if (chroma_format == 3)
        {
            separate_planes = reader.flag();
        }
        reader.ue();    // bit_depth_luma_minus8
        reader.ue();    // bit_depth_chroma_minus8
        reader.skip(1); // qpprime_y_zero_transform_bypass_flag
        if (reader.flag())
        {
            const int lists = chroma_format == 3 ? 12 : 8;
            for (int i = 0; i < lists; i++)
            {
                if (!reader.flag())
                {
                    continue;
                }
                const int entries = i < 6 ? 16 : 64;
                int32_t last = 8;
                int32_t next = 8;
                for (int j = 0; j < entries && reader.ok(); j++)
                {
                    if (next != 0)
                    {
                        // delta_scale is -128..127; the mask keeps the sum modulo 256.
                        next = static_cast<int32_t>((static_cast<uint32_t>(last) + static_cast<uint32_t>(reader.se())) & 0xFF);
                    }
                    last = next == 0 ? last : next;
                }
            }
        }
        break;
    }

    default:
        break;
    }
    reader.ue();  // log2_max_frame_num_minus4
    const uint32_t poc_type = reader.ue();
    if (poc_type == 0)
    {
        reader.ue();  // log2_max_pic_order_cnt_lsb_minus4
    }
    else if (poc_type == 1)
    {
        reader.skip(1);  // delta_pic_order_always_zero_flag
        reader.se();     // offset_for_non_ref_pic
        reader.se();     // offset_for_top_to_bottom_field
        const uint32_t cycle = reader.ue();
        for (uint32_t i = 0; i < cycle && reader.ok(); i++)
        {
            reader.se();  // offset_for_ref_frame
        }
    }
    reader.ue();     // max_num_ref_frames
    reader.skip(1);  // gaps_in_frame_num_value_allowed_flag
    const int64_t width_mbs = static_cast<int64_t>(reader.ue()) + 1;
    const int64_t height_units = static_cast<int64_t>(reader.ue()) + 1;
    const bool frames_only = reader.flag();
    if (!frames_only)
    {
        reader.skip(1);  // mb_adaptive_frame_field_flag
    }
    reader.skip(1);  // direct_8x8_inference_flag
    int64_t crop_x = 0;
    int64_t crop_y = 0;
    const int field_factor = frames_only ? 1 : 2;
    if (reader.flag())
    {
        const uint32_t chroma_array = separate_planes ? 0 : chroma_format;
        const int unit_x = chroma_array == 1 || chroma_array == 2 ? 2 : 1;
        const int unit_y = (chroma_array == 1 ? 2 : 1) * field_factor;
        const int64_t left = reader.ue();
        const int64_t right = reader.ue();
        const int64_t top = reader.ue();
        const int64_t bottom = reader.ue();
        crop_x = (left + right) * unit_x;
        crop_y = (top + bottom) * unit_y;
    }
    return finishSize(reader, width_mbs * 16, height_units * 16 * field_factor, crop_x, crop_y, out);
}

//===================================================================================
//===================================================================================
// H.265 seq_parameter_set_rbsp (7.3.2.2.1) up to the conformance window. coded gets the size before cropping.
bool readH265(BitReader& reader, SpsPictureSize& out, SpsPictureSize& coded, bool& separate_planes)
{
    reader.skip(4);  // sps_video_parameter_set_id
    const int sub_layers = static_cast<int>(reader.bits(3));
    reader.skip(1);  // sps_temporal_id_nesting_flag
    // profile_tier_level: the general profile (88 bits) and level (8 bits), then the
    // sub-layers it says are present.
    reader.skip(88 + 8);
    bool profile_present[8] = {};
    bool level_present[8] = {};
    for (int i = 0; i < sub_layers; i++)
    {
        profile_present[i] = reader.flag();
        level_present[i] = reader.flag();
    }
    if (sub_layers > 0)
    {
        reader.skip((8 - sub_layers) * 2);  // reserved_zero_2bits
    }
    for (int i = 0; i < sub_layers; i++)
    {
        reader.skip((profile_present[i] ? 88 : 0) + (level_present[i] ? 8 : 0));
    }
    reader.ue();  // sps_seq_parameter_set_id
    const uint32_t chroma_format = reader.ue();
    separate_planes = chroma_format == 3 && reader.flag();
    const int64_t width = reader.ue();
    const int64_t height = reader.ue();
    int64_t crop_x = 0;
    int64_t crop_y = 0;
    if (reader.flag())
    {
        const uint32_t chroma_array = separate_planes ? 0 : chroma_format;
        const int unit_x = chroma_array == 1 || chroma_array == 2 ? 2 : 1;
        const int unit_y = chroma_array == 1 ? 2 : 1;
        const int64_t left = reader.ue();
        const int64_t right = reader.ue();
        const int64_t top = reader.ue();
        const int64_t bottom = reader.ue();
        crop_x = (left + right) * unit_x;
        crop_y = (top + bottom) * unit_y;
    }
    return finishSize(reader, width, height, 0, 0, coded) && finishSize(reader, width, height, crop_x, crop_y, out);
}

}

//===================================================================================
//===================================================================================
// Skips the start code and the NAL header and reads the codec's SPS layout.
bool readSpsPictureSize(const uint8_t* data, size_t size, bool h265, SpsPictureSize& out)
{
    const size_t header = AccessUnitAssembler::startCodeSize(data, size) + (h265 ? 2 : 1);
    if (size <= header)
    {
        return false;
    }
    BitReader reader(data + header, size - header);
    if (!h265)
    {
        return readH264(reader, out);
    }
    SpsPictureSize coded;
    bool separate_planes = false;
    return readH265(reader, out, coded, separate_planes);
}

//===================================================================================
//===================================================================================
// Reads on in the SPS where the size ends.
bool H265SliceFilter::readSps(const uint8_t* data, size_t size)
{
    BitReader reader(data, size);
    reader.skip(16);  // NAL header
    SpsPictureSize shown;
    SpsPictureSize coded;
    m_separate_planes = false;
    if (!readH265(reader, shown, coded, m_separate_planes))
    {
        return false;
    }
    reader.ue();  // bit_depth_luma_minus8
    reader.ue();  // bit_depth_chroma_minus8
    m_order_bits = static_cast<int>(reader.ue()) + 4;
    // It is after the sub-layers, which profile_tier_level had the number of.
    const int sub_layers = size > 2 ? (data[2] >> 1) & 7 : 0;
    for (int i = reader.flag() ? 0 : sub_layers; i <= sub_layers; i++)
    {
        reader.ue();  // sps_max_dec_pic_buffering_minus1
        reader.ue();  // sps_max_num_reorder_pics
        reader.ue();  // sps_max_latency_increase_plus1
    }
    const uint32_t smallest = reader.ue() + 3;
    const uint32_t block = smallest + reader.ue();
    if (!reader.ok() || m_order_bits > 16 || block < 3 || block > 6)
    {
        return false;
    }
    const auto blocks = [block](int length) { return (static_cast<uint32_t>(length) + (1U << block) - 1) >> block; };
    const uint32_t count = blocks(coded.width) * blocks(coded.height);
    m_address_bits = 0;
    while ((1U << m_address_bits) < count)
    {
        m_address_bits++;
    }
    return true;
}

//===================================================================================
//===================================================================================
bool H265SliceFilter::readPps(const uint8_t* data, size_t size)
{
    BitReader reader(data, size);
    reader.skip(16);  // NAL header
    reader.ue();      // pps_pic_parameter_set_id
    reader.ue();      // pps_seq_parameter_set_id
    m_dependent_slices = reader.flag();
    m_output_flag = reader.flag();
    m_extra_bits = static_cast<int>(reader.bits(3));
    return reader.ok();
}

//===================================================================================
//===================================================================================
// slice_segment_header (7.3.6.1) up to the number of the picture. No dependent slice is ever kept alone: it follows the
// slice that it depends on.
bool H265SliceFilter::keep(const uint8_t* data, size_t size)
{
    constexpr int kFirstOther = 32;
    constexpr int kFirstIrap = 16;
    constexpr int kLastIrap = 23;
    constexpr int kSps = 33;
    constexpr int kPps = 34;
    constexpr size_t kLongestHeader = 32;
    if (size < 3)
    {
        return false;
    }
    const int type = (data[0] >> 1) & 0x3f;
    if (type >= kFirstOther)
    {
        if (type == kSps)
        {
            m_sps_known = readSps(data, size);
        }
        else if (type == kPps)
        {
            m_pps_known = readPps(data, size);
        }
        return true;
    }
    if (!m_sps_known || !m_pps_known)
    {
        return true;
    }
    BitReader reader(data, std::min(size, kLongestHeader));
    reader.skip(16);  // NAL header
    const bool first = reader.flag();
    if (type >= kFirstIrap && type <= kLastIrap)
    {
        reader.skip(1);  // no_output_of_prior_pics_flag
    }
    reader.ue();  // slice_pic_parameter_set_id
    if (!first)
    {
        const bool dependent = m_dependent_slices && reader.flag();
        reader.skip(m_address_bits);
        if (dependent)
        {
            return m_picture.has_value() && m_kept;
        }
    }
    reader.skip(m_extra_bits);
    reader.ue();  // slice_type
    reader.skip((m_output_flag ? 1 : 0) + (m_separate_planes ? 2 : 0));
    constexpr int kIdrWithLeading = 19;
    constexpr int kIdr = 20;
    // An IDR picture has no number, but its own type.
    const bool idr = type == kIdrWithLeading || type == kIdr;
    const uint32_t picture = idr ? 0xffffffffU : reader.bits(m_order_bits);
    if (!reader.ok())
    {
        m_kept = false;
        return false;
    }
    if (first)
    {
        m_picture = picture;
    }
    m_kept = m_picture == picture;
    return m_kept;
}

}
