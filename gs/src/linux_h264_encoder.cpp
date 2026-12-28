#include "linux_h264_encoder.h"

#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "Log.h"
#include "gs_nv12_picture.h"
#include "gs_yuv_picture.h"

namespace gs
{

namespace
{

// The driver numbers its devices from 0 on, the ones of the Raspberry Pi 4 are 10 to 16 and 18.
constexpr int kMaxDevices = 64;
// Pictures under way in the encoder: it works on one while the next ones wait.
constexpr int kPictureBuffers = 4;
constexpr int kStreamBuffers = 4;
// It takes 5 ms for a picture, and up to a second with real-time threads on all cores. After this time it is broken.
constexpr int kTimeoutMs = 5000;
// Bits for a pixel. An analog picture has noise that never repeats; the edges stay clean with this.
constexpr double kBitsPerPixel = 0.5;

//===================================================================================
//===================================================================================
// ioctl that goes on after a signal.
int control(int fd, unsigned long request, void* argument)
{
    int result = 0;
    do
    {
        result = ioctl(fd, request, argument);
    } while (result < 0 && errno == EINTR);
    return result;
}

//===================================================================================
//===================================================================================
// Reports whether the device offers a format on one of its two sides.
bool hasFormat(int fd, v4l2_buf_type side, uint32_t format)
{
    v4l2_fmtdesc description = {};
    description.type = side;
    while (control(fd, VIDIOC_ENUM_FMT, &description) == 0)
    {
        if (description.pixelformat == format)
        {
            return true;
        }
        description.index++;
    }
    return false;
}

//===================================================================================
//===================================================================================
// Finds a device that makes H.264 of NV12 pictures; empty without one.
std::string findDevice()
{
    for (int i = 0; i < kMaxDevices; i++)
    {
        const std::string path = "/dev/video" + std::to_string(i);
        const int fd = open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
        {
            continue;
        }
        v4l2_capability capability = {};
        constexpr uint32_t kNeeded = V4L2_CAP_VIDEO_M2M_MPLANE | V4L2_CAP_STREAMING;
        const bool found = control(fd, VIDIOC_QUERYCAP, &capability) == 0 && (capability.device_caps & kNeeded) == kNeeded &&
                           hasFormat(fd, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, V4L2_PIX_FMT_NV12) &&
                           hasFormat(fd, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, V4L2_PIX_FMT_H264);
        close(fd);
        if (found)
        {
            LOGI("H.264 encoder: {} ({})", path, reinterpret_cast<const char*>(capability.card));
            return path;
        }
    }
    return {};
}

//===================================================================================
//===================================================================================
// A memory-to-memory device of V4L2: its "output" side takes the pictures, its "capture" side gives the stream.
//
// The driver of the Raspberry Pi 4 (bcm2835-codec, kernel 5.10) counts a buffer as returned a moment before it is done
// with it. Ending the streams or closing the device in that moment leaves it working with freed memory, and the whole
// computer freezes. With real-time threads on all cores that happened within a minute of starting and stopping. So
// the streams only end when the driver has no buffer any more, see drain(), and the device is opened once and stays
// open. This does not help when the program is killed during a recording; a normal end stops the recording first.
class LinuxH264Encoder final : public IVideoEncoder
{
public:
    explicit LinuxH264Encoder(std::string path) : m_path(std::move(path)) {}
    ~LinuxH264Encoder() override;

    bool open(const Format& format, Output output) override;
    bool encode(const std::shared_ptr<std::vector<uint8_t>>& pixels, bool planes, uint32_t time_90k) override;
    bool finish() override;

private:
    struct Buffer
    {
        uint8_t* data = nullptr;
        size_t size = 0;
    };

    bool configure(const Format& format);
    void setControl(uint32_t id, int32_t value, const char* name);
    bool createBuffers(v4l2_buf_type side, int count, std::vector<Buffer>& buffers);
    bool startStreams();
    bool queue(v4l2_buf_type side, uint32_t index, size_t used, uint32_t time_90k);
    bool queuePicture(uint32_t index, uint32_t time_90k);
    bool takePictureBuffers();
    bool takeStream();
    bool drain();
    void release();

    const std::string m_path;
    int m_fd = -1;
    Format m_format;
    Output m_output;
    // Of a picture in the memory of the encoder.
    size_t m_stride = 0;
    size_t m_rows = 0;
    std::vector<Buffer> m_pictures;
    std::vector<Buffer> m_streams;
    std::vector<uint32_t> m_free_pictures;
    // How many buffers for the stream the driver has.
    size_t m_streams_inside = 0;
    // Pictures that went in and did not come out yet. Each comes in one buffer.
    size_t m_encoding = 0;
    // While it is emptied: the pictures of the recording that are still to come.
    bool m_draining = false;
    size_t m_wanted = 0;
    // It reported an error for a picture.
    bool m_failed = false;
    // It did not end its work and is not used any more.
    bool m_stuck = false;
};

//===================================================================================
//===================================================================================
// Without buffers in the driver, closing is safe.
LinuxH264Encoder::~LinuxH264Encoder()
{
    finish();
    if (m_fd >= 0 && !m_stuck)
    {
        ::close(m_fd);
    }
}

//===================================================================================
//===================================================================================
// Begins a new stream.
bool LinuxH264Encoder::open(const Format& format, Output output)
{
    if (!finish() || m_stuck)
    {
        return false;
    }
    if (m_fd < 0)
    {
        m_fd = ::open(m_path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    }
    if (m_fd < 0)
    {
        LOGE("H.264 encoder: cannot open {}: {}", m_path, std::strerror(errno));
        return false;
    }
    m_format = format;
    m_output = std::move(output);
    if (!configure(format) || !createBuffers(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, kPictureBuffers, m_pictures) ||
        !createBuffers(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, kStreamBuffers, m_streams))
    {
        release();
        return false;
    }
    for (uint32_t i = 0; i < m_pictures.size(); i++)
    {
        m_free_pictures.push_back(i);
    }
    if (!startStreams())
    {
        finish();
        return false;
    }
    return true;
}

//===================================================================================
//===================================================================================
// Gives the driver the buffers for the stream and starts both sides.
bool LinuxH264Encoder::startStreams()
{
    for (int side : {V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE})
    {
        if (control(m_fd, VIDIOC_STREAMON, &side) != 0)
        {
            LOGE("H.264 encoder: does not start: {}", std::strerror(errno));
            return false;
        }
    }
    for (uint32_t i = 0; i < m_streams.size(); i++)
    {
        if (!queue(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, i, 0, 0))
        {
            return false;
        }
        m_streams_inside++;
    }
    return true;
}

//===================================================================================
//===================================================================================
// Sets the formats, the rate and the quality.
bool LinuxH264Encoder::configure(const Format& format)
{
    const uint32_t width = static_cast<uint32_t>(format.width);
    const uint32_t height = static_cast<uint32_t>(format.height);
    // The colours of convertRgbaToNv12(), which the stream tells the player.
    const auto fill = [&](v4l2_format& side, uint32_t pixel_format)
    {
        side.fmt.pix_mp.width = width;
        side.fmt.pix_mp.height = height;
        side.fmt.pix_mp.pixelformat = pixel_format;
        side.fmt.pix_mp.field = V4L2_FIELD_NONE;
        side.fmt.pix_mp.colorspace = V4L2_COLORSPACE_SMPTE170M;
        side.fmt.pix_mp.num_planes = 1;
    };
    v4l2_format stream = {};
    stream.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    fill(stream, V4L2_PIX_FMT_H264);
    // Room for a picture that does not compress at all.
    stream.fmt.pix_mp.plane_fmt[0].sizeimage = width * height * 3 / 2;
    v4l2_format picture = {};
    picture.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    fill(picture, V4L2_PIX_FMT_NV12);
    if (control(m_fd, VIDIOC_S_FMT, &stream) != 0 || control(m_fd, VIDIOC_S_FMT, &picture) != 0)
    {
        LOGE("H.264 encoder: {}x{} refused: {}", width, height, std::strerror(errno));
        return false;
    }
    const v4l2_pix_format_mplane& got = picture.fmt.pix_mp;
    if (got.pixelformat != V4L2_PIX_FMT_NV12 || got.num_planes != 1 || got.width < width || got.height < height)
    {
        LOGE("H.264 encoder: {}x{} not possible, only {}x{}", width, height, got.width, got.height);
        return false;
    }
    m_stride = got.plane_fmt[0].bytesperline;
    m_rows = got.height;
    if (got.width != width || got.height != height)
    {
        // It makes whole macroblocks; the stream says which part is the picture. The Raspberry Pi 4 does not need this, and
        // it must not be set there: the driver keeps it for all later sizes, and then smaller ones do not start.
        v4l2_selection crop = {};
        crop.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
        crop.target = V4L2_SEL_TGT_CROP;
        crop.r.width = width;
        crop.r.height = height;
        if (control(m_fd, VIDIOC_S_SELECTION, &crop) != 0)
        {
            LOGE("H.264 encoder: {}x{} in {}x{} refused: {}", width, height, got.width, got.height, std::strerror(errno));
            return false;
        }
    }
    v4l2_streamparm rate = {};
    rate.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    rate.parm.output.timeperframe.numerator = 1;
    rate.parm.output.timeperframe.denominator = static_cast<uint32_t>(format.fps);
    if (control(m_fd, VIDIOC_S_PARM, &rate) != 0)
    {
        LOGW("H.264 encoder: the frame rate is not set: {}", std::strerror(errno));
    }
    const int32_t bits = static_cast<int32_t>(kBitsPerPixel * format.width * format.height * format.fps);
    setControl(V4L2_CID_MPEG_VIDEO_BITRATE_MODE, V4L2_MPEG_VIDEO_BITRATE_MODE_VBR, "bit rate mode");
    setControl(V4L2_CID_MPEG_VIDEO_BITRATE, bits, "bit rate");
    setControl(V4L2_CID_MPEG_VIDEO_H264_PROFILE, V4L2_MPEG_VIDEO_H264_PROFILE_HIGH, "profile");
    setControl(V4L2_CID_MPEG_VIDEO_H264_LEVEL, V4L2_MPEG_VIDEO_H264_LEVEL_4_0, "level");
    // A keyframe every second: a player can start there.
    setControl(V4L2_CID_MPEG_VIDEO_H264_I_PERIOD, format.fps, "keyframe distance");
    setControl(V4L2_CID_MPEG_VIDEO_REPEAT_SEQ_HEADER, 1, "repeated headers");
    return true;
}

//===================================================================================
//===================================================================================
// Sets a property. Without one the stream is still good, only larger or worse than wanted.
void LinuxH264Encoder::setControl(uint32_t id, int32_t value, const char* name)
{
    v4l2_control setting = {};
    setting.id = id;
    setting.value = value;
    if (control(m_fd, VIDIOC_S_CTRL, &setting) != 0)
    {
        LOGW("H.264 encoder: {} {} refused: {}", name, value, std::strerror(errno));
    }
}

//===================================================================================
//===================================================================================
// Lets the driver make the buffers of a side and maps them.
bool LinuxH264Encoder::createBuffers(v4l2_buf_type side, int count, std::vector<Buffer>& buffers)
{
    v4l2_requestbuffers request = {};
    request.count = static_cast<uint32_t>(count);
    request.type = side;
    request.memory = V4L2_MEMORY_MMAP;
    if (control(m_fd, VIDIOC_REQBUFS, &request) != 0 || request.count == 0)
    {
        LOGE("H.264 encoder: no buffers: {}", std::strerror(errno));
        return false;
    }
    for (uint32_t i = 0; i < request.count; i++)
    {
        v4l2_buffer buffer = {};
        v4l2_plane plane = {};
        buffer.type = side;
        buffer.memory = V4L2_MEMORY_MMAP;
        buffer.index = i;
        buffer.m.planes = &plane;
        buffer.length = 1;
        if (control(m_fd, VIDIOC_QUERYBUF, &buffer) != 0)
        {
            LOGE("H.264 encoder: a buffer is missing: {}", std::strerror(errno));
            return false;
        }
        void* data = mmap(nullptr, plane.length, PROT_READ | PROT_WRITE, MAP_SHARED, m_fd, plane.m.mem_offset);
        if (data == MAP_FAILED)
        {
            LOGE("H.264 encoder: a buffer cannot be mapped: {}", std::strerror(errno));
            return false;
        }
        buffers.push_back({static_cast<uint8_t*>(data), plane.length});
    }
    if (side == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE && buffers[0].size < m_stride * m_rows * 3 / 2)
    {
        LOGE("H.264 encoder: the buffers are too small");
        return false;
    }
    return true;
}

//===================================================================================
//===================================================================================
// Gives a buffer to the encoder. The time goes through it to the stream made of the picture.
bool LinuxH264Encoder::queue(v4l2_buf_type side, uint32_t index, size_t used, uint32_t time_90k)
{
    v4l2_buffer buffer = {};
    v4l2_plane plane = {};
    buffer.type = side;
    buffer.memory = V4L2_MEMORY_MMAP;
    buffer.index = index;
    buffer.field = V4L2_FIELD_NONE;
    buffer.m.planes = &plane;
    buffer.length = 1;
    plane.bytesused = static_cast<uint32_t>(used);
    const uint64_t time_us = (uint64_t{time_90k} * 100 + 4) / 9;
    buffer.timestamp.tv_sec = static_cast<decltype(buffer.timestamp.tv_sec)>(time_us / 1000000);
    buffer.timestamp.tv_usec = static_cast<decltype(buffer.timestamp.tv_usec)>(time_us % 1000000);
    if (control(m_fd, VIDIOC_QBUF, &buffer) != 0)
    {
        LOGE("H.264 encoder: a buffer is refused: {}", std::strerror(errno));
        return false;
    }
    return true;
}

//===================================================================================
//===================================================================================
// Takes back the pictures the encoder is done with.
bool LinuxH264Encoder::takePictureBuffers()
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
        m_free_pictures.push_back(buffer.index);
    }
}

//===================================================================================
//===================================================================================
// Gives a picture to the encoder.
bool LinuxH264Encoder::queuePicture(uint32_t index, uint32_t time_90k)
{
    if (!queue(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, index, m_stride * m_rows * 3 / 2, time_90k))
    {
        m_free_pictures.push_back(index);
        return false;
    }
    m_encoding++;
    return true;
}

//===================================================================================
//===================================================================================
// Passes on what the encoder has made.
bool LinuxH264Encoder::takeStream()
{
    while (m_streams_inside > 0)
    {
        v4l2_buffer buffer = {};
        v4l2_plane plane = {};
        buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        buffer.memory = V4L2_MEMORY_MMAP;
        buffer.m.planes = &plane;
        buffer.length = 1;
        if (control(m_fd, VIDIOC_DQBUF, &buffer) != 0)
        {
            return errno == EAGAIN;
        }
        m_streams_inside--;
        m_encoding -= m_encoding > 0 ? 1 : 0;
        if ((buffer.flags & V4L2_BUF_FLAG_ERROR) != 0)
        {
            LOGE("H.264 encoder: a picture failed");
            m_failed = true;
        }
        else if (plane.bytesused > 0 && (!m_draining || m_wanted > 0))
        {
            const uint64_t time_us = static_cast<uint64_t>(buffer.timestamp.tv_sec) * 1000000 + static_cast<uint64_t>(buffer.timestamp.tv_usec);
            m_output(m_streams[buffer.index].data, plane.bytesused, static_cast<uint32_t>((time_us * 9 + 50) / 100));
        }
        if (m_draining)
        {
            m_wanted -= m_wanted > 0 ? 1 : 0;
            continue;
        }
        if (!queue(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, buffer.index, 0, 0))
        {
            return false;
        }
        m_streams_inside++;
    }
    return true;
}

//===================================================================================
//===================================================================================
// Writes a picture into a buffer of the encoder. Waits only when all of them are under way.
bool LinuxH264Encoder::encode(const std::shared_ptr<std::vector<uint8_t>>& pixels, bool planes, uint32_t time_90k)
{
    if (m_streams.empty() || m_stuck)
    {
        return false;
    }
    while (true)
    {
        if (!takeStream() || !takePictureBuffers() || m_failed)
        {
            return false;
        }
        if (!m_free_pictures.empty())
        {
            break;
        }
        pollfd wait = {m_fd, POLLIN | POLLOUT, 0};
        if (poll(&wait, 1, kTimeoutMs) == 0)
        {
            LOGE("H.264 encoder: no answer");
            return false;
        }
    }
    const uint32_t index = m_free_pictures.back();
    m_free_pictures.pop_back();
    uint8_t* luma = m_pictures[index].data;
    uint8_t* chroma = luma + m_stride * m_rows;
    if (planes)
    {
        copyYuvRows(planesPicture(pixels, m_format.width, m_format.height), 0, m_format.height, YuvChange::toLimitedRange(), luma, chroma, m_stride);
    }
    else
    {
        convertRgbaToNv12(pixels->data(), m_format.width, m_format.height, luma, chroma, m_stride);
    }
    return queuePicture(index, time_90k);
}

//===================================================================================
//===================================================================================
// Waits for the last pictures and ends the stream: some 40 milliseconds.
bool LinuxH264Encoder::finish()
{
    if (m_streams.empty() || m_stuck)
    {
        return true;
    }
    if (!drain())
    {
        LOGE("H.264 encoder: does not end its work, no recording until the ground station starts again");
        m_stuck = true;
        return false;
    }
    const bool complete = !m_failed;
    release();
    return complete;
}

//===================================================================================
//===================================================================================
// Gets all buffers back from the driver. Those for the stream only come back with a picture in them, so the encoder gets
// some more pictures, which are not passed on. False when it does not answer.
bool LinuxH264Encoder::drain()
{
    m_draining = true;
    m_wanted = m_encoding;
    while (takeStream() && takePictureBuffers())
    {
        if (m_streams_inside == 0 && m_free_pictures.size() == m_pictures.size())
        {
            return true;
        }
        while (m_encoding < m_streams_inside && !m_free_pictures.empty())
        {
            const uint32_t index = m_free_pictures.back();
            m_free_pictures.pop_back();
            if (!queuePicture(index, 0))
            {
                return false;
            }
        }
        pollfd wait = {m_fd, static_cast<short>(m_streams_inside > 0 ? POLLIN : POLLOUT), 0};
        if (poll(&wait, 1, kTimeoutMs) == 0)
        {
            return false;
        }
    }
    return false;
}

//===================================================================================
//===================================================================================
// Ends the streams of an encoder without buffers and frees the buffers, so that the next stream can have another size.
void LinuxH264Encoder::release()
{
    for (int side : {V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE})
    {
        control(m_fd, VIDIOC_STREAMOFF, &side);
        std::vector<Buffer>& buffers = side == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE ? m_pictures : m_streams;
        for (const Buffer& buffer : buffers)
        {
            munmap(buffer.data, buffer.size);
        }
        buffers.clear();
        v4l2_requestbuffers none = {};
        none.type = static_cast<uint32_t>(side);
        none.memory = V4L2_MEMORY_MMAP;
        control(m_fd, VIDIOC_REQBUFS, &none);
    }
    m_free_pictures.clear();
    m_streams_inside = 0;
    m_encoding = 0;
    m_draining = false;
    m_wanted = 0;
    m_failed = false;
}

}

//===================================================================================
//===================================================================================
// Looks for the device once.
std::unique_ptr<IVideoEncoder> createLinuxH264Encoder()
{
    std::string path = findDevice();
    return path.empty() ? nullptr : std::make_unique<LinuxH264Encoder>(std::move(path));
}

}
