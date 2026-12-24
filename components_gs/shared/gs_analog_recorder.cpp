#include "gs_analog_recorder.h"

#include <csetjmp>
#include <cstddef>
#include <cstdio>
#include <utility>

#include <sys/resource.h>

#include <jpeglib.h>

#include "Log.h"
#include "gs_recordings_storage.h"

namespace gs::analog
{
namespace
{

// Pictures that may wait while the storage is busy: one second.
constexpr size_t kMaxWaiting = 60;
// The noise of the radio is not worth more, and the edges stay clean.
constexpr int kQuality = 85;

//===================================================================================
//===================================================================================
// libjpeg would end the process on an error. This one returns to JpegWriter::compress().
struct JpegError
{
    jpeg_error_mgr manager;
    jmp_buf jump;
};

//===================================================================================
//===================================================================================
// Leaves libjpeg.
void leaveJpeg(j_common_ptr info)
{
    longjmp(reinterpret_cast<JpegError*>(info->err)->jump, 1);
}

//===================================================================================
//===================================================================================
// Compresses RGBA pictures to JPEG. The colour channels are written although they are empty: not
// every video player takes black and white JPEG pictures.
class JpegWriter
{
public:
    JpegWriter();
    ~JpegWriter();
    JpegWriter(const JpegWriter&) = delete;
    JpegWriter& operator=(const JpegWriter&) = delete;

    bool compress(const uint8_t* rgba, int width, int height);
    const uint8_t* data() const { return m_buffer.data(); }
    size_t size() const { return m_size; }

private:
    jpeg_compress_struct m_info = {};
    JpegError m_error = {};
    std::vector<uint8_t> m_buffer;
    unsigned long m_size = 0;
};

//===================================================================================
//===================================================================================
// Prepares libjpeg.
JpegWriter::JpegWriter()
{
    m_info.err = jpeg_std_error(&m_error.manager);
    m_error.manager.error_exit = leaveJpeg;
    jpeg_create_compress(&m_info);
}

//===================================================================================
//===================================================================================
// Frees libjpeg's memory.
JpegWriter::~JpegWriter()
{
    jpeg_destroy_compress(&m_info);
}

//===================================================================================
//===================================================================================
// Compresses one picture; data() and size() are valid until the next one. No object with a
// destructor may be created here after setjmp(): an error jumps out of libjpeg.
bool JpegWriter::compress(const uint8_t* rgba, int width, int height)
{
    // libjpeg takes another buffer when this one is too small. It never is: TurboJPEG gives 3 bytes
    // per pixel of whole 16 x 16 blocks and 2048 more as the largest size of such a picture.
    m_buffer.resize(3 * static_cast<size_t>((width + 15) & ~15) * static_cast<size_t>((height + 15) & ~15) + 2048);
    uint8_t* out = m_buffer.data();
    m_size = static_cast<unsigned long>(m_buffer.size());
    if (setjmp(m_error.jump) != 0)
    {
        jpeg_abort_compress(&m_info);
        return false;
    }
    jpeg_mem_dest(&m_info, &out, &m_size);
    m_info.image_width = static_cast<JDIMENSION>(width);
    m_info.image_height = static_cast<JDIMENSION>(height);
    m_info.input_components = 4;
    m_info.in_color_space = JCS_EXT_RGBA;
    jpeg_set_defaults(&m_info);
    jpeg_set_quality(&m_info, kQuality, TRUE);
    jpeg_start_compress(&m_info, TRUE);
    while (m_info.next_scanline < m_info.image_height)
    {
        // libjpeg does not write to the row.
        JSAMPROW row = const_cast<uint8_t*>(rgba) + static_cast<size_t>(4 * width) * m_info.next_scanline;
        jpeg_write_scanlines(&m_info, &row, 1);
    }
    jpeg_finish_compress(&m_info);
    return true;
}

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
void AnalogRecorder::add(const Pixels& pixels, int width, int height, uint8_t fps, uint32_t number)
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
        m_waiting.push_back({pixels, width, height, fps, number});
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
    JpegWriter jpeg;
    while (true)
    {
        Picture picture;
        uint32_t dropped = 0;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_more.wait(lock, [this] { return !m_waiting.empty() || !m_running; });
            if (m_waiting.empty())
            {
                return;
            }
            picture = std::move(m_waiting.front());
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
        if (!jpeg.compress(picture.pixels->data(), picture.width, picture.height))
        {
            LOGW("Analog: a picture cannot be compressed");
            continue;
        }
        s_recordingsStorage->writeVideoFrame(jpeg.data(), jpeg.size(), picture.number, picture.fps);
    }
}

} // namespace gs::analog
