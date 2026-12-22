#include "linux_kms_video_layer.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#include <SDL2/SDL.h>
#include <drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

extern "C"
{
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
}

// libsdl2-dev depends on the EGL headers. Only types and constants are used: the functions
// are resolved through SDL_GL_GetProcAddress (see gs_linux_video_decoder.cpp).
#define EGL_NO_X11
#define MESA_EGL_NO_X11_HEADERS
#include <EGL/egl.h>
#include <EGL/eglext.h>

#include "../../components/common/Clock.h"
#include "../../components_gs/mcp/gs_mcp_server.h"
#include "Log.h"
#include "gs_latency_trace.h"
#include "gs_video_layout_shared.h"

namespace gs::kms
{

namespace
{

// On screen, committed, being decoded, complete and waiting, and one spare.
constexpr size_t kVideoBuffers = 5;
constexpr size_t kOsdBuffers = 4;
constexpr int kEventTimeoutMs = 100;
constexpr auto kStatsPeriod = std::chrono::seconds(2);
// A decoder buffer's framebuffer is removed after this many frames without use (the decoder
// freed its pool, e.g. for a new resolution). Decoders cycle through ~5-20 buffers.
constexpr uint64_t kDmabufIdleFrames = 120;

using Ms = std::chrono::duration<double, std::milli>;

//===================================================================================
//===================================================================================
// Reads a tuning override in ms from the environment (bench use only).
Clock::duration envMs(const char* name, double default_ms)
{
    const char* value = std::getenv(name);
    const double ms = (value != nullptr && value[0] != 0) ? std::atof(value) : default_ms;
    return std::chrono::duration_cast<Clock::duration>(Ms(ms));
}

//===================================================================================
//===================================================================================
// A plane with the ids of its properties.
struct Plane
{
    uint32_t id = 0;
    std::map<std::string, uint32_t> props;
};

//===================================================================================
//===================================================================================
// One video frame slot: a CPU-mapped (write-combined) RGB scanout buffer, used by JPEG
// video, or a hardware decoder's buffer (dmabuf set). The RGB buffer is only allocated
// once a JPEG frame uses the slot, and stays while decoder buffers pass through it.
struct VideoBuffer
{
    uint32_t handle = 0;
    uint32_t fb = 0;
    uint8_t* map = nullptr;
    size_t size = 0;
    uint32_t pitch = 0;
    int width = 0;
    int height = 0;

    // Decoder frame shown instead of the RGB buffer, and its framebuffer (owned by
    // Impl::dmabuf_fbs). Holding the frame keeps the decoder from writing to its buffer.
    std::shared_ptr<const LinuxDmabufFrame> dmabuf;
    uint32_t dmabuf_fb = 0;

    uint32_t frame_id = 0;
    // All rows written / sent to the display.
    TimePoint complete_tp = {};
    TimePoint commit_tp = {};
};

//===================================================================================
//===================================================================================
// Framebuffer of a hardware decoder's buffer. It holds a reference to the DMA buffer, so the
// buffer's inode (buffer_id) cannot be reused while the entry exists.
struct DmabufFramebuffer
{
    uint64_t buffer_id = 0;
    int width = 0;
    int height = 0;
    uint32_t fb = 0;
    uint64_t last_used = 0;
};

//===================================================================================
//===================================================================================
// GPU render target for the OSD that is scanned out directly.
struct OsdBuffer
{
    uint32_t handle = 0;
    uint32_t fb = 0;
    int prime_fd = -1;
    EGLImageKHR image = EGL_NO_IMAGE_KHR;
    GLuint texture = 0;
    GLuint framebuffer = 0;
    EGLSyncKHR fence = EGL_NO_SYNC_KHR;
};

//===================================================================================
//===================================================================================
// Visible part of a frame and where it goes on the screen, in whole pixels.
struct Placement
{
    int src_x = 0;
    int src_y = 0;
    int src_w = 0;
    int src_h = 0;
    int dst_x = 0;
    int dst_y = 0;
    int dst_w = 0;
    int dst_h = 0;
};

//===================================================================================
//===================================================================================
// Presenter counters of one statistics period.
struct Stats
{
    uint32_t flips = 0;
    uint32_t frames = 0;
    uint32_t dropped = 0;
    uint32_t missed = 0;
    uint32_t failed = 0;
    std::vector<double> last_row_to_display_ms;
};

}

//===================================================================================
//===================================================================================
// State shared by the render thread (OSD), the decoder threads (video rows) and the
// presenter thread. mutex guards everything below it; buffers are written outside the
// lock by the thread that holds them (decode_buffer / osd_rendering).
struct VideoLayer::Impl
{
    int fd = -1;
    uint32_t crtc_id = 0;
    uint32_t vblank_pipe_bits = 0;
    Clock::duration refresh_period{};
    Plane osd_plane;
    Plane video_plane;
    bool video_plane_nv12 = false;
    int display_width = 0;
    int display_height = 0;

    EGLDisplay egl_display = EGL_NO_DISPLAY;
    PFNEGLCREATEIMAGEKHRPROC create_image = nullptr;
    PFNEGLCREATESYNCKHRPROC create_sync = nullptr;
    PFNEGLDESTROYSYNCKHRPROC destroy_sync = nullptr;
    PFNEGLCLIENTWAITSYNCKHRPROC client_wait_sync = nullptr;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_target_texture = nullptr;

    // Commit this long before the vblank. The kernel programs a non-blocking commit from a
    // worker thread, and registers written after the vblank only take effect one later.
    // Radxa: the kernel's memory clock scaling (devfreq dmc) switches in the vblank and holds up
    // a commit meanwhile. At a light load (800x456 camera) it switches ~3 times a second and
    // 2-7% of the flips land one refresh late ("missed" in the KMSLAYER log); with dmc/min_freq
    // at 780 MHz, or at 1280x720 where the clock is steady, almost none do.
    Clock::duration commit_lead = envMs("GS_KMS_LEAD_MS", 2.0);

    std::atomic<bool> ready{false};
    std::atomic<bool> enabled{false};

    std::mutex mutex;
    std::condition_variable cv;
    std::thread thread;
    bool presenting = false;  // the presenter thread is inside its vblank loop
    bool owns_display = false;  // our buffers replaced SDL's; cleared when switched off

    std::array<VideoBuffer, kVideoBuffers> video;
    int decode_buffer = -1;
    int ready_buffer = -1;    // newest complete frame, not shown yet
    int pending_buffer = -1;  // committed, flip not done
    int screen_buffer = -1;
    int hiding_buffer = -1;   // still on screen until the commit that hides it is done
    std::vector<DmabufFramebuffer> dmabuf_fbs;
    uint64_t dmabuf_frames = 0;
    std::atomic<bool> dmabuf_refused{false};
    int copied_rows = 0;      // decoder side only
    int decode_stride = 0;
    bool hide = false;
    bool layout_changed = false;
    VideoLayerLayout layout;

    std::array<OsdBuffer, kOsdBuffers> osd;
    int osd_rendering = -1;
    std::deque<int> osd_queue;
    int osd_pending = -1;
    int osd_screen = -1;

    Stats stats;
    TimePoint stats_start = {};

    bool openDisplay();
    bool findPlanes();
    bool initEgl();
    bool createOsdBuffers();
    bool createVideoBuffer(VideoBuffer& buffer, int width, int height);
    void destroyVideoBuffer(VideoBuffer& buffer);
    int freeSlotLocked() const;
    uint32_t dmabufFramebufferLocked(const LinuxDmabufFrame& frame);
    void releaseDmabufSlotsLocked(std::vector<std::shared_ptr<const LinuxDmabufFrame>>& released);
    void removeUnusedDmabufFramebuffersLocked(uint64_t idle_frames);
    bool queryVblank(bool wait_next, TimePoint& vblank) const;
    Placement place(const VideoBuffer& buffer) const;
    void takeFinishedOsdLocked();
    int commit(int osd_index, int video_index, const Placement& placement, uint32_t flags);
    bool waitFlip(TimePoint& vblank);
    void presenterLoop();
    void presenterThread();
    void reportShownLocked(const VideoBuffer& buffer, TimePoint vblank);
    void logStatsLocked(TimePoint now);
};

//===================================================================================
//===================================================================================
// Finds SDL's open DRM device (only its file description is DRM master and may commit)
// and the CRTC it drives. SDL 2.0.14 does not expose the descriptor, so it is looked up
// in /proc/self/fd; that is why init() must run before the GS opens the device itself.
bool VideoLayer::Impl::openDisplay()
{
    DIR* directory = opendir("/proc/self/fd");
    if (directory == nullptr)
    {
        return false;
    }
    while (const dirent* entry = readdir(directory))
    {
        const std::string path = std::string("/proc/self/fd/") + entry->d_name;
        char target[64] = {};
        const ssize_t length = readlink(path.c_str(), target, sizeof(target) - 1);
        if (length > 0 && std::strncmp(target, "/dev/dri/card", 13) == 0)
        {
            fd = std::atoi(entry->d_name);
            break;
        }
    }
    closedir(directory);
    if (fd < 0)
    {
        LOGW("Video layer: SDL's DRM device not found");
        return false;
    }
    if (drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) != 0 ||
        drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1) != 0)
    {
        LOGW("Video layer: the display driver has no atomic modesetting");
        return false;
    }

    drmModeRes* resources = drmModeGetResources(fd);
    if (resources == nullptr)
    {
        return false;
    }
    for (int pipe = 0; pipe < resources->count_crtcs && crtc_id == 0; pipe++)
    {
        drmModeCrtc* crtc = drmModeGetCrtc(fd, resources->crtcs[pipe]);
        if (crtc != nullptr && crtc->mode_valid && crtc->mode.clock > 0)
        {
            crtc_id = crtc->crtc_id;
            refresh_period = std::chrono::duration_cast<Clock::duration>(
                Ms(static_cast<double>(crtc->mode.htotal) * crtc->mode.vtotal / crtc->mode.clock));
            vblank_pipe_bits = pipe == 1
                ? static_cast<uint32_t>(DRM_VBLANK_SECONDARY)
                : (static_cast<uint32_t>(pipe) << DRM_VBLANK_HIGH_CRTC_SHIFT) & DRM_VBLANK_HIGH_CRTC_MASK;
        }
        drmModeFreeCrtc(crtc);
    }
    drmModeFreeResources(resources);
    return crtc_id != 0;
}

//===================================================================================
//===================================================================================
// Picks the planes: the primary plane SDL scans out from becomes the OSD layer, and a free
// overlay plane that takes packed RGB (DRM BGR888 = R, G, B bytes in memory, the JPEG
// decoder's order) on this CRTC becomes the video layer. Both need a zpos property,
// because the video overlay normally lies above the primary plane. NV12 on the video plane
// is optional: without it hardware decoder frames stay on the GPU path.
// Rockchip's Cluster planes list RGB formats too but scale at most 4x and only read
// compressed (AFBC) buffers, hence the check for a linear modifier-free plane by name.
bool VideoLayer::Impl::findPlanes()
{
    drmModePlaneRes* planes = drmModeGetPlaneResources(fd);
    if (planes == nullptr)
    {
        return false;
    }
    for (uint32_t i = 0; i < planes->count_planes; i++)
    {
        drmModePlane* plane = drmModeGetPlane(fd, planes->planes[i]);
        if (plane == nullptr)
        {
            continue;
        }
        bool rgb = false;
        bool argb = false;
        bool nv12 = false;
        for (uint32_t j = 0; j < plane->count_formats; j++)
        {
            rgb = rgb || plane->formats[j] == DRM_FORMAT_BGR888;
            argb = argb || plane->formats[j] == DRM_FORMAT_ARGB8888;
            nv12 = nv12 || plane->formats[j] == DRM_FORMAT_NV12;
        }
        Plane candidate;
        candidate.id = plane->plane_id;
        uint64_t type = DRM_PLANE_TYPE_OVERLAY;
        bool cluster = false;
        drmModeObjectProperties* properties = drmModeObjectGetProperties(fd, plane->plane_id, DRM_MODE_OBJECT_PLANE);
        for (uint32_t j = 0; properties != nullptr && j < properties->count_props; j++)
        {
            drmModePropertyRes* property = drmModeGetProperty(fd, properties->props[j]);
            if (property == nullptr)
            {
                continue;
            }
            candidate.props[property->name] = property->prop_id;
            if (std::strcmp(property->name, "type") == 0)
            {
                type = properties->prop_values[j];
            }
            for (int k = 0; std::strcmp(property->name, "NAME") == 0 && k < property->count_enums; k++)
            {
                cluster = cluster || std::strncmp(property->enums[k].name, "Cluster", 7) == 0;
            }
            drmModeFreeProperty(property);
        }
        drmModeFreeObjectProperties(properties);
        const bool stackable = candidate.props.count("zpos") != 0;
        if (plane->crtc_id == crtc_id && type == DRM_PLANE_TYPE_PRIMARY && argb && stackable)
        {
            osd_plane = candidate;
        }
        else if (video_plane.id == 0 && plane->crtc_id == 0 && type == DRM_PLANE_TYPE_OVERLAY &&
                 rgb && stackable && !cluster)
        {
            video_plane = candidate;
            video_plane_nv12 = nv12;
        }
        drmModeFreePlane(plane);
    }
    drmModeFreePlaneResources(planes);
    if (osd_plane.id == 0 || video_plane.id == 0)
    {
        LOGI("Video layer: not available, no suitable planes (OSD {}, video {})", osd_plane.id, video_plane.id);
        return false;
    }
    return true;
}

//===================================================================================
//===================================================================================
// Resolves the EGL entry points through SDL's loader, so they match SDL's context.
bool VideoLayer::Impl::initEgl()
{
    const auto get_display =
        reinterpret_cast<EGLDisplay (*)()>(SDL_GL_GetProcAddress("eglGetCurrentDisplay"));
    egl_display = get_display != nullptr ? get_display() : EGL_NO_DISPLAY;
    create_image = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(SDL_GL_GetProcAddress("eglCreateImageKHR"));
    create_sync = reinterpret_cast<PFNEGLCREATESYNCKHRPROC>(SDL_GL_GetProcAddress("eglCreateSyncKHR"));
    destroy_sync = reinterpret_cast<PFNEGLDESTROYSYNCKHRPROC>(SDL_GL_GetProcAddress("eglDestroySyncKHR"));
    client_wait_sync = reinterpret_cast<PFNEGLCLIENTWAITSYNCKHRPROC>(SDL_GL_GetProcAddress("eglClientWaitSyncKHR"));
    image_target_texture =
        reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(SDL_GL_GetProcAddress("glEGLImageTargetTexture2DOES"));
    return egl_display != EGL_NO_DISPLAY && create_image != nullptr && create_sync != nullptr &&
           destroy_sync != nullptr && client_wait_sync != nullptr && image_target_texture != nullptr;
}

//===================================================================================
//===================================================================================
// Allocates the OSD buffers as DRM dumb buffers and wraps each as a GL render target.
bool VideoLayer::Impl::createOsdBuffers()
{
    for (OsdBuffer& buffer : osd)
    {
        drm_mode_create_dumb create = {};
        create.width = static_cast<uint32_t>(display_width);
        create.height = static_cast<uint32_t>(display_height);
        create.bpp = 32;
        if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &create) != 0)
        {
            LOGW("Video layer: OSD buffer allocation failed: {}", std::strerror(errno));
            return false;
        }
        buffer.handle = create.handle;
        const uint32_t handles[4] = {create.handle};
        const uint32_t pitches[4] = {create.pitch};
        const uint32_t offsets[4] = {};
        if (drmModeAddFB2(fd, create.width, create.height, DRM_FORMAT_ARGB8888,
                          handles, pitches, offsets, &buffer.fb, 0) != 0 ||
            drmPrimeHandleToFD(fd, create.handle, DRM_CLOEXEC | DRM_RDWR, &buffer.prime_fd) != 0)
        {
            LOGW("Video layer: OSD framebuffer setup failed: {}", std::strerror(errno));
            return false;
        }
        const EGLint attributes[] = {
            EGL_WIDTH, display_width,
            EGL_HEIGHT, display_height,
            EGL_LINUX_DRM_FOURCC_EXT, static_cast<EGLint>(DRM_FORMAT_ARGB8888),
            EGL_DMA_BUF_PLANE0_FD_EXT, buffer.prime_fd,
            EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
            EGL_DMA_BUF_PLANE0_PITCH_EXT, static_cast<EGLint>(create.pitch),
            EGL_NONE,
        };
        buffer.image = create_image(egl_display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attributes);
        if (buffer.image == EGL_NO_IMAGE_KHR)
        {
            LOGW("Video layer: the GPU cannot import the OSD buffer");
            return false;
        }
        glGenTextures(1, &buffer.texture);
        glBindTexture(GL_TEXTURE_2D, buffer.texture);
        image_target_texture(GL_TEXTURE_2D, buffer.image);
        glGenFramebuffers(1, &buffer.framebuffer);
        glBindFramebuffer(GL_FRAMEBUFFER, buffer.framebuffer);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, buffer.texture, 0);
        const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glBindTexture(GL_TEXTURE_2D, 0);
        if (status != GL_FRAMEBUFFER_COMPLETE)
        {
            LOGW("Video layer: the GPU cannot render into the OSD buffer ({:#x})", status);
            return false;
        }
    }
    return true;
}

//===================================================================================
//===================================================================================
// Frees a video buffer that is not on screen.
void VideoLayer::Impl::destroyVideoBuffer(VideoBuffer& buffer)
{
    if (buffer.map != nullptr)
    {
        munmap(buffer.map, buffer.size);
    }
    if (buffer.fb != 0)
    {
        drmModeRmFB(fd, buffer.fb);
    }
    if (buffer.handle != 0)
    {
        drm_mode_destroy_dumb destroy = {};
        destroy.handle = buffer.handle;
        drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
    }
    buffer = VideoBuffer{};
}

//===================================================================================
//===================================================================================
// Allocates and maps an RGB888 scanout buffer.
bool VideoLayer::Impl::createVideoBuffer(VideoBuffer& buffer, int width, int height)
{
    drm_mode_create_dumb create = {};
    create.width = static_cast<uint32_t>(width);
    create.height = static_cast<uint32_t>(height);
    create.bpp = 24;
    if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &create) != 0)
    {
        LOGE("Video layer: {}x{} buffer allocation failed: {}", width, height, std::strerror(errno));
        return false;
    }
    buffer.handle = create.handle;
    buffer.pitch = create.pitch;
    buffer.size = create.size;
    buffer.width = width;
    buffer.height = height;
    const uint32_t handles[4] = {create.handle};
    const uint32_t pitches[4] = {create.pitch};
    const uint32_t offsets[4] = {};
    drm_mode_map_dumb map = {};
    map.handle = create.handle;
    if (drmModeAddFB2(fd, create.width, create.height, DRM_FORMAT_BGR888,
                      handles, pitches, offsets, &buffer.fb, 0) != 0 ||
        drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map) != 0)
    {
        LOGE("Video layer: {}x{} framebuffer setup failed: {}", width, height, std::strerror(errno));
        destroyVideoBuffer(buffer);
        return false;
    }
    void* address = mmap(nullptr, buffer.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, static_cast<off_t>(map.offset));
    if (address == MAP_FAILED)
    {
        LOGE("Video layer: mapping a {}x{} buffer failed: {}", width, height, std::strerror(errno));
        destroyVideoBuffer(buffer);
        return false;
    }
    buffer.map = static_cast<uint8_t*>(address);
    return true;
}

//===================================================================================
//===================================================================================
// A slot that is neither on screen nor on its way there, or -1.
int VideoLayer::Impl::freeSlotLocked() const
{
    for (int i = 0; i < static_cast<int>(kVideoBuffers); i++)
    {
        if (i != ready_buffer && i != pending_buffer && i != screen_buffer && i != hiding_buffer &&
            i != decode_buffer)
        {
            return i;
        }
    }
    return -1;
}

//===================================================================================
//===================================================================================
// The framebuffer of a decoder buffer, created the first time the buffer is seen: a decoder
// reuses a fixed set of buffers. Returns 0 when the display driver refuses it.
uint32_t VideoLayer::Impl::dmabufFramebufferLocked(const LinuxDmabufFrame& frame)
{
    for (DmabufFramebuffer& entry : dmabuf_fbs)
    {
        if (entry.buffer_id == frame.buffer_id && entry.width == frame.width && entry.height == frame.height)
        {
            entry.last_used = dmabuf_frames;
            return entry.fb;
        }
    }
    uint32_t handle = 0;
    if (drmPrimeFDToHandle(fd, frame.fd, &handle) != 0)
    {
        LOGE("Video layer: the display cannot import a decoder buffer: {}", std::strerror(errno));
        return 0;
    }
    const uint32_t handles[4] = {handle, handle};
    const uint32_t pitches[4] = {frame.plane_pitches[0], frame.plane_pitches[1]};
    const uint32_t offsets[4] = {frame.plane_offsets[0], frame.plane_offsets[1]};
    DmabufFramebuffer entry;
    const int result = drmModeAddFB2(fd, static_cast<uint32_t>(frame.width), static_cast<uint32_t>(frame.height),
                                     frame.drm_format, handles, pitches, offsets, &entry.fb, 0);
    const int error = errno;
    // The framebuffer keeps the buffer; the handle is not needed any more.
    drm_gem_close close_handle = {};
    close_handle.handle = handle;
    drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &close_handle);
    if (result != 0)
    {
        LOGE("Video layer: no framebuffer for a {}x{} decoder buffer (pitch {}, UV offset {}): {}",
             frame.width, frame.height, pitches[0], offsets[1], std::strerror(error));
        return 0;
    }
    if (dmabuf_fbs.empty())
    {
        LOGI("Video layer: shows decoder buffers {}x{} pitch {}", frame.width, frame.height, pitches[0]);
    }
    entry.buffer_id = frame.buffer_id;
    entry.width = frame.width;
    entry.height = frame.height;
    entry.last_used = dmabuf_frames;
    dmabuf_fbs.push_back(entry);
    return entry.fb;
}

//===================================================================================
//===================================================================================
// Takes the decoder frames out of all slots that are off screen. The caller drops them after
// unlocking: that hands the buffers back to the decoder.
void VideoLayer::Impl::releaseDmabufSlotsLocked(std::vector<std::shared_ptr<const LinuxDmabufFrame>>& released)
{
    for (int i = 0; i < static_cast<int>(kVideoBuffers); i++)
    {
        VideoBuffer& buffer = video[static_cast<size_t>(i)];
        if (buffer.dmabuf && i != ready_buffer && i != pending_buffer && i != screen_buffer && i != hiding_buffer)
        {
            released.push_back(std::move(buffer.dmabuf));
            buffer.dmabuf.reset();
            buffer.dmabuf_fb = 0;
        }
    }
}

//===================================================================================
//===================================================================================
// Removes framebuffers unused for more than idle_frames frames, which lets the decoder's
// memory go. Never one a slot still refers to: removing the framebuffer on screen would
// switch its plane off.
void VideoLayer::Impl::removeUnusedDmabufFramebuffersLocked(uint64_t idle_frames)
{
    for (auto it = dmabuf_fbs.begin(); it != dmabuf_fbs.end();)
    {
        const bool used = std::any_of(video.begin(), video.end(), [&it](const VideoBuffer& buffer)
        {
            return buffer.dmabuf && buffer.dmabuf_fb == it->fb;
        });
        if (used || dmabuf_frames - it->last_used < idle_frames)
        {
            ++it;
            continue;
        }
        drmModeRmFB(fd, it->fb);
        it = dmabuf_fbs.erase(it);
    }
}

//===================================================================================
//===================================================================================
// Reads the time of the last vblank, or waits for the next one.
bool VideoLayer::Impl::queryVblank(bool wait_next, TimePoint& vblank) const
{
    drmVBlank request = {};
    request.request.type = static_cast<drmVBlankSeqType>(DRM_VBLANK_RELATIVE | vblank_pipe_bits);
    request.request.sequence = wait_next ? 1 : 0;
    if (drmWaitVBlank(fd, &request) != 0)
    {
        return false;
    }
    vblank = TimePoint(std::chrono::seconds(request.reply.tval_sec) +
                       std::chrono::microseconds(request.reply.tval_usec));
    return true;
}

//===================================================================================
//===================================================================================
// Where a frame goes on the screen: the same letterbox, zoom and 800x456 -> 800x450 row
// trim as the GPU path (PI_HAL drawVideoInViewport), clipped to the screen because a plane
// cannot start outside it.
Placement VideoLayer::Impl::place(const VideoBuffer& buffer) const
{
    const int frame_width = buffer.dmabuf ? buffer.dmabuf->width : buffer.width;
    const int frame_height = buffer.dmabuf ? buffer.dmabuf->height : buffer.height;
    const float frame_aspect = static_cast<float>(frame_width) / static_cast<float>(frame_height);
    const float video_aspect = frame_aspect > 1.4f ? 16.0f / 9.0f : 4.0f / 3.0f;
    const gs::render::RectI rect = gs::render::buildLetterboxedRect(
        0, 0, display_width, display_height, video_aspect, layout.screen_aspect);
    const float center_x = static_cast<float>(rect.x1 + rect.x2) * 0.5f;
    const float center_y = static_cast<float>(rect.y1 + rect.y2) * 0.5f;
    const float width = static_cast<float>(rect.x2 - rect.x1) * layout.zoom;
    const float height = static_cast<float>(rect.y2 - rect.y1) * layout.zoom;
    const float left = center_x - width * 0.5f;
    const float top = center_y - height * 0.5f;

    const gs::render::DisplayFrameWindow window =
        gs::render::getDisplayFrameWindow(frame_width, frame_height);
    const float window_top = std::round(window.v_top * static_cast<float>(frame_height));
    const float window_height = static_cast<float>(window.visible_height);

    Placement p;
    p.dst_x = std::max(0, static_cast<int>(std::lround(left)));
    p.dst_y = std::max(0, static_cast<int>(std::lround(top)));
    p.dst_w = std::min(display_width, static_cast<int>(std::lround(left + width))) - p.dst_x;
    p.dst_h = std::min(display_height, static_cast<int>(std::lround(top + height))) - p.dst_y;
    const float scale_x = static_cast<float>(frame_width) / width;
    const float scale_y = window_height / height;
    p.src_x = std::max(0, static_cast<int>(std::lround((static_cast<float>(p.dst_x) - left) * scale_x)));
    p.src_y = static_cast<int>(window_top) +
              std::max(0, static_cast<int>(std::lround((static_cast<float>(p.dst_y) - top) * scale_y)));
    p.src_w = std::min(frame_width - p.src_x,
                       static_cast<int>(std::lround(static_cast<float>(p.dst_w) * scale_x)));
    p.src_h = std::min(static_cast<int>(window_top + window_height) - p.src_y,
                       static_cast<int>(std::lround(static_cast<float>(p.dst_h) * scale_y)));
    if (buffer.dmabuf)
    {
        // 4:2:0 chroma covers 2x2 pixels: the driver refuses a YUV source at an odd position.
        p.src_x &= ~1;
        p.src_y &= ~1;
        p.src_w &= ~1;
        p.src_h &= ~1;
    }
    return p;
}

//===================================================================================
//===================================================================================
// Reports a shown frame to the latency trace and the layer statistics.
void VideoLayer::Impl::reportShownLocked(const VideoBuffer& buffer, TimePoint vblank)
{
    gs::latency::markRenderStart(buffer.frame_id, buffer.commit_tp);
    gs::latency::markRenderEnd(buffer.frame_id, buffer.commit_tp);
    gs::latency::markDisplayed(buffer.frame_id, buffer.commit_tp, vblank);
    if (buffer.dmabuf)
    {
        gs::mcp::noteExternalVideoFrameShown();
    }
    stats.last_row_to_display_ms.push_back(Ms(vblank - buffer.complete_tp).count());
}

//===================================================================================
//===================================================================================
// Moves the newest OSD the GPU has finished to the front of the queue and drops older ones.
void VideoLayer::Impl::takeFinishedOsdLocked()
{
    int finished = -1;
    for (size_t i = 0; i < osd_queue.size(); i++)
    {
        const OsdBuffer& buffer = osd[static_cast<size_t>(osd_queue[i])];
        if (buffer.fence == EGL_NO_SYNC_KHR ||
            client_wait_sync(egl_display, buffer.fence, 0, 0) == EGL_CONDITION_SATISFIED_KHR)
        {
            finished = static_cast<int>(i);
        }
    }
    for (int i = 0; i <= finished; i++)
    {
        OsdBuffer& buffer = osd[static_cast<size_t>(osd_queue.front())];
        if (buffer.fence != EGL_NO_SYNC_KHR)
        {
            destroy_sync(egl_display, buffer.fence);
            buffer.fence = EGL_NO_SYNC_KHR;
        }
        if (i == finished)
        {
            osd_pending = osd_queue.front();
        }
        osd_queue.pop_front();
    }
}

//===================================================================================
//===================================================================================
// Rockchip's COLOR_SPACE plane property (a V4L2 colorspace number) for a decoder frame's YUV
// to RGB conversion. The plane has full range only for BT.601 (JPEG); see supportsDmabuf().
static uint64_t planeColorSpace(const LinuxDmabufFrame& frame)
{
    constexpr uint64_t kV4l2Smpte170m = 1;
    constexpr uint64_t kV4l2Rec709 = 3;
    constexpr uint64_t kV4l2Jpeg = 7;
    constexpr uint64_t kV4l2Bt2020 = 10;
    switch (frame.color_space)
    {
    case LinuxDmabufFrame::ColorSpace::Bt601: return frame.full_range ? kV4l2Jpeg : kV4l2Smpte170m;
    case LinuxDmabufFrame::ColorSpace::Bt2020: return kV4l2Bt2020;
    case LinuxDmabufFrame::ColorSpace::Bt709: break;
    }
    return kV4l2Rec709;
}

//===================================================================================
//===================================================================================
// Commits both planes. A negative video_index turns the video plane off.
int VideoLayer::Impl::commit(int osd_index, int video_index, const Placement& placement, uint32_t flags)
{
    drmModeAtomicReq* request = drmModeAtomicAlloc();
    if (request == nullptr)
    {
        return -ENOMEM;
    }
    const auto set = [request](const Plane& plane, const char* name, uint64_t value)
    {
        const auto property = plane.props.find(name);
        if (property != plane.props.end())
        {
            drmModeAtomicAddProperty(request, plane.id, property->second, value);
        }
    };
    if (osd_index >= 0)
    {
        set(osd_plane, "FB_ID", osd[static_cast<size_t>(osd_index)].fb);
        set(osd_plane, "CRTC_ID", crtc_id);
        set(osd_plane, "CRTC_X", 0);
        set(osd_plane, "CRTC_Y", 0);
        set(osd_plane, "CRTC_W", static_cast<uint64_t>(display_width));
        set(osd_plane, "CRTC_H", static_cast<uint64_t>(display_height));
        set(osd_plane, "SRC_X", 0);
        set(osd_plane, "SRC_Y", 0);
        set(osd_plane, "SRC_W", static_cast<uint64_t>(display_width) << 16);
        set(osd_plane, "SRC_H", static_cast<uint64_t>(display_height) << 16);
        set(osd_plane, "zpos", 1);
    }
    if (video_index >= 0)
    {
        const VideoBuffer& buffer = video[static_cast<size_t>(video_index)];
        set(video_plane, "FB_ID", buffer.dmabuf ? buffer.dmabuf_fb : buffer.fb);
        set(video_plane, "COLOR_SPACE", buffer.dmabuf ? planeColorSpace(*buffer.dmabuf) : 0);
        set(video_plane, "CRTC_ID", crtc_id);
        set(video_plane, "CRTC_X", static_cast<uint64_t>(placement.dst_x));
        set(video_plane, "CRTC_Y", static_cast<uint64_t>(placement.dst_y));
        set(video_plane, "CRTC_W", static_cast<uint64_t>(placement.dst_w));
        set(video_plane, "CRTC_H", static_cast<uint64_t>(placement.dst_h));
        set(video_plane, "SRC_X", static_cast<uint64_t>(placement.src_x) << 16);
        set(video_plane, "SRC_Y", static_cast<uint64_t>(placement.src_y) << 16);
        set(video_plane, "SRC_W", static_cast<uint64_t>(placement.src_w) << 16);
        set(video_plane, "SRC_H", static_cast<uint64_t>(placement.src_h) << 16);
        set(video_plane, "zpos", 0);
    }
    else
    {
        set(video_plane, "FB_ID", 0);
        set(video_plane, "CRTC_ID", 0);
    }
    const int result = drmModeAtomicCommit(fd, request, flags, this) == 0 ? 0 : -errno;
    drmModeAtomicFree(request);
    return result;
}

//===================================================================================
//===================================================================================
// Waits for the flip event of our last commit and returns its vblank time.
bool VideoLayer::Impl::waitFlip(TimePoint& vblank)
{
    const TimePoint deadline = Clock::now() + std::chrono::milliseconds(kEventTimeoutMs);
    while (true)
    {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
        pollfd descriptor = {fd, POLLIN, 0};
        if (left <= 0 || poll(&descriptor, 1, static_cast<int>(left)) <= 0)
        {
            return false;
        }
        alignas(drm_event_vblank) char data[1024];
        const ssize_t length = read(fd, data, sizeof(data));
        for (ssize_t offset = 0; offset + static_cast<ssize_t>(sizeof(drm_event)) <= length;)
        {
            const drm_event* event = reinterpret_cast<const drm_event*>(data + offset);
            if (event->type == DRM_EVENT_FLIP_COMPLETE)
            {
                const drm_event_vblank* flip = reinterpret_cast<const drm_event_vblank*>(event);
                if (flip->user_data == reinterpret_cast<uintptr_t>(this))
                {
                    vblank = TimePoint(std::chrono::seconds(flip->tv_sec) + std::chrono::microseconds(flip->tv_usec));
                    return true;
                }
            }
            offset += event->length;
        }
    }
}

//===================================================================================
//===================================================================================
// Logs and resets the counters every kStatsPeriod.
void VideoLayer::Impl::logStatsLocked(TimePoint now)
{
    if (now - stats_start < kStatsPeriod)
    {
        return;
    }
    std::vector<double>& delays = stats.last_row_to_display_ms;
    std::sort(delays.begin(), delays.end());
    const auto quantile = [&delays](double q)
    {
        return delays.empty() ? 0.0 : delays[static_cast<size_t>(q * static_cast<double>(delays.size() - 1) + 0.5)];
    };
    LOGI("KMSLAYER {:.1f}s frames={} dropped={} flips={} missed={} failed={} | "
         "last row>display {:.1f}/{:.1f}/{:.1f}",
         Ms(now - stats_start).count() / 1000.0,
         stats.frames, stats.dropped,
         stats.flips, stats.missed, stats.failed,
         quantile(0.5), quantile(0.95), quantile(1.0));
    stats = Stats{};
    stats_start = now;
}

//===================================================================================
//===================================================================================
// Presents until the layer is switched off: once per refresh, commit_lead before the vblank,
// commits the newest complete video frame and OSD if either changed.
//
// Showing a frame that is still arriving was tried and removed: the display reads a frame
// in 16.7 ms while it takes ~31 ms to arrive at 30 fps, so scanout can start before the last
// rows are in. It gained 3-4 ms over complete frames, but one late packet holds rows back by
// up to ~8 ms without warning, and no safety margin kept frames from tearing (one torn frame
// per 30-40 s on a clean bench link).
void VideoLayer::Impl::presenterLoop()
{
    TimePoint last_vblank{};
    if (!queryVblank(true, last_vblank))
    {
        last_vblank = Clock::now();
    }
    while (enabled.load())
    {
        TimePoint now = Clock::now();
        TimePoint target = last_vblank + refresh_period;
        while (target - commit_lead <= now)
        {
            target += refresh_period;
        }
        std::this_thread::sleep_until(target - commit_lead);
        now = Clock::now();

        int next_video = -1;
        int next_osd = -1;
        bool changed = false;
        Placement placement;
        // Decoder frames that left the screen; dropped outside the lock.
        std::vector<std::shared_ptr<const LinuxDmabufFrame>> released;
        {
            std::lock_guard<std::mutex> lock(mutex);
            logStatsLocked(now);
            takeFinishedOsdLocked();
            next_osd = osd_pending >= 0 ? osd_pending : osd_screen;
            changed = osd_pending >= 0 || layout_changed || hide;
            if (hide)
            {
                hide = false;
                hiding_buffer = screen_buffer;
                screen_buffer = -1;
            }
            next_video = screen_buffer;
            if (ready_buffer >= 0)
            {
                next_video = ready_buffer;
                ready_buffer = -1;
            }
            if (next_video >= 0)
            {
                VideoBuffer& buffer = video[static_cast<size_t>(next_video)];
                if (next_video != screen_buffer)
                {
                    changed = true;
                    pending_buffer = next_video;
                    buffer.commit_tp = now;
                }
                placement = place(buffer);
            }
            layout_changed = false;
        }
        if (!changed || next_osd < 0)
        {
            TimePoint vblank{};
            if (queryVblank(false, vblank) && now - vblank < 3 * refresh_period)
            {
                last_vblank = vblank;
            }
            else
            {
                last_vblank = target - refresh_period;
            }
            // The commit time just passed; do not decide twice for one vblank.
            std::this_thread::sleep_until(target);
            continue;
        }

        const int result = commit(next_osd, next_video, placement,
                                  DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT);
        TimePoint vblank = target;
        const bool flipped = result == 0 && waitFlip(vblank);

        std::lock_guard<std::mutex> lock(mutex);
        if (result != 0)
        {
            // Nothing changed on screen: keep a complete frame and the OSD for the next vblank.
            stats.failed++;
            if (pending_buffer >= 0)
            {
                if (ready_buffer < 0)
                {
                    ready_buffer = pending_buffer;
                }
                pending_buffer = -1;
            }
            if (hiding_buffer >= 0)
            {
                screen_buffer = hiding_buffer;
                hiding_buffer = -1;
                hide = true;
            }
            last_vblank = target;
            if (result == -EINVAL || result == -EACCES)
            {
                LOGE("Video layer: commit failed ({}), using the GPU path: video {}x{}+{}+{} -> {}x{}+{}+{}",
                     std::strerror(-result),
                     placement.src_w, placement.src_h, placement.src_x, placement.src_y,
                     placement.dst_w, placement.dst_h, placement.dst_x, placement.dst_y);
                ready.store(false);
                enabled.store(false);
            }
            continue;
        }
        if (!flipped)
        {
            LOGW("Video layer: no flip event for a commit");
        }
        stats.flips++;
        if (vblank - target > refresh_period / 2)
        {
            stats.missed++;
        }
        last_vblank = vblank;
        if (pending_buffer >= 0)
        {
            stats.frames++;
            reportShownLocked(video[static_cast<size_t>(pending_buffer)], vblank);
            screen_buffer = pending_buffer;
            pending_buffer = -1;
        }
        const bool hidden = hiding_buffer >= 0;
        hiding_buffer = -1;
        releaseDmabufSlotsLocked(released);
        if (hidden)
        {
            // The stream ended or changed: do not hold on to the decoder's memory.
            removeUnusedDmabufFramebuffersLocked(0);
        }
        if (osd_pending >= 0)
        {
            osd_screen = osd_pending;
            osd_pending = -1;
        }
    }
}

//===================================================================================
//===================================================================================
// Presenter thread: runs presenterLoop while the layer is on. Real-time priority, because
// waking a few ms late misses the vblank; the loop itself does almost no work.
void VideoLayer::Impl::presenterThread()
{
    pthread_setname_np(pthread_self(), "gs-kms");
    sched_param parameters = {};
    parameters.sched_priority = 20;
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &parameters) != 0)
    {
        LOGW("Video layer: no real-time priority for the presenter thread");
    }
    std::unique_lock<std::mutex> lock(mutex);
    while (true)
    {
        cv.wait(lock, [this] { return enabled.load(); });
        presenting = true;
        stats = Stats{};
        stats_start = Clock::now();
        lock.unlock();
        presenterLoop();
        lock.lock();
        presenting = false;
        cv.notify_all();
    }
}

//===================================================================================
//===================================================================================
VideoLayer::VideoLayer()
    : m_impl(new Impl)
{
}

//===================================================================================
//===================================================================================
VideoLayer::~VideoLayer() = default;

//===================================================================================
//===================================================================================
// Lets SDL set the display mode, finds the planes and prepares the OSD render targets.
bool VideoLayer::init(SDL_Window* window, int display_width, int display_height)
{
    const char* driver = SDL_GetCurrentVideoDriver();
    if (window == nullptr || driver == nullptr || SDL_strcasecmp(driver, "KMSDRM") != 0)
    {
        return false;
    }
    m_impl->display_width = display_width;
    m_impl->display_height = display_height;
    // SDL only sets the window's display mode in its first swap. If the layer took over before
    // that, the console's mode would stay on: started at 1280x720 on a 1920x1080 console, the
    // picture covered only the top left of the screen. openDisplay() reads the refresh period
    // from the CRTC, so the mode has to be set before it too.
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    SDL_GL_SwapWindow(window);
    if (!m_impl->openDisplay() || !m_impl->findPlanes() || !m_impl->initEgl() || !m_impl->createOsdBuffers())
    {
        return false;
    }
    m_impl->ready.store(true);
    LOGI("Video layer: available, OSD on plane {}, video on plane {}, CRTC {}, refresh {:.3f} ms",
         m_impl->osd_plane.id, m_impl->video_plane.id, m_impl->crtc_id, Ms(m_impl->refresh_period).count());
    return true;
}

//===================================================================================
//===================================================================================
bool VideoLayer::active() const
{
    return m_impl->enabled.load();
}

//===================================================================================
//===================================================================================
// Switches the layer on or off. Switching off waits for the presenter to stop and removes
// the video plane; the last OSD stays up until SDL's next swap replaces it.
bool VideoLayer::setEnabled(bool enabled)
{
    Impl& impl = *m_impl;
    enabled = enabled && impl.ready.load();
    std::unique_lock<std::mutex> lock(impl.mutex);
    if (enabled)
    {
        if (!impl.enabled.load())
        {
            impl.owns_display = true;
            LOGI("Video layer: on");
            impl.enabled.store(true);
            if (!impl.thread.joinable())
            {
                impl.thread = std::thread(&Impl::presenterThread, &impl);
            }
            impl.cv.notify_all();
        }
        return true;
    }

    if (!impl.owns_display)
    {
        return false;
    }
    // The presenter may have switched itself off already after a failed commit.
    impl.enabled.store(false);
    impl.cv.wait(lock, [&impl] { return !impl.presenting; });
    const int result = impl.commit(-1, -1, Placement{}, 0);
    LOGI("Video layer: off{}", result == 0 ? "" : " (plane could not be disabled)");
    for (const int index : impl.osd_queue)
    {
        OsdBuffer& buffer = impl.osd[static_cast<size_t>(index)];
        if (buffer.fence != EGL_NO_SYNC_KHR)
        {
            impl.destroy_sync(impl.egl_display, buffer.fence);
            buffer.fence = EGL_NO_SYNC_KHR;
        }
    }
    impl.osd_queue.clear();
    impl.osd_pending = -1;
    impl.osd_screen = -1;
    impl.ready_buffer = -1;
    impl.pending_buffer = -1;
    impl.screen_buffer = -1;
    impl.hiding_buffer = -1;
    std::vector<std::shared_ptr<const LinuxDmabufFrame>> released;
    impl.releaseDmabufSlotsLocked(released);
    impl.removeUnusedDmabufFramebuffersLocked(0);
    impl.owns_display = false;
    lock.unlock();
    return false;
}

//===================================================================================
//===================================================================================
// Picks an OSD buffer that is neither on screen nor committed and binds it for rendering.
// If the GPU is behind, the oldest queued OSD is rendered over: GL keeps the order.
bool VideoLayer::beginOsd()
{
    Impl& impl = *m_impl;
    {
        std::lock_guard<std::mutex> lock(impl.mutex);
        impl.osd_rendering = -1;
        for (int i = 0; i < static_cast<int>(kOsdBuffers); i++)
        {
            if (i != impl.osd_screen && i != impl.osd_pending &&
                std::find(impl.osd_queue.begin(), impl.osd_queue.end(), i) == impl.osd_queue.end())
            {
                impl.osd_rendering = i;
                break;
            }
        }
        if (impl.osd_rendering < 0 && !impl.osd_queue.empty())
        {
            impl.osd_rendering = impl.osd_queue.front();
            impl.osd_queue.pop_front();
            OsdBuffer& buffer = impl.osd[static_cast<size_t>(impl.osd_rendering)];
            if (buffer.fence != EGL_NO_SYNC_KHR)
            {
                impl.destroy_sync(impl.egl_display, buffer.fence);
                buffer.fence = EGL_NO_SYNC_KHR;
            }
        }
        if (impl.osd_rendering < 0)
        {
            return false;
        }
    }
    glBindFramebuffer(GL_FRAMEBUFFER, impl.osd[static_cast<size_t>(impl.osd_rendering)].framebuffer);
    return true;
}

//===================================================================================
//===================================================================================
// Submits the OSD rendered since beginOsd with a GPU fence, so the presenter never shows
// a half-drawn one.
void VideoLayer::endOsd(const VideoLayerLayout& layout)
{
    Impl& impl = *m_impl;
    const EGLint attributes[] = {EGL_NONE};
    const EGLSyncKHR fence = impl.create_sync(impl.egl_display, EGL_SYNC_FENCE_KHR, attributes);
    glFlush();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    std::lock_guard<std::mutex> lock(impl.mutex);
    impl.osd[static_cast<size_t>(impl.osd_rendering)].fence = fence;
    impl.osd_queue.push_back(impl.osd_rendering);
    impl.osd_rendering = -1;
    if (!(impl.layout == layout))
    {
        impl.layout = layout;
        impl.layout_changed = true;
    }
}

//===================================================================================
//===================================================================================
void VideoLayer::hideVideo()
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    m_impl->ready_buffer = -1;
    m_impl->hide = true;
}

//===================================================================================
//===================================================================================
// Takes a free scanout buffer for a new frame.
bool VideoLayer::beginFrame(uint32_t frame_id, int width, int height, int stride)
{
    Impl& impl = *m_impl;
    if (!active())
    {
        return false;
    }
    int index = -1;
    {
        std::lock_guard<std::mutex> lock(impl.mutex);
        index = impl.freeSlotLocked();
    }
    if (index < 0)
    {
        return false;
    }
    VideoBuffer& buffer = impl.video[static_cast<size_t>(index)];
    if (buffer.width != width || buffer.height != height)
    {
        impl.destroyVideoBuffer(buffer);
        if (!impl.createVideoBuffer(buffer, width, height))
        {
            return false;
        }
    }
    std::lock_guard<std::mutex> lock(impl.mutex);
    // A decoder frame dropped by hideVideo() may still sit in the slot.
    buffer.dmabuf.reset();
    buffer.dmabuf_fb = 0;
    buffer.frame_id = frame_id;
    impl.copied_rows = 0;
    impl.decode_stride = stride;
    impl.decode_buffer = index;
    return true;
}

//===================================================================================
//===================================================================================
// Copies newly finished rows to the scanout buffer while the frame still arrives, so only its
// last rows are left to copy when it completes. The decoder does not write there
// directly: the mapping is write-combined, and deblocking and dithering read back their
// rows, which is an order of magnitude slower on uncached memory than this copy.
void VideoLayer::rowsReady(const uint8_t* pixels, int rows)
{
    Impl& impl = *m_impl;
    const int index = impl.decode_buffer;
    if (index < 0)
    {
        return;
    }
    VideoBuffer& buffer = impl.video[static_cast<size_t>(index)];
    rows = std::min(rows, buffer.height);
    for (int row = impl.copied_rows; row < rows; row++)
    {
        std::memcpy(buffer.map + static_cast<size_t>(row) * buffer.pitch,
                    pixels + static_cast<size_t>(row) * static_cast<size_t>(impl.decode_stride),
                    static_cast<size_t>(buffer.width) * 3);
    }
    impl.copied_rows = std::max(impl.copied_rows, rows);
}

//===================================================================================
//===================================================================================
// All rows are in: the frame waits for the next vblank.
void VideoLayer::finishFrame()
{
    Impl& impl = *m_impl;
    std::lock_guard<std::mutex> lock(impl.mutex);
    const int index = impl.decode_buffer;
    if (index < 0)
    {
        return;
    }
    impl.decode_buffer = -1;
    VideoBuffer& buffer = impl.video[static_cast<size_t>(index)];
    if (impl.copied_rows < buffer.height || !active())
    {
        // Incomplete, or switched off while the frame was decoded: do not keep it.
        return;
    }
    // Drain the write-combining buffers before the display may read the rows.
    __sync_synchronize();
    buffer.complete_tp = Clock::now();
    if (impl.ready_buffer >= 0)
    {
        impl.stats.dropped++;
    }
    impl.ready_buffer = index;
}

//===================================================================================
//===================================================================================
// The frame will not be completed (lost packets, decoder reset); its buffer is free again.
void VideoLayer::abortFrame()
{
    Impl& impl = *m_impl;
    std::lock_guard<std::mutex> lock(impl.mutex);
    impl.decode_buffer = -1;
}

//===================================================================================
//===================================================================================
// Full range is only available for BT.601: other full range streams stay on the GPU path.
bool VideoLayer::supportsDmabuf(const LinuxDmabufFrame& frame) const
{
    return m_impl->ready.load() && m_impl->video_plane_nv12 && !m_impl->dmabuf_refused.load() &&
           frame.drm_format == kDrmFormatNv12 &&
           (!frame.full_range || frame.color_space == LinuxDmabufFrame::ColorSpace::Bt601);
}

//===================================================================================
//===================================================================================
// Queues a decoder buffer for the next vblank in place of an older frame still waiting.
bool VideoLayer::showDmabuf(std::shared_ptr<const LinuxDmabufFrame> frame, uint32_t frame_id)
{
    Impl& impl = *m_impl;
    if (!active() || !supportsDmabuf(*frame))
    {
        return false;
    }
    // Dropped after the lock (declared first).
    std::vector<std::shared_ptr<const LinuxDmabufFrame>> released;
    std::lock_guard<std::mutex> lock(impl.mutex);
    impl.dmabuf_frames++;
    const int index = impl.freeSlotLocked();
    if (index < 0 || !active())
    {
        return false;
    }
    const uint32_t fb = impl.dmabufFramebufferLocked(*frame);
    if (fb == 0)
    {
        impl.dmabuf_refused.store(true);
        return false;
    }
    VideoBuffer& buffer = impl.video[static_cast<size_t>(index)];
    buffer.dmabuf = std::move(frame);
    buffer.dmabuf_fb = fb;
    buffer.frame_id = frame_id;
    buffer.complete_tp = Clock::now();
    if (impl.ready_buffer >= 0)
    {
        impl.stats.dropped++;
    }
    impl.ready_buffer = index;
    impl.releaseDmabufSlotsLocked(released);
    impl.removeUnusedDmabufFramebuffersLocked(kDmabufIdleFrames);
    return true;
}

//===================================================================================
//===================================================================================
// Never destroyed: its presenter thread runs until the process ends (exitApp uses _Exit).
VideoLayer& videoLayer()
{
    static VideoLayer* layer = new VideoLayer;
    return *layer;
}

}
