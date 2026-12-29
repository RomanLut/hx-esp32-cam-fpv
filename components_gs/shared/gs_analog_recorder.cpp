#include "gs_analog_recorder.h"

#include <utility>

#include <sys/resource.h>

#include "gs_jpeg_writer.h"
#include "Log.h"
#include "gs_analog_decoder.h"
#include "gs_yuv_picture.h"

namespace gs::analog
{
namespace
{

// Pictures that may wait for the compression: one second, or less when they are large.
constexpr size_t kMaxWaiting = 60;
constexpr size_t kMaxWaitingBytes = 96 * 1024 * 1024;
// The noise of the radio is not worth more, and the edges stay clean.
constexpr int kQuality = 85;

} // namespace

//===================================================================================
//===================================================================================
// Ends the thread.
AnalogRecorder::~AnalogRecorder()
{
    stop();
}

//===================================================================================
//===================================================================================
// Starts to take pictures.
void AnalogRecorder::start()
{
    stop();
    m_running = true;
    m_thread = std::thread(&AnalogRecorder::run, this);
    if (s_recordingsStorage != nullptr)
    {
        s_recordingsStorage->setFrameSource(this);
    }
}

//===================================================================================
//===================================================================================
// The recording ends with the mode, like that of the OpenIPC modes.
void AnalogRecorder::stop()
{
    if (!m_thread.joinable())
    {
        return;
    }
    if (s_recordingsStorage != nullptr)
    {
        // Ends the recording while the thread still gives it the last pictures.
        s_recordingsStorage->setFrameSource(nullptr);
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
// No new pictures come: add() takes none for a stopped recording.
void AnalogRecorder::finishFrames()
{
    std::unique_lock<std::mutex> lock(m_mutex);
    m_done.wait(lock, [this] { return m_waiting.empty() && !m_compressing; });
}

//===================================================================================
//===================================================================================
// Called by the decoding thread. Pictures only wait here while a recording runs, or they would keep their memory.
void AnalogRecorder::add(const RecordedPicture& picture, FrameRate fps, uint32_t number)
{
    {
        // Before the look at the recording: finishFrames() then waits for this picture too.
        const std::lock_guard<std::mutex> lock(m_mutex);
        const uint32_t recording = s_recordingsStorage != nullptr ? s_recordingsStorage->runningRecording() : 0;
        if (!m_running || recording == 0)
        {
            return;
        }
        const size_t bytes = picture.pixels->size();
        while (!m_waiting.empty() && (m_waiting.size() >= kMaxWaiting || m_waiting_bytes + bytes > kMaxWaitingBytes))
        {
            m_waiting_bytes -= m_waiting.front().picture.pixels->size();
            m_waiting.pop_front();
            m_dropped++;
        }
        m_waiting_bytes += bytes;
        m_waiting.push_back({picture, fps, number, recording});
    }
    m_more.notify_one();
}

//===================================================================================
//===================================================================================
// Compresses and writes the pictures while the storage records.
void AnalogRecorder::run()
{
    // A new thread takes the priority of the one that starts it, here often one that draws.
    setpriority(PRIO_PROCESS, 0, 0);
    // Keep the chroma channels even for monochrome input for player compatibility.
    JpegWriter jpeg;
    while (true)
    {
        Picture next;
        uint32_t dropped = 0;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_compressing = false;
            m_done.notify_all();
            m_more.wait(lock, [this] { return !m_waiting.empty() || !m_running; });
            if (m_waiting.empty())
            {
                return;
            }
            m_compressing = true;
            next = std::move(m_waiting.front());
            m_waiting.pop_front();
            m_waiting_bytes -= next.picture.pixels->size();
            dropped = std::exchange(m_dropped, 0);
        }
        if (s_recordingsStorage == nullptr || !s_recordingsStorage->takesFramesOf(next.recording))
        {
            continue;
        }
        if (dropped > 0)
        {
            LOGW("Analog: the compression is too slow, {} pictures are missing in the recording", dropped);
        }
        RecordedPicture& picture = next.picture;
        const uint8_t* pixels = picture.pixels->data();
        if (picture.planes)
        {
            m_rgba_picture.resize(static_cast<size_t>(4 * picture.width * picture.height));
            convertYuvRows(planesPicture(picture.pixels, picture.width, picture.height), 0, picture.height, {}, true, m_rgba_picture.data());
            pixels = m_rgba_picture.data();
        }
        if (picture.squeezed)
        {
            const int wide_width = wideWidth(picture.height);
            m_wide_picture.resize(static_cast<size_t>(4 * wide_width * picture.height));
            widenPicture(pixels, picture.width, picture.height, m_wide_picture.data());
            pixels = m_wide_picture.data();
            picture.width = wide_width;
        }
        if (!jpeg.compress(pixels, picture.width, picture.height, kQuality))
        {
            LOGW("Analog: a picture cannot be compressed");
            continue;
        }
        s_recordingsStorage->writeVideoFrame(jpeg.data(), jpeg.size(), next.number, next.fps, next.recording);
    }
}

} // namespace gs::analog
