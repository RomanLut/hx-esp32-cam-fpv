#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace gs::openipc
{

//===================================================================================
//===================================================================================
// Picture size that a sequence parameter set describes, after cropping.
struct SpsPictureSize
{
    int width = 0;
    int height = 0;
    // The shape of a pixel, width to height. Only read from H.264; square otherwise, and when the stream does not tell.
    int pixel_width = 1;
    int pixel_height = 1;

    // The picture has 4:3 of the pixels or fewer, and is to be shown wider than that.
    bool isSqueezed() const
    {
        // The numbers of a damaged SPS can be large.
        const int64_t across = int64_t{10} * width;
        const int64_t down = int64_t{14} * height;
        return across <= down && across * pixel_width > down * pixel_height;
    }
};

// Reads the picture size from an H.264 or H.265 SPS NAL unit (with or without its start
// code). Returns false when the SPS is damaged or uses a layout this reader does not know.
bool readSpsPictureSize(const uint8_t* data, size_t size, bool h265, SpsPictureSize& out);

// A copy of an H.264 SPS NAL unit (with or without its start code) that says that the pixels are 4:3, so that players
// show a picture of 4:3 pixels as 16:9. Empty when the SPS is damaged.
std::vector<uint8_t> withWidePixels(const uint8_t* data, size_t size);

//===================================================================================
//===================================================================================
// What a hardware decoder has to be told about an H.264 stream.
struct H264StreamInfo
{
    SpsPictureSize size;
    // 8 bit 4:2:0, no interlaced video and nothing cut off at the left and top.
    bool simple = false;
    // matrix_coefficients; 2 when the stream does not tell.
    int matrix = 2;
    bool full_range = false;
    // How many pictures may have to wait for one that is shown before them. Empty when the stream does not tell: a decoder
    // then has to hold back as many as it can store.
    std::optional<int> reordered;
    int reference_pictures = 0;
};

// Reads an H.264 SPS NAL unit (with or without its start code). False when it is damaged.
bool readH264StreamInfo(const uint8_t* data, size_t size, H264StreamInfo& out);

// A copy of an H.264 SPS NAL unit (with or without its start code) that says that all pictures are shown in the order in
// which they come, so that a decoder gives them out at once. Unchanged when the SPS already tells how many are reordered,
// or is damaged.
std::vector<uint8_t> withoutReordering(const uint8_t* data, size_t size);

// Whether an H.264 slice NAL unit (with or without its start code) belongs to a picture that can refer to later ones (B).
bool isH264BSlice(const uint8_t* data, size_t size);

//===================================================================================
//===================================================================================
// Leaves out the slices of H.265 pictures whose first slice was lost, for a link that can lose any part of the stream.
// Without that slice, the next ones look like more of the picture before. The hardware decoder of the Oculus Go
// (Snapdragon 821) stops for 100 to 200 ms at such a mixture, and also at a picture without its beginning. A picture
// that only lacks later slices is no problem.
class H265SliceFilter
{
public:
    // A NAL unit without start code. False: it does not belong to the picture that was begun.
    bool keep(const uint8_t* data, size_t size);

private:
    bool readSps(const uint8_t* data, size_t size);
    bool readPps(const uint8_t* data, size_t size);

    // Where the number of the picture is in a slice header.
    bool m_sps_known = false;
    bool m_pps_known = false;
    bool m_separate_planes = false;
    bool m_dependent_slices = false;
    bool m_output_flag = false;
    int m_extra_bits = 0;
    int m_address_bits = 0;
    int m_order_bits = 0;

    std::optional<uint32_t> m_picture;
    bool m_kept = false;
};

}
