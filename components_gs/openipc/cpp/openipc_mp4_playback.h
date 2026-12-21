#pragma once

#include <cstdint>
#include <string>

#include "android_playback_manager.h"

namespace gs::openipc
{

//===================================================================================
//===================================================================================
// MP4 player for OpenIPC recordings: FragmentedMp4Reader reads the video track of
// fragmented files (the recorder's format), AMediaExtractor any other MP4; an
// OpenIpcVideoDecoder renders it into the renderer's external video surface (so GS
// postprocessing and lens correction apply as for live video), and a render gate on the
// decoder output paces pictures by their timestamps at the selected speed
// (playbackPacingDelayUs).
class OpenIpcMp4Playback final : public IMp4PlaybackBackend
{
public:
    std::string playMp4(const std::string& path, const Mp4PlaybackControl& control) override;
};

}
