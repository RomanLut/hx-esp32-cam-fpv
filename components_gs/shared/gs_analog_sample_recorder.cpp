#include "gs_analog_sample_recorder.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <ctime>

#include <fcntl.h>
#include <sys/resource.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include "Log.h"
#include "gs_recordings_storage.h"

namespace gs::analog
{
namespace
{

using Clock = std::chrono::steady_clock;

// 2 seconds of samples in 59 MB, for a storage that pauses.
constexpr uint64_t kSlots = 1200;
// Blocks that are written at once.
constexpr uint64_t kBlocksAtOnce = 16;
// 3.6 GB. The files also stay below 4 GB, which some file systems and tools do not go beyond.
constexpr auto kLongest = std::chrono::seconds(120);
// The video and the system need some room too.
constexpr uint64_t kLeaveFree = 500ULL * 1024 * 1024;
// The data goes to the storage in portions of this size. Left to the kernel, more than 100 MB gather, and the
// video file, which is flushed every half second on the same file system, has to wait for all of them.
constexpr uint64_t kFlushBytes = 16ULL * 1024 * 1024;
constexpr auto kAlertTime = std::chrono::seconds(15);

//===================================================================================
//===================================================================================
// Free space where a file is, none if it cannot be told.
uint64_t freeSpace(int file)
{
    struct statvfs status = {};
    return fstatvfs(file, &status) == 0 ? static_cast<uint64_t>(status.f_bavail) * static_cast<uint64_t>(status.f_frsize) : 0;
}

//===================================================================================
//===================================================================================
// Writes all of it, or returns false with errno set.
bool writeAll(int file, const void* data, size_t size)
{
    const uint8_t* from = static_cast<const uint8_t*>(data);
    while (size > 0)
    {
        const ssize_t written = ::write(file, from, size);
        if (written < 0 && errno == EINTR)
        {
            continue;
        }
        if (written <= 0)
        {
            return false;
        }
        from += written;
        size -= static_cast<size_t>(written);
    }
    return true;
}

} // namespace

//===================================================================================
//===================================================================================
// The one recorder of the app.
SampleRecorder& sampleRecorder()
{
    static SampleRecorder s_recorder;
    return s_recorder;
}

//===================================================================================
//===================================================================================
// Ends a recording and its thread.
SampleRecorder::~SampleRecorder()
{
    leaveMode();
}

//===================================================================================
//===================================================================================
// Called by the thread that draws, so the file is opened and closed by the other one.
void SampleRecorder::toggle()
{
    const std::lock_guard<std::mutex> lock(m_control_mutex);
    if (m_state != State::Idle)
    {
        State recording = State::Recording;
        m_state.compare_exchange_strong(recording, State::Ending);
        m_more.notify_one();
        return;
    }
    if (!m_in_mode || s_recordingsStorage == nullptr || s_recordingsStorage->sampleRecordingDirectory().empty())
    {
        return;
    }
    if (m_thread.joinable())
    {
        // It has ended by itself.
        m_thread.join();
    }
    m_state = State::Recording;
    m_thread = std::thread(&SampleRecorder::run, this);
}

//===================================================================================
//===================================================================================
// From now on a recording can be started.
void SampleRecorder::enterMode()
{
    const std::lock_guard<std::mutex> lock(m_control_mutex);
    m_in_mode = true;
}

//===================================================================================
//===================================================================================
// Waits until the file is complete.
void SampleRecorder::leaveMode()
{
    const std::lock_guard<std::mutex> lock(m_control_mutex);
    m_in_mode = false;
    if (m_thread.joinable())
    {
        State recording = State::Recording;
        m_state.compare_exchange_strong(recording, State::Ending);
        m_more.notify_one();
        m_thread.join();
    }
}

//===================================================================================
//===================================================================================
// Copies a block for the writing thread, or leaves it out when there is no room.
void SampleRecorder::add(const Block& block)
{
    if (m_state != State::Recording)
    {
        return;
    }
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        if (m_ring.empty() || block.arrival < m_start)
        {
            return;
        }
        if (m_samples_per_second == 0)
        {
            m_samples_per_second = block.samples_per_second;
        }
        else if (m_samples_per_second != block.samples_per_second)
        {
            State recording = State::Recording;
            m_state.compare_exchange_strong(recording, State::Ending);
            return;
        }
        if (m_added - m_written >= kSlots)
        {
            m_dropped++;
            return;
        }
        samplefile::BlockHeader header = {};
        header.time_us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(block.arrival - m_start).count());
        header.run = block.run;
        header.sequence = block.sequence;
        header.channel_mhz = static_cast<uint16_t>(block.channel_mhz);
        header.gain[0] = static_cast<uint8_t>(block.gain[0]);
        header.gain[1] = static_cast<uint8_t>(block.gain[1]);
        header.both_antennas = block.both_antennas ? 1 : 0;
        header.rtl8822e = block.rtl8822e ? 1 : 0;
        uint8_t* slot = &m_ring[static_cast<size_t>(m_added % kSlots) * samplefile::kBlockSize];
        std::memcpy(slot, &header, sizeof(header));
        samplefile::pack(block.samples, slot + sizeof(header));
        m_added++;
    }
    m_more.notify_one();
}

//===================================================================================
//===================================================================================
// The recording from its first to its last byte, with the video beside it.
void SampleRecorder::run()
{
    // A new thread takes the priority of the one that starts it, here one that draws. The picture goes first.
    setpriority(PRIO_PROCESS, 0, 0);
    // A video that runs already goes on after the samples.
    const bool with_video = !s_recordingsStorage->isRecording();
    if (with_video)
    {
        s_recordingsStorage->toggleRecording(0, 0, "with_samples");
    }
    const std::string path = s_recordingsStorage->buildSamplePath("iq");
    setAlert(record(path));
    if (with_video)
    {
        s_recordingsStorage->stopRecording("samples_end");
    }
    m_state = State::Idle;
}

//===================================================================================
//===================================================================================
// Writes the samples until the recording is to end. Returns what to tell the user when that was not as wanted; what is
// in the file by then is good.
std::string SampleRecorder::record(const std::string& path)
{
    constexpr const char* kFailed = "TEST NOT RECORDING!";
    constexpr const char* kFull = "STORAGE FULL, TEST NOT RECORDING!";
    const int file = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0660);
    if (file < 0)
    {
        LOGW("Analog: cannot create {}: {}", path, std::strerror(errno));
        return kFailed;
    }
    if (freeSpace(file) < kLeaveFree)
    {
        LOGW("Analog: not enough free space for samples");
        ::close(file);
        ::unlink(path.c_str());
        return kFull;
    }
    samplefile::FileHeader header = {};
    std::memcpy(header.magic, samplefile::kMagic, sizeof(header.magic));
    header.block_samples = samplefile::kBlockSamples;
    // The rate is known with the first block, and is written at the end. A file that was cut off has a zero there.
    header.unix_time = static_cast<int64_t>(std::time(nullptr));
    std::string failure;
    const auto check = [&failure](bool done)
    {
        if (!done && failure.empty())
        {
            failure = std::strerror(errno);
        }
        return done;
    };
    bool good = check(writeAll(file, &header, sizeof(header)));
    bool full = false;

    // The memory is touched here for the first time, not by the decoding thread.
    std::vector<uint8_t> ring(good ? static_cast<size_t>(kSlots) * samplefile::kBlockSize : 0);
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_ring.swap(ring);
        m_added = 0;
        m_written = 0;
        m_dropped = 0;
        m_samples_per_second = 0;
        m_start = Clock::now();
    }
    LOGI("Analog: recording samples to {}", path);
    uint64_t unflushed = 0;
    uint64_t most_waiting = 0;
    const char* reason = "stopped";
    while (good)
    {
        uint64_t first = 0;
        uint64_t count = 0;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_more.wait_for(lock, std::chrono::milliseconds(100), [this] { return m_added - m_written >= kBlocksAtOnce || m_state == State::Ending; });
            first = m_written % kSlots;
            count = m_added - m_written;
        }
        most_waiting = std::max(most_waiting, count);
        if (count == 0 && m_state == State::Ending)
        {
            break;
        }
        // Up to the end of the ring at once.
        count = std::min({count, kBlocksAtOnce, kSlots - first});
        if (count > 0)
        {
            const size_t size = static_cast<size_t>(count) * samplefile::kBlockSize;
            // The other thread does not touch these slots until they are counted as written.
            good = check(writeAll(file, &m_ring[static_cast<size_t>(first) * samplefile::kBlockSize], size));
            unflushed += size;
            if (good && unflushed >= kFlushBytes)
            {
                good = check(::fdatasync(file) == 0);
                unflushed = 0;
                if (good && m_state == State::Recording && freeSpace(file) < kLeaveFree)
                {
                    reason = "the storage is nearly full";
                    full = true;
                    m_state = State::Ending;
                }
            }
            if (!good)
            {
                break;
            }
            const std::lock_guard<std::mutex> lock(m_mutex);
            m_written += count;
        }
        if (m_state == State::Recording && Clock::now() - m_start >= kLongest)
        {
            reason = "the longest time is over";
            m_state = State::Ending;
        }
    }

    uint64_t written = 0;
    uint32_t dropped = 0;
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_ring.swap(ring);
        written = m_written;
        dropped = m_dropped;
        header.samples_per_second = m_samples_per_second;
    }
    good = check(::pwrite(file, &header, sizeof(header), 0) == static_cast<ssize_t>(sizeof(header))) && good;
    good = check(::fsync(file) == 0) && good;
    good = check(::close(file) == 0) && good;
    if (written == 0)
    {
        // Without an adapter there are none.
        ::unlink(path.c_str());
        good = false;
    }
    LOGI("Analog: {:.1f} s of samples recorded, {} blocks left out, up to {} of {} waited, end: {}",
         static_cast<double>(written) * samplefile::kBlockSamples / std::max(header.samples_per_second, 1u), dropped, most_waiting, kSlots, failure.empty() ? reason : failure.c_str());
    return full ? kFull : good ? "" : kFailed;
}

//===================================================================================
//===================================================================================
// Shows a text for a while, or none any more.
void SampleRecorder::setAlert(const std::string& text)
{
    const std::lock_guard<std::mutex> lock(m_alert_mutex);
    m_alert = text;
    m_alert_time = Clock::now();
}

//===================================================================================
//===================================================================================
// The text while it is new and no recording runs.
std::string SampleRecorder::alert() const
{
    const std::lock_guard<std::mutex> lock(m_alert_mutex);
    return !isRecording() && Clock::now() - m_alert_time < kAlertTime ? m_alert : std::string();
}

} // namespace gs::analog
