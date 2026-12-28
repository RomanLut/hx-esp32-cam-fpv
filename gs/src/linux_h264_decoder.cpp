#include "linux_h264_decoder.h"

#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "Log.h"
#include "linux_dma_heap.h"
#include "linux_v4l2.h"

namespace gs
{

namespace
{

using v4l2::control;

// The chip decodes H.264 up to level 4.2.
constexpr int kMaxWidth = 1920;
constexpr int kMaxHeight = 1088;
constexpr uint32_t kStreamBuffers = 4;
// The display has up to 3 pictures, lens correction and VR mode 2, the renderer 1, and the decoder needs one to write to.
constexpr uint32_t kPictureBuffers = 8;
// Pictures in work, besides those the stream holds back. The chip would take a hundred, and the video would be late by that.
constexpr uint32_t kMaxDecoding = 4;
// It takes 6 ms for a picture of 1280x720 and 12 ms for 1920x1080. After this time it is broken.
constexpr int kTimeoutMs = 3000;
// While the decoder is emptied, it gets another picture after this time without a result.
constexpr int kDrainStepMs = 50;

//===================================================================================
//===================================================================================
// Decoder behind the V4L2 driver bcm2835-codec.
//
// It gives out exactly one picture for each one it gets, also for damaged ones and when some are missing, so the numbers of the
// pictures tell how many are in work.
//
// The driver must not have any buffers when the streams end, see LinuxH264Encoder: it works on with freed memory
// otherwise, and the computer can freeze. Buffers for pictures only come back with a picture in them. So at the end it gets
// the last keyframe again and again, until all are back.
class LinuxH264Decoder final : public IH264Decoder
{
public:
    explicit LinuxH264Decoder(std::string path) : m_path(std::move(path)) {}
    ~LinuxH264Decoder() override;

    bool open(int width, int height, int held_back, Output output) override;
    bool decode(const uint8_t* data, size_t size, bool keyframe, uint32_t id) override;
    void close() override;

private:
    //===================================================================================
    //===================================================================================
    // A buffer for the stream, made by the driver.
    struct StreamBuffer
    {
        uint8_t* data = nullptr;
        size_t size = 0;
    };

    //===================================================================================
    //===================================================================================
    // The buffers for pictures and which of them the driver has. The thread that takes the pictures needs nothing else, and
    // the pictures shown hold on to it: both can outlive the decoder.
    struct Pictures
    {
        // More than there can be in work.
        static constexpr size_t kIds = 256;

        // Do not change while the thread runs.
        int device = -1;
        Output output;
        int width = 0;
        int height = 0;
        // Of a picture in its buffer.
        uint32_t stride = 0;
        uint32_t rows = 0;

        std::mutex mutex;
        // A buffer came back, a picture came out, or the end begins.
        std::condition_variable changed;
        // Buffers go back to the driver.
        bool streaming = false;
        std::vector<std::shared_ptr<DmaBuffer>> buffers;
        size_t inside = 0;
        bool draining = false;
        bool failed = false;
        // Numbers of the last picture that went in and came out, from 1 on.
        uint32_t last_in = 0;
        uint32_t last_out = 0;
        // The ids of the pictures in work, by their number.
        uint32_t ids[kIds] = {};

        bool queueLocked(uint32_t index);
        uint32_t decodingLocked() const { return last_in - last_out; }
    };

    static void outputThread(const std::shared_ptr<Pictures>& pictures);
    static bool takePicture(const std::shared_ptr<Pictures>& pictures);

    bool configure(int width, int height);
    bool createStreamBuffers();
    bool createPictureBuffers();
    bool takeStreamBuffers();
    bool queueStream(const uint8_t* data, size_t size, uint32_t id);
    bool drain();
    void release();

    const std::string m_path;
    int m_fd = -1;
    uint32_t m_max_decoding = kMaxDecoding;
    size_t m_picture_size = 0;
    std::vector<StreamBuffer> m_streams;
    std::vector<uint32_t> m_free_streams;
    std::shared_ptr<Pictures> m_pictures;
    // For drain().
    std::vector<uint8_t> m_keyframe;
    std::thread m_thread;
    // It did not end its work and is not used any more.
    bool m_stuck = false;
};

//===================================================================================
//===================================================================================
// Gives the driver a buffer to write to.
bool LinuxH264Decoder::Pictures::queueLocked(uint32_t index)
{
    v4l2_buffer buffer = {};
    v4l2_plane plane = {};
    buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    buffer.memory = V4L2_MEMORY_DMABUF;
    buffer.index = index;
    buffer.m.planes = &plane;
    buffer.length = 1;
    plane.m.fd = buffers[index]->fd;
    plane.length = static_cast<uint32_t>(buffers[index]->size);
    if (control(device, VIDIOC_QBUF, &buffer) != 0)
    {
        LOGE("H.264 decoder: a buffer for a picture is refused: {}", std::strerror(errno));
        failed = true;
        return false;
    }
    inside++;
    return true;
}

//===================================================================================
//===================================================================================
// Without buffers in the driver, closing is safe.
LinuxH264Decoder::~LinuxH264Decoder()
{
    close();
    if (m_fd >= 0 && !m_stuck)
    {
        ::close(m_fd);
    }
}

//===================================================================================
//===================================================================================
// Begins a new stream.
bool LinuxH264Decoder::open(int width, int height, int held_back, Output output)
{
    close();
    if (m_stuck || width <= 0 || height <= 0 || width > kMaxWidth || height > kMaxHeight)
    {
        return false;
    }
    if (m_fd < 0)
    {
        m_fd = ::open(m_path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    }
    if (m_fd < 0)
    {
        LOGE("H.264 decoder: cannot open {}: {}", m_path, std::strerror(errno));
        return false;
    }
    m_max_decoding = kMaxDecoding + static_cast<uint32_t>(std::clamp(held_back, 0, 16));
    m_pictures = std::make_shared<Pictures>();
    m_pictures->device = m_fd;
    m_pictures->output = std::move(output);
    m_pictures->width = width;
    m_pictures->height = height;
    if (!configure(width, height) || !createStreamBuffers() || !createPictureBuffers())
    {
        release();
        return false;
    }
    for (int side : {V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE})
    {
        if (control(m_fd, VIDIOC_STREAMON, &side) != 0)
        {
            LOGE("H.264 decoder: does not start: {}", std::strerror(errno));
            release();
            return false;
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_pictures->mutex);
        m_pictures->streaming = true;
        for (uint32_t i = 0; i < m_pictures->buffers.size() && m_pictures->queueLocked(i); i++)
        {
        }
    }
    m_thread = std::thread(&LinuxH264Decoder::outputThread, m_pictures);
    return true;
}

//===================================================================================
//===================================================================================
// Sets the formats of both sides.
bool LinuxH264Decoder::configure(int width, int height)
{
    v4l2_format stream = {};
    stream.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    stream.fmt.pix_mp.width = static_cast<uint32_t>(width);
    stream.fmt.pix_mp.height = static_cast<uint32_t>(height);
    stream.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_H264;
    stream.fmt.pix_mp.field = V4L2_FIELD_NONE;
    stream.fmt.pix_mp.num_planes = 1;
    // Half of what the picture has without compression. A keyframe at the highest bit rates has a tenth.
    stream.fmt.pix_mp.plane_fmt[0].sizeimage = static_cast<uint32_t>(std::max(width * height * 3 / 4, 1 << 18));
    v4l2_format picture = {};
    picture.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    picture.fmt.pix_mp.width = static_cast<uint32_t>(width);
    picture.fmt.pix_mp.height = static_cast<uint32_t>(height);
    picture.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
    picture.fmt.pix_mp.field = V4L2_FIELD_NONE;
    picture.fmt.pix_mp.num_planes = 1;
    if (control(m_fd, VIDIOC_S_FMT, &stream) != 0 || control(m_fd, VIDIOC_S_FMT, &picture) != 0 ||
        control(m_fd, VIDIOC_G_FMT, &picture) != 0)
    {
        LOGE("H.264 decoder: {}x{} refused: {}", width, height, std::strerror(errno));
        return false;
    }
    const v4l2_pix_format_mplane& got = picture.fmt.pix_mp;
    const uint32_t stride = got.plane_fmt[0].bytesperline;
    m_pictures->stride = stride;
    m_pictures->rows = got.height;
    m_picture_size = got.plane_fmt[0].sizeimage;
    if (got.pixelformat != V4L2_PIX_FMT_NV12 || got.num_planes != 1 || stride < static_cast<uint32_t>(width) ||
        got.height < static_cast<uint32_t>(height) || m_picture_size < size_t{stride} * got.height * 3 / 2)
    {
        LOGE("H.264 decoder: {}x{} not possible, only {}x{}", width, height, got.width, got.height);
        return false;
    }
    return true;
}

//===================================================================================
//===================================================================================
// Lets the driver make the buffers for the stream and maps them.
bool LinuxH264Decoder::createStreamBuffers()
{
    v4l2_requestbuffers request = {};
    request.count = kStreamBuffers;
    request.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    request.memory = V4L2_MEMORY_MMAP;
    if (control(m_fd, VIDIOC_REQBUFS, &request) != 0 || request.count == 0)
    {
        LOGE("H.264 decoder: no buffers: {}", std::strerror(errno));
        return false;
    }
    for (uint32_t i = 0; i < request.count; i++)
    {
        v4l2_buffer buffer = {};
        v4l2_plane plane = {};
        buffer.type = request.type;
        buffer.memory = V4L2_MEMORY_MMAP;
        buffer.index = i;
        buffer.m.planes = &plane;
        buffer.length = 1;
        if (control(m_fd, VIDIOC_QUERYBUF, &buffer) != 0)
        {
            LOGE("H.264 decoder: a buffer is missing: {}", std::strerror(errno));
            return false;
        }
        void* const data = mmap(nullptr, plane.length, PROT_READ | PROT_WRITE, MAP_SHARED, m_fd, plane.m.mem_offset);
        if (data == MAP_FAILED)
        {
            LOGE("H.264 decoder: a buffer cannot be mapped: {}", std::strerror(errno));
            return false;
        }
        m_streams.push_back({static_cast<uint8_t*>(data), plane.length});
        m_free_streams.push_back(i);
    }
    return true;
}

//===================================================================================
//===================================================================================
// Allocates the buffers for pictures. The driver gets each always with the same number, so it imports it only once.
bool LinuxH264Decoder::createPictureBuffers()
{
    v4l2_requestbuffers request = {};
    request.count = kPictureBuffers;
    request.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    request.memory = V4L2_MEMORY_DMABUF;
    if (control(m_fd, VIDIOC_REQBUFS, &request) != 0 || request.count == 0)
    {
        LOGE("H.264 decoder: does not take buffers for pictures: {}", std::strerror(errno));
        return false;
    }
    const int heap = openDmaHeap();
    if (heap < 0)
    {
        LOGW("H.264 decoder: the kernel has no DMA heap");
        return false;
    }
    bool complete = true;
    for (uint32_t i = 0; i < request.count && complete; i++)
    {
        auto buffer = std::make_shared<DmaBuffer>();
        complete = buffer->allocate(heap, m_picture_size);
        m_pictures->buffers.push_back(std::move(buffer));
    }
    ::close(heap);
    return complete;
}

//===================================================================================
//===================================================================================
// Takes back the buffers of the stream that the chip has read.
bool LinuxH264Decoder::takeStreamBuffers()
{
    while (true)
    {
        v4l2_buffer buffer = {};
        v4l2_plane plane = {};
        buffer.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        buffer.memory = V4L2_MEMORY_MMAP;
        buffer.m.planes = &plane;
        buffer.length = 1;
        if (control(m_fd, VIDIOC_DQBUF, &buffer) != 0)
        {
            return errno == EAGAIN;
        }
        m_free_streams.push_back(buffer.index);
    }
}

//===================================================================================
//===================================================================================
// Gives a coded picture to the driver, in a free buffer. The number of the picture goes through it as the time.
bool LinuxH264Decoder::queueStream(const uint8_t* data, size_t size, uint32_t id)
{
    uint32_t number = 0;
    {
        std::lock_guard<std::mutex> lock(m_pictures->mutex);
        number = ++m_pictures->last_in;
        m_pictures->ids[number % Pictures::kIds] = id;
    }
    const uint32_t index = m_free_streams.back();
    std::memcpy(m_streams[index].data, data, size);
    v4l2_buffer buffer = {};
    v4l2_plane plane = {};
    buffer.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    buffer.memory = V4L2_MEMORY_MMAP;
    buffer.index = index;
    buffer.field = V4L2_FIELD_NONE;
    buffer.m.planes = &plane;
    buffer.length = 1;
    plane.bytesused = static_cast<uint32_t>(size);
    buffer.timestamp.tv_sec = static_cast<decltype(buffer.timestamp.tv_sec)>(number / 1000000);
    buffer.timestamp.tv_usec = static_cast<decltype(buffer.timestamp.tv_usec)>(number % 1000000);
    if (control(m_fd, VIDIOC_QBUF, &buffer) != 0)
    {
        LOGE("H.264 decoder: a picture is refused: {}", std::strerror(errno));
        std::lock_guard<std::mutex> lock(m_pictures->mutex);
        m_pictures->last_in--;
        return false;
    }
    m_free_streams.pop_back();
    return true;
}

//===================================================================================
//===================================================================================
// Waits first until few enough pictures are in work, then for a buffer.
bool LinuxH264Decoder::decode(const uint8_t* data, size_t size, bool keyframe, uint32_t id)
{
    if (m_streams.empty() || m_stuck)
    {
        return false;
    }
    if (size == 0 || size > m_streams[0].size)
    {
        LOGW("H.264 decoder: a picture of {} bytes is left out", size);
        return true;
    }
    {
        std::unique_lock<std::mutex> lock(m_pictures->mutex);
        const bool ready = m_pictures->changed.wait_for(lock, std::chrono::milliseconds(kTimeoutMs), [this]
        {
            return m_pictures->failed || m_pictures->decodingLocked() < m_max_decoding;
        });
        if (!ready || m_pictures->failed)
        {
            LOGE("H.264 decoder: {}", ready ? "failed" : "no answer");
            return false;
        }
    }
    while (true)
    {
        if (!takeStreamBuffers())
        {
            LOGE("H.264 decoder: does not give a buffer back: {}", std::strerror(errno));
            return false;
        }
        if (!m_free_streams.empty())
        {
            break;
        }
        pollfd wait = {m_fd, POLLOUT, 0};
        if (poll(&wait, 1, kTimeoutMs) == 0)
        {
            LOGE("H.264 decoder: no answer");
            return false;
        }
    }
    if (keyframe)
    {
        m_keyframe.assign(data, data + size);
    }
    return queueStream(data, size, id);
}

//===================================================================================
//===================================================================================
// Gives out the pictures until the stream is emptied.
void LinuxH264Decoder::outputThread(const std::shared_ptr<Pictures>& pictures)
{
    pthread_setname_np(pthread_self(), "gs-h264");
    while (true)
    {
        {
            std::unique_lock<std::mutex> lock(pictures->mutex);
            // Without a buffer in the driver poll() would not wait.
            pictures->changed.wait(lock, [&pictures] { return pictures->inside > 0 || pictures->draining; });
            if (pictures->inside == 0)
            {
                return;
            }
        }
        pollfd wait = {pictures->device, POLLIN, 0};
        if ((poll(&wait, 1, -1) < 0 && errno != EINTR) || !takePicture(pictures))
        {
            LOGE("H.264 decoder: does not give a picture: {}", std::strerror(errno));
            std::lock_guard<std::mutex> lock(pictures->mutex);
            pictures->failed = true;
            pictures->changed.notify_all();
            return;
        }
    }
}

//===================================================================================
//===================================================================================
// Takes one picture from the driver, if there is one, and gives it out. False when the driver has failed.
bool LinuxH264Decoder::takePicture(const std::shared_ptr<Pictures>& pictures)
{
    v4l2_buffer buffer = {};
    v4l2_plane plane = {};
    buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    buffer.memory = V4L2_MEMORY_DMABUF;
    buffer.m.planes = &plane;
    buffer.length = 1;
    if (control(pictures->device, VIDIOC_DQBUF, &buffer) != 0)
    {
        return errno == EAGAIN;
    }
    const uint32_t index = buffer.index;
    const uint32_t number = static_cast<uint32_t>(buffer.timestamp.tv_sec) * 1000000 + static_cast<uint32_t>(buffer.timestamp.tv_usec);
    std::shared_ptr<DmaBuffer> memory;
    uint32_t id = 0;
    {
        std::lock_guard<std::mutex> lock(pictures->mutex);
        pictures->inside--;
        // With reordered pictures the numbers do not come in order.
        if (plane.bytesused > 0 && static_cast<int32_t>(number - pictures->last_out) > 0)
        {
            pictures->last_out = number;
        }
        id = pictures->ids[number % Pictures::kIds];
        pictures->changed.notify_all();
        if (pictures->draining)
        {
            return true;
        }
        if (plane.bytesused == 0)
        {
            return pictures->queueLocked(index);
        }
        memory = pictures->buffers[index];
    }
    auto picture = std::make_shared<LinuxDmabufFrame>();
    picture->fd = memory->fd;
    picture->buffer_id = memory->id;
    picture->width = pictures->width & ~1;
    picture->height = pictures->height & ~1;
    picture->plane_offsets[1] = pictures->stride * pictures->rows;
    picture->plane_pitches[0] = pictures->stride;
    picture->plane_pitches[1] = pictures->stride;
    picture->pixels = memory->pixels;
    picture->owner = std::shared_ptr<void>(memory.get(), [memory, pictures, index](void*)
    {
        std::lock_guard<std::mutex> lock(pictures->mutex);
        if (pictures->streaming && !pictures->draining)
        {
            pictures->queueLocked(index);
            pictures->changed.notify_all();
        }
    });
    pictures->output(picture, id);
    return true;
}

//===================================================================================
//===================================================================================
// Gets all buffers for pictures back from the driver, some 50 to 150 ms. False when it does not answer.
bool LinuxH264Decoder::drain()
{
    using Clock = std::chrono::steady_clock;
    std::unique_lock<std::mutex> lock(m_pictures->mutex);
    m_pictures->draining = true;
    m_pictures->changed.notify_all();
    Clock::time_point last_result = Clock::now();
    size_t before = m_pictures->inside;
    bool one_more = false;
    while (m_pictures->inside > 0)
    {
        if (m_pictures->failed || m_keyframe.empty() || Clock::now() - last_result > std::chrono::milliseconds(kTimeoutMs))
        {
            return false;
        }
        if (m_pictures->decodingLocked() < m_pictures->inside || one_more)
        {
            lock.unlock();
            const bool fed = takeStreamBuffers() && (m_free_streams.empty() || queueStream(m_keyframe.data(), m_keyframe.size(), 0));
            lock.lock();
            one_more = false;
            if (!fed)
            {
                return false;
            }
        }
        // The stream may hold pictures back: then it takes more than there are buffers.
        const bool more_wanted = m_pictures->decodingLocked() < m_pictures->inside;
        m_pictures->changed.wait_for(lock, std::chrono::milliseconds(more_wanted ? 2 : kDrainStepMs), [&]
        {
            return m_pictures->inside != before || m_pictures->failed;
        });
        if (m_pictures->inside != before)
        {
            before = m_pictures->inside;
            last_result = Clock::now();
        }
        else
        {
            one_more = !more_wanted;
        }
    }
    return true;
}

//===================================================================================
//===================================================================================
// The buffers of the stream come back when the chip has read them.
void LinuxH264Decoder::close()
{
    if (m_streams.empty() || m_stuck)
    {
        return;
    }
    if (m_thread.joinable())
    {
        const bool empty = drain();
        while (empty && takeStreamBuffers() && m_free_streams.size() < m_streams.size())
        {
            pollfd wait = {m_fd, POLLOUT, 0};
            if (poll(&wait, 1, kTimeoutMs) == 0)
            {
                break;
            }
        }
        if (!empty || m_free_streams.size() < m_streams.size())
        {
            // Everything stays as it is: ending the streams is not safe, and the thread may still wait. It has all it needs.
            LOGE("H.264 decoder: does not end its work, no more H.264 in the hardware until the ground station starts again");
            m_stuck = true;
            m_thread.detach();
            return;
        }
        m_thread.join();
    }
    release();
}

//===================================================================================
//===================================================================================
// Ends the streams of a decoder without buffers and frees them. Pictures on the display keep theirs.
void LinuxH264Decoder::release()
{
    {
        std::lock_guard<std::mutex> lock(m_pictures->mutex);
        m_pictures->streaming = false;
        m_pictures->buffers.clear();
    }
    for (int side : {V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE})
    {
        control(m_fd, VIDIOC_STREAMOFF, &side);
        const bool stream = side == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        if (stream)
        {
            for (const StreamBuffer& buffer : m_streams)
            {
                munmap(buffer.data, buffer.size);
            }
        }
        v4l2_requestbuffers none = {};
        none.type = static_cast<uint32_t>(side);
        none.memory = stream ? V4L2_MEMORY_MMAP : V4L2_MEMORY_DMABUF;
        control(m_fd, VIDIOC_REQBUFS, &none);
    }
    m_streams.clear();
    m_free_streams.clear();
    m_pictures.reset();
    m_keyframe.clear();
}

}

//===================================================================================
//===================================================================================
// Looks for the device once.
std::unique_ptr<IH264Decoder> createLinuxH264Decoder()
{
    static const std::string path = v4l2::findCodec(V4L2_PIX_FMT_H264, V4L2_PIX_FMT_NV12, "H.264 decoder");
    return path.empty() ? nullptr : std::make_unique<LinuxH264Decoder>(path);
}

}
