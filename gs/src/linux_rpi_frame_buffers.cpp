#include "linux_rpi_frame_buffers.h"

extern "C"
{
#include <libavcodec/avcodec.h>
#if defined(__linux__) && defined(__has_include)
#if __has_include(<libavcodec/rpi_zc.h>)
#include <libavcodec/rpi_zc.h>
#define GS_RPI_VIDEO_DECODER 1
#endif
#endif
}

#ifdef GS_RPI_VIDEO_DECODER
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <mutex>
#include <vector>
#endif

#include "Log.h"

namespace gs::rpi
{

#ifdef GS_RPI_VIDEO_DECODER
namespace
{

// linux/dma-heap.h, which the headers of Raspberry Pi OS Buster do not have.
struct DmaHeapAllocation
{
    uint64_t length;
    uint32_t fd;
    uint32_t fd_flags;
    uint64_t heap_flags;
};
constexpr unsigned long kDmaHeapAllocate = _IOWR('H', 0x0, DmaHeapAllocation);
// The heap of physically contiguous memory, where decoder and display want their buffers.
constexpr const char* kHeaps[] = {"/dev/dma_heap/reserved", "/dev/dma_heap/linux,cma"};
constexpr const char* kDecoderDevice = "/dev/rpivid-hevcmem";

//===================================================================================
//===================================================================================
// Functions of the Raspberry Pi's libvcsm, which gives the address of a buffer as the decoder sees it. FFmpeg is linked
// with this library, so it is always there with the decoder, and the GS needs neither its header nor its directory.
struct Vcsm
{
    int (*init)(int use_cma, int fd) = nullptr;
    unsigned int (*import)(int dmabuf, const char* name) = nullptr;
    void (*free)(unsigned int handle) = nullptr;
    unsigned int (*vc_handle)(unsigned int handle) = nullptr;
    unsigned int (*vc_address)(unsigned int handle) = nullptr;
    bool ready = false;
};

//===================================================================================
//===================================================================================
// Finds the functions once and opens the library for the rest of the run.
const Vcsm& vcsm()
{
    static const Vcsm functions = []
    {
        Vcsm found;
        found.init = reinterpret_cast<decltype(found.init)>(dlsym(RTLD_DEFAULT, "vcsm_init_ex"));
        found.import = reinterpret_cast<decltype(found.import)>(dlsym(RTLD_DEFAULT, "vcsm_import_dmabuf"));
        found.free = reinterpret_cast<decltype(found.free)>(dlsym(RTLD_DEFAULT, "vcsm_free"));
        found.vc_handle = reinterpret_cast<decltype(found.vc_handle)>(dlsym(RTLD_DEFAULT, "vcsm_vc_hdl_from_hdl"));
        found.vc_address = reinterpret_cast<decltype(found.vc_address)>(dlsym(RTLD_DEFAULT, "vcsm_vc_addr_from_hdl"));
        found.ready = found.init && found.import && found.free && found.vc_handle && found.vc_address &&
            found.init(1, -1) == 0;
        return found;
    }();
    return functions;
}

class FrameBuffers;

//===================================================================================
//===================================================================================
// A buffer for one picture, mapped for the CPU.
struct FrameBuffer
{
    int fd = -1;
    uint64_t id = 0;
    size_t size = 0;
    void* pixels = MAP_FAILED;
    unsigned int handle = 0;
    unsigned int vc_handle = 0;
    unsigned int vc_address = 0;
    // Set while the decoder or a picture uses the buffer: the pool lives as long as the last of them.
    std::shared_ptr<FrameBuffers> pool;

    ~FrameBuffer();
};

//===================================================================================
//===================================================================================
// Frees the buffer. The display may still hold on to its memory.
FrameBuffer::~FrameBuffer()
{
    if (handle != 0)
    {
        vcsm().free(handle);
    }
    if (pixels != MAP_FAILED)
    {
        munmap(pixels, size);
    }
    if (fd >= 0)
    {
        close(fd);
    }
}

//===================================================================================
//===================================================================================
// The buffers of a decoder, from a DMA heap of the kernel.
//
// FFmpeg would allocate them itself, from the driver vc_sm_cma. But this driver (Linux 5.10) crashes in the kernel when
// the CPU access to one of its buffers begins or ends while another driver has it too: here the display. The decoder does
// that when it closes, and the process then never ends. Buffers of a DMA heap are only imported there. And
// the CPU can read them through its cache, 5 times faster than without: that is needed for the lens correction.
class FrameBuffers : public std::enable_shared_from_this<FrameBuffers>
{
public:
    ~FrameBuffers();
    bool open();
    FrameBuffer* take(size_t size);
    void giveBack(FrameBuffer* buffer);

private:
    std::unique_ptr<FrameBuffer> allocate(size_t size) const;

    int m_heap = -1;
    std::mutex m_mutex;
    std::vector<std::unique_ptr<FrameBuffer>> m_free;
};

//===================================================================================
//===================================================================================
// Closes the heap.
FrameBuffers::~FrameBuffers()
{
    if (m_heap >= 0)
    {
        close(m_heap);
    }
}

//===================================================================================
//===================================================================================
// Opens the heap.
bool FrameBuffers::open()
{
    for (const char* heap : kHeaps)
    {
        m_heap = ::open(heap, O_RDWR | O_CLOEXEC);
        if (m_heap >= 0)
        {
            return true;
        }
    }
    return false;
}

//===================================================================================
//===================================================================================
// Allocates a buffer and maps it for the CPU and the decoder.
std::unique_ptr<FrameBuffer> FrameBuffers::allocate(size_t size) const
{
    auto buffer = std::make_unique<FrameBuffer>();
    const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    buffer->size = (size + page - 1) / page * page;
    DmaHeapAllocation allocation = {};
    allocation.length = buffer->size;
    allocation.fd_flags = O_RDWR | O_CLOEXEC;
    if (ioctl(m_heap, kDmaHeapAllocate, &allocation) != 0)
    {
        LOGE("Raspberry Pi decoder: no memory for a picture of {} bytes: {}", buffer->size, std::strerror(errno));
        return nullptr;
    }
    buffer->fd = static_cast<int>(allocation.fd);
    struct stat status = {};
    buffer->id = fstat(buffer->fd, &status) == 0 ? static_cast<uint64_t>(status.st_ino) : 0;
    buffer->pixels = mmap(nullptr, buffer->size, PROT_READ | PROT_WRITE, MAP_SHARED, buffer->fd, 0);
    buffer->handle = vcsm().import(buffer->fd, "esp32camfpv");
    buffer->vc_handle = buffer->handle != 0 ? vcsm().vc_handle(buffer->handle) : 0;
    buffer->vc_address = buffer->handle != 0 ? vcsm().vc_address(buffer->handle) : 0;
    if (buffer->pixels == MAP_FAILED || buffer->vc_handle == 0 || buffer->vc_address == 0)
    {
        LOGE("Raspberry Pi decoder: a buffer of {} bytes cannot be shared with it", buffer->size);
        return nullptr;
    }
    return buffer;
}

//===================================================================================
//===================================================================================
// A free buffer, or a new one. Those of another picture size are freed.
FrameBuffer* FrameBuffers::take(size_t size)
{
    std::unique_ptr<FrameBuffer> buffer;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        while (!m_free.empty() && buffer == nullptr)
        {
            buffer = std::move(m_free.back());
            m_free.pop_back();
            if (buffer->size < size || buffer->size > size + (size_t{1} << 17))
            {
                buffer.reset();
            }
        }
    }
    if (buffer == nullptr)
    {
        buffer = allocate(size);
    }
    if (buffer != nullptr)
    {
        buffer->pool = shared_from_this();
    }
    return buffer.release();
}

//===================================================================================
//===================================================================================
// The decoder and the pictures no longer use the buffer.
void FrameBuffers::giveBack(FrameBuffer* buffer)
{
    // Not under the lock: this can be the last reference to the pool itself.
    const std::shared_ptr<FrameBuffers> pool = std::move(buffer->pool);
    std::lock_guard<std::mutex> lock(m_mutex);
    m_free.emplace_back(buffer);
}

const av_rpi_zc_buf_fn_tab_t kBufferFunctions = {
    [](void* buffer) { static_cast<FrameBuffer*>(buffer)->pool->giveBack(static_cast<FrameBuffer*>(buffer)); },
    [](void* buffer) { return static_cast<FrameBuffer*>(buffer)->handle; },
    [](void* buffer) { return static_cast<FrameBuffer*>(buffer)->vc_handle; },
    [](void* buffer) { return static_cast<FrameBuffer*>(buffer)->pixels; },
    [](void* buffer) { return static_cast<FrameBuffer*>(buffer)->vc_address; },
};

//===================================================================================
//===================================================================================
// FFmpeg asks for a buffer.
AVBufferRef* allocateForDecoder(void* pool, size_t size, const AVRpiZcFrameGeometry*)
{
    FrameBuffer* buffer = (*static_cast<std::shared_ptr<FrameBuffers>*>(pool))->take(size);
    if (buffer == nullptr)
    {
        return nullptr;
    }
    AVBufferRef* reference = av_rpi_zc_buf(size, 0, buffer, &kBufferFunctions);
    if (reference == nullptr)
    {
        kBufferFunctions.free(buffer);
    }
    return reference;
}

//===================================================================================
//===================================================================================
// The decoder and all its frames are gone.
void releasePool(void* pool)
{
    delete static_cast<std::shared_ptr<FrameBuffers>*>(pool);
}

//===================================================================================
//===================================================================================
// Chooses the hardware for 8-bit video. FFmpeg asks again without it when it cannot be opened, and then the
// CPU decodes.
AVPixelFormat chooseFormat(AVCodecContext* codec, const AVPixelFormat* formats)
{
    for (const AVPixelFormat* format = formats; *format != AV_PIX_FMT_NONE; format++)
    {
        if (*format == AV_PIX_FMT_RPI4_8)
        {
            return *format;
        }
    }
    return avcodec_default_get_format(codec, formats);
}

}

//===================================================================================
//===================================================================================
bool useHardwareDecoder(AVCodecContext* codec)
{
    if (access(kDecoderDevice, R_OK | W_OK) != 0 || !vcsm().ready)
    {
        return false;
    }
    auto buffers = std::make_shared<FrameBuffers>();
    if (!buffers->open())
    {
        LOGW("Raspberry Pi decoder: the kernel has no DMA heap");
        return false;
    }
    auto pool = std::make_unique<std::shared_ptr<FrameBuffers>>(std::move(buffers));
    if (av_rpi_zc_init2(codec, pool.get(), allocateForDecoder, releasePool) < 0)
    {
        return false;
    }
    pool.release();
    codec->get_format = chooseFormat;
    return true;
}

//===================================================================================
//===================================================================================
bool isHardwareFrame(const AVFrame* frame)
{
    return frame->format == AV_PIX_FMT_RPI4_8;
}

//===================================================================================
//===================================================================================
std::shared_ptr<LinuxDmabufFrame> wrapFrame(AVFrame* frame)
{
    AVFrame* held = av_frame_alloc();
    if (held == nullptr)
    {
        return nullptr;
    }
    av_frame_move_ref(held, frame);
    const std::shared_ptr<void> owner(held, [](void* last)
    {
        AVFrame* released = static_cast<AVFrame*>(last);
        av_frame_free(&released);
    });
    const auto* buffer = static_cast<const FrameBuffer*>(av_rpi_zc_buf_v(held->buf[0]));
    if (buffer == nullptr)
    {
        return nullptr;
    }
    auto picture = std::make_shared<LinuxDmabufFrame>();
    picture->fd = buffer->fd;
    picture->buffer_id = buffer->id;
    picture->width = held->width & ~1;
    picture->height = held->height & ~1;
    picture->plane_offsets[1] = static_cast<uint32_t>(held->data[1] - held->data[0]);
    picture->plane_pitches[0] = static_cast<uint32_t>(picture->width);
    picture->plane_pitches[1] = static_cast<uint32_t>(picture->width);
    // FFmpeg keeps the height of the columns, luma and chroma together, in the last line size.
    picture->column_height = static_cast<uint32_t>(held->linesize[3]);
    picture->pixels = static_cast<const uint8_t*>(buffer->pixels);
    switch (held->colorspace)
    {
    case AVCOL_SPC_BT709:
        picture->color_space = LinuxDmabufFrame::ColorSpace::Bt709;
        break;
    case AVCOL_SPC_BT470BG:
    case AVCOL_SPC_SMPTE170M:
    case AVCOL_SPC_FCC:
        picture->color_space = LinuxDmabufFrame::ColorSpace::Bt601;
        break;
    case AVCOL_SPC_BT2020_NCL:
    case AVCOL_SPC_BT2020_CL:
        picture->color_space = LinuxDmabufFrame::ColorSpace::Bt2020;
        break;
    default:
        // No colour description in the stream: HD video is BT.709 by convention.
        picture->color_space = picture->height >= 720 ? LinuxDmabufFrame::ColorSpace::Bt709 : LinuxDmabufFrame::ColorSpace::Bt601;
        break;
    }
    picture->full_range = held->color_range == AVCOL_RANGE_JPEG;
    picture->owner = owner;
    return picture;
}
#else
//===================================================================================
//===================================================================================
// This FFmpeg is not the one of Raspberry Pi OS.
bool useHardwareDecoder(AVCodecContext*)
{
    return false;
}

//===================================================================================
//===================================================================================
bool isHardwareFrame(const AVFrame*)
{
    return false;
}

//===================================================================================
//===================================================================================
std::shared_ptr<LinuxDmabufFrame> wrapFrame(AVFrame*)
{
    return nullptr;
}
#endif

}
