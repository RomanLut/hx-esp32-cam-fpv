#include "gs_linux_playback_manager.h"

#include <memory>
#include <thread>

#include "Log.h"
#include "gs_linux_transport_manager.h"
#include "gs_linux_video_decoder.h"
#include "gs_runtime_core.h"
#include "main.h"

//===================================================================================
//===================================================================================
// Constructs an idle Linux playback manager.
LinuxPlaybackManager::LinuxPlaybackManager() = default;

//===================================================================================
//===================================================================================
// Stops any active playback worker before the manager is destroyed.
LinuxPlaybackManager::~LinuxPlaybackManager()
{
    stopPlayback();
}

//===================================================================================
//===================================================================================
// Starts playback of the selected recording file on a background pacing thread.
bool LinuxPlaybackManager::startPlayback(const RecordingEntry& entry)
{
    if (status().active)
    {
        // The next file follows at once; the picture kept for the end of the playback stays kept.
        endPlayback();
    }
    else
    {
        s_decoder.keepExternalPicture();
    }

    const bool mp4 = entry.extension == "mp4";
    beginFile(mp4);
    m_speed_index.store(kPlaybackNormalSpeedIndex);
    m_source_path = entry.path;
    PlaybackStatus status = {};
    status.active = true;
    status.speed_multiplier = speedMultiplier();
    status.source_path = entry.path;
    setStatus(status);

    m_stop_requested.store(false);
    // Playback shares the live decoder, so queued camera frames must be dropped before
    // the file frames are submitted. The reception is paused, but the comms thread may still close the radios.
    // An analog picture that is still being painted would come after that and take the place of
    // the first one of the file.
    s_decoder.pauseAnalog(true);
    s_decoder.invalidate_displayed_frame();
    m_thread = std::thread([this, path = entry.path, mp4]()
    {
        if (mp4)
        {
            runMp4File(path);
            return;
        }
        runPlaybackFile(path);
    });
    return true;
}

//===================================================================================
//===================================================================================
// Stops the playback and shows what was received last, until new video comes.
void LinuxPlaybackManager::stopPlayback()
{
    const bool was_active = status().active;
    endPlayback();
    if (was_active)
    {
        showLastReceivedPicture();
    }
}

//===================================================================================
//===================================================================================
// Without a reception nothing else would take the place of the playback's last picture.
void LinuxPlaybackManager::showLastReceivedPicture()
{
    if (s_decoder.showKeptPicture() || getLinuxTransportManager().showLastAnalogPicture())
    {
        return;
    }
    uint32_t frame_id = 0;
    if (const auto jpeg = s_runtimeCore.last_picture.get(frame_id))
    {
        s_decoder.decode_data(jpeg, frame_id);
    }
}

//===================================================================================
//===================================================================================
// Requests playback stop and waits until the worker has left the decoder path.
void LinuxPlaybackManager::endPlayback()
{
    m_stop_requested.store(true);
    if (m_thread.joinable())
    {
        m_thread.join();
    }
    endFile();

    PlaybackStatus status = {};
    setStatus(status);
    m_source_path.clear();
    s_decoder.invalidate_displayed_frame();
    s_decoder.pauseAnalog(false);
}

//===================================================================================
//===================================================================================
// Submits one playback JPEG frame through the normal Linux decoder path.
void LinuxPlaybackManager::submitPlaybackFrame(const std::vector<uint8_t>& jpeg_frame, uint32_t current_frame)
{
    auto frame_buffer = std::make_shared<gs::core::VideoFrameAssembler::FrameBuffer>();
    frame_buffer->data = jpeg_frame;
    s_decoder.decode_data(frame_buffer, current_frame);
}

//===================================================================================
//===================================================================================
// Reports playback failures through the shared Linux GS logger.
void LinuxPlaybackManager::logPlaybackFailure(const std::string& message)
{
    LOGW("Playback failed: {}", message);
}

//===================================================================================
//===================================================================================
// Returns the process-wide Linux playback manager instance.
LinuxPlaybackManager& getLinuxPlaybackManager()
{
    static LinuxPlaybackManager manager;
    return manager;
}
