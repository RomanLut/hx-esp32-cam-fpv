#include "android_playback_manager.h"

#include <algorithm>
#include <memory>
#include <thread>

#include "Log.h"

//===================================================================================
//===================================================================================
// Stores the Android decoder reference used for playback.
AndroidPlaybackManager::AndroidPlaybackManager(AndroidBitmapJpegDecoder& jpeg_decoder)
    : m_jpeg_decoder(jpeg_decoder)
{
}

//===================================================================================
//===================================================================================
// Stops any active playback worker before the manager is destroyed.
AndroidPlaybackManager::~AndroidPlaybackManager()
{
    stopPlayback();
}

//===================================================================================
//===================================================================================
// Starts playback of the selected recording file on a background pacing thread.
bool AndroidPlaybackManager::startPlayback(const RecordingEntry& entry)
{
    LOGI("Starting playback name={} path={}", entry.name, entry.path);
    stopPlayback();

    m_speed_index.store(kPlaybackNormalSpeedIndex);
    // Steps queued for an earlier file must not advance this one.
    m_step_frames.store(0);
    // For the whole playback, including the paused last picture after the end.
    m_mp4_playing.store(entry.extension == "mp4");
    m_mp4_ended.store(false);
    m_source_path = entry.path;
    PlaybackStatus status = {};
    status.active = true;
    status.speed_multiplier = speedMultiplier();
    status.source_path = entry.path;
    setStatus(status);

    m_stop_requested.store(false);
    // Playback shares the Android decoder queue with live video. Clear pending camera
    // frames before submitting file frames.
    m_jpeg_decoder.clearPending();
    if (entry.extension == "mp4")
    {
        m_thread = std::thread([this, path = entry.path]()
        {
            runMp4File(path);
        });
        return true;
    }
    m_thread = std::thread([this, path = entry.path]()
    {
        runPlaybackFile(path);
    });
    return true;
}

//===================================================================================
//===================================================================================
// Installs the MP4 player (OpenIPC module); nullptr leaves MP4 files unplayable.
void AndroidPlaybackManager::setMp4Backend(IMp4PlaybackBackend* backend)
{
    m_mp4_backend = backend;
}

//===================================================================================
//===================================================================================
// Playback thread for an MP4 recording: the backend decodes and paces the file, this
// side maps the shared speed/step controls and publishes the progress status.
void AndroidPlaybackManager::runMp4File(const std::string& path)
{
    if (m_mp4_backend == nullptr)
    {
        m_mp4_ended.store(true);
        markBroken("mp4_not_supported");
        return;
    }
    Mp4PlaybackControl control;
    control.stop = &m_stop_requested;
    control.speed = [this]()
    {
        // minSpeedIndex() keeps the selection at 0x or above while an MP4 plays.
        return std::max(0, speedMultiplier());
    };
    control.take_steps = [this]()
    {
        // One queued step per shown picture: each press advances one frame.
        int steps = m_step_frames.load();
        while (steps > 0 && !m_step_frames.compare_exchange_weak(steps, steps - 1))
        {
        }
        return steps > 0 ? 1 : 0;
    };
    control.progress = [this](uint32_t current_ms, uint32_t total_ms, uint32_t frame, int /* speed */)
    {
        // The speed and its text are filled in under the status lock (setProgressStatus).
        PlaybackStatus status = {};
        status.active = true;
        status.current_frame = frame;
        status.current_ms = current_ms;
        status.total_ms = total_ms;
        setProgressStatus(status);
    };
    const std::string error = m_mp4_backend->playMp4(path, control);
    // Nothing plays the file any more: the speed stays at 0x (maxSpeedIndex()).
    m_mp4_ended.store(true);
    if (!error.empty())
    {
        markBroken(error);
        return;
    }
    // Like AVI playback, the last frame stays on screen paused until the user leaves.
    holdLastPicture();
    onPlaybackFinished();
}

//===================================================================================
//===================================================================================
// Slowest selectable speed: 0x for MP4 playback (no reverse decoding), including its
// paused last picture; reverse speeds for AVI.
int AndroidPlaybackManager::minSpeedIndex() const
{
    return m_mp4_playing.load() ? kPlaybackStoppedSpeedIndex : 0;
}

//===================================================================================
//===================================================================================
// Fastest selectable speed: 0x once the MP4 worker ended (paused last picture or error).
int AndroidPlaybackManager::maxSpeedIndex() const
{
    return m_mp4_ended.load() ? kPlaybackStoppedSpeedIndex : PlaybackManager::maxSpeedIndex();
}

//===================================================================================
//===================================================================================
// Requests playback stop and clears pending playback decode input.
void AndroidPlaybackManager::stopPlayback()
{
    m_stop_requested.store(true);
    if (m_thread.joinable())
    {
        m_thread.join();
    }

    PlaybackStatus status = {};
    setStatus(status);
    m_source_path.clear();
    m_mp4_playing.store(false);
    m_mp4_ended.store(false);
    m_step_frames.store(0);
    m_jpeg_decoder.clearPending();
}

//===================================================================================
//===================================================================================
// Submits one playback JPEG frame through the Android decoder queue.
void AndroidPlaybackManager::submitPlaybackFrame(const std::vector<uint8_t>& jpeg_frame, uint32_t current_frame)
{
    auto frame_buffer = std::make_shared<gs::core::VideoFrameAssembler::FrameBuffer>();
    frame_buffer->data = jpeg_frame;
    m_jpeg_decoder.submitJpeg(frame_buffer, current_frame);
}

//===================================================================================
//===================================================================================
// Reports playback failures through Android logging.
void AndroidPlaybackManager::logPlaybackFailure(const std::string& message)
{
    LOGW("Playback failed: {}", message);
}
