#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

namespace gs::openipc
{

//===================================================================================
//===================================================================================
// Picture size that a sequence parameter set describes, after cropping.
struct SpsPictureSize
{
    int width = 0;
    int height = 0;
};

// Reads the picture size from an H.264 or H.265 SPS NAL unit (with or without its start
// code). Returns false when the SPS is damaged or uses a layout this reader does not know.
bool readSpsPictureSize(const uint8_t* data, size_t size, bool h265, SpsPictureSize& out);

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
