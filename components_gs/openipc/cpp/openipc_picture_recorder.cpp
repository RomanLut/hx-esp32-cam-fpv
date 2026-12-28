#include "openipc_picture_recorder.h"

#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>

#include <algorithm>
#include <chrono>
#include <utility>

#include "Log.h"
#include "openipc_sps.h"

namespace gs::openipc
{

namespace
{

// Pictures that may wait while the storage is busy: one second.
constexpr size_t kMaxWaiting = 60;
// With so many waiting, the processor is too slow and not only the storage busy for a moment.
constexpr size_t kTooManyWaiting = 40;
// Every second picture is left out for so many pictures then, 10 seconds, and twice as long each time it happens again.
constexpr uint32_t kHalfRate = 500;
constexpr uint32_t kMostHalfRate = 32 * kHalfRate;
constexpr uint32_t kTimescale = 90000;
constexpr auto kReportPeriod = std::chrono::seconds(1);

//===================================================================================
//===================================================================================
// A new thread takes the priority of the one that starts it, here often one that draws. This one gets the lowest
// real-time priority: it gives way to all threads of the reception and the display, but the kernel moves it at once to a
// core that they leave free. A thread of normal priority stays where it is. On the Raspberry Pi 4 it waited for the
// core of the USB thread then, and half of the pictures of 1024x576 were lost while other cores had time.
void setRecorderPriority()
{
    sched_param parameters = {};
    parameters.sched_priority = sched_get_priority_min(SCHED_FIFO);
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &parameters) != 0)
    {
        parameters.sched_priority = 0;
        pthread_setschedparam(pthread_self(), SCHED_OTHER, &parameters);
        setpriority(PRIO_PROCESS, 0, 0);
    }
}

}

//===================================================================================
//===================================================================================
// Connects the encoder with the file.
PictureMp4Recorder::PictureMp4Recorder(std::unique_ptr<IVideoEncoder> encoder) : m_encoder(std::move(encoder)), m_files(*this)
{
    m_assembler.on_access_unit = [this](AccessUnit&& unit)
    {
        m_mp4.writeAccessUnit(unit, m_assembler, m_format.width, m_format.height);
    };
}

//===================================================================================
//===================================================================================
// Ends the thread.
PictureMp4Recorder::~PictureMp4Recorder()
{
    stop();
}

//===================================================================================
//===================================================================================
// From now on the record key starts this recorder instead of the one for AVI files.
void PictureMp4Recorder::start()
{
    stop();
    m_running = true;
    m_thread = std::thread(&PictureMp4Recorder::run, this);
    if (s_recordingsStorage != nullptr)
    {
        s_recordingsStorage->setExternalRecorder(this);
    }
}

//===================================================================================
//===================================================================================
// The recording ends with the mode, like that of the OpenIPC modes.
void PictureMp4Recorder::stop()
{
    if (!m_thread.joinable())
    {
        return;
    }
    if (s_recordingsStorage != nullptr)
    {
        // This ends the recording. The thread still finishes the file.
        s_recordingsStorage->setExternalRecorder(nullptr);
    }
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_running = false;
    }
    m_more.notify_one();
    m_thread.join();
}

//===================================================================================
//===================================================================================
// Called by the decoding thread. Pictures only wait here while a recording runs.
void PictureMp4Recorder::add(const RecordedPicture& picture, uint8_t fps, uint32_t number)
{
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_running || !m_recording)
        {
            return;
        }
        if (leavesOutLocked(number))
        {
            m_dropped++;
            return;
        }
        if (m_waiting.size() >= kMaxWaiting)
        {
            m_waiting.pop_front();
            m_dropped++;
        }
        m_waiting.push_back({picture.pixels, picture.planes, {picture.width, picture.height, fps, picture.squeezed}, number});
    }
    m_more.notify_one();
}

//===================================================================================
//===================================================================================
// Halves the rate when the thread does not keep up. Without that it would take all the time that the threads of the
// reception leave, the menu would hardly move, and the pictures would be missing at irregular times.
bool PictureMp4Recorder::leavesOutLocked(uint32_t number)
{
    if (m_half_rate_left > 0)
    {
        m_half_rate_left--;
    }
    else if (m_waiting.size() >= kTooManyWaiting)
    {
        m_half_rate_left = m_half_rate_next;
        m_half_rate_next = std::min(2 * m_half_rate_next, kMostHalfRate);
    }
    return m_half_rate_left > 0 && number % 2 != 0;
}

//===================================================================================
//===================================================================================
// Creates the file. RecordingsStorage calls this and the next two with its lock held.
bool PictureMp4Recorder::startExternalRecording(const std::string& path)
{
    {
        // The thread may still write the end of the recording before, a few pictures.
        std::unique_lock<std::mutex> lock(m_mutex);
        m_finished.wait(lock, [this] { return !m_finishing; });
    }
    // Without the lock: the decoding thread takes it for every picture and must not wait for the storage.
    if (!m_files.start(path))
    {
        return false;
    }
    const std::lock_guard<std::mutex> lock(m_mutex);
    m_half_rate_left = 0;
    m_half_rate_next = kHalfRate;
    m_recording = true;
    return true;
}

//===================================================================================
//===================================================================================
// Lets the thread finish the file.
void PictureMp4Recorder::stopExternalRecording()
{
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_recording)
        {
            return;
        }
        m_recording = false;
        m_finishing = true;
    }
    m_more.notify_one();
}

//===================================================================================
//===================================================================================
// Reports whether the user's recording runs.
bool PictureMp4Recorder::isExternalRecording() const
{
    const std::lock_guard<std::mutex> lock(m_mutex);
    return m_recording;
}

//===================================================================================
//===================================================================================
// Encodes and writes the pictures, and finishes the files.
void PictureMp4Recorder::run()
{
    setRecorderPriority();
    std::chrono::steady_clock::time_point reported = {};
    std::unique_lock<std::mutex> lock(m_mutex);
    while (true)
    {
        m_more.wait(lock, [this] { return !m_waiting.empty() || m_finishing || !m_running; });
        if (!m_waiting.empty())
        {
            const Picture picture = std::move(m_waiting.front());
            m_waiting.pop_front();
            uint32_t dropped = 0;
            if (const auto now = std::chrono::steady_clock::now(); m_dropped > 0 && now - reported >= kReportPeriod)
            {
                reported = now;
                dropped = std::exchange(m_dropped, 0);
            }
            lock.unlock();
            if (dropped > 0)
            {
                LOGW("Encoding or writing is too slow, {} pictures are missing in the recording", dropped);
            }
            write(picture);
            lock.lock();
        }
        else if (m_finishing)
        {
            lock.unlock();
            finish();
            lock.lock();
            m_finishing = false;
            m_finished.notify_all();
        }
        else
        {
            return;
        }
    }
}

//===================================================================================
//===================================================================================
// Encodes a picture. Another size, shape or rate is another stream; the file recorder goes on in a new file then.
void PictureMp4Recorder::write(const Picture& picture)
{
    if (!m_mp4.isRecording())
    {
        // It failed with the picture before.
        return;
    }
    const bool first = m_format.width == 0;
    if (!first)
    {
        m_time_90k += (picture.number - m_last_number) * kTimescale / static_cast<uint32_t>(picture.format.fps);
    }
    m_last_number = picture.number;
    if (first || !(picture.format == m_format))
    {
        if (!m_encoder->finish())
        {
            fail("the encoder lost pictures");
            return;
        }
        m_format = picture.format;
        if (!m_encoder->open(m_format, [this](const uint8_t* data, size_t size, uint32_t time_90k) { addEncoded(data, size, time_90k); }))
        {
            fail("the encoder does not start");
            return;
        }
    }
    if (!m_encoder->encode(picture.pixels, picture.planes, m_time_90k))
    {
        fail("the encoder failed");
        return;
    }
    // Opens the next file, or reports that the recorder closed the last one because it cannot be written.
    m_files.follow();
    if (!m_mp4.isRecording())
    {
        fail(nullptr);
    }
}

//===================================================================================
//===================================================================================
// Ends the recording by itself. Without a reason it was reported already.
void PictureMp4Recorder::fail(const char* reason)
{
    finish();
    if (reason != nullptr && s_recordingsStorage != nullptr)
    {
        s_recordingsStorage->reportRecordingFailure(reason);
    }
    const std::lock_guard<std::mutex> lock(m_mutex);
    m_recording = false;
    m_waiting.clear();
}

//===================================================================================
//===================================================================================
// Writes the pictures that are still in the encoder and closes the file.
void PictureMp4Recorder::finish()
{
    if (!m_encoder->finish())
    {
        LOGW("The last pictures of the recording are missing");
    }
    // The last of them may have been the first ones for a new file.
    m_files.follow();
    m_files.stop();
    m_assembler.reset();
    m_format = {};
    m_time_90k = 0;
}

//===================================================================================
//===================================================================================
// Output of the encoder. A buffer is complete, so nothing waits for the next one. The encoder cannot be told the shape of
// the pixels, so it is written into its stream here.
void PictureMp4Recorder::addEncoded(const uint8_t* data, size_t size, uint32_t time_90k)
{
    m_assembler.setRtpTimestamp(time_90k);
    splitAnnexB(data, size, [this](const uint8_t* nalu, size_t nalu_size)
    {
        constexpr int kSps = 7;
        if (m_format.squeezed && AccessUnitAssembler::nalType(nalu, nalu_size, false) == kSps)
        {
            if (const std::vector<uint8_t> sps = withWidePixels(nalu, nalu_size); !sps.empty())
            {
                m_assembler.pushNalu(sps.data(), sps.size(), false);
                return;
            }
            LOGW("The recording will be shown as 4:3: unknown stream parameters");
        }
        m_assembler.pushNalu(nalu, nalu_size, false);
    });
    m_assembler.endAccessUnit();
}

}
