#include "gs_playback_manager.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <memory>
#include <thread>

#include "avi.h"

namespace
{

// dwScale and dwRate of the stream header: the frames per second are rate / scale.
constexpr size_t kAviHeaderScaleOffset = 0x80;
constexpr size_t kAviHeaderRateOffset = 0x84;

}

PlaybackManager* s_playbackManager = nullptr;

//===================================================================================
//===================================================================================
// Closes a C FILE handle owned by a unique_ptr.
void PlaybackManager::FileCloser::operator()(FILE* file) const
{
    if (file != nullptr)
    {
        std::fclose(file);
    }
}

//===================================================================================
//===================================================================================
// AVI indexes pictures. MP4 reports presentation timestamps and duration, without a frame count.
float PlaybackStatus::progress() const
{
    if (at_end)
    {
        return 1.0f;
    }
    const uint32_t position = total_frames ? current_frame : current_ms;
    const uint32_t total = total_frames ? total_frames : total_ms;
    return total ? static_cast<float>(std::min(position, total)) / static_cast<float>(total) : 0.0f;
}

//===================================================================================
//===================================================================================
// Moves playback speed one step toward slower/reverse playback.
void PlaybackManager::decreaseSpeed()
{
    adjustSpeed(-1);
}

//===================================================================================
//===================================================================================
// Moves playback speed one step toward faster/forward playback.
void PlaybackManager::increaseSpeed()
{
    adjustSpeed(1);
}

//===================================================================================
//===================================================================================
// Toggles between paused 0x playback and forward 1x playback (stays at 0x when playback
// cannot move forward).
void PlaybackManager::togglePaused()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const int current_speed = speedMultiplier();
        m_speed_index.store(current_speed == 0 ? std::min(kPlaybackNormalSpeedIndex, maxSpeedIndex()) : kPlaybackStoppedSpeedIndex);
        updateSpeedStatusLocked();
    }
    onPlaybackStateChanged();
}

//===================================================================================
//===================================================================================
// Queues a single-frame advance when playback is paused.
void PlaybackManager::stepForward()
{
    m_step_frames.fetch_add(1);
}

//===================================================================================
//===================================================================================
// Coalesce repeated seek keys before the playback thread takes the request.
bool PlaybackManager::seekRelative(int milliseconds)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_status.active || m_status.broken)
    {
        return false;
    }
    m_step_frames.store(0);
    m_seek_ms.fetch_add(milliseconds);
    return true;
}

//===================================================================================
//===================================================================================
// Returns a snapshot of the current playback progress.
PlaybackStatus PlaybackManager::status() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_status;
}

//===================================================================================
//===================================================================================
// Parses the fixed GS AVI header and positions the file at the first MJPEG chunk.
bool PlaybackManager::readAviHeader(FILE* file, gs::FrameRate& fps)
{
    std::array<uint8_t, AVI_HEADER_LEN> header = {};
    if (std::fread(header.data(), 1, header.size(), file) != header.size())
    {
        return false;
    }

    if (std::memcmp(header.data(), "RIFF", 4) != 0 ||
        std::memcmp(header.data() + 8, "AVI ", 4) != 0 ||
        std::memcmp(header.data() + AVI_HEADER_LEN - 4, "movi", 4) != 0)
    {
        return false;
    }

    fps = {readAviLe32(header.data() + kAviHeaderRateOffset), readAviLe32(header.data() + kAviHeaderScaleOffset)};
    if (!fps.known())
    {
        fps = kDefaultPlaybackFps;
    }
    else if (fps.rate < uint64_t{kMinPlaybackFps} * fps.scale)
    {
        fps = kMinPlaybackFps;
    }
    else if (fps.rate > uint64_t{kMaxPlaybackFps} * fps.scale)
    {
        fps = kMaxPlaybackFps;
    }
    return true;
}

//===================================================================================
//===================================================================================
// Builds a random-access frame index for speed changes and reverse playback: every whole
// frame up to the AVI index or the end of the file. The header's frame count is not used,
// it is written when the recording ends: a file cut off by a crash has none (or, from
// older versions, that of another recording).
bool PlaybackManager::buildAviFrameIndex(FILE* file, std::vector<AviFrameIndex>& frame_index)
{
    frame_index.clear();
    long chunk_offset = std::ftell(file);
    if (chunk_offset < 0 || std::fseek(file, 0, SEEK_END) != 0)
    {
        return false;
    }
    const long file_size = std::ftell(file);
    if (file_size < 0)
    {
        return false;
    }

    while (std::fseek(file, chunk_offset, SEEK_SET) == 0)
    {
        std::array<uint8_t, CHUNK_HDR> chunk_header = {};
        if (std::fread(chunk_header.data(), 1, chunk_header.size(), file) != chunk_header.size() ||
            std::memcmp(chunk_header.data(), dcBuf, 4) != 0)
        {
            break;
        }

        const uint32_t chunk_size = readAviLe32(chunk_header.data() + 4);
        // The size is checked before it is added: a damaged one overflows a 32-bit long.
        if (chunk_size == 0 || chunk_size > 1024U * 1024U ||
            static_cast<long>(chunk_size) > file_size - chunk_offset - CHUNK_HDR)
        {
            break;
        }

        frame_index.push_back({chunk_offset, chunk_size});
        chunk_offset += CHUNK_HDR + static_cast<long>(chunk_size);
    }

    return !frame_index.empty();
}

//===================================================================================
//===================================================================================
// Reads one padded 00dc MJPEG chunk from an indexed AVI frame position.
bool PlaybackManager::readAviFrameAt(FILE* file, const AviFrameIndex& frame_index, std::vector<uint8_t>& jpeg_frame)
{
    if (std::fseek(file, frame_index.chunk_offset, SEEK_SET) != 0)
    {
        return false;
    }

    std::array<uint8_t, CHUNK_HDR> chunk_header = {};
    if (std::fread(chunk_header.data(), 1, chunk_header.size(), file) != chunk_header.size())
    {
        return false;
    }

    if (std::memcmp(chunk_header.data(), dcBuf, 4) != 0)
    {
        return false;
    }

    uint32_t chunk_size = 0;
    std::memcpy(&chunk_size, chunk_header.data() + 4, sizeof(chunk_size));
    if (chunk_size == 0 || chunk_size != frame_index.chunk_size || chunk_size > 1024U * 1024U)
    {
        return false;
    }

    jpeg_frame.resize(chunk_size);
    if (std::fread(jpeg_frame.data(), 1, jpeg_frame.size(), file) != jpeg_frame.size())
    {
        return false;
    }

    while (!jpeg_frame.empty() && jpeg_frame.back() == 0)
    {
        jpeg_frame.pop_back();
    }
    return jpeg_frame.size() >= 4 &&
           jpeg_frame[0] == 0xFF &&
           jpeg_frame[1] == 0xD8;
}

//===================================================================================
//===================================================================================
// Play and seek indexed MJPEG frames. Compute time from frame counts to avoid drift at 60 fps.
void PlaybackManager::runPlaybackFile(std::string path)
{
    std::unique_ptr<FILE, FileCloser> file(std::fopen(path.c_str(), "rb"));
    if (!file)
    {
        markBroken("open_failed");
        return;
    }

    gs::FrameRate fps;
    if (!readAviHeader(file.get(), fps))
    {
        markBroken("bad_header");
        return;
    }

    const auto frameTime = [fps](uint32_t frames)
    {
        return static_cast<uint32_t>(uint64_t{frames} * 1000 * fps.scale / fps.rate);
    };
    const auto frame_interval = std::chrono::nanoseconds(uint64_t{1000000000} * fps.scale / fps.rate);
    std::vector<AviFrameIndex> frame_index;
    if (!buildAviFrameIndex(file.get(), frame_index))
    {
        markBroken("bad_index");
        return;
    }
    const uint32_t total_frames = static_cast<uint32_t>(frame_index.size());
    const uint32_t total_ms = frameTime(total_frames);
    auto next_frame_tp = std::chrono::steady_clock::now();

    std::vector<uint8_t> jpeg_frame;
    int64_t frame_position = 0;
    int64_t shown = 0;
    while (!m_stop_requested.load() && frame_position >= 0 && frame_position < static_cast<int64_t>(frame_index.size()))
    {
        const int delta_ms = m_seek_ms.exchange(0);
        if (delta_ms != 0)
        {
            frame_position = std::clamp<int64_t>(shown + int64_t{delta_ms} * fps.rate / (int64_t{1000} * fps.scale), 0, total_frames - 1);
            next_frame_tp = std::chrono::steady_clock::now();
        }
        const int speed = speedMultiplier();
        const uint32_t current_frame = static_cast<uint32_t>(frame_position);
        if (!readAviFrameAt(file.get(), frame_index[current_frame], jpeg_frame))
        {
            markBroken("bad_frame");
            return;
        }

        submitPlaybackFrame(jpeg_frame, current_frame);
        shown = current_frame;

        PlaybackStatus status = {};
        status.active = true;
        status.current_frame = current_frame + 1U;
        status.total_frames = total_frames;
        status.current_ms = frameTime(current_frame + 1U);
        status.total_ms = total_ms;
        status.speed_multiplier = speed;
        int64_t next_frame_position = frame_position + speed;
        int visible_speed = speed;
        if (speed == 0)
        {
            const int steps = m_step_frames.exchange(0);
            next_frame_position = std::clamp(
                frame_position + steps,
                static_cast<int64_t>(0),
                static_cast<int64_t>(frame_index.size()) - 1);
        }
        else if (speed < 0 && next_frame_position < 0)
        {
            next_frame_position = 0;
            visible_speed = 0;
            m_speed_index.store(kPlaybackStoppedSpeedIndex);
        }
        else if (speed > 0 && next_frame_position >= static_cast<int64_t>(frame_index.size()))
        {
            next_frame_position = static_cast<int64_t>(frame_index.size()) - 1;
            visible_speed = 0;
            m_speed_index.store(kPlaybackStoppedSpeedIndex);
        }

        status.speed_multiplier = visible_speed;
        status.at_end = visible_speed == 0 && status.current_frame == total_frames;
        status.message = std::to_string(visible_speed) + "x " +
                         formatPlaybackTime(status.current_ms) + " / " + formatPlaybackTime(status.total_ms);
        setStatus(status);

        frame_position = next_frame_position;
        next_frame_tp += frame_interval;
        std::this_thread::sleep_until(next_frame_tp);
    }

    onPlaybackFinished();
}

//===================================================================================
//===================================================================================
// Returns the currently selected playback speed multiplier.
int PlaybackManager::speedMultiplier() const
{
    const int index = std::clamp(m_speed_index.load(), 0, static_cast<int>(kPlaybackSpeeds.size()) - 1);
    return kPlaybackSpeeds[index];
}

//===================================================================================
//===================================================================================
// Stores a playback status snapshot under lock.
void PlaybackManager::setStatus(const PlaybackStatus& status)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_status = status;
    if (m_status.active && m_status.source_path.empty())
    {
        m_status.source_path = m_source_path;
    }
}

//===================================================================================
//===================================================================================
// Marks the current playback as active but broken so the overlay shows the error text.
// Nothing plays any more, so the speed is 0x.
void PlaybackManager::markBroken(const std::string& message)
{
    PlaybackStatus status = {};
    status.active = true;
    status.broken = true;
    status.speed_multiplier = 0;
    status.message = message;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_speed_index.store(kPlaybackStoppedSpeedIndex);
        m_status = status;
        m_status.source_path = m_source_path;
    }
    onPlaybackStateChanged();
    logPlaybackFailure(message);
}

//===================================================================================
//===================================================================================
// Pause at the last picture. Its timestamp marks the beginning of that picture, so
// the progress bar needs the end signal to reach 100%. A seek publishes a fresh status.
void PlaybackManager::holdLastPicture()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_status.at_end = true;
        m_speed_index.store(kPlaybackStoppedSpeedIndex);
        updateSpeedStatusLocked();
    }
    onPlaybackStateChanged();
}

//===================================================================================
//===================================================================================
// Publishes the worker's position with the speed selected now (under m_mutex), not the
// one the worker read before: a key pressed in between is not overwritten.
void PlaybackManager::setProgressStatus(const PlaybackStatus& status)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_status = status;
    if (m_status.active && m_status.source_path.empty())
    {
        m_status.source_path = m_source_path;
    }
    updateSpeedStatusLocked();
}

//===================================================================================
//===================================================================================
// Copies the selected speed into the status (and its text unless broken); m_mutex held.
void PlaybackManager::updateSpeedStatusLocked()
{
    m_status.speed_multiplier = speedMultiplier();
    if (m_status.active && !m_status.broken)
    {
        m_status.message = std::to_string(m_status.speed_multiplier) + "x " +
                           formatPlaybackTime(m_status.current_ms) + " / " + formatPlaybackTime(m_status.total_ms);
    }
}

//===================================================================================
//===================================================================================
// Formats milliseconds as HH:MM:SS for the playback progress label.
std::string PlaybackManager::formatPlaybackTime(uint32_t milliseconds)
{
    const uint32_t total_seconds = milliseconds / 1000U;
    const uint32_t hours = total_seconds / 3600U;
    const uint32_t minutes = (total_seconds / 60U) % 60U;
    const uint32_t seconds = total_seconds % 60U;

    char buffer[16];
    std::snprintf(buffer, sizeof(buffer), "%02u:%02u:%02u", hours, minutes, seconds);
    return buffer;
}

//===================================================================================
//===================================================================================
// Adjusts playback speed within the selectable range. The index and the status change
// under m_mutex, like the worker's end and error transitions, so neither overwrites the
// other with a stale speed.
void PlaybackManager::adjustSpeed(int delta)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const int next = std::clamp(m_speed_index.load() + delta, minSpeedIndex(), maxSpeedIndex());
        m_speed_index.store(next);
        updateSpeedStatusLocked();
    }
    onPlaybackStateChanged();
}

//===================================================================================
//===================================================================================
// Lets platform managers react after the playback worker exits normally or by stop.
void PlaybackManager::onPlaybackFinished()
{
}

//===================================================================================
//===================================================================================
// Lets platform managers react after user-visible playback state changes.
void PlaybackManager::onPlaybackStateChanged()
{
}

//===================================================================================
//===================================================================================
// Lets platform managers report playback failures with platform-specific logging.
void PlaybackManager::logPlaybackFailure(const std::string& message)
{
    (void)message;
}
