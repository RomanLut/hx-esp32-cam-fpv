#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "android_bitmap_jpeg_decoder.h"
#include "gs_mp4_playback.h"

//===================================================================================
//===================================================================================
// Plays Android GS recordings: AVI (esp32 MJPEG) through the Android JPEG decoder, MP4
// (OpenIPC H.264/H.265) through the MP4 backend when one is installed.
class AndroidPlaybackManager final : public Mp4PlaybackManager
{
public:
    explicit AndroidPlaybackManager(AndroidBitmapJpegDecoder& jpeg_decoder);
    ~AndroidPlaybackManager() override;

    bool startPlayback(const RecordingEntry& entry) override;
    void stopPlayback() override;

private:
    void submitPlaybackFrame(const std::vector<uint8_t>& jpeg_frame, uint32_t current_frame) override;
    void logPlaybackFailure(const std::string& message) override;

    AndroidBitmapJpegDecoder& m_jpeg_decoder;
    std::thread m_thread;
};
