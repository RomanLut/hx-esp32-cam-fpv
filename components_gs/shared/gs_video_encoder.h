#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include "gs_frame_rate.h"

namespace gs
{

//===================================================================================
//===================================================================================
// Hardware encoder for H.264 or H.265 recordings. One thread owns the stream.
class IVideoEncoder
{
public:
    struct Format
    {
        // Even numbers.
        int width = 0;
        int height = 0;
        FrameRate fps;
        // A picture of 4:3 pixels that is to be shown as 16:9. The encoder does not care, but it is another stream.
        bool squeezed = false;

        bool operator==(const Format& other) const
        {
            return width == other.width && height == other.height && fps == other.fps && squeezed == other.squeezed;
        }
    };
    // NAL units with start codes: a picture, parameter sets, or both. time_90k is that of the picture.
    using Output = std::function<void(const uint8_t* data, size_t size, uint32_t time_90k)>;

    virtual ~IVideoEncoder() = default;
    virtual bool isH265() const { return false; }

    // Starts a stream, which begins with parameter sets and a keyframe. "output" is called in encode() and finish().
    virtual bool open(const Format& format, Output output) = 0;
    // Takes an RGBA picture, or one in planes as planesPicture() in gs_yuv_picture.h describes them; both may take turns in
    // a stream. Its output may come with one of the next calls. False when the encoder failed.
    virtual bool encode(const std::shared_ptr<std::vector<uint8_t>>& pixels, bool planes, uint32_t time_90k) = 0;
    // Gives out what is still in the encoder and ends the stream; does nothing without one. False when something is
    // missing.
    virtual bool finish() = 0;
};

}
