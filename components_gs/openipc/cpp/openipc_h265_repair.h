#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <vector>

namespace gs::openipc
{

//===================================================================================
//===================================================================================
// Makes the pictures of an H.265 stream complete when a link has lost some of their slices.
//
// The hardware decoder of the Oculus Go (Snapdragon 821) stops for 0.1 to 0.4 s at some of the pictures that lack a
// slice. In a recording of a Walksnail Avatar VTX (17 slices per picture, 45 of 1690 pictures damaged) all freezes of the
// playback began at such a picture. Live, with three slices left out on purpose about once a second, there were 9 freezes
// in 30 s, and with this class one short one. A slice that is missing is therefore replaced by
// one of a few bytes that shows this part of the picture before again (all blocks skipped, no motion).
//
// Whole pictures that are missing are replaced, too. The Go does without them, but players on a PC show nothing up to the
// next keyframe then, a third of a second in a recording of this VTX.
//
// This needs a stream with one slice for each row of blocks: only there the gap tells what is missing. It is taken for
// one when a picture has come with exactly these slices. In all other streams the slices of a picture whose first slice
// was lost are left out: they would look like more of the picture before, and the decoder stops there, too.
//
// A keyframe (IDR) must not repeat anything. One that is damaged becomes an ordinary picture, so that the slices that came
// stay and the others show the picture before. Its number and those of all pictures up to the next good keyframe have to
// go on from there. A keyframe that is missing completely is treated the same way.
class H265PictureRepair
{
public:
    // Gets NAL units without start code.
    using Sink = std::function<void(const uint8_t* data, size_t size)>;

    explicit H265PictureRepair(bool whole_pictures = true)
        : m_whole_pictures(whole_pictures)
    {
    }

    // Hands on one NAL unit without start code, and before it what was missing. The end of a picture is only noticed at the
    // NAL unit after it.
    void push(const uint8_t* data, size_t size, const Sink& sink);
    // The same for NAL units with start codes.
    void pushAnnexB(const uint8_t* data, size_t size, const Sink& sink);
    // No more NAL units for this picture.
    void endPicture(const Sink& sink);

    // Slices that were replaced so far.
    uint32_t replacedSlices() const
    {
        return m_replaced;
    }

private:
    // What the parameter sets say about the slices.
    struct Layout
    {
        bool separate_planes = false;
        int width = 0;
        int height = 0;
        int block_log2 = 0;
        int smallest_log2 = 0;
        int order_bits = 0;
        int address_bits = 0;
        int columns = 0;
        int rows = 0;
        bool offset_filter = false;
        bool temporal_motion = false;
        // For each set of reference pictures: only the last picture is used.
        std::vector<bool> last_only;
        // Nothing in the SPS that the replaced slices do not know.
        bool simple = false;
    };

    struct PictureLayout
    {
        bool dependent_slices = false;
        bool output_flag = false;
        int extra_bits = 0;
        int id = 0;
        int qp = 0;
        bool cabac_choice = false;
        bool filter_across = false;
        bool simple = false;
    };

    struct Slice
    {
        bool first = false;
        bool dependent = false;
        uint32_t address = 0;
        bool keyframe = false;
        // Of the picture; a keyframe (IDR) has none and counts as 0.
        uint32_t number = 0;
        // Where the number is in the NAL unit, or would be: in bits, without the emulation prevention bytes.
        size_t number_at = 0;
        // Empty when the picture cannot be completed.
        std::optional<uint32_t> references;
        bool temporal_motion = false;
        uint8_t header[2] = {};

        bool isSamePicture(const Slice& other) const
        {
            return keyframe == other.keyframe && number == other.number;
        }
    };

    static std::optional<Layout> readSps(const uint8_t* data, size_t size);
    static std::optional<PictureLayout> readPps(const uint8_t* data, size_t size);
    bool readSlice(const uint8_t* data, size_t size, Slice& slice) const;
    void begin(const Slice& slice, const Sink& sink);
    void endKeyframe(const Sink& sink);
    std::vector<uint8_t> ordinary(const std::vector<uint8_t>& keyframe_slice) const;
    void handOn(const uint8_t* data, size_t size, const Slice& slice, const Sink& sink);
    uint32_t numberMask() const;
    void replaceRows(int end, const Sink& sink);
    // The coded blocks of one row.
    std::vector<uint8_t> skippedRow(int row) const;

    const bool m_whole_pictures;
    std::vector<uint8_t> m_sps;
    std::vector<uint8_t> m_pps;
    std::optional<Layout> m_layout;
    std::optional<PictureLayout> m_picture_layout;
    // Coded blocks of a row, and of the last one, which can be lower. Empty until needed.
    std::vector<uint8_t> m_row;
    std::vector<uint8_t> m_last_row;

    bool m_slice_per_row = false;
    // The slices of this picture came one per row, without a gap.
    bool m_in_order = false;
    // A slice of the picture that is being received.
    std::optional<Slice> m_slice;
    int m_next_row = 0;
    // The slices of the keyframe that is being received, one for each row.
    std::vector<std::vector<uint8_t>> m_keyframe;
    // Difference between the numbers handed on and those received.
    uint32_t m_offset = 0;
    bool m_kept = false;

    std::vector<uint8_t> m_nal;
    uint32_t m_replaced = 0;
};

}
