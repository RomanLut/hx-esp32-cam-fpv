#include "openipc_h265_repair.h"

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <utility>

#include "openipc_access_unit.h"
#include "openipc_bit_reader.h"
#include "openipc_bit_writer.h"
#include "openipc_sps.h"

namespace gs::openipc
{

namespace
{

constexpr int kFirstIrap = 16;
constexpr int kLastIrap = 23;
constexpr int kIdrWithLeading = 19;
constexpr int kIdr = 20;
constexpr int kFirstOther = 32;
constexpr int kSps = 33;
constexpr int kPps = 34;
constexpr int kFillerData = 38;
// TRAIL_R: an ordinary picture that others refer to.
constexpr int kOrdinary = 1;

// slice_type.
constexpr uint32_t kPredicted = 1;
constexpr uint32_t kIntra = 2;

// H.265 table 9-46: the range of the less probable symbol for each state.
constexpr uint8_t kLpsRange[64][4] = {
    {128, 176, 208, 240}, {128, 167, 197, 227}, {128, 158, 187, 216}, {123, 150, 178, 205}, {116, 142, 169, 195}, {111, 135, 160, 185},
    {105, 128, 152, 175}, {100, 122, 144, 166}, {95, 116, 137, 158}, {90, 110, 130, 150}, {85, 104, 123, 142}, {81, 99, 117, 135},
    {77, 94, 111, 128}, {73, 89, 105, 122}, {69, 85, 100, 116}, {66, 80, 95, 110}, {62, 76, 90, 104}, {59, 72, 86, 99},
    {56, 69, 81, 94}, {53, 65, 77, 89}, {51, 62, 73, 85}, {48, 59, 69, 80}, {46, 56, 66, 76}, {43, 53, 63, 72},
    {41, 50, 59, 69}, {39, 48, 56, 65}, {37, 45, 54, 62}, {35, 43, 51, 59}, {33, 41, 48, 56}, {32, 39, 46, 53},
    {30, 37, 43, 50}, {29, 35, 41, 48}, {27, 33, 39, 45}, {26, 31, 37, 43}, {24, 30, 35, 41}, {23, 28, 33, 39},
    {22, 27, 32, 37}, {21, 26, 30, 35}, {20, 24, 29, 33}, {19, 23, 27, 31}, {18, 22, 26, 30}, {17, 21, 25, 28},
    {16, 20, 23, 27}, {15, 19, 22, 25}, {14, 18, 21, 24}, {14, 17, 20, 23}, {13, 16, 19, 22}, {12, 15, 18, 21},
    {12, 14, 17, 20}, {11, 14, 16, 19}, {11, 13, 15, 18}, {10, 12, 15, 17}, {10, 12, 14, 16}, {9, 11, 13, 15},
    {9, 11, 12, 14}, {8, 10, 12, 14}, {8, 9, 11, 13}, {7, 9, 11, 12}, {7, 9, 10, 12}, {7, 8, 10, 11},
    {6, 8, 9, 11}, {6, 7, 9, 10}, {6, 7, 8, 9}, {2, 2, 2, 2}};

// H.265 table 9-47: the next state after the less probable symbol.
constexpr uint8_t kNextAfterLps[64] = {0, 0, 1, 2, 2, 4, 4, 5, 6, 7, 8, 9, 9, 11, 11, 12, 13, 13, 15, 15, 16, 16,
    18, 18, 19, 19, 21, 21, 22, 22, 23, 24, 24, 25, 26, 26, 27, 27, 28, 29, 29, 30, 30, 30, 31, 32, 32, 33, 33, 33, 34, 34, 35,
    35, 35, 36, 36, 36, 37, 37, 37, 38, 38, 63};

//===================================================================================
//===================================================================================
// The arithmetic encoder of H.265 (9.3.4), for the few symbols that skipped blocks need.
class CabacWriter
{
public:
    struct Context
    {
        uint8_t state = 0;
        bool likely = false;
    };

    explicit CabacWriter(BitWriter& writer)
        : m_writer(writer)
    {
    }

    // 9.3.2.2: the start of a context for the quantizer of the slice.
    static Context context(int init_value, int qp)
    {
        const int slope = (init_value >> 4) * 5 - 45;
        const int offset = ((init_value & 15) << 3) - 16;
        const int start = std::clamp(((slope * std::clamp(qp, 0, 51)) >> 4) + offset, 1, 126);
        Context context;
        context.likely = start > 63;
        context.state = static_cast<uint8_t>(context.likely ? start - 64 : 63 - start);
        return context;
    }

    void write(Context& context, bool symbol)
    {
        const uint32_t less = kLpsRange[context.state][(m_range >> 6) & 3];
        m_range -= less;
        if (symbol != context.likely)
        {
            m_low += m_range;
            m_range = less;
            if (context.state == 0)
            {
                context.likely = !context.likely;
            }
            context.state = kNextAfterLps[context.state];
        }
        else if (context.state < 62)
        {
            context.state++;
        }
        renormalize();
    }

    // end_of_slice_segment_flag. The last one also writes the stop bit of the NAL unit.
    void writeEnd(bool end)
    {
        m_range -= 2;
        if (!end)
        {
            renormalize();
            return;
        }
        m_low += m_range;
        m_range = 2;
        renormalize();
        put((m_low >> 9) & 1);
        m_writer.bits(((m_low >> 7) & 3) | 1, 2);
    }

private:
    void renormalize()
    {
        while (m_range < 256)
        {
            if (m_low < 256)
            {
                put(0);
            }
            else if (m_low >= 512)
            {
                m_low -= 512;
                put(1);
            }
            else
            {
                m_low -= 256;
                m_outstanding++;
            }
            m_range <<= 1;
            m_low <<= 1;
        }
    }

    void put(uint32_t bit)
    {
        if (m_first)
        {
            m_first = false;
        }
        else
        {
            m_writer.bits(bit, 1);
        }
        for (; m_outstanding > 0; m_outstanding--)
        {
            m_writer.bits(1 - bit, 1);
        }
    }

    BitWriter& m_writer;
    uint32_t m_low = 0;
    uint32_t m_range = 510;
    int m_outstanding = 0;
    bool m_first = true;
};

//===================================================================================
//===================================================================================
// Writes one row of blocks that are all skipped and do not move.
class SkippedRowWriter
{
public:
    SkippedRowWriter(BitWriter& writer, int width, int height, int block_log2, int smallest_log2, int qp)
        : m_cabac(writer),
          m_width(width),
          m_height(height),
          m_block_log2(block_log2),
          m_smallest_log2(smallest_log2),
          m_columns((width + (1 << smallest_log2) - 1) >> smallest_log2),
          m_depths(static_cast<size_t>(m_columns) << (block_log2 - smallest_log2), kNone)
    {
        // Table 9-7 and 9-8 for P slices, and table 9-11.
        constexpr int kSplit[3] = {107, 139, 126};
        constexpr int kSkip[3] = {197, 185, 201};
        constexpr int kMerge = 122;
        for (int i = 0; i < 3; i++)
        {
            m_split[i] = CabacWriter::context(kSplit[i], qp);
            m_skip[i] = CabacWriter::context(kSkip[i], qp);
        }
        m_merge = CabacWriter::context(kMerge, qp);
    }

    void write()
    {
        const int block = 1 << m_block_log2;
        for (int x = 0; x < m_width; x += block)
        {
            writeBlock(x, 0, m_block_log2, 0);
            m_cabac.writeEnd(x + block >= m_width);
        }
    }

private:
    static constexpr int kNone = -1;

    int& depth(int x, int y)
    {
        return m_depths[static_cast<size_t>((y >> m_smallest_log2) * m_columns + (x >> m_smallest_log2))];
    }

    // coding_quadtree (7.3.8.4). A block that reaches over the edge of the picture is split without saying so.
    void writeBlock(int x, int y, int log2, int level)
    {
        if (x >= m_width || y >= m_height)
        {
            return;
        }
        const int size = 1 << log2;
        const int left = x > 0 ? depth(x - 1, y) : kNone;
        const int above = y > 0 ? depth(x, y - 1) : kNone;
        if (x + size > m_width || y + size > m_height)
        {
            if (log2 <= m_smallest_log2)
            {
                return;
            }
            const int half = size / 2;
            writeBlock(x, y, log2 - 1, level + 1);
            writeBlock(x + half, y, log2 - 1, level + 1);
            writeBlock(x, y + half, log2 - 1, level + 1);
            writeBlock(x + half, y + half, log2 - 1, level + 1);
            return;
        }
        if (log2 > m_smallest_log2)
        {
            m_cabac.write(m_split[(left > level ? 1 : 0) + (above > level ? 1 : 0)], false);
        }
        m_cabac.write(m_skip[(left != kNone ? 1 : 0) + (above != kNone ? 1 : 0)], true);
        // Which motion of the neighbours to take, of two. The first block has none: there the first choice can be the motion
        // of the picture before, but the second one never moves. All others take that of the block to the left or above.
        m_cabac.write(m_merge, m_first);
        m_first = false;
        for (int j = y; j < y + size; j += 1 << m_smallest_log2)
        {
            for (int i = x; i < x + size; i += 1 << m_smallest_log2)
            {
                depth(i, j) = level;
            }
        }
    }

    CabacWriter m_cabac;
    CabacWriter::Context m_split[3];
    CabacWriter::Context m_skip[3];
    CabacWriter::Context m_merge;
    const int m_width;
    const int m_height;
    const int m_block_log2;
    const int m_smallest_log2;
    const int m_columns;
    // Of the smallest blocks of the row: how often the block around them was split.
    std::vector<int> m_depths;
    bool m_first = true;
};

//===================================================================================
//===================================================================================
// The bits that tell one of count apart.
int bitsFor(uint32_t count)
{
    int bits = 0;
    while ((1U << bits) < count)
    {
        bits++;
    }
    return bits;
}

//===================================================================================
//===================================================================================
// A NAL unit without the emulation prevention bytes.
std::vector<uint8_t> withoutProtection(const uint8_t* data, size_t size)
{
    std::vector<uint8_t> out;
    out.reserve(size);
    int zeros = 0;
    for (size_t i = 0; i < size; i++)
    {
        if (zeros >= 2 && data[i] == 3)
        {
            zeros = 0;
            continue;
        }
        zeros = data[i] == 0 ? zeros + 1 : 0;
        out.push_back(data[i]);
    }
    return out;
}

}

//===================================================================================
//===================================================================================
// Reads on in the SPS where the size ends (7.3.2.2.1).
std::optional<H265PictureRepair::Layout> H265PictureRepair::readSps(const uint8_t* data, size_t size)
{
    BitReader reader(data, size);
    reader.skip(16);  // NAL header
    Layout layout;
    SpsPictureSize shown;
    SpsPictureSize coded;
    if (!readH265SpsSize(reader, shown, coded, layout.separate_planes))
    {
        return std::nullopt;
    }
    layout.width = coded.width;
    layout.height = coded.height;
    reader.ue();  // bit_depth_luma_minus8
    reader.ue();  // bit_depth_chroma_minus8
    layout.order_bits = static_cast<int>(std::min(reader.ue(), 32U)) + 4;
    // It is after the sub-layers, which profile_tier_level had the number of.
    const int sub_layers = size > 2 ? (data[2] >> 1) & 7 : 0;
    for (int i = reader.flag() ? 0 : sub_layers; i <= sub_layers; i++)
    {
        reader.ue();  // sps_max_dec_pic_buffering_minus1
        reader.ue();  // sps_max_num_reorder_pics
        reader.ue();  // sps_max_latency_increase_plus1
    }
    const uint32_t smallest = std::min(reader.ue(), 32U) + 3;
    const uint32_t block = smallest + std::min(reader.ue(), 32U);
    if (!reader.ok() || layout.order_bits > 16 || block > 6)
    {
        return std::nullopt;
    }
    layout.smallest_log2 = static_cast<int>(smallest);
    layout.block_log2 = static_cast<int>(block);
    layout.columns = (layout.width + (1 << block) - 1) >> block;
    layout.rows = (layout.height + (1 << block) - 1) >> block;
    layout.address_bits = bitsFor(static_cast<uint32_t>(layout.columns * layout.rows));

    // From here on it only matters for slices of our own.
    reader.ue();  // log2_min_luma_transform_block_size_minus2
    reader.ue();  // log2_diff_max_min_luma_transform_block_size
    reader.ue();  // max_transform_hierarchy_depth_inter
    reader.ue();  // max_transform_hierarchy_depth_intra
    const bool scaling_lists = reader.flag();
    reader.skip(1);  // amp_enabled_flag
    layout.offset_filter = reader.flag();
    const bool pcm = !scaling_lists && reader.flag();
    const uint32_t sets = reader.ue();
    constexpr uint32_t kMostSets = 64;
    if (scaling_lists || pcm || !reader.ok() || sets > kMostSets)
    {
        return layout;
    }
    for (uint32_t i = 0; i < sets; i++)
    {
        // inter_ref_pic_set_prediction_flag
        if (i > 0 && reader.flag())
        {
            return layout;
        }
        const uint32_t before = reader.ue();
        const uint32_t after = reader.ue();
        if (!reader.ok() || before > 16 || after > 16)
        {
            return layout;
        }
        bool last_only = after == 0;
        for (uint32_t j = 0; j < before + after; j++)
        {
            const bool last = reader.ue() == 0 && j == 0;  // delta_poc_s0_minus1, delta_poc_s1_minus1
            const bool used = reader.flag();
            last_only = last_only && used == last;
        }
        layout.last_only.push_back(last_only && before > 0);
    }
    const bool long_term = reader.flag();
    layout.temporal_motion = !long_term && reader.flag();
    layout.simple = reader.ok() && !long_term && !layout.separate_planes;
    return layout;
}

//===================================================================================
//===================================================================================
// pic_parameter_set_rbsp (7.3.2.3.1).
std::optional<H265PictureRepair::PictureLayout> H265PictureRepair::readPps(const uint8_t* data, size_t size)
{
    BitReader reader(data, size);
    reader.skip(16);  // NAL header
    PictureLayout layout;
    layout.id = static_cast<int>(reader.ue());
    reader.ue();  // pps_seq_parameter_set_id
    layout.dependent_slices = reader.flag();
    layout.output_flag = reader.flag();
    layout.extra_bits = static_cast<int>(reader.bits(3));
    if (!reader.ok() || layout.id > 63)
    {
        return std::nullopt;
    }
    reader.skip(1);  // sign_data_hiding_enabled_flag
    layout.cabac_choice = reader.flag();
    const bool one_reference = reader.ue() == 0;  // num_ref_idx_l0_default_active_minus1
    reader.ue();                                  // num_ref_idx_l1_default_active_minus1
    layout.qp = 26 + reader.se();
    reader.skip(2);  // constrained_intra_pred_flag, transform_skip_enabled_flag
    if (reader.flag())  // cu_qp_delta_enabled_flag
    {
        reader.ue();
    }
    reader.se();  // pps_cb_qp_offset
    reader.se();  // pps_cr_qp_offset
    const bool chroma_offsets = reader.flag();
    const bool weights = reader.flag();
    reader.skip(1);  // weighted_bipred_flag
    const bool lossless = reader.flag();
    const bool tiles = reader.flag();
    const bool row_sync = reader.flag();
    if (tiles)
    {
        return layout;
    }
    layout.filter_across = reader.flag();
    const bool deblocking = reader.flag();  // deblocking_filter_control_present_flag
    const bool scaling_lists = !deblocking && reader.flag();
    // lists_modification_present_flag: slices with one reference picture do not have that part.
    reader.skip(1);
    reader.ue();  // log2_parallel_merge_level_minus2
    const bool extension = reader.flag();
    layout.simple = reader.ok() && one_reference && !layout.output_flag && !chroma_offsets && !weights && !lossless && !row_sync && !deblocking &&
                    !scaling_lists && !extension && layout.qp >= 0 && layout.qp <= 51;
    return layout;
}

//===================================================================================
//===================================================================================
// slice_segment_header (7.3.6.1), as far as a slice in its place needs it.
bool H265PictureRepair::readSlice(const uint8_t* data, size_t size, Slice& slice) const
{
    constexpr size_t kLongestHeader = 32;
    const int type = (data[0] >> 1) & 0x3f;
    slice.header[0] = data[0];
    slice.header[1] = data[1];
    BitReader reader(data, std::min(size, kLongestHeader));
    reader.skip(16);  // NAL header
    slice.first = reader.flag();
    const bool irap = type >= kFirstIrap && type <= kLastIrap;
    if (irap)
    {
        reader.skip(1);  // no_output_of_prior_pics_flag
    }
    reader.ue();  // slice_pic_parameter_set_id
    if (!slice.first)
    {
        slice.dependent = m_picture_layout->dependent_slices && reader.flag();
        slice.address = reader.bits(m_layout->address_bits);
        if (slice.dependent)
        {
            return reader.ok();
        }
    }
    reader.skip(m_picture_layout->extra_bits);
    reader.ue();  // slice_type
    reader.skip((m_picture_layout->output_flag ? 1 : 0) + (m_layout->separate_planes ? 2 : 0));
    slice.number_at = reader.position();
    if (type == kIdrWithLeading || type == kIdr)
    {
        slice.keyframe = true;
        if (m_layout->simple && m_picture_layout->simple && !m_layout->last_only.empty() && m_layout->last_only[0])
        {
            // For the slices that take its place.
            slice.references = 0;
            slice.header[0] = static_cast<uint8_t>((data[0] & 0x81) | (kOrdinary << 1));
        }
        return reader.ok();
    }
    slice.number = reader.bits(m_layout->order_bits);
    if (!reader.ok())
    {
        return false;
    }
    if (irap || !m_layout->simple || !m_picture_layout->simple)
    {
        return true;
    }
    if (reader.flag())  // short_term_ref_pic_set_sps_flag
    {
        const uint32_t set = reader.bits(bitsFor(static_cast<uint32_t>(m_layout->last_only.size())));
        slice.temporal_motion = m_layout->temporal_motion && reader.flag();
        if (reader.ok() && set < m_layout->last_only.size() && m_layout->last_only[set])
        {
            slice.references = set;
        }
    }
    return true;
}

//===================================================================================
//===================================================================================
std::vector<uint8_t> H265PictureRepair::skippedRow(int row) const
{
    BitWriter writer;
    const int top = row << m_layout->block_log2;
    SkippedRowWriter(writer, m_layout->width, std::min(m_layout->height - top, 1 << m_layout->block_log2), m_layout->block_log2,
                     m_layout->smallest_log2, m_picture_layout->qp).write();
    return writer.data();
}

//===================================================================================
//===================================================================================
// Hands on a slice of our own for each row from the next one up to end.
void H265PictureRepair::replaceRows(int end, const Sink& sink)
{
    if (!m_slice_per_row || !m_slice || !m_slice->references)
    {
        return;
    }
    for (; m_next_row < end; m_next_row++)
    {
        BitWriter writer;
        writer.bits(m_next_row == 0 ? 1 : 0, 1);  // first_slice_segment_in_pic_flag
        writer.ue(static_cast<uint32_t>(m_picture_layout->id));
        if (m_next_row > 0)
        {
            if (m_picture_layout->dependent_slices)
            {
                writer.bits(0, 1);
            }
            writer.bits(static_cast<uint32_t>(m_next_row * m_layout->columns), m_layout->address_bits);
        }
        writer.bits(0, m_picture_layout->extra_bits);
        writer.ue(kPredicted);
        writer.bits((m_slice->number + m_offset) & numberMask(), m_layout->order_bits);
        writer.bits(1, 1);  // short_term_ref_pic_set_sps_flag
        writer.bits(*m_slice->references, bitsFor(static_cast<uint32_t>(m_layout->last_only.size())));
        if (m_layout->temporal_motion)
        {
            // Has to be the same in all slices of a picture.
            writer.bits(m_slice->temporal_motion ? 1 : 0, 1);
        }
        if (m_layout->offset_filter)
        {
            writer.bits(0, 2);  // slice_sao_luma_flag, slice_sao_chroma_flag
        }
        writer.bits(0, 1);  // num_ref_idx_active_override_flag
        if (m_picture_layout->cabac_choice)
        {
            writer.bits(0, 1);
        }
        writer.ue(3);  // five_minus_max_num_merge_cand: two, see SkippedRowWriter
        writer.ue(0);  // slice_qp_delta
        if (m_picture_layout->filter_across)
        {
            writer.bits(1, 1);
        }
        writer.bits(1, 1);
        writer.align();
        std::vector<uint8_t>& row = m_next_row == m_layout->rows - 1 ? m_last_row : m_row;
        if (row.empty())
        {
            row = skippedRow(m_next_row);
        }
        for (const uint8_t byte : row)
        {
            writer.bits(byte, 8);
        }
        m_nal.assign(std::begin(m_slice->header), std::end(m_slice->header));
        writer.append(m_nal);
        sink(m_nal.data(), m_nal.size());
        m_replaced++;
    }
}

//===================================================================================
//===================================================================================
uint32_t H265PictureRepair::numberMask() const
{
    return (1U << m_layout->order_bits) - 1;
}

//===================================================================================
//===================================================================================
// Hands on a slice as it came, but for the number of its picture.
void H265PictureRepair::handOn(const uint8_t* data, size_t size, const Slice& slice, const Sink& sink)
{
    if (m_offset == 0 || slice.keyframe)
    {
        sink(data, size);
        return;
    }
    std::vector<uint8_t> payload = withoutProtection(data, size);
    const uint32_t number = slice.number + m_offset;
    for (int i = 0; i < m_layout->order_bits; i++)
    {
        const size_t at = slice.number_at + static_cast<size_t>(m_layout->order_bits - 1 - i);
        const auto bit = static_cast<uint8_t>(0x80 >> (at % 8));
        uint8_t& byte = payload[at / 8];
        byte = static_cast<uint8_t>(((number >> i) & 1) != 0 ? byte | bit : byte & ~bit);
    }
    m_nal.clear();
    appendProtected(payload, m_nal);
    sink(m_nal.data(), m_nal.size());
}

//===================================================================================
//===================================================================================
// The slice of a keyframe as one of an ordinary picture: the coded blocks stay the same, the header gets a number and
// reference pictures. Empty when the header is not as expected.
std::vector<uint8_t> H265PictureRepair::ordinary(const std::vector<uint8_t>& keyframe_slice) const
{
    const std::vector<uint8_t> payload = withoutProtection(keyframe_slice.data(), keyframe_slice.size());
    BitReader reader(keyframe_slice.data(), keyframe_slice.size());
    BitWriter writer;
    const auto copy = [&reader, &writer](int count) { writer.bits(reader.bits(count), count); };
    writer.bits((static_cast<uint32_t>(reader.bits(16)) & 0x81ff) | (kOrdinary << 9), 16);  // NAL header
    const bool first = reader.flag();
    writer.bits(first ? 1 : 0, 1);
    reader.skip(1);  // no_output_of_prior_pics_flag
    writer.ue(reader.ue());
    if (!first)
    {
        copy((m_picture_layout->dependent_slices ? 1 : 0) + m_layout->address_bits);
    }
    copy(m_picture_layout->extra_bits);
    const uint32_t type = reader.ue();
    writer.ue(type);
    writer.bits(m_offset & numberMask(), m_layout->order_bits);
    writer.bits(1, 1);  // short_term_ref_pic_set_sps_flag
    writer.bits(0, bitsFor(static_cast<uint32_t>(m_layout->last_only.size())));
    writer.bits(0, m_layout->temporal_motion ? 1 : 0);
    copy(m_layout->offset_filter ? 2 : 0);
    // slice_qp_delta: the code stays the same.
    const uint32_t quantizer = reader.ue();
    writer.ue(quantizer);
    copy(m_picture_layout->filter_across ? 1 : 0);
    const bool end = reader.flag();
    if (!reader.ok() || !end || type != kIntra || quantizer > 104)
    {
        return {};
    }
    writer.bits(1, 1);
    writer.align();
    std::vector<uint8_t> changed = writer.data();
    changed.insert(changed.end(), payload.begin() + static_cast<std::ptrdiff_t>((reader.position() + 7) / 8), payload.end());
    std::vector<uint8_t> out;
    appendProtected(changed, out);
    return out;
}

//===================================================================================
//===================================================================================
// A keyframe is complete or becomes an ordinary picture.
void H265PictureRepair::endKeyframe(const Sink& sink)
{
    const auto lost = [](const std::vector<uint8_t>& nal) { return nal.empty(); };
    std::vector<std::vector<uint8_t>> slices = std::exchange(m_keyframe, {});
    if (std::none_of(slices.begin(), slices.end(), lost))
    {
        m_offset = 0;
        for (const std::vector<uint8_t>& nal : slices)
        {
            sink(nal.data(), nal.size());
        }
        m_next_row = m_layout->rows;
        return;
    }
    for (int row = 0; row < m_layout->rows; row++)
    {
        const std::vector<uint8_t>& nal = slices[static_cast<size_t>(row)];
        const std::vector<uint8_t> changed = nal.empty() ? nal : ordinary(nal);
        if (!changed.empty())
        {
            sink(changed.data(), changed.size());
            m_next_row = row + 1;
        }
        else
        {
            replaceRows(row + 1, sink);
        }
    }
}

//===================================================================================
//===================================================================================
// The first slice of a picture that arrived. Hands on whole pictures of our own when the numbers say that some are missing
// before it.
void H265PictureRepair::begin(const Slice& slice, const Sink& sink)
{
    // More than that is a new start of the stream.
    constexpr uint32_t kMost = 8;
    if (m_slice_per_row && m_slice && slice.references)
    {
        const uint32_t next = (m_slice->number + 1) & numberMask();
        if (slice.keyframe)
        {
            m_offset = (m_offset + next) & numberMask();
            m_keyframe.assign(static_cast<size_t>(m_layout->rows), {});
        }
        else
        {
            uint32_t from = next;
            uint32_t missing = (slice.number - next) & numberMask();
            if (missing > kMost && slice.number <= kMost)
            {
                // The numbers began again: the keyframe is missing.
                m_offset = (m_offset + next) & numberMask();
                from = 0;
                missing = slice.number;
            }
            if (m_whole_pictures && missing <= kMost)
            {
                m_slice = slice;
                for (uint32_t i = 0; i < missing; i++)
                {
                    m_slice->number = (from + i) & numberMask();
                    m_next_row = 0;
                    replaceRows(m_layout->rows, sink);
                }
            }
        }
    }
    else if (slice.keyframe)
    {
        m_offset = 0;
    }
    m_slice = slice;
    m_next_row = 0;
    m_in_order = slice.first;
}

//===================================================================================
//===================================================================================
void H265PictureRepair::endPicture(const Sink& sink)
{
    if (!m_slice)
    {
        return;
    }
    if (!m_keyframe.empty())
    {
        endKeyframe(sink);
        return;
    }
    if (m_in_order && m_layout->rows > 1 && m_next_row == m_layout->rows)
    {
        m_slice_per_row = true;
    }
    replaceRows(m_layout->rows, sink);
    m_in_order = false;
}

//===================================================================================
//===================================================================================
void H265PictureRepair::pushAnnexB(const uint8_t* data, size_t size, const Sink& sink)
{
    splitAnnexB(data, size, [this, &sink](const uint8_t* nal, size_t nal_size)
    {
        const size_t prefix = AccessUnitAssembler::startCodeSize(nal, nal_size);
        push(nal + prefix, nal_size - prefix, sink);
    });
}

//===================================================================================
//===================================================================================
// No dependent slice is ever kept alone: it follows the slice that it depends on.
void H265PictureRepair::push(const uint8_t* data, size_t size, const Sink& sink)
{
    if (size < 3)
    {
        return;
    }
    const int type = (data[0] >> 1) & 0x3f;
    if (type >= kFirstOther)
    {
        if (type == kFillerData)
        {
            sink(data, size);
            return;
        }
        endPicture(sink);
        if (type == kSps || type == kPps)
        {
            // They come again with every keyframe, mostly the same.
            std::vector<uint8_t>& known = type == kSps ? m_sps : m_pps;
            if (!std::equal(known.begin(), known.end(), data, data + size))
            {
                known.assign(data, data + size);
                if (type == kSps)
                {
                    m_layout = readSps(data, size);
                }
                else
                {
                    m_picture_layout = readPps(data, size);
                }
                m_slice.reset();
                m_slice_per_row = false;
                m_offset = 0;
                m_row.clear();
                m_last_row.clear();
            }
        }
        sink(data, size);
        return;
    }
    if (!m_layout || !m_picture_layout)
    {
        sink(data, size);
        return;
    }
    Slice slice;
    if (!readSlice(data, size, slice))
    {
        m_kept = false;
        return;
    }
    if (slice.dependent)
    {
        m_in_order = false;
        m_slice_per_row = false;
        if (m_slice && m_kept)
        {
            sink(data, size);
        }
        return;
    }
    const uint32_t columns = static_cast<uint32_t>(m_layout->columns);
    const bool row_start = slice.address % columns == 0;
    const int row = static_cast<int>(slice.address / columns);
    if (slice.first || !m_slice || !m_slice->isSamePicture(slice))
    {
        endPicture(sink);
        if (!slice.first && (!m_slice_per_row || !slice.references))
        {
            m_kept = false;
            return;
        }
        begin(slice, sink);
    }
    m_kept = true;
    if (!m_keyframe.empty())
    {
        if (row_start && row < m_layout->rows)
        {
            m_keyframe[static_cast<size_t>(row)].assign(data, data + size);
        }
        return;
    }
    if (!row_start)
    {
        m_in_order = false;
        m_slice_per_row = false;
    }
    if (m_slice_per_row)
    {
        if (row < m_next_row)
        {
            // It came twice, or its place is already taken.
            return;
        }
        replaceRows(row, sink);
    }
    m_in_order = m_in_order && row == m_next_row;
    m_next_row = row + 1;
    handOn(data, size, slice, sink);
}

}
