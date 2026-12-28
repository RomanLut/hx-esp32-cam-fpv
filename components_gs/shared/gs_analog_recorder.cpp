#include "gs_analog_recorder.h"

#include <utility>

#include <sys/resource.h>

#include "gs_jpeg_writer.h"
#include "Log.h"
#include "gs_analog_decoder.h"
#include "gs_recordings_storage.h"
#include "gs_yuv_picture.h"

namespace gs::analog
{
namespace
{

// Pictures that may wait while the storage is busy: one second.
constexpr size_t kMaxWaiting = 60;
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
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_running = false;
    }
    m_more.notify_one();
    m_thread.join();
    if (s_recordingsStorage != nullptr && s_recordingsStorage->isRecording())
    {
        s_recordingsStorage->toggleRecording(0, 0, "analog_mode_ends");
    }
}

//===================================================================================
//===================================================================================
// Called by the decoding thread, so it does not even ask the storage whether it records: that would
// wait for its lock.
void AnalogRecorder::add(const RecordedPicture& picture, uint8_t fps, uint32_t number)
{
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_running)
        {
            return;
        }
        if (m_waiting.size() >= kMaxWaiting)
        {
            m_waiting.pop_front();
            m_dropped++;
        }
        m_waiting.push_back({picture, fps, number});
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
            m_more.wait(lock, [this] { return !m_waiting.empty() || !m_running; });
            if (m_waiting.empty())
            {
                return;
            }
            next = std::move(m_waiting.front());
            m_waiting.pop_front();
            dropped = std::exchange(m_dropped, 0);
        }
        if (s_recordingsStorage == nullptr || !s_recordingsStorage->isRecording())
        {
            continue;
        }
        if (dropped > 0)
        {
            LOGW("Analog: the storage is too slow, {} pictures are missing in the recording", dropped);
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
        s_recordingsStorage->writeVideoFrame(jpeg.data(), jpeg.size(), next.number, next.fps);
    }
}

} // namespace gs::analog
