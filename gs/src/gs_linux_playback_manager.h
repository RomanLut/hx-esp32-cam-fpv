#pragma once

#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include "gs_mp4_playback.h"

//===================================================================================
//===================================================================================
// Plays the recordings of the Linux GS: AVI through the normal JPEG decoder path, MP4 (OpenIPC) through the MP4
// backend.
class LinuxPlaybackManager final : public Mp4PlaybackManager
{
public:
    LinuxPlaybackManager();
    ~LinuxPlaybackManager() override;

    bool startPlayback(const RecordingEntry& entry) override;
    void stopPlayback() override;

private:
    void submitPlaybackFrame(const std::vector<uint8_t>& jpeg_frame, uint32_t current_frame) override;
    void logPlaybackFailure(const std::string& message) override;
    void endPlayback();
    void showLastReceivedPicture();

    std::thread m_thread;
};

LinuxPlaybackManager& getLinuxPlaybackManager();
