#pragma once

#include <cstddef>
#include <cstdint>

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

}
