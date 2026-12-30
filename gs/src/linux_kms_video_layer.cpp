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
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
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
#include "../../components_gs/shared/gs_interrupt_core.h"
#include "Log.h"
#include "gs_display_sync.h"
#include "gs_plane_turns.h"
#include "gs_scanout_halves.h"
#include "gs_latency_trace.h"
#include "gs_lens_correction_cpu.h"
#include "gs_nv12_picture.h"
#include "gs_turned_rows.h"
#include "gs_video_layout_shared.h"
#include "gs_vr_canvas.h"
#include "linux_display_clock.h"

namespace gs::kms
{

namespace
{

// On screen, committed, being decoded, complete and waiting, and one spare.
constexpr size_t kVideoBuffers = 6;
constexpr size_t kOsdBuffers = 4;
constexpr int kEventTimeoutMs = 100;
constexpr auto kStatsPeriod = std::chrono::seconds(2);
// Longest wait for a picture of the GPU path to appear on screen.
constexpr auto kPictureTimeout = std::chrono::milliseconds(200);
// A decoder buffer's framebuffer is removed after this many frames without use (the decoder
// freed its pool, e.g. for a new resolution). Decoders cycle through ~5-20 buffers.
constexpr uint64_t kDmabufIdleFrames = 120;
// Of the buffer with both eyes. 1920x1080 needs it at full size, 1280x720 at 50 % zoom.
constexpr int kMostCanvasWidth = 3840;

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
    bool reflect_y = false;  // can scan a buffer out bottom row first
    bool rotate_180 = false;
    bool columns = false;    // reads NV12 in the columns of the Raspberry Pi's H.265 decoder
};

//===================================================================================
//===================================================================================
// One video frame slot: a CPU-mapped (write-combined) scanout buffer, RGB for JPEG video and
// NV12 for pictures in planes and those of a hardware decoder after the lens correction, or a hardware decoder's
// buffer (dmabuf set). The scanout buffer is only allocated once a frame needs it, and stays
// while decoder buffers pass through the slot.
struct VideoBuffer
{
    uint32_t handle = 0;
    uint32_t fb = 0;
    uint8_t* map = nullptr;
    size_t size = 0;
    uint32_t pitch = 0;
    int width = 0;
    int height = 0;
    bool nv12 = false;

    // VR mode: where the two copies of the picture are. The width above is that of the canvas then.
    gs::render::VrCanvas canvas;
    // The canvas, and its range of the luma, around whose pictures the buffer is black already.
    gs::render::VrCanvas black_around;
    bool black_full_range = false;

    // Decoder frame shown instead of the RGB buffer, and its framebuffer (owned by
    // Impl::dmabuf_fbs). Holding the frame keeps the decoder from writing to its buffer.
    std::shared_ptr<const LinuxDmabufFrame> dmabuf;
    uint32_t dmabuf_fb = 0;

    bool analog = false;
    // The display can keep in step with it: analog and Walksnail Avatar cameras.
    bool steady = false;
    // The pixels are 4:3 and the picture is to be shown as 16:9.
    bool squeezed = false;
    // The picture is written turned by 180 degrees.
    bool turned = false;
    // The plane turns it by 180 degrees.
    bool rotated = false;
    // YUV video: how the plane converts it.
    LinuxDmabufFrame::ColorSpace color_space = LinuxDmabufFrame::ColorSpace::Bt709;
    bool full_range = false;
    uint32_t frame_id = 0;
    // All rows written / sent to the display.
    TimePoint complete_tp = {};
    TimePoint commit_tp = {};

    // The columns of the picture that is copied into it.
    int pictureWidth() const { return canvas.width > 0 ? canvas.frame_width : width; }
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
// GPU render target for the OSD that is scanned out directly. Once the layer presents every
// picture (see setMode) it also takes those of the GPU path, video and OSD in one.
struct OsdBuffer
{
    uint32_t handle = 0;
    uint32_t fb = 0;
    int prime_fd = -1;
    EGLImageKHR image = EGL_NO_IMAGE_KHR;
    GLuint texture = 0;
    GLuint framebuffer = 0;
    EGLSyncKHR fence = EGL_NO_SYNC_KHR;
    // Rendered in GL's orientation (first row = bottom line): the plane mirrors it.
    bool bottom_up = false;
    TimePoint shown_tp = {};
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
    // Changes of the OSD in place, and the longest copy of a half.
    uint32_t osd_copies = 0;
    double osd_copy_ms = 0.0;
};

}

//===================================================================================
//===================================================================================
// State shared by the render thread (OSD), the decoder threads (video rows) and the
// presenter thread. mutex guards everything below it; buffers are written outside the
// lock by the thread that holds them (decode_buffer / analog_buffer / osd_rendering).
struct VideoLayer::Impl
{
    int fd = -1;
    uint32_t crtc_id = 0;
    uint32_t connector_id = 0;
    int connector_type_id = 0;  // 1 for HDMI-A-1
    uint32_t connector_crtc_prop = 0;
    uint32_t crtc_mode_prop = 0;
    uint32_t crtc_active_prop = 0;
    uint32_t vblank_pipe_bits = 0;
    Clock::duration refresh_period{};
    Plane osd_plane;
    Plane video_plane;
    bool video_plane_nv12 = false;
    int display_width = 0;
    int display_height = 0;
    // Modes setMode() can switch to and their timings; the mode in use.
    std::vector<DisplayVideoMode> modes;
    std::vector<drmModeModeInfo> mode_timings;
    // The same modes 0.1 % slower, 59.94 instead of 60 Hz, as NTSC cameras run; clock 0 if not offered.
    std::vector<drmModeModeInfo> slower_timings;
    DisplayVideoMode current_mode;

    // Keeps the display in step with an analog or a Walksnail Avatar camera, see followVideo(). The clock is only open
    // while the display runs at the rate of a camera.
    DisplayClock display_clock;
    std::unique_ptr<gs::display::DisplaySync> display_sync;
    // What the clock has to be changed by for the rate of the camera, in millionths. The sync corrects the rest.
    double camera_ppm = 0.0;
    // When the pictures were complete that another one replaced since the last one shown. The sync has to know them: they
    // are the ones that came too late, and without them it took the pictures for more even than they are.
    std::vector<TimePoint> replaced_tps;
    // The rate of the camera the clock was opened for, or tried to, and that of the camera now received. 0: none.
    double clock_fps = 0.0;
    double steady_fps = 0.0;
    // Auto / Even motion, see setEvenMotion(), and the rate of the live video (0: not known).
    std::atomic<bool> even_motion = {false};
    double video_fps = 0.0;
    gs::display::SpareDelay spare_delay;
    // The display runs in the one of slower_timings.
    bool runs_slower = false;
    // Modes the display refused to Auto, the second value is runs_slower.
    std::vector<std::pair<DisplayVideoMode, bool>> refused;

    EGLDisplay egl_display = EGL_NO_DISPLAY;
    PFNEGLCREATEIMAGEKHRPROC create_image = nullptr;
    PFNEGLDESTROYIMAGEKHRPROC destroy_image = nullptr;
    PFNEGLCREATESYNCKHRPROC create_sync = nullptr;
    PFNEGLDESTROYSYNCKHRPROC destroy_sync = nullptr;
    PFNEGLCLIENTWAITSYNCKHRPROC client_wait_sync = nullptr;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_target_texture = nullptr;

    // Commit this long before the vblank. Registers written after the vblank only take effect one
    // later.
    // Radxa: the kernel's memory clock scaling (devfreq dmc) switches in the vblank and holds up
    // a commit meanwhile. At a light load (800x456 camera) it switches ~3 times a second and
    // 2-7% of the flips land one refresh late ("missed" in the KMSLAYER log); with dmc/min_freq
    // at 780 MHz, or at 1280x720 where the clock is steady, almost none do.
    Clock::duration commit_lead = envMs("GS_KMS_LEAD_MS", 2.0);
    // The firmware display driver of the Raspberry Pi (vc4-fkms-v3d): a commit has only one plane, see PlaneTurns.
    bool one_plane_per_refresh = false;
    // Its lead. A commit that comes too late for the firmware is shown at the next refresh, the driver still reports
    // it as shown in time, and with video at every refresh all following pictures are late as well. The limit is not
    // sharp: with 60 fps video 31% of the pictures were late at 2 ms, 9% at 3 ms, none at 4.5 ms.
    static constexpr double kFirmwareLeadMs = 4.5;

    std::atomic<bool> ready{false};
    std::atomic<bool> enabled{false};  // video goes to its plane
    std::atomic<bool> running{false};  // the presenter commits; like enabled until setMode()
    // Set by the first setMode(): SDL cannot present in the new mode (see there), so the
    // layer presents every picture until the process ends.
    std::atomic<bool> presents_all{false};

    mutable std::mutex mutex;
    std::condition_variable cv;
    std::thread thread;
    bool presenting = false;  // the presenter thread is inside its vblank loop
    bool owns_display = false;  // our buffers replaced SDL's; cleared when switched off

    std::array<VideoBuffer, kVideoBuffers> video;
    int decode_buffer = -1;
    int analog_buffer = -1;   // being filled by analogRowsReady()
    int corrected_buffer = -1;  // being filled by showCorrected()
    int yuv_buffer = -1;      // being filled by showYuv()
    int again_buffer = -1;    // being filled by copyRgbAgain() or copyYuvAgain()
    int ready_buffer = -1;    // complete frame for the next refresh, the newest one unless next_buffer is set
    int next_buffer = -1;     // the one behind it, only with even_motion
    int pending_buffer = -1;  // committed, flip not done
    int screen_buffer = -1;
    int hiding_buffer = -1;   // still on screen until the commit that hides it is done
    std::vector<DmabufFramebuffer> dmabuf_fbs;
    uint64_t dmabuf_frames = 0;
    std::atomic<bool> dmabuf_refused{false};
    std::atomic<bool> image_flip{false};
    int copied_rows = 0;      // decoder side only
    int decode_stride = 0;
    gs::render::LensCorrectionParams lens;  // guarded by mutex
    bool lens_frame = false;  // decoder side only: the frame being decoded goes through lens_corrector
    int analog_rows = 0;      // by the thread that paints analog video, as the next two
    gs::YuvPicture analog_yuv;
    gs::YuvChange analog_change;
    bool hide = false;
    bool layout_changed = false;
    VideoLayerLayout layout;

    std::array<OsdBuffer, kOsdBuffers> osd;
    int osd_rendering = -1;
    std::deque<int> osd_queue;
    int osd_pending = -1;
    int osd_screen = -1;
    uint64_t osd_content = 0;  // of the last submitted OSD, 0: not known
    TimePoint osd_submit_tp = {};
    // Render thread only, see changeOsdInPlace(). The draft is an ordinary texture of the GPU.
    GLuint osd_draft = 0;
    GLuint osd_draft_framebuffer = 0;
    int osd_draft_width = 0;
    int osd_draft_height = 0;
    bool osd_in_place = false;
    double osd_copy_ms = 0.0;  // the last copy of a half
    bool menu_in_use = false;
    std::condition_variable osd_cv;  // osd_screen changed

    Stats stats;
    TimePoint stats_start = {};

    bool openDisplay();
    bool findPlanes();
    bool initEgl();
    void findModes(drmModeRes* resources);
    uint32_t findProperty(uint32_t object_id, uint32_t object_type, const char* name) const;
    bool createOsdBuffers(std::array<OsdBuffer, kOsdBuffers>& buffers, int width, int height);
    void destroyOsdBuffer(OsdBuffer& buffer);
    bool switchDisplay(size_t index, bool slower);
    bool isRefused(const DisplayVideoMode& mode, bool slower) const;
    void forgetPicturesLocked(std::vector<std::shared_ptr<const LinuxDmabufFrame>>& released);
    int commitMode(uint32_t mode_blob, const OsdBuffer& picture, int width, int height, uint32_t flags);
    void submitOsd(bool bottom_up);
    bool canChangeOsdInPlaceLocked() const;
    bool prepareOsdDraft();
    void changeOsdInPlace();
    bool planeReadsColumns(uint64_t formats_blob) const;
    bool createVideoBuffer(VideoBuffer& buffer, int width, int height, bool nv12);
    void destroyVideoBuffer(VideoBuffer& buffer);
    int freeSlotLocked() const;
    gs::render::VrCanvas vrCanvas(const VideoLayerLayout& layout, int width, int height, bool squeezed) const;
    bool takeVideoBuffer(int& holder, int width, int height, bool squeezed, bool nv12, bool full_range, uint32_t frame_id);
    void queueAgain(bool analog);
    void discardUncorrectedLocked(std::vector<std::shared_ptr<const LinuxDmabufFrame>>& released);
    void nv12Thread();
    bool takeYuvBuffer(int& holder, const gs::YuvPicture& picture, uint32_t frame_id);
    bool showCorrected(const LinuxDmabufFrame& frame, uint32_t frame_id, const gs::render::LensCorrectionParams& params,
                       uint32_t discards);
    void queueVideoBufferLocked(int index);
    uint32_t dmabufFramebufferLocked(const LinuxDmabufFrame& frame);
    void releaseDmabufSlotsLocked(std::vector<std::shared_ptr<const LinuxDmabufFrame>>& released);
    void removeUnusedDmabufFramebuffersLocked(uint64_t idle_frames);
    bool queryVblank(bool wait_next, TimePoint& vblank) const;
    Placement place(const VideoBuffer& buffer) const;
    void takeFinishedOsdLocked();
    using ChangedPlanes = gs::display::PlaneTurns::Planes;
    int commit(int osd_index, int video_index, const Placement& placement, uint32_t flags, ChangedPlanes planes);
    bool waitFlip(TimePoint& vblank);
    void presenterLoop();
    void presenterThread();
    void reportShownLocked(const VideoBuffer& buffer, TimePoint vblank);
    size_t currentModeIndex() const;
    void openDisplayClockLocked(double fps);
    void keepInStepLocked(const VideoBuffer& buffer, TimePoint vblank);
    void replaceReadyBufferLocked(int index);
    void dropReadyBufferLocked();
    void logStatsLocked(TimePoint now);

    // Lens correction of decoder buffers, on a thread of its own that always takes the newest one. On the decoder's
    // thread it held up the next pictures: at 120 fps (3.4 ms to decode, 8 ms to correct) a delay once there, like the
    // 100 ms for the table of a new lens, never went away, and the latency was 270 ms.
    std::thread nv12_thread;
    std::condition_variable nv12_cv;
    std::shared_ptr<const LinuxDmabufFrame> nv12_waiting;  // guarded by mutex, as the next two
    uint32_t nv12_waiting_id = 0;
    uint32_t nv12_discards = 0;  // counts up when a picture in work must not be shown any more
    // Only for the thread.
    gs::Nv12LensCorrector nv12_corrector;
    std::unique_ptr<gs::RowWorkers> nv12_workers;
    std::vector<uint8_t> nv12_planes;  // the picture for the VR mode

    // Last member: its threads write to the buffers above, so they are joined first.
    gs::render::CpuLensCorrector lens_corrector;
};

//===================================================================================
//===================================================================================
// Time between two vblanks of a mode.
static Clock::duration refreshPeriod(const drmModeModeInfo& mode)
{
    return std::chrono::duration_cast<Clock::duration>(
        Ms(static_cast<double>(mode.htotal) * mode.vtotal / mode.clock));
}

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
    // The directory is there without this display driver too, the device in it is not.
    if (DIR* firmware_display = opendir("/sys/bus/platform/drivers/vc4_firmware_kms"))
    {
        while (const dirent* entry = readdir(firmware_display))
        {
            one_plane_per_refresh |= std::strstr(entry->d_name, ".firmwarekms") != nullptr;
        }
        closedir(firmware_display);
    }
    if (one_plane_per_refresh)
    {
        commit_lead = envMs("GS_KMS_LEAD_MS", kFirmwareLeadMs);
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
            current_mode = {crtc->mode.hdisplay, crtc->mode.vdisplay, static_cast<int>(crtc->mode.vrefresh)};
            refresh_period = refreshPeriod(crtc->mode);
            vblank_pipe_bits = pipe == 1
                ? static_cast<uint32_t>(DRM_VBLANK_SECONDARY)
                : (static_cast<uint32_t>(pipe) << DRM_VBLANK_HIGH_CRTC_SHIFT) & DRM_VBLANK_HIGH_CRTC_MASK;
        }
        drmModeFreeCrtc(crtc);
    }
    if (crtc_id != 0)
    {
        findModes(resources);
    }
    drmModeFreeResources(resources);
    return crtc_id != 0;
}

//===================================================================================
//===================================================================================
// Id of a property of a CRTC or connector, 0 when it has none of this name.
uint32_t VideoLayer::Impl::findProperty(uint32_t object_id, uint32_t object_type, const char* name) const
{
    uint32_t id = 0;
    drmModeObjectProperties* properties = drmModeObjectGetProperties(fd, object_id, object_type);
    for (uint32_t i = 0; properties != nullptr && i < properties->count_props && id == 0; i++)
    {
        drmModePropertyRes* property = drmModeGetProperty(fd, properties->props[i]);
        if (property != nullptr && std::strcmp(property->name, name) == 0)
        {
            id = property->prop_id;
        }
        drmModeFreeProperty(property);
    }
    drmModeFreeObjectProperties(properties);
    return id;
}

//===================================================================================
//===================================================================================
// Finds the connector on our CRTC and the modes it offers in the sizes of the Screen menu.
// Without them (no modes) the layer still works, but the mode cannot be changed.
void VideoLayer::Impl::findModes(drmModeRes* resources)
{
    for (int i = 0; i < resources->count_connectors && connector_id == 0; i++)
    {
        // "Current" does not probe the display again, which takes a while.
        drmModeConnector* connector = drmModeGetConnectorCurrent(fd, resources->connectors[i]);
        drmModeEncoder* encoder = connector != nullptr && connector->encoder_id != 0
            ? drmModeGetEncoder(fd, connector->encoder_id)
            : nullptr;
        if (encoder != nullptr && encoder->crtc_id == crtc_id)
        {
            connector_id = connector->connector_id;
            connector_type_id = static_cast<int>(connector->connector_type_id);
            for (int j = 0; j < connector->count_modes; j++)
            {
                const drmModeModeInfo& timing = connector->modes[j];
                const DisplayVideoMode mode = {timing.hdisplay, timing.vdisplay, static_cast<int>(timing.vrefresh)};
                const bool offered = (mode.width == 1280 && mode.height == 720) ||
                                     (mode.width == 1920 && mode.height == 1080);
                // A display lists some rates twice (60 and 59.94 Hz): the first one is used,
                // as SDL does at start. For the other one see followVideo().
                if (offered && timing.clock > 0 &&
                    (timing.flags & (DRM_MODE_FLAG_INTERLACE | DRM_MODE_FLAG_DBLSCAN)) == 0 &&
                    std::find(modes.begin(), modes.end(), mode) == modes.end())
                {
                    modes.push_back(mode);
                    mode_timings.push_back(timing);
                    drmModeModeInfo slower = {};
                    for (int k = 0; k < connector->count_modes; k++)
                    {
                        const drmModeModeInfo& other = connector->modes[k];
                        const double part = static_cast<double>(other.clock) / timing.clock;
                        if (other.hdisplay == timing.hdisplay && other.vdisplay == timing.vdisplay &&
                            other.htotal == timing.htotal && other.vtotal == timing.vtotal &&
                            (other.flags & (DRM_MODE_FLAG_INTERLACE | DRM_MODE_FLAG_DBLSCAN)) == 0 && part > 0.9989 && part < 0.9991)
                        {
                            slower = other;
                        }
                    }
                    slower_timings.push_back(slower);
                }
            }
        }
        drmModeFreeEncoder(encoder);
        drmModeFreeConnector(connector);
    }
    if (connector_id != 0)
    {
        connector_crtc_prop = findProperty(connector_id, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID");
    }
    crtc_mode_prop = findProperty(crtc_id, DRM_MODE_OBJECT_CRTC, "MODE_ID");
    crtc_active_prop = findProperty(crtc_id, DRM_MODE_OBJECT_CRTC, "ACTIVE");
    if (connector_crtc_prop == 0 || crtc_mode_prop == 0 || crtc_active_prop == 0)
    {
        modes.clear();
        mode_timings.clear();
        slower_timings.clear();
    }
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
        uint64_t formats_blob = 0;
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
            if (std::strcmp(property->name, "IN_FORMATS") == 0)
            {
                formats_blob = properties->prop_values[j];
            }
            for (int k = 0; std::strcmp(property->name, "NAME") == 0 && k < property->count_enums; k++)
            {
                cluster = cluster || std::strncmp(property->enums[k].name, "Cluster", 7) == 0;
            }
            for (int k = 0; std::strcmp(property->name, "rotation") == 0 && k < property->count_enums; k++)
            {
                candidate.reflect_y = candidate.reflect_y || std::strcmp(property->enums[k].name, "reflect-y") == 0;
                candidate.rotate_180 = candidate.rotate_180 || std::strcmp(property->enums[k].name, "rotate-180") == 0;
            }
            drmModeFreeProperty(property);
        }
        drmModeFreeObjectProperties(properties);
        candidate.columns = nv12 && planeReadsColumns(formats_blob);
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
    if (!osd_plane.reflect_y)
    {
        // The pictures of the GPU path could not be shown after a change of the mode.
        modes.clear();
        mode_timings.clear();
        slower_timings.clear();
    }
    return true;
}

//===================================================================================
//===================================================================================
// Whether a plane's list of formats has NV12 in columns 128 bytes wide.
bool VideoLayer::Impl::planeReadsColumns(uint64_t formats_blob) const
{
    drmModePropertyBlobRes* blob = formats_blob != 0 ? drmModeGetPropertyBlob(fd, static_cast<uint32_t>(formats_blob)) : nullptr;
    if (blob == nullptr)
    {
        return false;
    }
    bool found = false;
    const uint8_t* data = static_cast<const uint8_t*>(blob->data);
    const auto* header = reinterpret_cast<const drm_format_modifier_blob*>(data);
    const auto* formats = reinterpret_cast<const uint32_t*>(data + header->formats_offset);
    const auto* modifiers = reinterpret_cast<const drm_format_modifier*>(data + header->modifiers_offset);
    for (uint32_t i = 0; i < header->count_modifiers; i++)
    {
        for (uint32_t bit = 0; bit < 64 && modifiers[i].modifier == DRM_FORMAT_MOD_BROADCOM_SAND128; bit++)
        {
            const uint32_t index = modifiers[i].offset + bit;
            found = found || ((modifiers[i].formats >> bit & 1) != 0 && index < header->count_formats && formats[index] == DRM_FORMAT_NV12);
        }
    }
    drmModeFreePropertyBlob(blob);
    return found;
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
    destroy_image = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(SDL_GL_GetProcAddress("eglDestroyImageKHR"));
    create_sync = reinterpret_cast<PFNEGLCREATESYNCKHRPROC>(SDL_GL_GetProcAddress("eglCreateSyncKHR"));
    destroy_sync = reinterpret_cast<PFNEGLDESTROYSYNCKHRPROC>(SDL_GL_GetProcAddress("eglDestroySyncKHR"));
    client_wait_sync = reinterpret_cast<PFNEGLCLIENTWAITSYNCKHRPROC>(SDL_GL_GetProcAddress("eglClientWaitSyncKHR"));
    image_target_texture =
        reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(SDL_GL_GetProcAddress("glEGLImageTargetTexture2DOES"));
    return egl_display != EGL_NO_DISPLAY && create_image != nullptr && destroy_image != nullptr &&
           create_sync != nullptr &&
           destroy_sync != nullptr && client_wait_sync != nullptr && image_target_texture != nullptr;
}

//===================================================================================
//===================================================================================
// Allocates OSD buffers of the screen's size as DRM dumb buffers and wraps each as a GL render
// target. After a failure the caller destroys those that were made.
bool VideoLayer::Impl::createOsdBuffers(std::array<OsdBuffer, kOsdBuffers>& buffers, int width, int height)
{
    for (OsdBuffer& buffer : buffers)
    {
        drm_mode_create_dumb create = {};
        create.width = static_cast<uint32_t>(width);
        create.height = static_cast<uint32_t>(height);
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
            EGL_WIDTH, width,
            EGL_HEIGHT, height,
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
// Frees an OSD buffer that is not on screen (render thread, GL context current).
void VideoLayer::Impl::destroyOsdBuffer(OsdBuffer& buffer)
{
    if (buffer.fence != EGL_NO_SYNC_KHR)
    {
        destroy_sync(egl_display, buffer.fence);
    }
    if (buffer.framebuffer != 0)
    {
        glDeleteFramebuffers(1, &buffer.framebuffer);
    }
    if (buffer.texture != 0)
    {
        glDeleteTextures(1, &buffer.texture);
    }
    if (buffer.image != EGL_NO_IMAGE_KHR)
    {
        destroy_image(egl_display, buffer.image);
    }
    if (buffer.prime_fd >= 0)
    {
        close(buffer.prime_fd);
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
    buffer = OsdBuffer{};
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
// Allocates and maps an RGB888 or NV12 scanout buffer.
bool VideoLayer::Impl::createVideoBuffer(VideoBuffer& buffer, int width, int height, bool nv12)
{
    drm_mode_create_dumb create = {};
    create.width = static_cast<uint32_t>(width);
    create.height = static_cast<uint32_t>(nv12 ? height + height / 2 : height);
    create.bpp = nv12 ? 8 : 24;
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
    buffer.nv12 = nv12;
    const uint32_t handles[4] = {create.handle, nv12 ? create.handle : 0};
    const uint32_t pitches[4] = {create.pitch, nv12 ? create.pitch : 0};
    const uint32_t offsets[4] = {0, nv12 ? create.pitch * static_cast<uint32_t>(height) : 0};
    drm_mode_map_dumb map = {};
    map.handle = create.handle;
    if (drmModeAddFB2(fd, create.width, static_cast<uint32_t>(height), nv12 ? DRM_FORMAT_NV12 : DRM_FORMAT_BGR888,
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
        if (i != ready_buffer && i != next_buffer && i != pending_buffer && i != screen_buffer && i != hiding_buffer &&
            i != decode_buffer && i != analog_buffer && i != corrected_buffer && i != yuv_buffer && i != again_buffer)
        {
            return i;
        }
    }
    return -1;
}

//===================================================================================
//===================================================================================
// The shape that a picture has on the screen.
static float shownAspect(int width, int height, bool squeezed)
{
    return squeezed || static_cast<float>(width) / static_cast<float>(height) > 1.4f ? 16.0f / 9.0f : 4.0f / 3.0f;
}

//===================================================================================
//===================================================================================
// The canvas of a picture. Without the VR mode, and when the display could not read it, its width is 0.
gs::render::VrCanvas VideoLayer::Impl::vrCanvas(const VideoLayerLayout& settings, int width, int height, bool squeezed) const
{
    if (!settings.vr || width <= 0 || height <= 0)
    {
        return {};
    }
    const gs::render::VrCanvas canvas = gs::render::buildVrCanvas(display_width, display_height, settings.screen_aspect, settings.zoom,
                                                                  settings.vr_separation, width, height, shownAspect(width, height, squeezed));
    return canvas.width <= kMostCanvasWidth ? canvas : gs::render::VrCanvas{};
}

//===================================================================================
//===================================================================================
// Fills a buffer with black. The luma of black depends on its range.
static void makeBlack(VideoBuffer& buffer, bool full_range)
{
    const size_t luma_size = static_cast<size_t>(buffer.pitch) * static_cast<size_t>(buffer.height);
    std::memset(buffer.map, buffer.nv12 && !full_range ? 16 : 0, luma_size);
    if (buffer.nv12)
    {
        std::memset(buffer.map + luma_size, 128, luma_size / 2);
    }
}

//===================================================================================
//===================================================================================
// Reserves a free scanout buffer of the right size for a new frame, in the VR mode for its canvas. "holder" is decode_buffer,
// analog_buffer, corrected_buffer, yuv_buffer or again_buffer: it is set before the lock is released, because the start of a
// playback and the last analog picture can ask for a buffer at the same moment. It is -1 when there is none.
bool VideoLayer::Impl::takeVideoBuffer(int& holder, int width, int height, bool squeezed, bool nv12, bool full_range, uint32_t frame_id)
{
    int index = -1;
    gs::render::VrCanvas canvas;
    {
        std::lock_guard<std::mutex> lock(mutex);
        canvas = vrCanvas(layout, width, height, squeezed);
        index = layout.vr && canvas.width == 0 ? -1 : freeSlotLocked();
        holder = index;
    }
    if (index < 0)
    {
        return false;
    }
    if (canvas.width > 0)
    {
        width = canvas.width;
    }
    VideoBuffer& buffer = video[static_cast<size_t>(index)];
    if (buffer.width != width || buffer.height != height || buffer.nv12 != nv12)
    {
        // The presenter looks for decoder frames in all slots, reserved or not: a slot only changes under the lock.
        VideoBuffer old;
        {
            std::lock_guard<std::mutex> lock(mutex);
            std::swap(old, buffer);
        }
        destroyVideoBuffer(old);
        VideoBuffer fresh;
        const bool created = createVideoBuffer(fresh, width, height, nv12);
        std::lock_guard<std::mutex> lock(mutex);
        if (!created)
        {
            holder = -1;
            return false;
        }
        std::swap(buffer, fresh);
    }
    if (canvas.width == 0)
    {
        buffer.black_around = {};
    }
    else if (!(buffer.black_around == canvas) || buffer.black_full_range != full_range)
    {
        // Only once: the copies always cover the same places.
        makeBlack(buffer, full_range);
        buffer.black_around = canvas;
        buffer.black_full_range = full_range;
    }
    std::lock_guard<std::mutex> lock(mutex);
    // A decoder frame dropped by hideVideo() may still sit in the slot.
    buffer.dmabuf.reset();
    buffer.dmabuf_fb = 0;
    buffer.frame_id = frame_id;
    buffer.analog = false;
    buffer.steady = false;
    buffer.squeezed = squeezed;
    buffer.canvas = canvas;
    buffer.full_range = full_range;
    // For the whole picture, also when the setting changes in the middle of it.
    buffer.turned = image_flip.load();
    buffer.rotated = false;
    return true;
}

//===================================================================================
//===================================================================================
// Lets a completely written buffer wait for the next vblank in place of an older one.
void VideoLayer::Impl::queueVideoBufferLocked(int index)
{
    // Drain the write-combining buffers before the display may read the rows.
    __sync_synchronize();
    VideoBuffer& buffer = video[static_cast<size_t>(index)];
    buffer.complete_tp = Clock::now();
    replaceReadyBufferLocked(index);
}

//===================================================================================
//===================================================================================
// The buffer waits for the next vblank. One that still waited is not shown any more, or first with even motion. Not when the
// video is faster than the display: then two would always wait, and just as many pictures would not be shown.
void VideoLayer::Impl::replaceReadyBufferLocked(int index)
{
    const bool in_turn = even_motion.load() && video_fps > 0.0 && video_fps * Ms(refresh_period).count() < 1050.0;
    if (ready_buffer >= 0 && next_buffer < 0 && in_turn)
    {
        next_buffer = index;
        return;
    }
    if (ready_buffer >= 0)
    {
        dropReadyBufferLocked();
    }
    if (ready_buffer >= 0 && !in_turn)
    {
        dropReadyBufferLocked();
    }
    (ready_buffer >= 0 ? next_buffer : ready_buffer) = index;
}

//===================================================================================
//===================================================================================
// The waiting frame is not shown; the one behind it takes its place.
void VideoLayer::Impl::dropReadyBufferLocked()
{
    stats.dropped++;
    const VideoBuffer& dropped = video[static_cast<size_t>(ready_buffer)];
    if (dropped.steady && display_clock.isOpen())
    {
        replaced_tps.push_back(dropped.complete_tp);
    }
    ready_buffer = std::exchange(next_buffer, -1);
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
    int result = 0;
    if (frame.column_height != 0)
    {
        const uint64_t modifier = DRM_FORMAT_MOD_BROADCOM_SAND128_COL_HEIGHT(frame.column_height);
        const uint64_t modifiers[4] = {modifier, modifier};
        result = drmModeAddFB2WithModifiers(fd, static_cast<uint32_t>(frame.width), static_cast<uint32_t>(frame.height),
                                            frame.drm_format, handles, pitches, offsets, modifiers, &entry.fb, DRM_MODE_FB_MODIFIERS);
    }
    else
    {
        result = drmModeAddFB2(fd, static_cast<uint32_t>(frame.width), static_cast<uint32_t>(frame.height),
                               frame.drm_format, handles, pitches, offsets, &entry.fb, 0);
    }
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
        if (buffer.dmabuf && i != ready_buffer && i != next_buffer && i != pending_buffer && i != screen_buffer && i != hiding_buffer)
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
// In the VR mode the canvas has the columns, and only the rows are left to place.
Placement VideoLayer::Impl::place(const VideoBuffer& buffer) const
{
    const bool vr = !buffer.dmabuf && buffer.canvas.width > 0;
    const int frame_width = buffer.dmabuf ? buffer.dmabuf->width : buffer.width;
    const int frame_height = buffer.dmabuf ? buffer.dmabuf->height : buffer.height;
    const float video_aspect = shownAspect(frame_width, frame_height, buffer.squeezed);
    const gs::render::RectI rect = gs::render::buildLetterboxedRect(
        0, 0, display_width, display_height, video_aspect, layout.screen_aspect);
    const float center_x = static_cast<float>(rect.x1 + rect.x2) * 0.5f;
    const float center_y = static_cast<float>(rect.y1 + rect.y2) * 0.5f;
    const float width = vr ? static_cast<float>(buffer.canvas.screen_width) : static_cast<float>(rect.x2 - rect.x1) * layout.zoom;
    const float height = vr ? buffer.canvas.height : static_cast<float>(rect.y2 - rect.y1) * layout.zoom;
    const float left = vr ? static_cast<float>(buffer.canvas.screen_x) : center_x - width * 0.5f;
    const float top = vr ? buffer.canvas.top : center_y - height * 0.5f;

    const gs::render::DisplayFrameWindow window =
        gs::render::getDisplayFrameWindow(buffer.dmabuf ? frame_width : buffer.pictureWidth(), frame_height);
    const float window_top = std::round((buffer.turned ? 1.0f - window.v_bottom : window.v_top) * static_cast<float>(frame_height));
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
    if (buffer.dmabuf || buffer.nv12)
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
    if ((buffer.dmabuf || buffer.nv12) && !buffer.analog)
    {
        gs::mcp::noteExternalVideoFrameShown();
    }
    stats.last_row_to_display_ms.push_back(Ms(vblank - buffer.complete_tp).count());
    if (buffer.steady)
    {
        keepInStepLocked(buffer, vblank);
    }
}

//===================================================================================
//===================================================================================
// Index of the mode in use, or the number of modes if it is none of them.
size_t VideoLayer::Impl::currentModeIndex() const
{
    return static_cast<size_t>(std::find(modes.begin(), modes.end(), current_mode) - modes.begin());
}

//===================================================================================
//===================================================================================
// Before the display is kept in step with a camera: possible only if the mode has nearly the camera's rate, or a
// multiple, and the clock can be changed.
void VideoLayer::Impl::openDisplayClockLocked(double fps)
{
    display_clock.close();
    replaced_tps.clear();
    clock_fps = fps;
    const size_t index = currentModeIndex();
    if (fps <= 0.0 || index >= modes.size())
    {
        return;
    }
    const drmModeModeInfo& timing = runs_slower ? slower_timings[index] : mode_timings[index];
    const double refresh_hz = 1000.0 / Ms(refreshPeriod(timing)).count();
    camera_ppm = gs::display::ppmToShowEvenly(refresh_hz, fps);
    // 59.94 and 60 Hz are 1000 millionths apart, and the sync needs some more to both sides.
    if (std::fabs(camera_ppm) < 1100.0 && DisplayClock::canChange(timing.clock) && display_clock.open(timing.clock, connector_type_id))
    {
        const double period = 1000.0 / (refresh_hz * (1.0 + camera_ppm * 1e-6));
        // A little earlier than the commit, as the presenter may wake up late.
        display_sync = std::make_unique<gs::display::DisplaySync>(display_clock.slowest() - camera_ppm, display_clock.fastest() - camera_ppm,
                                                                  period, Ms(commit_lead).count() + 0.2);
        display_clock.set(camera_ppm);
    }
}

//===================================================================================
//===================================================================================
// Corrects the clock of the display by the time that a picture had to wait. Not with a camera of another
// rate: its pictures wait for a different time each.
void VideoLayer::Impl::keepInStepLocked(const VideoBuffer& buffer, TimePoint vblank)
{
    if (display_clock.isOpen() && steady_fps == clock_fps)
    {
        bool changed = false;
        for (const TimePoint complete_tp : replaced_tps)
        {
            changed |= display_sync->finished(Ms(vblank - complete_tp).count());
        }
        changed |= display_sync->finished(Ms(vblank - buffer.complete_tp).count());
        if (changed)
        {
            display_clock.set(camera_ppm + display_sync->ppm());
        }
    }
    replaced_tps.clear();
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
static uint64_t planeColorSpace(const VideoBuffer& frame)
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
// Commits the given planes; the others stay as they are. A negative video_index turns the video
// plane off.
int VideoLayer::Impl::commit(int osd_index, int video_index, const Placement& placement, uint32_t flags, ChangedPlanes planes)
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
    if (planes.osd && osd_index >= 0)
    {
        const OsdBuffer& buffer = osd[static_cast<size_t>(osd_index)];
        set(osd_plane, "FB_ID", buffer.fb);
        if (osd_plane.reflect_y)
        {
            set(osd_plane, "rotation", DRM_MODE_ROTATE_0 | (buffer.bottom_up ? DRM_MODE_REFLECT_Y : 0));
        }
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
    if (planes.video && video_index >= 0)
    {
        const VideoBuffer& buffer = video[static_cast<size_t>(video_index)];
        set(video_plane, "FB_ID", buffer.dmabuf ? buffer.dmabuf_fb : buffer.fb);
        const bool yuv = buffer.dmabuf || buffer.nv12;
        set(video_plane, "COLOR_SPACE", yuv ? planeColorSpace(buffer) : 0);
        if (yuv)
        {
            // The usual properties of other display drivers; the numbers are those of the enum in the kernel, where
            // BT.601, BT.709 and BT.2020 have the same order.
            set(video_plane, "COLOR_ENCODING", static_cast<uint64_t>(buffer.color_space));
            set(video_plane, "COLOR_RANGE", buffer.full_range ? 1 : 0);
        }
        if (video_plane.rotate_180)
        {
            set(video_plane, "rotation", buffer.rotated ? DRM_MODE_ROTATE_180 : DRM_MODE_ROTATE_0);
        }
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
    else if (planes.video)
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
// Commits a display mode together with its first picture, without video. Blocks until the
// display runs in the mode (or only checks it, with DRM_MODE_ATOMIC_TEST_ONLY).
int VideoLayer::Impl::commitMode(uint32_t mode_blob, const OsdBuffer& picture, int width, int height, uint32_t flags)
{
    drmModeAtomicReq* request = drmModeAtomicAlloc();
    if (request == nullptr)
    {
        return -ENOMEM;
    }
    drmModeAtomicAddProperty(request, connector_id, connector_crtc_prop, crtc_id);
    drmModeAtomicAddProperty(request, crtc_id, crtc_mode_prop, mode_blob);
    drmModeAtomicAddProperty(request, crtc_id, crtc_active_prop, 1);
    const std::pair<const char*, uint64_t> osd_values[] = {
        {"FB_ID", picture.fb},
        {"CRTC_ID", crtc_id},
        {"CRTC_X", 0},
        {"CRTC_Y", 0},
        {"CRTC_W", static_cast<uint64_t>(width)},
        {"CRTC_H", static_cast<uint64_t>(height)},
        {"SRC_X", 0},
        {"SRC_Y", 0},
        {"SRC_W", static_cast<uint64_t>(width) << 16},
        {"SRC_H", static_cast<uint64_t>(height) << 16},
        // The driver has to accept the mirrored buffers of the GPU path too.
        {"rotation", DRM_MODE_ROTATE_0 | DRM_MODE_REFLECT_Y},
        {"zpos", 1},
    };
    for (const auto& [name, value] : osd_values)
    {
        drmModeAtomicAddProperty(request, osd_plane.id, osd_plane.props.at(name), value);
    }
    drmModeAtomicAddProperty(request, video_plane.id, video_plane.props.at("FB_ID"), 0);
    drmModeAtomicAddProperty(request, video_plane.id, video_plane.props.at("CRTC_ID"), 0);
    const int result = drmModeAtomicCommit(fd, request, flags | DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr) == 0
        ? 0
        : -errno;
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
                if (flip->user_data != 0)
                {
                    // SDL's last flip before the layer was switched on. Its next swap, after the layer is off again,
                    // waits without a limit for this event, so do what SDL's handler does with it (KMSDRM_FlipHandler,
                    // the same in all SDL2 versions with KMSDRM). Without this the GS hung at the second switch-off.
                    *reinterpret_cast<SDL_bool*>(static_cast<uintptr_t>(flip->user_data)) = SDL_FALSE;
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
    std::string sync;
    if (display_clock.isOpen())
    {
        if (stats.frames == 0)
        {
            display_sync->stopped();
            display_clock.set(camera_ppm + display_sync->ppm());
        }
        sync = fmt::format(" | sync off by {:.1f} from {:.1f} ms, {:.0f} ppm", display_sync->error(), display_sync->target(), camera_ppm + display_sync->ppm());
    }
    if (stats.osd_copies > 0)
    {
        sync += fmt::format(" | {} OSD in place, up to {:.1f} ms for a half", stats.osd_copies, stats.osd_copy_ms);
    }
    LOGI("KMSLAYER {:.1f}s frames={} dropped={} flips={} missed={} failed={} | "
         "last row>display {:.1f}/{:.1f}/{:.1f}{}",
         Ms(now - stats_start).count() / 1000.0,
         stats.frames, stats.dropped,
         stats.flips, stats.missed, stats.failed,
         quantile(0.5), quantile(0.95), quantile(1.0), sync);
    stats = Stats{};
    stats_start = now;
}

//===================================================================================
//===================================================================================
// Presents until the layer is switched off: once per refresh, commit_lead before the vblank,
// commits the newest complete video frame and OSD if either changed. With one plane per refresh
// (see one_plane_per_refresh) a new OSD waits while there is new video, but not for long: video
// at the rate of the display leaves no free refresh, and then both go together.
//
// Showing a frame that is still arriving was tried and removed: the display reads a frame
// in 16.7 ms while it takes ~31 ms to arrive at 30 fps, so scanout can start before the last
// rows are in. It gained 3-4 ms over complete frames, but one late packet holds rows back by
// up to ~8 ms without warning, and no safety margin kept frames from tearing (one torn frame
// per 30-40 s on a clean bench link).
void VideoLayer::Impl::presenterLoop()
{
    gs::display::PlaneTurns turns;
    // The planes are not known to show our pictures: at the start and after a failed commit.
    bool commit_all = true;
    TimePoint last_vblank{};
    if (!queryVblank(true, last_vblank))
    {
        last_vblank = Clock::now();
    }
    while (running.load())
    {
        TimePoint now = Clock::now();
        TimePoint target = last_vblank + refresh_period;
        // Lets this refresh pass without a commit.
        const auto pass = [&]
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
        };
        while (target - commit_lead <= now)
        {
            target += refresh_period;
        }
        std::this_thread::sleep_until(target - commit_lead);
        now = Clock::now();
        if (one_plane_per_refresh && !turns.startRefresh())
        {
            pass();
            continue;
        }

        int next_video = -1;
        int next_osd = -1;
        bool changed = false;
        ChangedPlanes planes;
        Placement placement;
        // Decoder frames that left the screen; dropped outside the lock.
        std::vector<std::shared_ptr<const LinuxDmabufFrame>> released;
        {
            std::lock_guard<std::mutex> lock(mutex);
            logStatsLocked(now);
            takeFinishedOsdLocked();
            if (one_plane_per_refresh && !commit_all)
            {
                planes = turns.choose(osd_pending >= 0, ready_buffer >= 0 || layout_changed || hide, menu_in_use);
            }
            changed = planes.video && (layout_changed || hide);
            if (planes.video && hide)
            {
                hide = false;
                hiding_buffer = screen_buffer;
                screen_buffer = -1;
            }
            next_video = screen_buffer;
            if (planes.video && ready_buffer >= 0)
            {
                const Ms waited = now - video[static_cast<size_t>(ready_buffer)].complete_tp;
                if (spare_delay.taken(waited.count(), Ms(refresh_period).count()) && next_buffer >= 0)
                {
                    dropReadyBufferLocked();
                }
                next_video = ready_buffer;
                ready_buffer = std::exchange(next_buffer, -1);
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
            else
            {
                // Without video the OSD plane is in every commit: a commit with nothing but a plane
                // that is off already has no CRTC, and the kernel refuses its flip event (EINVAL).
                planes.osd = true;
            }
            next_osd = planes.osd && osd_pending >= 0 ? osd_pending : osd_screen;
            changed |= next_osd != osd_screen;
            layout_changed &= !planes.video;
        }
        if (!changed || next_osd < 0)
        {
            pass();
            continue;
        }

        // Not DRM_MODE_ATOMIC_NONBLOCK: then a kernel thread of normal priority writes the registers, and while
        // the decoder threads are busy it does so too late for this vblank.
        const int result = commit(next_osd, next_video, placement, DRM_MODE_PAGE_FLIP_EVENT, planes);
        TimePoint vblank = target;
        const bool flipped = result == 0 && waitFlip(vblank);

        std::lock_guard<std::mutex> lock(mutex);
        if (result != 0)
        {
            // Nothing changed on screen: keep a complete frame and the OSD for the next vblank.
            stats.failed++;
            commit_all = true;
            if (pending_buffer >= 0)
            {
                if (ready_buffer < 0 || (next_buffer < 0 && even_motion.load()))
                {
                    next_buffer = std::exchange(ready_buffer, pending_buffer);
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
                if (ready.exchange(false))
                {
                    LOGE("Video layer: commit failed ({}), using the GPU path: video {}x{}+{}+{} -> {}x{}+{}+{}",
                         std::strerror(-result),
                         placement.src_w, placement.src_h, placement.src_x, placement.src_y,
                         placement.dst_w, placement.dst_h, placement.dst_x, placement.dst_y);
                }
                enabled.store(false);
                if (presents_all.load())
                {
                    // Keep presenting: the GPU path has no other way to the screen.
                    ready_buffer = -1;
                    next_buffer = -1;
                    hide = true;
                }
                else
                {
                    running.store(false);
                }
            }
            continue;
        }
        if (!flipped)
        {
            LOGW("Video layer: no flip event for a commit");
        }
        commit_all = false;
        turns.committed(planes);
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
        if (planes.osd && osd_pending >= 0)
        {
            osd_screen = osd_pending;
            osd_pending = -1;
            osd[static_cast<size_t>(osd_screen)].shown_tp = vblank;
            osd_cv.notify_all();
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
    if (!avoidInterruptCore())
    {
        LOGW("Video layer: the presenter thread stays on the core of the interrupts");
    }
    std::unique_lock<std::mutex> lock(mutex);
    while (true)
    {
        cv.wait(lock, [this] { return running.load(); });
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
// Preserves the input descriptor across SDL's first KMS commit, before any video buffers are created.
static void swapFirstWindow(SDL_Window* window)
{
    // SDL 2.0.14 KMSDRM can close fd 0 as an uninitialized input fence on the first swap.
    // If a DMA buffer gets that number, Rockchip MPP treats it as an absent buffer and the
    // decoder writes to address zero (observed for the HEVC motion vectors in register 131).
    const int flags = fcntl(STDIN_FILENO, F_GETFD);
    const int saved = flags >= 0 ? fcntl(STDIN_FILENO, F_DUPFD_CLOEXEC, 3) : -1;
    SDL_GL_SwapWindow(window);
    if (fcntl(STDIN_FILENO, F_GETFD) < 0 && errno == EBADF)
    {
        // Allocate the lowest free number instead of overwriting a descriptor another thread
        // may have opened. A service may also have started without standard input.
        const int command = (flags & FD_CLOEXEC) ? F_DUPFD_CLOEXEC : F_DUPFD;
        const int input = saved >= 0 ? fcntl(saved, command, STDIN_FILENO) : open("/dev/null", O_RDONLY);
        if (input < 0)
        {
            LOGE("KMS could not reserve standard input after the first swap: {}", std::strerror(errno));
        }
        else if (input != STDIN_FILENO)
        {
            close(input);
        }
    }
    if (saved >= 0)
    {
        close(saved);
    }
}

//===================================================================================
//===================================================================================
// Lets SDL set the display mode while preserving stdin, finds the planes and prepares the OSD render targets.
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
    swapFirstWindow(window);
    if (!m_impl->openDisplay() || !m_impl->findPlanes() || !m_impl->initEgl() ||
        !m_impl->createOsdBuffers(m_impl->osd, display_width, display_height))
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
void VideoLayer::setImageFlip(bool flip)
{
    m_impl->image_flip.store(flip);
}

//===================================================================================
//===================================================================================
void VideoLayer::setLensCorrection(const gs::render::LensCorrectionParams& params)
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    m_impl->lens = params;
}

//===================================================================================
//===================================================================================
// Switches the layer on or off. Switching off waits for the presenter to stop and removes
// the video plane; the last OSD stays up until SDL's next swap replaces it. After setMode()
// the presenter goes on, and only the video plane is switched.
bool VideoLayer::setEnabled(bool enabled)
{
    Impl& impl = *m_impl;
    enabled = enabled && impl.ready.load();
    std::unique_lock<std::mutex> lock(impl.mutex);
    if (impl.presents_all.load())
    {
        if (impl.enabled.load() != enabled)
        {
            LOGI("Video layer: {}", enabled ? "on" : "off");
            impl.enabled.store(enabled);
            if (!enabled)
            {
                impl.ready_buffer = -1;
                impl.next_buffer = -1;
                impl.hide = true;
            }
        }
        return enabled;
    }
    if (enabled)
    {
        if (!impl.enabled.load())
        {
            impl.owns_display = true;
            LOGI("Video layer: on");
            impl.enabled.store(true);
            impl.running.store(true);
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
    impl.running.store(false);
    impl.cv.wait(lock, [&impl] { return !impl.presenting; });
    const int result = impl.commit(-1, -1, Placement{}, 0, Impl::ChangedPlanes{});
    LOGI("Video layer: off{}", result == 0 ? "" : " (plane could not be disabled)");
    std::vector<std::shared_ptr<const LinuxDmabufFrame>> released;
    impl.forgetPicturesLocked(released);
    impl.owns_display = false;
    lock.unlock();
    return false;
}

//===================================================================================
//===================================================================================
// Forgets all OSD and video pictures: none of them is on screen any more. The presenter does
// not run. The caller drops the released decoder frames after unlocking.
void VideoLayer::Impl::forgetPicturesLocked(std::vector<std::shared_ptr<const LinuxDmabufFrame>>& released)
{
    for (const int index : osd_queue)
    {
        OsdBuffer& buffer = osd[static_cast<size_t>(index)];
        if (buffer.fence != EGL_NO_SYNC_KHR)
        {
            destroy_sync(egl_display, buffer.fence);
            buffer.fence = EGL_NO_SYNC_KHR;
        }
    }
    osd_queue.clear();
    osd_pending = -1;
    osd_screen = -1;
    ready_buffer = -1;
    next_buffer = -1;
    pending_buffer = -1;
    screen_buffer = -1;
    hiding_buffer = -1;
    discardUncorrectedLocked(released);
    releaseDmabufSlotsLocked(released);
    removeUnusedDmabufFramebuffersLocked(0);
}

//===================================================================================
//===================================================================================
const std::vector<DisplayVideoMode>& VideoLayer::modes() const
{
    return m_impl->modes;
}

//===================================================================================
//===================================================================================
bool VideoLayer::presentsAll() const
{
    return m_impl->presents_all.load();
}

//===================================================================================
//===================================================================================
// Switches the display to one of modes(). From then on the layer presents every picture, also
// those of the GPU path (endPicture), and SDL must not swap any more.
//
// SDL is not asked to change the mode, because SDL 2.0.14 (Debian 11) only gets it right before
// the first swap: SetDisplayMode makes a new surface without freeing the old one, keeps the old
// plane size, and the next swap releases the old surface's buffer to the new one.
// If the display refuses the mode, everything stays as it was.
bool VideoLayer::setMode(const DisplayVideoMode& mode, bool automatic)
{
    Impl& impl = *m_impl;
    const auto found = std::find(impl.modes.begin(), impl.modes.end(), mode);
    if (found == impl.modes.end())
    {
        return false;
    }
    const size_t index = static_cast<size_t>(found - impl.modes.begin());
    // Beside an NTSC camera the display would soon go back to the slower timing and be dark a second time.
    const bool slower = automatic && impl.runs_slower && impl.slower_timings[index].clock != 0;
    impl.refused.clear();
    if (mode == impl.current_mode && slower == impl.runs_slower)
    {
        return true;
    }
    return impl.switchDisplay(index, slower);
}

//===================================================================================
//===================================================================================
DisplayVideoMode VideoLayer::mode() const
{
    return m_impl->current_mode;
}

//===================================================================================
//===================================================================================
// The display is dark for a moment when it switches, so it only does so for a camera that would not be shown evenly, or
// that it could not be kept in step with: 59.94 Hz stay for all other video of 30 or 60 pictures per second.
void VideoLayer::followVideo(const gs::display::LiveVideoRate::Rate& video)
{
    Impl& impl = *m_impl;
    {
        std::lock_guard<std::mutex> lock(impl.mutex);
        impl.steady_fps = video.steady ? video.fps : 0.0;
        impl.video_fps = video.fps;
    }
    const int suitable = gs::display::pickModeForVideo(impl.modes, impl.current_mode.width, impl.current_mode.height, video.fps);
    if (suitable < 0)
    {
        return;
    }
    const size_t index = static_cast<size_t>(suitable);
    const DisplayVideoMode& mode = impl.modes[index];
    const drmModeModeInfo& slower_timing = impl.slower_timings[index];
    bool slower = mode == impl.current_mode && impl.runs_slower;
    // The slower timing is only worth it when the display can be kept in step. It is also the way to do that for a camera
    // with exactly 60 pictures per second on a Rockchip, which cannot change the clock of the 60 Hz timing: on a Radxa ZERO 3
    // with 60 Hz, 50 to 60 of 60 pictures of a Walksnail Avatar VTX were shown, depending on the moment between two
    // refreshes at which they happened to be finished.
    const bool needs_slower = !gs::display::showsEvenly(mode.refresh_hz, video.fps, 0.0003) ||
                              !DisplayClock::canChange(impl.mode_timings[index].clock);
    if (video.steady && needs_slower && slower_timing.clock != 0 &&
        DisplayClock::canChange(slower_timing.clock) && !impl.isRefused(mode, true))
    {
        slower = true;
    }
    if (!(mode == impl.current_mode) || slower != impl.runs_slower)
    {
        // Not to be tried at every picture.
        if (impl.isRefused(mode, slower))
        {
            return;
        }
        if (!impl.switchDisplay(index, slower))
        {
            impl.refused.emplace_back(mode, slower);
            return;
        }
    }
    if (video.steady)
    {
        std::lock_guard<std::mutex> lock(impl.mutex);
        if (impl.clock_fps != video.fps)
        {
            impl.openDisplayClockLocked(video.fps);
        }
    }
}

//===================================================================================
//===================================================================================
// Only does something after the setting has changed from Auto.
void VideoLayer::keepRate()
{
    Impl& impl = *m_impl;
    const size_t index = impl.currentModeIndex();
    if (impl.runs_slower && !impl.isRefused(impl.current_mode, false) && !impl.switchDisplay(index, false))
    {
        impl.refused.emplace_back(impl.current_mode, false);
    }
    std::lock_guard<std::mutex> lock(impl.mutex);
    impl.steady_fps = 0.0;
    impl.video_fps = 0.0;
    if (impl.clock_fps != 0.0)
    {
        impl.openDisplayClockLocked(0.0);
    }
}

//===================================================================================
//===================================================================================
void VideoLayer::setEvenMotion(bool even)
{
    m_impl->even_motion.store(even);
}

//===================================================================================
//===================================================================================
bool VideoLayer::Impl::isRefused(const DisplayVideoMode& mode, bool slower) const
{
    return std::find(refused.begin(), refused.end(), std::make_pair(mode, slower)) != refused.end();
}

//===================================================================================
//===================================================================================
// Switches to one of modes, or to its slower timing, see setMode() and followVideo().
bool VideoLayer::Impl::switchDisplay(size_t index, bool slower)
{
    Impl& impl = *this;
    const DisplayVideoMode mode = modes[index];
    const drmModeModeInfo& timing = slower ? slower_timings[index] : mode_timings[index];
    std::array<OsdBuffer, kOsdBuffers> buffers;
    const auto destroy_buffers = [&impl, &buffers]
    {
        for (OsdBuffer& buffer : buffers)
        {
            impl.destroyOsdBuffer(buffer);
        }
    };
    if (!impl.createOsdBuffers(buffers, mode.width, mode.height))
    {
        destroy_buffers();
        return false;
    }
    // The mode starts with a black picture.
    glBindFramebuffer(GL_FRAMEBUFFER, buffers[0].framebuffer);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glFinish();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    buffers[0].bottom_up = true;

    std::unique_lock<std::mutex> lock(impl.mutex);
    const bool was_enabled = impl.enabled.load();
    const bool was_running = impl.running.load();
    impl.enabled.store(false);
    impl.running.store(false);
    impl.cv.wait(lock, [&impl] { return !impl.presenting; });
    // Nobody else touches the planes now. Decoders need the mutex while the display switches.
    // The driver sets the clock anew with the mode.
    impl.display_clock.close();
    lock.unlock();

    uint32_t blob = 0;
    int result = drmModeCreatePropertyBlob(impl.fd, &timing, sizeof(timing), &blob) == 0 ? 0 : -errno;
    if (result == 0)
    {
        result = impl.commitMode(blob, buffers[0], mode.width, mode.height, DRM_MODE_ATOMIC_TEST_ONLY);
    }
    if (result == 0)
    {
        result = impl.commitMode(blob, buffers[0], mode.width, mode.height, 0);
    }
    if (blob != 0)
    {
        drmModeDestroyPropertyBlob(impl.fd, blob);
    }

    lock.lock();
    if (result != 0)
    {
        impl.openDisplayClockLocked(impl.clock_fps);
        impl.enabled.store(was_enabled);
        impl.running.store(was_running);
        impl.cv.notify_all();
        lock.unlock();
        destroy_buffers();
        LOGE("Video layer: the display refused {}x{} {} Hz: {}",
             mode.width, mode.height, timing.vrefresh, std::strerror(-result));
        return false;
    }

    // Dropped after the lock (the lock is released below).
    std::vector<std::shared_ptr<const LinuxDmabufFrame>> released;
    impl.forgetPicturesLocked(released);
    std::swap(impl.osd, buffers);
    impl.osd_screen = 0;
    impl.display_width = mode.width;
    impl.display_height = mode.height;
    impl.refresh_period = refreshPeriod(timing);
    impl.current_mode = mode;
    impl.runs_slower = slower;
    // followVideo() opens the clock again.
    impl.clock_fps = 0.0;
    impl.owns_display = true;
    impl.presents_all.store(true);
    impl.running.store(true);
    if (!impl.thread.joinable())
    {
        impl.thread = std::thread(&Impl::presenterThread, &impl);
    }
    impl.cv.notify_all();
    lock.unlock();
    destroy_buffers();
    LOGI("Video layer: display switched to {}x{} {} Hz, refresh {:.3f} ms",
         mode.width, mode.height, timing.vrefresh, Ms(refreshPeriod(timing)).count());
    return true;
}

//===================================================================================
//===================================================================================
// Picks an OSD buffer that is neither on screen nor committed and binds it for rendering.
// If the GPU is behind, the oldest queued OSD is rendered over: GL keeps the order.
// An OSD that will be changed in place is drawn into the draft instead.
bool VideoLayer::beginOsd()
{
    Impl& impl = *m_impl;
    {
        std::unique_lock<std::mutex> lock(impl.mutex);
        impl.osd_in_place = impl.canChangeOsdInPlaceLocked();
        if (impl.osd_in_place)
        {
            lock.unlock();
            impl.osd_in_place = impl.prepareOsdDraft();
            if (impl.osd_in_place)
            {
                glBindFramebuffer(GL_FRAMEBUFFER, impl.osd_draft_framebuffer);
                return true;
            }
            lock.lock();
        }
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
// Queues the buffer rendered since beginOsd with a GPU fence, so the presenter never shows
// a half-drawn one.
void VideoLayer::Impl::submitOsd(bool bottom_up)
{
    const EGLint attributes[] = {EGL_NONE};
    const EGLSyncKHR fence = create_sync(egl_display, EGL_SYNC_FENCE_KHR, attributes);
    glFlush();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    std::lock_guard<std::mutex> lock(mutex);
    OsdBuffer& buffer = osd[static_cast<size_t>(osd_rendering)];
    buffer.fence = fence;
    buffer.bottom_up = bottom_up;
    osd_content = 0;
    osd_submit_tp = Clock::now();
    osd_queue.push_back(osd_rendering);
    osd_rendering = -1;
}

//===================================================================================
//===================================================================================
// Whether a new OSD can be written into the buffer on the screen: only where a change of the plane would cost a
// picture of the video, see PlaneTurns. Nothing else changes that buffer or osd_screen before the render thread
// submits an OSD.
bool VideoLayer::Impl::canChangeOsdInPlaceLocked() const
{
    return one_plane_per_refresh && enabled.load() && screen_buffer >= 0 && osd_screen >= 0 && osd_pending < 0 && osd_queue.empty() &&
           !osd[static_cast<size_t>(osd_screen)].bottom_up;
}

//===================================================================================
//===================================================================================
// The draft, in the size of the display.
bool VideoLayer::Impl::prepareOsdDraft()
{
    if (osd_draft != 0 && osd_draft_width == display_width && osd_draft_height == display_height)
    {
        return true;
    }
    if (osd_draft == 0)
    {
        glGenTextures(1, &osd_draft);
        glGenFramebuffers(1, &osd_draft_framebuffer);
    }
    glBindTexture(GL_TEXTURE_2D, osd_draft);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, display_width, display_height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, osd_draft_framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, osd_draft, 0);
    const bool usable = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
    osd_draft_width = usable ? display_width : 0;
    osd_draft_height = usable ? display_height : 0;
    return usable;
}

//===================================================================================
//===================================================================================
// Copies the draft into the OSD on the screen, each half while the display reads the other one: no line of the OSD is
// seen half old and half new. The firmware of the Raspberry Pi changes one plane per refresh, so every new OSD as a
// change of the plane takes a refresh from 60 fps video, 3 to 4 pictures per second in the Avatar mode.
void VideoLayer::Impl::changeOsdInPlace()
{
    using gs::display::ScanoutHalves;
    // The copies have to start at once when their time has come.
    glFinish();
    const GLuint on_screen = osd[static_cast<size_t>(osd_screen)].texture;
    const double period_ms = Ms(refresh_period).count();
    const auto position = [&]
    {
        TimePoint vblank{};
        return queryVblank(false, vblank) ? Ms(Clock::now() - vblank).count() / period_ms : 0.0;
    };
    const auto copy = [&](ScanoutHalves::Half half)
    {
        // Again when the thread woke up too late.
        for (int attempt = 0; attempt < 3; attempt++)
        {
            const double wait = ScanoutHalves::waitFor(half, position(), osd_copy_ms / period_ms);
            if (wait <= 0.0)
            {
                break;
            }
            // A little into the time for it.
            std::this_thread::sleep_for(Ms((wait + 0.01) * period_ms));
        }
        const TimePoint begin = Clock::now();
        const int middle = display_height / 2;
        const int from = half == ScanoutHalves::Half::Upper ? 0 : middle;
        const int rows = half == ScanoutHalves::Half::Upper ? middle : display_height - middle;
        glBindFramebuffer(GL_FRAMEBUFFER, osd_draft_framebuffer);
        glBindTexture(GL_TEXTURE_2D, on_screen);
        glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, from, 0, from, display_width, rows);
        glFinish();
        return Ms(Clock::now() - begin).count();
    };
    const ScanoutHalves::Half first = ScanoutHalves::next(position(), osd_copy_ms / period_ms);
    osd_copy_ms = copy(first);
    double longest = osd_copy_ms;
    osd_copy_ms = copy(first == ScanoutHalves::Half::Upper ? ScanoutHalves::Half::Lower : ScanoutHalves::Half::Upper);
    longest = std::max(longest, osd_copy_ms);
    glBindTexture(GL_TEXTURE_2D, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    std::lock_guard<std::mutex> lock(mutex);
    osd_submit_tp = Clock::now();
    stats.osd_copies++;
    stats.osd_copy_ms = std::max(stats.osd_copy_ms, longest);
}

//===================================================================================
//===================================================================================
// Submits a picture of the GPU path and waits until it is on screen, as SDL's blocking swap
// does: without the wait the render thread would queue pictures and add latency.
bool VideoLayer::endPicture(TimePoint& shown)
{
    Impl& impl = *m_impl;
    const int index = impl.osd_rendering;
    impl.submitOsd(true);
    std::unique_lock<std::mutex> lock(impl.mutex);
    if (!impl.osd_cv.wait_for(lock, kPictureTimeout, [&impl, index] { return impl.osd_screen == index; }))
    {
        return false;
    }
    shown = impl.osd[static_cast<size_t>(index)].shown_tp;
    return true;
}

//===================================================================================
//===================================================================================
// Tells whether an OSD with this content need not be drawn. Most pictures of the OSD are equal to the one before, and
// a new one costs the render thread more than a refresh on the Raspberry Pi, see changeOsdInPlace().
bool VideoLayer::osdIsShown(uint64_t content, const VideoLayerLayout& layout) const
{
    // Contents that are equal by accident, or a texture that changed in place, stay wrong for this long at most.
    constexpr auto kNewOsdAfter = std::chrono::seconds(5);
    const Impl& impl = *m_impl;
    std::lock_guard<std::mutex> lock(impl.mutex);
    const bool kept = impl.osd_screen >= 0 || impl.osd_pending >= 0 || !impl.osd_queue.empty();
    return kept && impl.screen_buffer >= 0 && impl.osd_content == content && impl.layout == layout &&
           Clock::now() - impl.osd_submit_tp < kNewOsdAfter;
}

//===================================================================================
//===================================================================================
void VideoLayer::setMenuInUse(bool in_use)
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    m_impl->menu_in_use = in_use;
}

//===================================================================================
//===================================================================================
// Submits the OSD drawn over the video plane.
void VideoLayer::endOsd(const VideoLayerLayout& layout, uint64_t content)
{
    Impl& impl = *m_impl;
    if (impl.osd_in_place)
    {
        impl.changeOsdInPlace();
    }
    else
    {
        impl.submitOsd(false);
    }
    std::lock_guard<std::mutex> lock(impl.mutex);
    impl.osd_content = content;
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
    // Dropped after the lock (declared first).
    std::vector<std::shared_ptr<const LinuxDmabufFrame>> released;
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    m_impl->discardUncorrectedLocked(released);
    m_impl->ready_buffer = -1;
    m_impl->next_buffer = -1;
    m_impl->hide = true;
}

//===================================================================================
//===================================================================================
// Copies one row of a picture. A turned picture is filled from its last row on.
// In the VR mode the visible part of it goes to both eyes.
static void copyRow(VideoBuffer& buffer, const uint8_t* from, int row)
{
    const gs::render::VrCanvas& canvas = buffer.canvas;
    const bool vr = canvas.width > 0;
    const int width = vr ? canvas.eye_width : buffer.width;
    uint8_t* to = buffer.map + static_cast<size_t>(buffer.turned ? buffer.height - 1 - row : row) * buffer.pitch;
    for (int eye = 0; eye < (vr ? 2 : 1); eye++)
    {
        uint8_t* place = to + 3 * canvas.eye_x[eye];
        if (buffer.turned)
        {
            // The first column that is visible is the last one of the part.
            copyTurnedRow(from + 3 * (buffer.pictureWidth() - width - canvas.frame_x[eye]), place, static_cast<size_t>(width));
        }
        else
        {
            std::memcpy(place, from + 3 * canvas.frame_x[eye], static_cast<size_t>(width) * 3);
        }
    }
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
    if (!impl.takeVideoBuffer(impl.decode_buffer, width, height, false, false, true, frame_id))
    {
        return false;
    }
    impl.copied_rows = 0;
    impl.decode_stride = stride;
    gs::render::LensCorrectionParams lens;
    {
        std::lock_guard<std::mutex> lock(impl.mutex);
        lens = impl.lens;
    }
    VideoBuffer& buffer = impl.video[static_cast<size_t>(impl.decode_buffer)];
    impl.lens_frame = impl.lens_corrector.begin(width, height, stride, lens, [&buffer](int row, const uint8_t* pixels)
    {
        copyRow(buffer, pixels, row);
    });
    return true;
}

//===================================================================================
//===================================================================================
// Copies the rows from "copied" to before "rows" of a picture, and counts them.
static void copyRows(VideoBuffer& buffer, const uint8_t* pixels, size_t stride, int& copied, int rows)
{
    rows = std::min(rows, buffer.height);
    for (int row = copied; row < rows; row++)
    {
        copyRow(buffer, pixels + static_cast<size_t>(row) * stride, row);
    }
    copied = std::max(copied, rows);
}

//===================================================================================
//===================================================================================
// Copies newly finished rows to the scanout buffer while the frame still arrives, so only its
// last rows are left to copy when it completes. The decoder does not write there
// directly: the mapping is write-combined, and deblocking and dithering read back their
// rows, which is an order of magnitude slower on uncached memory than this copy.
// With lens correction its threads write the rows, when all rows they are made of are in.
void VideoLayer::rowsReady(const uint8_t* pixels, int rows)
{
    Impl& impl = *m_impl;
    const int index = impl.decode_buffer;
    if (index < 0)
    {
        return;
    }
    if (impl.lens_frame)
    {
        impl.lens_corrector.rowsReady(pixels, rows);
        impl.copied_rows = std::max(impl.copied_rows, rows);
        return;
    }
    copyRows(impl.video[static_cast<size_t>(index)], pixels, static_cast<size_t>(impl.decode_stride), impl.copied_rows, rows);
}

//===================================================================================
//===================================================================================
// All rows are in: the frame waits for the next vblank.
void VideoLayer::finishFrame()
{
    Impl& impl = *m_impl;
    if (impl.lens_frame)
    {
        impl.lens_corrector.finish();
        impl.lens_frame = false;
    }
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
    impl.queueVideoBufferLocked(index);
}

//===================================================================================
//===================================================================================
// The frame will not be completed (lost packets, decoder reset); its buffer is free again.
void VideoLayer::abortFrame()
{
    Impl& impl = *m_impl;
    impl.lens_corrector.cancel();
    impl.lens_frame = false;
    std::lock_guard<std::mutex> lock(impl.mutex);
    impl.decode_buffer = -1;
}

//===================================================================================
//===================================================================================
// Analog video has a scanout buffer of its own, not the one of the JPEG decoder.
bool VideoLayer::beginAnalog(int width, int height, bool squeezed)
{
    Impl& impl = *m_impl;
    impl.analog_rows = 0;
    if (!active() || !impl.takeVideoBuffer(impl.analog_buffer, width, height, squeezed, false, true, 0))
    {
        abortAnalog();
        return false;
    }
    impl.video[static_cast<size_t>(impl.analog_buffer)].analog = true;
    impl.video[static_cast<size_t>(impl.analog_buffer)].steady = true;
    return true;
}

//===================================================================================
//===================================================================================
// Copies rows of analog video while the next ones are painted.
void VideoLayer::analogRowsReady(const uint8_t* pixels, int rows)
{
    Impl& impl = *m_impl;
    if (impl.analog_buffer >= 0)
    {
        VideoBuffer& buffer = impl.video[static_cast<size_t>(impl.analog_buffer)];
        copyRows(buffer, pixels, static_cast<size_t>(buffer.pictureWidth()) * 3, impl.analog_rows, rows);
    }
}

//===================================================================================
//===================================================================================
// Reserves a buffer for a picture in planes. The display controller turns it for Image Flip.
bool VideoLayer::Impl::takeYuvBuffer(int& holder, const gs::YuvPicture& picture, uint32_t frame_id)
{
    if (!takeVideoBuffer(holder, picture.width, picture.height, picture.squeezed, true, picture.full_range, frame_id))
    {
        return false;
    }
    VideoBuffer& buffer = video[static_cast<size_t>(holder)];
    // The two eyes of the VR mode change places then, but they mirror each other and show the same.
    buffer.rotated = std::exchange(buffer.turned, false);
    // The same order in both.
    buffer.color_space = static_cast<LinuxDmabufFrame::ColorSpace>(picture.matrix);
    return true;
}

//===================================================================================
//===================================================================================
// Copies rows of a picture into its buffer. Both are even, or the end.
static void copyYuvRows(VideoBuffer& buffer, const gs::YuvPicture& picture, int from, int to, const gs::YuvChange& change)
{
    uint8_t* const chroma = buffer.map + static_cast<size_t>(buffer.pitch) * static_cast<size_t>(buffer.height);
    const gs::render::VrCanvas& canvas = buffer.canvas;
    if (canvas.width == 0)
    {
        gs::copyYuvRows(picture, from, to, change, buffer.map, chroma, buffer.pitch);
        return;
    }
    for (int eye = 0; eye < 2; eye++)
    {
        gs::YuvPicture part = picture;
        part.width = canvas.eye_width;
        part.luma += canvas.frame_x[eye];
        part.chroma += picture.chroma_v != nullptr ? canvas.frame_x[eye] / 2 : canvas.frame_x[eye];
        part.chroma_v += picture.chroma_v != nullptr ? canvas.frame_x[eye] / 2 : 0;
        gs::copyYuvRows(part, from, to, change, buffer.map + canvas.eye_x[eye], chroma + canvas.eye_x[eye], buffer.pitch);
    }
}

//===================================================================================
//===================================================================================
// Only with the display driver of the Raspberry Pi. There the copy of a 768x576 picture into a texture takes 48-72 ms with
// busy decoder threads, and the GPU needs only 2.4 ms for both eyes. The Radxa ZERO 3 copies faster, and its GPU reads the
// buffers of the decoder in place; the canvas was not tried on its display.
bool VideoLayer::supportsVr() const
{
    return m_impl->ready.load() && m_impl->one_plane_per_refresh;
}

//===================================================================================
//===================================================================================
// A large picture with a small zoom needs a canvas that is too wide.
bool VideoLayer::fitsVr(const VideoLayerLayout& layout, int width, int height, bool squeezed) const
{
    return m_impl->vrCanvas(layout, width, height, squeezed).width > 0;
}

//===================================================================================
//===================================================================================
// A picture for which the canvas has no place does not count: the GPU shows it.
bool VideoLayer::needsNewCopy(uint32_t frame_id) const
{
    const Impl& impl = *m_impl;
    std::lock_guard<std::mutex> lock(impl.mutex);
    if (!impl.enabled.load() || impl.hide || impl.ready_buffer >= 0 || impl.pending_buffer >= 0 || impl.screen_buffer < 0)
    {
        return false;
    }
    const VideoBuffer& buffer = impl.video[static_cast<size_t>(impl.screen_buffer)];
    if (buffer.frame_id != frame_id)
    {
        return false;
    }
    if (buffer.dmabuf)
    {
        return impl.layout.vr;
    }
    const gs::render::VrCanvas wanted = impl.vrCanvas(impl.layout, buffer.pictureWidth(), buffer.height, buffer.squeezed);
    return !(buffer.canvas == wanted) && (wanted.width > 0 || !impl.layout.vr);
}

//===================================================================================
//===================================================================================
// The lens of JPEG video is corrected on the way from the decoder. That is over for this picture, so it stays as it is.
void VideoLayer::copyRgbAgain(const uint8_t* pixels, int width, int height, bool squeezed, bool analog, uint32_t frame_id)
{
    Impl& impl = *m_impl;
    {
        std::lock_guard<std::mutex> lock(impl.mutex);
        if (!analog && gs::render::isLensCorrectionEnabled(impl.lens))
        {
            return;
        }
    }
    if (impl.takeVideoBuffer(impl.again_buffer, width, height, squeezed, false, true, frame_id))
    {
        int copied = 0;
        copyRows(impl.video[static_cast<size_t>(impl.again_buffer)], pixels, static_cast<size_t>(width) * 3, copied, height);
        impl.queueAgain(analog);
    }
}

//===================================================================================
//===================================================================================
// The same for a picture in planes.
void VideoLayer::copyYuvAgain(const gs::YuvPicture& picture, const gs::YuvChange& change, bool analog, uint32_t frame_id)
{
    Impl& impl = *m_impl;
    if (supportsYuv(picture.matrix, picture.full_range) && impl.takeYuvBuffer(impl.again_buffer, picture, frame_id))
    {
        copyYuvRows(impl.video[static_cast<size_t>(impl.again_buffer)], picture, 0, picture.height, change);
        impl.queueAgain(analog);
    }
}

//===================================================================================
//===================================================================================
// Shows the new copy, unless a newer picture came meanwhile.
void VideoLayer::Impl::queueAgain(bool analog)
{
    std::lock_guard<std::mutex> lock(mutex);
    const int index = std::exchange(again_buffer, -1);
    video[static_cast<size_t>(index)].analog = analog;
    video[static_cast<size_t>(index)].steady = analog;
    if (enabled.load() && !hide && ready_buffer < 0 && pending_buffer < 0 && screen_buffer >= 0 &&
        video[static_cast<size_t>(screen_buffer)].frame_id == video[static_cast<size_t>(index)].frame_id)
    {
        queueVideoBufferLocked(index);
    }
}

//===================================================================================
//===================================================================================
// Analog video in planes: half the bytes of RGB.
bool VideoLayer::beginAnalogYuv(const gs::YuvPicture& picture, const gs::YuvChange& change)
{
    Impl& impl = *m_impl;
    impl.analog_rows = 0;
    if (!active() || !supportsYuv(picture.matrix, picture.full_range) || !impl.takeYuvBuffer(impl.analog_buffer, picture, 0))
    {
        abortAnalog();
        return false;
    }
    impl.video[static_cast<size_t>(impl.analog_buffer)].analog = true;
    impl.video[static_cast<size_t>(impl.analog_buffer)].steady = true;
    impl.analog_yuv = picture;
    impl.analog_change = change;
    return true;
}

//===================================================================================
//===================================================================================
// Copies rows while the next ones are still received.
void VideoLayer::analogYuvRowsReady(int rows)
{
    Impl& impl = *m_impl;
    if (impl.analog_buffer >= 0 && rows > impl.analog_rows)
    {
        copyYuvRows(impl.video[static_cast<size_t>(impl.analog_buffer)], impl.analog_yuv, impl.analog_rows, rows, impl.analog_change);
        impl.analog_rows = rows;
    }
}

//===================================================================================
//===================================================================================
// Rockchip's display has full range only for BT.601. It cannot turn a picture either.
bool VideoLayer::supportsYuv(gs::YuvMatrix matrix, bool full_range) const
{
    return m_impl->ready.load() && m_impl->video_plane_nv12 && (!m_impl->image_flip.load() || m_impl->video_plane.rotate_180) &&
           (!full_range || matrix == gs::YuvMatrix::Bt601 || m_impl->video_plane.props.count("COLOR_RANGE") != 0);
}

//===================================================================================
//===================================================================================
// For pictures of a software decoder, which it goes on reading, so that they cannot be scanned out in place.
bool VideoLayer::showYuv(const gs::YuvPicture& picture, uint32_t frame_id)
{
    Impl& impl = *m_impl;
    if (!active() || !supportsYuv(picture.matrix, picture.full_range) || !impl.takeYuvBuffer(impl.yuv_buffer, picture, frame_id))
    {
        return false;
    }
    copyYuvRows(impl.video[static_cast<size_t>(impl.yuv_buffer)], picture, 0, picture.height, {});
    std::lock_guard<std::mutex> lock(impl.mutex);
    const int index = std::exchange(impl.yuv_buffer, -1);
    if (!active())
    {
        return false;
    }
    impl.queueVideoBufferLocked(index);
    return true;
}

//===================================================================================
//===================================================================================
// All rows are in: the picture waits for the next vblank.
void VideoLayer::showAnalog(uint32_t frame_id)
{
    Impl& impl = *m_impl;
    std::lock_guard<std::mutex> lock(impl.mutex);
    const int index = impl.analog_buffer;
    if (index < 0)
    {
        return;
    }
    impl.analog_buffer = -1;
    impl.analog_yuv = {};
    VideoBuffer& buffer = impl.video[static_cast<size_t>(index)];
    if (impl.analog_rows < buffer.height || !active())
    {
        return;
    }
    buffer.frame_id = frame_id;
    impl.queueVideoBufferLocked(index);
}

//===================================================================================
//===================================================================================
// The picture will not be completed.
void VideoLayer::abortAnalog()
{
    Impl& impl = *m_impl;
    impl.analog_yuv = {};
    std::lock_guard<std::mutex> lock(impl.mutex);
    impl.analog_buffer = -1;
}

//===================================================================================
//===================================================================================
// Rockchip's display has full range only for BT.601: other full range streams stay on the GPU path.
// For the VR mode the CPU has to read the buffer.
bool VideoLayer::supportsDmabuf(const LinuxDmabufFrame& frame) const
{
    {
        std::lock_guard<std::mutex> lock(m_impl->mutex);
        if (m_impl->layout.vr && frame.pixels == nullptr)
        {
            return false;
        }
    }
    return m_impl->ready.load() && m_impl->video_plane_nv12 && !m_impl->dmabuf_refused.load() &&
           (!m_impl->image_flip.load() || m_impl->video_plane.rotate_180) &&
           frame.drm_format == kDrmFormatNv12 &&
           (frame.column_height == 0 || m_impl->video_plane.columns) &&
           (!frame.full_range || frame.color_space == LinuxDmabufFrame::ColorSpace::Bt601 ||
            m_impl->video_plane.props.count("COLOR_RANGE") != 0);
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
    if (frame->pixels != nullptr && (impl.layout.vr || gs::render::isLensCorrectionEnabled(impl.lens)))
    {
        if (impl.nv12_waiting != nullptr)
        {
            impl.stats.dropped++;
            released.push_back(std::move(impl.nv12_waiting));
        }
        impl.nv12_waiting = std::move(frame);
        impl.nv12_waiting_id = frame_id;
        if (!impl.nv12_thread.joinable())
        {
            impl.nv12_thread = std::thread(&Impl::nv12Thread, &impl);
        }
        impl.nv12_cv.notify_one();
        return true;
    }
    // The correction was just switched off: an older picture must not follow this one.
    impl.discardUncorrectedLocked(released);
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
    buffer.turned = false;
    buffer.rotated = impl.image_flip.load();
    buffer.color_space = frame->color_space;
    buffer.full_range = frame->full_range;
    buffer.squeezed = frame->squeezed;
    buffer.steady = frame->steady;
    buffer.dmabuf = std::move(frame);
    buffer.dmabuf_fb = fb;
    buffer.frame_id = frame_id;
    buffer.analog = false;
    buffer.complete_tp = Clock::now();
    impl.replaceReadyBufferLocked(index);
    impl.releaseDmabufSlotsLocked(released);
    impl.removeUnusedDmabufFramebuffersLocked(kDmabufIdleFrames);
    return true;
}

//===================================================================================
//===================================================================================
// Forgets the decoder buffer that waits for lens correction or the VR mode, and the result of the one in work.
void VideoLayer::Impl::discardUncorrectedLocked(std::vector<std::shared_ptr<const LinuxDmabufFrame>>& released)
{
    nv12_discards++;
    if (nv12_waiting != nullptr)
    {
        released.push_back(std::move(nv12_waiting));
    }
}

//===================================================================================
//===================================================================================
// Corrects or copies the newest decoder buffer, again and again. Runs until the process ends, like the presenter.
void VideoLayer::Impl::nv12Thread()
{
    pthread_setname_np(pthread_self(), "gs-lens");
    while (true)
    {
        std::shared_ptr<const LinuxDmabufFrame> frame;
        uint32_t frame_id = 0;
        uint32_t discards = 0;
        gs::render::LensCorrectionParams params;
        {
            std::unique_lock<std::mutex> lock(mutex);
            nv12_cv.wait(lock, [this] { return nv12_waiting != nullptr; });
            frame = std::move(nv12_waiting);
            frame_id = nv12_waiting_id;
            discards = nv12_discards;
            params = lens;
        }
        showCorrected(*frame, frame_id, params, discards);
    }
}

//===================================================================================
//===================================================================================
// Corrects the lens of a decoder buffer into a scanout buffer that waits for the next vblank. A picture larger than the
// display is made as large as the display, for the VR mode as large as an eye sees it: there is no more to see, and less to
// calculate. In the VR mode it is made in the cached memory first, because it is read twice then. A picture with whole rows that needs no correction is there already.
bool VideoLayer::Impl::showCorrected(const LinuxDmabufFrame& frame, uint32_t frame_id, const gs::render::LensCorrectionParams& params,
                                     uint32_t discards)
{
    const bool correct = gs::render::isLensCorrectionEnabled(params);
    bool vr = false;
    int visible_width = display_width;
    {
        std::lock_guard<std::mutex> lock(mutex);
        vr = layout.vr;
        if (const gs::render::VrCanvas canvas = vr ? vrCanvas(layout, frame.width, frame.height, frame.squeezed) : gs::render::VrCanvas{}; canvas.width > 0)
        {
            visible_width = std::clamp(frame.width * canvas.screen_width / canvas.width, 320, display_width);
        }
    }
    if (!correct && !vr)
    {
        // The VR mode ended meanwhile. The next picture needs no copy.
        return false;
    }
    const gs::Nv12Picture picture = frame.picture();
    int width = frame.width;
    int height = frame.height;
    if (correct && width > visible_width)
    {
        width = visible_width & ~1;
        height = (frame.height * width / frame.width) & ~1;
    }
    if (nv12_workers == nullptr)
    {
        // With the calling thread three of the four cores: the radio has work too.
        nv12_workers = std::make_unique<gs::RowWorkers>(2);
    }
    if (correct && !nv12_corrector.prepare(picture, width, height, params, *nv12_workers))
    {
        return false;
    }
    gs::YuvPicture result;
    result.width = width;
    result.height = height;
    result.squeezed = frame.squeezed;
    // The same order in both.
    result.matrix = static_cast<gs::YuvMatrix>(frame.color_space);
    result.full_range = frame.full_range;
    if (!takeYuvBuffer(corrected_buffer, result, frame_id))
    {
        return false;
    }
    VideoBuffer& buffer = video[static_cast<size_t>(corrected_buffer)];
    buffer.steady = frame.steady;
    // As it was when the buffer was taken: without a canvas the picture goes right into it.
    vr = buffer.canvas.width > 0;
    uint8_t* luma = buffer.map;
    size_t stride = buffer.pitch;
    const bool in_place = vr && !correct && picture.column_step == 0;
    if (in_place)
    {
        result.luma = picture.luma;
        result.chroma = picture.chroma;
        result.luma_stride = picture.stride;
        result.chroma_stride = picture.stride;
    }
    else if (vr)
    {
        nv12_planes.resize(gs::planesSize(width, height));
        luma = nv12_planes.data();
        stride = static_cast<size_t>(width);
        result.luma = luma;
        result.chroma = luma + stride * static_cast<size_t>(height);
        result.luma_stride = stride;
        result.chroma_stride = stride;
    }
    uint8_t* const chroma = luma + stride * static_cast<size_t>(height);
    frame.beginCpuRead();
    if (correct)
    {
        nv12_corrector.correct(picture, frame.full_range, luma, chroma, stride, *nv12_workers);
    }
    // Rows of a part, even.
    constexpr int kPart = 32;
    const int parts = (height + kPart - 1) / kPart;
    if (!correct && !in_place)
    {
        nv12_workers->run(parts, [&](int part)
        {
            const int from = part * kPart;
            const int rows = std::min(kPart, height - from);
            gs::copyLumaRows(picture, from, rows, luma + stride * static_cast<size_t>(from), stride);
            gs::copyChromaRows(picture, from / 2, rows / 2, chroma + stride * static_cast<size_t>(from / 2), stride);
        });
    }
    if (vr)
    {
        nv12_workers->run(parts, [&](int part) { copyYuvRows(buffer, result, part * kPart, std::min((part + 1) * kPart, height), {}); });
    }
    frame.endCpuRead();
    std::lock_guard<std::mutex> lock(mutex);
    const int index = corrected_buffer;
    corrected_buffer = -1;
    if (!enabled.load() || discards != nv12_discards)
    {
        // Switched off or hidden meanwhile: do not keep it.
        return false;
    }
    queueVideoBufferLocked(index);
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
