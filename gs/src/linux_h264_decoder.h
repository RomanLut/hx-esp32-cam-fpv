#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>

#include "gs_linux_dmabuf_frame.h"

namespace gs
{

//===================================================================================
//===================================================================================
// The H.264 decoder of the Raspberry Pi's video chip, up to 1920x1080: 160 pictures a second of 1280x720 and 80 of
// 1920x1080, where a core of the Raspberry Pi 4 at 1000 MHz makes 45 and 33. The display shows its buffers directly.
class IH264Decoder
{
public:
    // Called on a thread of the decoder, in the order of decode(). The picture has its size, buffer and layout; the
    // colours are up to the receiver. Its buffer goes back to the decoder with the last copy of the pointer.
    using Output = std::function<void(const std::shared_ptr<LinuxDmabufFrame>& picture, uint32_t id)>;

    // Waits until the last picture is done: nothing is given out after that.
    virtual ~IH264Decoder() = default;

    // Before the first picture of a stream and when its size changes. "held_back" is how many pictures the stream lets the
    // decoder keep before it has to give out the first one.
    virtual bool open(int width, int height, int held_back, Output output) = 0;
    // A whole coded picture with start codes. The first one after open() is a keyframe with its parameter sets. Waits
    // while the decoder has enough to do. False: the decoder does not work any more.
    virtual bool decode(const uint8_t* data, size_t size, bool keyframe, uint32_t id) = 0;
    // Ends the stream. Pictures in work are not given out.
    virtual void close() = 0;
};

// Null when this computer has no such decoder.
std::unique_ptr<IH264Decoder> createLinuxH264Decoder();

}
