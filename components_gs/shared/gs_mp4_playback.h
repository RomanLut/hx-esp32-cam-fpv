#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>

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
    // Only installed for backends that can jump to a keyframe and decode forward.
    std::atomic<int>* seek_ms = nullptr;
    std::function<void(bool)> at_end;
    // Progress after each shown frame; speed is the multiplier actually applied.
    std::function<void(uint32_t current_ms, uint32_t total_ms, uint32_t frame, int speed)> progress;
};

//===================================================================================
//===================================================================================
// Plays H.264/H.265 MP4 recordings (OpenIPC). Implemented by the optional OpenIPC module.
class IMp4PlaybackBackend
{
public:
    virtual ~IMp4PlaybackBackend() = default;
    virtual bool canSeek() const { return false; }
    // Runs on the playback thread until the file ended, failed or *control.stop is set.
    // Returns an error message, empty on success.
    virtual std::string playMp4(const std::string& path, const Mp4PlaybackControl& control) = 0;
};

//===================================================================================
//===================================================================================
// Playback manager that also plays MP4 files, when a backend for them is installed: connects the keys (speed, pause,
// single steps and relative seeks) and the progress bar with it.
class Mp4PlaybackManager : public PlaybackManager
{
public:
    // nullptr leaves MP4 files unplayable.
    void setMp4Backend(IMp4PlaybackBackend* backend);
    bool seekRelative(int milliseconds) override;

protected:
    // Before the playback thread starts, with whether the file is an MP4.
    void beginFile(bool mp4);
    // After it has ended.
    void endFile();
    // The playback thread of an MP4 file.
    void runMp4File(const std::string& path);

private:
    // MP4 pictures depend on earlier ones: no reverse speeds while one plays.
    int minSpeedIndex() const override;
    // The last picture stays paused until the user seeks back or exits.
    int maxSpeedIndex() const override;

    // For the whole playback, including the paused last picture after the end.
    std::atomic<bool> m_mp4_playing = {false};
    std::atomic<bool> m_mp4_ended = {false};
    IMp4PlaybackBackend* m_mp4_backend = nullptr;
};
