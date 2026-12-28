#include "openipc_sps.h"

#include <algorithm>
#include <array>
#include <utility>

#include "openipc_access_unit.h"
#include "openipc_bit_reader.h"
#include "openipc_bit_writer.h"

namespace gs::openipc
{

namespace
{

// Larger than any H.264/H.265 level allows: such a size means a damaged SPS.
constexpr int64_t kMaxDimension = 16384;

// aspect_ratio_idc of H.264 (table E-1): 4:3, and that the numbers follow.
constexpr uint32_t kPixels4To3 = 14;
constexpr uint32_t kPixelsAsWritten = 255;

// Most pictures that an H.264 decoder stores.
constexpr uint32_t kMaxPictures = 16;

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
// H.264 seq_parameter_set_data (7.3.2.1.1) up to the cropping. Of the info it fills what is there.
bool readH264(BitReader& reader, H264StreamInfo& info)
{
    SpsPictureSize& out = info.size;
    bool eight_bits = true;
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
        const uint32_t luma_bits = reader.ue();
        const uint32_t chroma_bits = reader.ue();
        eight_bits = luma_bits == 0 && chroma_bits == 0;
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
    info.reference_pictures = static_cast<int>(std::min(reader.ue(), kMaxPictures));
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
    info.simple = eight_bits && chroma_format == 1 && frames_only;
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
        info.simple = info.simple && left == 0 && top == 0;
        crop_x = (left + right) * unit_x;
        crop_y = (top + bottom) * unit_y;
    }
    return finishSize(reader, width_mbs * 16, height_units * 16 * field_factor, crop_x, crop_y, out);
}

//===================================================================================
//===================================================================================
// Reads on behind vui_parameters_present_flag: the pixel shape (E.1.1).
void readPixelShape(BitReader& reader, SpsPictureSize& out)
{
    static constexpr std::array<std::pair<int, int>, 17> kShapes = {{{1, 1}, {1, 1}, {12, 11}, {10, 11}, {16, 11}, {40, 33},
                                                                     {24, 11}, {20, 11}, {32, 11}, {80, 33}, {18, 11}, {15, 11},
                                                                     {64, 33}, {160, 99}, {4, 3}, {3, 2}, {2, 1}}};
    out.pixel_width = 1;
    out.pixel_height = 1;
    // aspect_ratio_info_present_flag
    if (!reader.flag())
    {
        return;
    }
    const uint32_t shape = reader.bits(8);
    std::pair<int, int> pixel = shape < kShapes.size() ? kShapes[shape] : std::pair{1, 1};
    if (shape == kPixelsAsWritten)
    {
        pixel.first = static_cast<int>(reader.bits(16));
        pixel.second = static_cast<int>(reader.bits(16));
    }
    if (reader.ok() && pixel.first > 0 && pixel.second > 0)
    {
        out.pixel_width = pixel.first;
        out.pixel_height = pixel.second;
    }
}

//===================================================================================
//===================================================================================
// hrd_parameters (E.1.2): nothing in it is needed.
void skipHrd(BitReader& reader)
{
    const uint32_t count = reader.ue() + 1;
    reader.skip(8);  // bit_rate_scale, cpb_size_scale
    for (uint32_t i = 0; i < count && reader.ok(); i++)
    {
        reader.ue();     // bit_rate_value_minus1
        reader.ue();     // cpb_size_value_minus1
        reader.skip(1);  // cbr_flag
    }
    reader.skip(20);  // lengths of the delays and of time_offset
}

//===================================================================================
//===================================================================================
// Reads on behind vui_parameters_present_flag up to bitstream_restriction_flag (E.1.1).
void readVui(BitReader& reader, H264StreamInfo& info)
{
    readPixelShape(reader, info.size);
    if (reader.flag())  // overscan_info_present_flag
    {
        reader.skip(1);
    }
    if (reader.flag())  // video_signal_type_present_flag
    {
        reader.skip(3);  // video_format
        info.full_range = reader.flag();
        if (reader.flag())  // colour_description_present_flag
        {
            reader.skip(16);  // colour_primaries, transfer_characteristics
            info.matrix = static_cast<int>(reader.bits(8));
        }
    }
    if (reader.flag())  // chroma_loc_info_present_flag
    {
        reader.ue();
        reader.ue();
    }
    if (reader.flag())  // timing_info_present_flag
    {
        reader.skip(65);
    }
    const bool nal_hrd = reader.flag();
    if (nal_hrd)
    {
        skipHrd(reader);
    }
    const bool vcl_hrd = reader.flag();
    if (vcl_hrd)
    {
        skipHrd(reader);
    }
    reader.skip(nal_hrd || vcl_hrd ? 2 : 1);  // low_delay_hrd_flag, pic_struct_present_flag
}

}

//===================================================================================
//===================================================================================
// H.265 seq_parameter_set_rbsp (7.3.2.2.1) up to the conformance window. coded gets the size before cropping.
bool readH265SpsSize(BitReader& reader, SpsPictureSize& out, SpsPictureSize& coded, bool& separate_planes)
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
        H264StreamInfo info;
        if (!readH264(reader, info))
        {
            return false;
        }
        if (reader.flag())  // vui_parameters_present_flag
        {
            readPixelShape(reader, info.size);
        }
        out = info.size;
        return true;
    }
    SpsPictureSize coded;
    bool separate_planes = false;
    return readH265SpsSize(reader, out, coded, separate_planes);
}

//===================================================================================
//===================================================================================
// Everything else stays as it is. The start of the VUI parameters is only added if they are missing.
std::vector<uint8_t> withWidePixels(const uint8_t* data, size_t size)
{
    const size_t header = AccessUnitAssembler::startCodeSize(data, size) + 1;
    if (size <= header)
    {
        return {};
    }
    BitReader reader(data + header, size - header);
    H264StreamInfo info;
    if (!readH264(reader, info))
    {
        return {};
    }
    const size_t before = reader.position();
    const bool has_vui = reader.flag();
    if (has_vui && reader.flag() && reader.bits(8) == kPixelsAsWritten)
    {
        reader.skip(32);
    }
    const size_t after = reader.position();
    if (!reader.ok())
    {
        return {};
    }
    // The last bit that is set ends the payload.
    size_t end = after;
    for (size_t at = after; at < reader.bitCount(); at++)
    {
        end = reader.flag() ? at : end;
    }

    BitWriter writer;
    BitReader copy(data + header, size - header);
    for (size_t at = 0; at < before; at++)
    {
        writer.bits(copy.bits(1), 1);
    }
    writer.bits(1, 1);  // vui_parameters_present_flag
    writer.bits(1, 1);  // aspect_ratio_info_present_flag
    writer.bits(kPixels4To3, 8);
    if (has_vui)
    {
        copy.skip(static_cast<int>(after - before));
        for (size_t at = after; at < end; at++)
        {
            writer.bits(copy.bits(1), 1);
        }
    }
    else
    {
        // No overscan, signal type, chroma location, timing, NAL HRD, VCL HRD, picture structure and restrictions.
        writer.bits(0, 8);
    }
    writer.bits(1, 1);  // rbsp_stop_one_bit
    std::vector<uint8_t> out(data, data + header);
    writer.append(out);
    return out;
}

//===================================================================================
//===================================================================================
// bitstream_restriction (E.1.1) is the last part of the SPS.
bool readH264StreamInfo(const uint8_t* data, size_t size, H264StreamInfo& out)
{
    out = {};
    const size_t header = AccessUnitAssembler::startCodeSize(data, size) + 1;
    if (size <= header)
    {
        return false;
    }
    BitReader reader(data + header, size - header);
    if (!readH264(reader, out))
    {
        return false;
    }
    if (!reader.flag())  // vui_parameters_present_flag
    {
        return reader.ok();
    }
    readVui(reader, out);
    if (reader.flag())  // bitstream_restriction_flag
    {
        reader.skip(1);  // motion_vectors_over_pic_boundaries_flag
        for (int i = 0; i < 4; i++)
        {
            reader.ue();  // the largest picture, block and motion vector
        }
        out.reordered = static_cast<int>(std::min(reader.ue(), kMaxPictures));
        reader.ue();  // max_dec_frame_buffering
    }
    return reader.ok();
}

//===================================================================================
//===================================================================================
// Everything before the last part stays as it is.
std::vector<uint8_t> withoutReordering(const uint8_t* data, size_t size)
{
    H264StreamInfo info;
    if (!readH264StreamInfo(data, size, info) || info.reordered)
    {
        return std::vector<uint8_t>(data, data + size);
    }
    const size_t header = AccessUnitAssembler::startCodeSize(data, size) + 1;
    BitReader reader(data + header, size - header);
    readH264(reader, info);
    size_t kept = reader.position();
    const bool has_vui = reader.flag();
    if (has_vui)
    {
        readVui(reader, info);
        kept = reader.position();
    }
    BitWriter writer;
    BitReader copy(data + header, size - header);
    for (size_t at = 0; at < kept; at++)
    {
        writer.bits(copy.bits(1), 1);
    }
    if (!has_vui)
    {
        writer.bits(1, 1);  // vui_parameters_present_flag
        // No pixel shape, overscan, signal type, chroma location, timing, NAL HRD, VCL HRD and picture structure.
        writer.bits(0, 8);
    }
    writer.bits(1, 1);  // bitstream_restriction_flag
    writer.bits(1, 1);  // motion_vectors_over_pic_boundaries_flag
    writer.ue(0);       // max_bytes_per_pic_denom: no limit
    writer.ue(0);       // max_bits_per_mb_denom: no limit
    writer.ue(15);      // log2_max_mv_length_horizontal, as without this part
    writer.ue(15);      // log2_max_mv_length_vertical
    writer.ue(0);       // max_num_reorder_frames
    writer.ue(static_cast<uint32_t>(std::max(info.reference_pictures, 1)));  // max_dec_frame_buffering
    writer.bits(1, 1);  // rbsp_stop_one_bit
    std::vector<uint8_t> out(data, data + header);
    writer.append(out);
    return out;
}

//===================================================================================
//===================================================================================
// slice_header (7.3.3) begins with first_mb_in_slice and slice_type.
bool isH264BSlice(const uint8_t* data, size_t size)
{
    const size_t start = AccessUnitAssembler::startCodeSize(data, size);
    if (size <= start + 1)
    {
        return false;
    }
    const int type = data[start] & 0x1f;
    if (type != 1 && type != 5)
    {
        return false;
    }
    constexpr size_t kEnough = 12;
    BitReader reader(data + start + 1, std::min(size - start - 1, kEnough));
    reader.ue();
    const uint32_t slice = reader.ue();
    return reader.ok() && slice % 5 == 1;
}

}
