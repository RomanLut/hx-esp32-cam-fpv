#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "android_bitmap_jpeg_decoder.h"
#include "gs_playback_manager.h"

//===================================================================================
//===================================================================================
// Playback state an MP4 backend reads and reports while it plays a file.
struct Mp4PlaybackControl
{
    const std::atomic<bool>* stop = nullptr;
    // Current speed multiplier: >0 forward, 0 paused; MP4 has no reverse playback.
    std::function<int()> speed;
    // Takes pending single-step requests (paused playback): returns how many frames.
    std::function<int()> take_steps;
    // Progress after each shown frame; speed is the multiplier actually applied.
    std::function<void(uint32_t current_ms, uint32_t total_ms, uint32_t frame, int speed)> progress;
};

//===================================================================================
//===================================================================================
// Plays H.264/H.265 MP4 recordings (OpenIPC) into the renderer's external video surface.
// Implemented by the optional OpenIPC module.
class IMp4PlaybackBackend
{
public:
    virtual ~IMp4PlaybackBackend() = default;
    // Runs on the playback thread until the file ended, failed or *control.stop is set.
    // Returns an error message, empty on success.
    virtual std::string playMp4(const std::string& path, const Mp4PlaybackControl& control) = 0;
};

//===================================================================================
//===================================================================================
// Plays Android GS recordings: AVI (esp32 MJPEG) through the Android JPEG decoder, MP4
// (OpenIPC H.264/H.265) through the MP4 backend when one is installed.
class AndroidPlaybackManager final : public PlaybackManager
{
public:
    explicit AndroidPlaybackManager(AndroidBitmapJpegDecoder& jpeg_decoder);
    ~AndroidPlaybackManager() override;

    bool startPlayback(const RecordingEntry& entry) override;
    void stopPlayback() override;
    void setMp4Backend(IMp4PlaybackBackend* backend);

private:
    void submitPlaybackFrame(const std::vector<uint8_t>& jpeg_frame, uint32_t current_frame) override;
    void logPlaybackFailure(const std::string& message) override;
    void runMp4File(const std::string& path);
    // MP4 pictures depend on earlier ones: no reverse speeds while one plays.
    int minSpeedIndex() const override;
    // The MP4 worker returns at the end of the file: no forward speeds after that.
    int maxSpeedIndex() const override;

    AndroidBitmapJpegDecoder& m_jpeg_decoder;
    std::atomic<bool> m_mp4_playing = {false};
    std::atomic<bool> m_mp4_ended = {false};
    IMp4PlaybackBackend* m_mp4_backend = nullptr;
    std::thread m_thread;
};
