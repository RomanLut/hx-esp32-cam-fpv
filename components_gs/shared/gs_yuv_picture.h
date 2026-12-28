#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "gs_nv12_picture.h"

// Pictures whose brightness (luma) and colours (chroma) are kept apart, one pair of colours for 2x2 pixels. A display
// controller and a hardware encoder take them as they are, and they have three bytes for two pixels where RGBA has eight:
// on the Raspberry Pi 4 most of the time that a picture takes goes into moving it.
namespace gs
{

//===================================================================================
//===================================================================================
// Such a picture in the memory of the CPU. Width and height are even.
struct YuvPicture
{
    int width = 0;
    int height = 0;
    // The pixels are 4:3 and the picture is to be shown as 16:9.
    bool squeezed = false;
    const uint8_t* luma = nullptr;
    size_t luma_stride = 0;
    // Pairs of U and V, and no "chroma_v" (NV12), or a plane for each of them (I420).
    const uint8_t* chroma = nullptr;
    const uint8_t* chroma_v = nullptr;
    size_t chroma_stride = 0;
    YuvMatrix matrix = YuvMatrix::Bt601;
    bool full_range = false;
    // Keeps the pixels.
    std::shared_ptr<const void> owner;
};

// The pictures that the ground station draws itself: BT.601 with the full range, pairs of colours, no gaps.
size_t planesSize(int width, int height);
YuvPicture planesPicture(std::shared_ptr<const std::vector<uint8_t>> planes, int width, int height);

//===================================================================================
//===================================================================================
// What is done to the values of a picture while it is copied. The default changes nothing. The multiples are below 4.
struct YuvChange
{
    float luma = 1.0f;
    // Added to the luma, in its own steps.
    float luma_rest = 0.0f;
    float chroma = 1.0f;

    bool changesNothing() const { return luma == 1.0f && luma_rest == 0.0f && chroma == 1.0f; }
    // From the full range to the limited one of most video streams.
    static YuvChange toLimitedRange() { return {219.0f / 255.0f, 16.0f, 224.0f / 255.0f}; }
};

// Copies the rows "from" to before "to" to NV12 with "stride" bytes from a row to the next one in both planes. Both are
// even, or the end of the picture. The output is written from the start of a row to its end and never read: it may be
// memory of the display or of an encoder.
void copyYuvRows(const YuvPicture& picture, int from, int to, const YuvChange& change, uint8_t* luma, uint8_t* chroma, size_t stride);

// Converts rows to RGB888 or RGBA without gaps, for everything that cannot take the planes. "output" is where row "from"
// goes.
void convertYuvRows(const YuvPicture& picture, int from, int to, const YuvChange& change, bool alpha, uint8_t* output);

}
