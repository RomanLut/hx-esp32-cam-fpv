#pragma once

#include <memory>

#include "gs_video_encoder.h"

namespace gs
{

// The H.264 encoder of the chip through the V4L2 driver of the Linux kernel, as on the Raspberry Pi 4 (/dev/video11).
// Nullptr on devices without one.
std::unique_ptr<IVideoEncoder> createLinuxH264Encoder();

#ifdef GS_HAVE_ROCKCHIP_ENCODER
std::unique_ptr<IVideoEncoder> createRockchipH265Encoder();
#endif

}
