#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>

namespace gs
{

//===================================================================================
//===================================================================================
// A hardware encoder that makes an H.264 stream of pictures, for recording. One thread uses it.
class IVideoEncoder
{
public:
    struct Format
    {
        // Even numbers.
        int width = 0;
        int height = 0;
        int fps = 0;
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

    // Starts a stream, which begins with parameter sets and a keyframe. "output" is called in encode() and finish().
    virtual bool open(const Format& format, Output output) = 0;
    // Takes an RGBA picture. Its output may come with one of the next calls. False when the encoder failed.
    virtual bool encode(const uint8_t* rgba, uint32_t time_90k) = 0;
    // Gives out what is still in the encoder and ends the stream; does nothing without one. False when something is
    // missing.
    virtual bool finish() = 0;
};

}
