#include "openipc_sps.h"

#include <vector>

#include "openipc_access_unit.h"

namespace gs::openipc
{

namespace
{

// Larger than any H.264/H.265 level allows: such a size means a damaged SPS.
constexpr int64_t kMaxDimension = 16384;

//===================================================================================
//===================================================================================
// Bit reader over the payload of a NAL unit. Reading past the end returns zeros and
// clears ok().
class BitReader
{
public:
    // Removes the emulation prevention bytes (00 00 03 -> 00 00).
    BitReader(const uint8_t* data, size_t size)
    {
        m_data.reserve(size);
        int zeros = 0;
        for (size_t i = 0; i < size; i++)
        {
            if (zeros >= 2 && data[i] == 3)
            {
                zeros = 0;
                continue;
            }
            zeros = data[i] == 0 ? zeros + 1 : 0;
            m_data.push_back(data[i]);
        }
    }

    bool ok() const
    {
        return m_ok;
    }

    uint32_t bits(int count)
    {
        uint32_t value = 0;
        for (int i = 0; i < count; i++)
        {
            value = (value << 1) | bit();
        }
        return value;
    }

    bool flag()
    {
        return bit() != 0;
    }

    void skip(int count)
    {
        for (int i = 0; i < count; i++)
        {
            bit();
        }
    }

    // Exp-Golomb code, ue(v).
    uint32_t ue()
    {
        int zeros = 0;
        while (m_ok && bit() == 0)
        {
            zeros++;
        }
        if (!m_ok || zeros > 31)
        {
            m_ok = false;
            return 0;
        }
        return ((1u << zeros) - 1) + bits(zeros);
    }

    // Signed Exp-Golomb code, se(v).
    int32_t se()
    {
        const uint32_t code = ue();
        const int32_t half = static_cast<int32_t>((static_cast<uint64_t>(code) + 1) / 2);
        return (code & 1) != 0 ? half : -half;
    }

private:
    uint32_t bit()
    {
        if (m_position >= m_data.size() * 8)
        {
            m_ok = false;
            return 0;
        }
        const uint32_t value = (m_data[m_position / 8] >> (7 - m_position % 8)) & 1;
        m_position++;
        return value;
    }

    std::vector<uint8_t> m_data;
    size_t m_position = 0;
    bool m_ok = true;
};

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
// H.265 seq_parameter_set_rbsp (7.3.2.2.1) up to the conformance window.
bool readH265(BitReader& reader, SpsPictureSize& out)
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
    const bool separate_planes = chroma_format == 3 && reader.flag();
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
    return finishSize(reader, width, height, crop_x, crop_y, out);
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
    return h265 ? readH265(reader, out) : readH264(reader, out);
}

}
