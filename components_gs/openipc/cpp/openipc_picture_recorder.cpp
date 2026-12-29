#include "openipc_picture_recorder.h"

#include <algorithm>
#include <chrono>
#include <utility>

#include "Log.h"
#include "gs_recorder_thread.h"
#include "openipc_sps.h"

namespace gs::openipc
{

namespace
{

// Pictures that may wait for the encoder: one second, or less when they are large.
constexpr size_t kMaxWaiting = 60;
constexpr size_t kMaxWaitingBytes = 96 * 1024 * 1024;
// With so many waiting, the encoder or the processor is too slow and not only busy for a moment.
constexpr size_t kTooManyWaiting = 40;
constexpr size_t kTooManyWaitingBytes = 64 * 1024 * 1024;
// Every second picture is left out for so many pictures then, 10 seconds, and twice as long each time it happens again.
constexpr uint32_t kHalfRate = 500;
constexpr uint32_t kMostHalfRate = 32 * kHalfRate;
constexpr uint64_t kTimescale = 90000;
constexpr auto kReportPeriod = std::chrono::seconds(1);

}

//===================================================================================
//===================================================================================
// Connects the encoder with the file.
PictureMp4Recorder::PictureMp4Recorder(std::unique_ptr<IVideoEncoder> encoder) : m_encoder(std::move(encoder))
{
    m_assembler.on_access_unit = [this](AccessUnit&& unit)
    {
        m_files.add(std::move(unit), m_assembler, m_format.width, m_format.height);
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
void PictureMp4Recorder::add(const RecordedPicture& picture, FrameRate fps, uint32_t number)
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
        const size_t bytes = picture.pixels->size();
        while (!m_waiting.empty() && (m_waiting.size() >= kMaxWaiting || m_waiting_bytes + bytes > kMaxWaitingBytes))
        {
            m_waiting_bytes -= m_waiting.front().pixels->size();
            m_waiting.pop_front();
            m_dropped++;
        }
        m_waiting_bytes += bytes;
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
    else if (m_waiting.size() >= kTooManyWaiting || m_waiting_bytes >= kTooManyWaitingBytes)
    {
        m_half_rate_left = m_half_rate_next;
        m_half_rate_next = std::min(2 * m_half_rate_next, kMostHalfRate);
    }
    return m_half_rate_left > 0 && number % 2 != 0;
}

//===================================================================================
//===================================================================================
// From now on pictures are taken.
bool PictureMp4Recorder::startExternalRecording(const std::string& path)
{
    // The threads may still write the end of the recording before, a few pictures.
    waitForExternalRecording();
    // Without the lock: the decoding thread takes it for every picture and must not wait for anything.
    m_files.start(path);
    const std::lock_guard<std::mutex> lock(m_mutex);
    m_half_rate_left = 0;
    m_half_rate_next = kHalfRate;
    m_dropped = 0;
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
// Returns when the file is complete.
void PictureMp4Recorder::waitForExternalRecording()
{
    std::unique_lock<std::mutex> lock(m_mutex);
    m_finished.wait(lock, [this] { return !m_finishing; });
}

//===================================================================================
//===================================================================================
// Reports whether the user's recording runs.
bool PictureMp4Recorder::isExternalRecording() const
{
    const std::lock_guard<std::mutex> lock(m_mutex);
    return m_recording && m_files.isRecording();
}

//===================================================================================
//===================================================================================
// Encodes the pictures, and has the files finished. The priority of StreamRecorder is right for it too.
void PictureMp4Recorder::run()
{
    setRecorderThreadPriority();
    std::chrono::steady_clock::time_point reported = {};
    std::unique_lock<std::mutex> lock(m_mutex);
    while (true)
    {
        m_more.wait(lock, [this] { return !m_waiting.empty() || m_finishing || !m_running; });
        if (!m_waiting.empty())
        {
            const Picture picture = std::move(m_waiting.front());
            m_waiting.pop_front();
            m_waiting_bytes -= picture.pixels->size();
            uint32_t dropped = 0;
            if (const auto now = std::chrono::steady_clock::now(); m_dropped > 0 && now - reported >= kReportPeriod)
            {
                reported = now;
                dropped = std::exchange(m_dropped, 0);
            }
            lock.unlock();
            if (dropped > 0)
            {
                LOGW("Encoding is too slow, {} pictures are missing in the recording", dropped);
            }
            write(picture);
            lock.lock();
        }
        else if (m_finishing)
        {
            lock.unlock();
            if (!finish() && s_recordingsStorage != nullptr)
            {
                s_recordingsStorage->reportRecordingFailure("the encoder lost the last pictures");
            }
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
    const bool first = m_format.width == 0;
    if (first || picture.format.fps != m_format.fps)
    {
        m_base_time_90k = first ? 0 : m_time_90k + ticks(picture.number - m_last_number, picture.format.fps);
        m_base_number = picture.number;
    }
    m_time_90k = m_base_time_90k + ticks(picture.number - m_base_number, picture.format.fps);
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
    if (!m_files.isRecording())
    {
        // The file cannot be written.
        fail(nullptr);
    }
}

//===================================================================================
//===================================================================================
// How long pictures take on the 90 kHz clock.
uint32_t PictureMp4Recorder::ticks(uint32_t pictures, FrameRate fps)
{
    return static_cast<uint32_t>(pictures * kTimescale * fps.scale / fps.rate);
}

//===================================================================================
//===================================================================================
// Ends the recording by itself. Without a reason it was reported already.
void PictureMp4Recorder::fail(const char* reason)
{
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_recording = false;
        m_finishing = true;
        m_waiting.clear();
        m_waiting_bytes = 0;
    }
    finish();
    if (reason != nullptr && s_recordingsStorage != nullptr)
    {
        s_recordingsStorage->reportRecordingFailure(reason);
    }
    const std::lock_guard<std::mutex> lock(m_mutex);
    m_finishing = false;
    m_finished.notify_all();
}

//===================================================================================
//===================================================================================
// Writes the pictures that are still in the encoder and closes the file. False when some of them are missing.
bool PictureMp4Recorder::finish()
{
    const bool complete = m_encoder->finish();
    m_files.stop();
    m_files.wait();
    m_assembler.reset();
    m_format = {};
    m_time_90k = 0;
    return complete;
}

//===================================================================================
//===================================================================================
// Each output buffer is complete. Only the H.264 encoder needs the wide pixel shape added to its SPS.
void PictureMp4Recorder::addEncoded(const uint8_t* data, size_t size, uint32_t time_90k)
{
    m_assembler.setRtpTimestamp(time_90k);
    if (m_encoder->isH265())
    {
        m_assembler.pushAnnexB(data, size, true);
        m_assembler.endAccessUnit();
        return;
    }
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
