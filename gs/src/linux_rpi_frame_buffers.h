#pragma once

#include <memory>

#include "gs_linux_dmabuf_frame.h"

struct AVCodecContext;
struct AVFrame;

// The H.265 decoder of the Raspberry Pi 4, through the FFmpeg of Raspberry Pi OS (Buster and Bullseye with a 32-bit
// system and the device /dev/rpivid-hevcmem). It decodes 1280x720 in 5 ms and 1920x1080 in 7.5 ms, where a core at
// 1000 MHz needs 65 ms.
namespace gs::rpi
{

// Before avcodec_open2() of an H.265 decoder: lets it use the hardware and gives it buffers that can be shown without a
// copy. False when this board or this build has no such decoder; then nothing is changed.
bool useHardwareDecoder(AVCodecContext* codec);

// Before avcodec_free_context() of every decoder: closes one that useHardwareDecoder() has set up and frees its buffers,
// except those of pictures still in use. Does nothing to other decoders.
void closeHardwareDecoder(AVCodecContext* codec);

// Whether the picture was made by the hardware, so that wrapFrame() can be used.
bool isHardwareFrame(const AVFrame* frame);

// Moves a picture out of the frame. Its buffer goes back to the decoder with the last copy of the pointer.
std::shared_ptr<LinuxDmabufFrame> wrapFrame(AVFrame* frame);

}
