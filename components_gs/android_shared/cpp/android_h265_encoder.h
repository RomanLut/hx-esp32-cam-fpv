#pragma once

#include <string>

#include "gs_video_encoder.h"

namespace gs
{

std::unique_ptr<IVideoEncoder> createAndroidH265Encoder(const std::string& name, bool planar);

}
