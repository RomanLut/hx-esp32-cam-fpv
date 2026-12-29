#pragma once

#include <atomic>
#include <array>
#include <cstdio>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "gs_recordings_storage.h"

//===================================================================================
//===================================================================================
// Captures the current ground recording playback state for menu and overlay rendering.
struct PlaybackStatus
{
    bool active = false;
    bool broken = false;
    bool at_end = false;
    uint32_t current_frame = 0;
    uint32_t total_frames = 0;
    uint32_t current_ms = 0;
    uint32_t total_ms = 0;
    int speed_multiplier = 1;
    std::string message;
    std::string source_path;

    float progress() const;
};

//===================================================================================
//===================================================================================
// Provides shared playback state handling for files selected from the Playback menu.
class PlaybackManager
{
public:
    virtual ~PlaybackManager() = default;

    // Starts the playback for the user. A running ground recording ends first, in every mode: the GS does not have to
    // receive, record and play at the same time. None starts later, as the record key does nothing during a playback.
    // The reception is already paused then, see setReceptionPaused().
    bool play(const RecordingEntry& entry)
    {
        if (s_recordingsStorage != nullptr)
        {
            s_recordingsStorage->stopRecording("playback starts");
        }
        return startPlayback(entry);
    }
    virtual bool startPlayback(const RecordingEntry& entry) = 0;
    virtual void stopPlayback() = 0;
    virtual void decreaseSpeed();
    virtual void increaseSpeed();
    virtual void togglePaused();
    virtual void stepForward();
    // Queue a jump relative to the displayed picture, including while paused.
    virtual bool seekRelative(int milliseconds);
    virtual PlaybackStatus status() const;
    static std::string formatPlaybackTime(uint32_t milliseconds);

protected:
    static constexpr uint32_t kDefaultPlaybackFps = 30;
    static constexpr uint32_t kMinPlaybackFps = 1;
    static constexpr uint32_t kMaxPlaybackFps = 120;
    static constexpr int kPlaybackStoppedSpeedIndex = 4;
    static constexpr int kPlaybackNormalSpeedIndex = 5;
    static constexpr std::array<int, 9> kPlaybackSpeeds = {-8, -4, -2, -1, 0, 1, 2, 4, 8};

    //===================================================================================
    //===================================================================================
    // Closes a C FILE handle owned by a unique_ptr.
    struct FileCloser
    {
        void operator()(FILE* file) const;
    };

    //===================================================================================
    //===================================================================================
    // Stores the byte position and padded chunk size for one AVI MJPEG frame.
    struct AviFrameIndex
    {
        long chunk_offset = 0;
        uint32_t chunk_size = 0;
    };

    bool readAviHeader(FILE* file, gs::FrameRate& fps);
    bool buildAviFrameIndex(FILE* file, std::vector<AviFrameIndex>& frame_index);
    bool readAviFrameAt(FILE* file, const AviFrameIndex& frame_index, std::vector<uint8_t>& jpeg_frame);
    void runPlaybackFile(std::string path);
    int speedMultiplier() const;
    // Slowest selectable speed: 0 (reverse speeds allowed) unless the playing format
    // cannot play backwards.
    virtual int minSpeedIndex() const
    {
        return 0;
    }
    // Fastest selectable speed: the fastest forward speed unless playback cannot move
    // forward any more (its worker ended at the last picture).
    virtual int maxSpeedIndex() const
    {
        return static_cast<int>(kPlaybackSpeeds.size()) - 1;
    }
    void setStatus(const PlaybackStatus& status);
    void markBroken(const std::string& message);
    void holdLastPicture();
    void setProgressStatus(const PlaybackStatus& status);

    mutable std::mutex m_mutex;
    PlaybackStatus m_status = {};
    std::atomic<bool> m_stop_requested = false;
    std::atomic<int> m_speed_index = kPlaybackNormalSpeedIndex;
    std::atomic<int> m_step_frames = 0;
    std::atomic<int> m_seek_ms = 0;
    std::string m_source_path;

    virtual void onPlaybackFinished();

private:
    void adjustSpeed(int delta);
    void updateSpeedStatusLocked();
    virtual void submitPlaybackFrame(const std::vector<uint8_t>& jpeg_frame, uint32_t current_frame) = 0;
    virtual void onPlaybackStateChanged();
    virtual void logPlaybackFailure(const std::string& message);
};

extern PlaybackManager* s_playbackManager;
