#include "gs_mp4_playback.h"

#include <algorithm>

//===================================================================================
//===================================================================================
// Installs the MP4 player (OpenIPC module).
void Mp4PlaybackManager::setMp4Backend(IMp4PlaybackBackend* backend)
{
    m_mp4_backend = backend;
}

//===================================================================================
//===================================================================================
// Queue a jump on the playback thread, including while paused on the last frame.
bool Mp4PlaybackManager::seekRelative(int milliseconds)
{
    if (m_mp4_playing.load() && (!m_mp4_backend || !m_mp4_backend->canSeek()))
    {
        return false;
    }
    return PlaybackManager::seekRelative(milliseconds);
}

//===================================================================================
//===================================================================================
// Sets the speed limits for the next file.
void Mp4PlaybackManager::beginFile(bool mp4)
{
    // Steps queued for an earlier file must not advance this one.
    m_step_frames.store(0);
    m_seek_ms.store(0);
    m_mp4_playing.store(mp4);
    m_mp4_ended.store(false);
}

//===================================================================================
//===================================================================================
// Nothing is played any more.
void Mp4PlaybackManager::endFile()
{
    m_mp4_playing.store(false);
    m_mp4_ended.store(false);
    m_step_frames.store(0);
}

//===================================================================================
//===================================================================================
// Playback thread for an MP4 recording: the backend decodes and paces the file, this
// side maps the shared speed/step controls and publishes the progress status.
void Mp4PlaybackManager::runMp4File(const std::string& path)
{
    if (m_mp4_backend == nullptr)
    {
        m_mp4_ended.store(true);
        markBroken("mp4_not_supported");
        return;
    }
    Mp4PlaybackControl control;
    control.stop = &m_stop_requested;
    if (m_mp4_backend->canSeek())
    {
        control.seek_ms = &m_seek_ms;
        control.at_end = [this](bool ended)
        {
            m_mp4_ended.store(ended);
            if (ended)
            {
                holdLastPicture();
            }
        };
    }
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
int Mp4PlaybackManager::minSpeedIndex() const
{
    return m_mp4_playing.load() ? kPlaybackStoppedSpeedIndex : 0;
}

//===================================================================================
//===================================================================================
// Fastest selectable speed: 0x once the MP4 worker ended (paused last picture or error).
int Mp4PlaybackManager::maxSpeedIndex() const
{
    return m_mp4_ended.load() ? kPlaybackStoppedSpeedIndex : PlaybackManager::maxSpeedIndex();
}
