#include "linux_kms_present_tracker.h"

#include <algorithm>
#include <cstdlib>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

// libdrm-dev's copy of the DRM UAPI header. <drm/drm.h> comes from the kernel headers
// package, which Raspbian Buster's linux-libc-dev does not ship; libdrm-dev is a listed
// dependency on every Linux GS target.
#include <libdrm/drm.h>
#include <SDL2/SDL.h>

#include "Log.h"
#include "gs_latency_trace.h"

namespace gs::linux_present
{
namespace
{

// Minimal EGL_KHR_fence_sync declarations: the GS does not link libEGL, the functions
// come from SDL's EGL loader so they belong to the same EGL implementation SDL uses.
using EGLDisplay = void*;
using EGLSyncKHR = void*;
using EGLint = int32_t;
using EGLenum = unsigned int;
using EGLBoolean = unsigned int;
using EGLTimeKHR = uint64_t;
using PfnGetCurrentDisplay = EGLDisplay (*)();
using PfnCreateSync = EGLSyncKHR (*)(EGLDisplay, EGLenum, const EGLint*);
using PfnClientWaitSync = EGLint (*)(EGLDisplay, EGLSyncKHR, EGLint, EGLTimeKHR);
using PfnDestroySync = EGLBoolean (*)(EGLDisplay, EGLSyncKHR);
using PfnQueryString = const char* (*)(EGLDisplay, EGLint);
constexpr EGLint kEglExtensions = 0x3055;
constexpr EGLenum kEglSyncFenceKhr = 0x30F9;
constexpr EGLint kEglNone = 0x3038;
constexpr EGLTimeKHR kFenceTimeoutNs = 100000000ull;

//===================================================================================
//===================================================================================
// One swapped video frame waiting for its display time.
struct PendingSwap
{
    uint32_t frame_id = 0;
    TimePoint swap_end{};
    EGLSyncKHR fence = nullptr;
};

//===================================================================================
//===================================================================================
// Shared state of the tracker: EGL fence entry points (render thread resolves them),
// the DRM vblank source (tracker thread opens it) and the queue between both threads.
struct Tracker
{
    bool egl_resolved = false;
    EGLDisplay display = nullptr;
    PfnCreateSync create_sync = nullptr;
    PfnClientWaitSync client_wait_sync = nullptr;
    PfnDestroySync destroy_sync = nullptr;
    // SDL 2.0.14 KMSDRM uses its fenced, non-blocking page flip only when the EGL display
    // has EGL_ANDROID_native_fence_sync and SDL_VIDEO_DOUBLE_BUFFER is not set; otherwise
    // its atomic commit blocks until the flip, so the swap returns after the frame is shown.
    // SDL 2.0.16 and newer have no atomic commits: the swap waits for the previous flip, queues
    // its own and returns before the frame is shown, unless SDL_VIDEO_DOUBLE_BUFFER is set.
    bool swap_returns_after_flip = false;

    bool drm_resolved = false;
    int drm_fd = -1;
    uint32_t vblank_pipe_bits = 0;
    std::chrono::nanoseconds refresh_period{16666667};

    std::mutex mutex;
    std::condition_variable cv;
    std::deque<PendingSwap> queue;
    bool thread_started = false;
};

Tracker g_tracker;

//===================================================================================
//===================================================================================
// Resolves the EGL fence functions through SDL once (render thread, context current).
void resolveEglLocked()
{
    if (g_tracker.egl_resolved)
    {
        return;
    }
    g_tracker.egl_resolved = true;

    auto get_display = reinterpret_cast<PfnGetCurrentDisplay>(SDL_GL_GetProcAddress("eglGetCurrentDisplay"));
    g_tracker.create_sync = reinterpret_cast<PfnCreateSync>(SDL_GL_GetProcAddress("eglCreateSyncKHR"));
    g_tracker.client_wait_sync = reinterpret_cast<PfnClientWaitSync>(SDL_GL_GetProcAddress("eglClientWaitSyncKHR"));
    g_tracker.destroy_sync = reinterpret_cast<PfnDestroySync>(SDL_GL_GetProcAddress("eglDestroySyncKHR"));
    g_tracker.display = get_display != nullptr ? get_display() : nullptr;
    auto query_string = reinterpret_cast<PfnQueryString>(SDL_GL_GetProcAddress("eglQueryString"));
    const char* extensions = (query_string != nullptr && g_tracker.display != nullptr)
        ? query_string(g_tracker.display, kEglExtensions)
        : nullptr;
    const bool native_fence_sync =
        extensions != nullptr && std::strstr(extensions, "EGL_ANDROID_native_fence_sync") != nullptr;
    const char* double_buffer = std::getenv("SDL_VIDEO_DOUBLE_BUFFER");
    const bool double_buffer_hint = double_buffer != nullptr && double_buffer[0] == '1';
    SDL_version sdl = {};
    SDL_GetVersion(&sdl);
    const bool atomic_sdl = SDL_VERSIONNUM(sdl.major, sdl.minor, sdl.patch) < SDL_VERSIONNUM(2, 0, 16);
    g_tracker.swap_returns_after_flip = double_buffer_hint || (atomic_sdl && !native_fence_sync);
    LOGI("Latency trace: EGL_ANDROID_native_fence_sync={} SDL_VIDEO_DOUBLE_BUFFER={} -> {} page flip",
         native_fence_sync ? 1 : 0,
         double_buffer_hint ? 1 : 0,
         g_tracker.swap_returns_after_flip ? "blocking" : "fenced non-blocking");
    if (g_tracker.display == nullptr || g_tracker.create_sync == nullptr ||
        g_tracker.client_wait_sync == nullptr || g_tracker.destroy_sync == nullptr)
    {
        g_tracker.create_sync = nullptr;
        LOGW("Latency trace: EGL fence sync unavailable, display time ignores GPU completion");
    }
}

//===================================================================================
//===================================================================================
// Opens a DRM device and picks the CRTC that drives a mode (the one SDL scans out from) for
// vblank waits. False when the device drives no display.
bool openDisplayDevice(const char* path)
{
    const int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0)
    {
        return false;
    }

    drm_mode_card_res resources = {};
    if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &resources) != 0 || resources.count_crtcs == 0)
    {
        close(fd);
        return false;
    }
    std::vector<uint32_t> crtc_ids(resources.count_crtcs);
    drm_mode_card_res crtc_query = {};
    crtc_query.crtc_id_ptr = reinterpret_cast<uint64_t>(crtc_ids.data());
    crtc_query.count_crtcs = resources.count_crtcs;
    if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &crtc_query) != 0)
    {
        close(fd);
        return false;
    }

    for (uint32_t pipe = 0; pipe < crtc_ids.size(); pipe++)
    {
        drm_mode_crtc crtc = {};
        crtc.crtc_id = crtc_ids[pipe];
        if (ioctl(fd, DRM_IOCTL_MODE_GETCRTC, &crtc) != 0 || !crtc.mode_valid)
        {
            continue;
        }
        if (crtc.mode.clock > 0 && crtc.mode.htotal > 0 && crtc.mode.vtotal > 0)
        {
            const double period_s = static_cast<double>(crtc.mode.htotal) * crtc.mode.vtotal /
                                    (static_cast<double>(crtc.mode.clock) * 1000.0);
            g_tracker.refresh_period = std::chrono::nanoseconds(static_cast<int64_t>(period_s * 1e9));
        }
        if (pipe == 1)
        {
            g_tracker.vblank_pipe_bits = _DRM_VBLANK_SECONDARY;
        }
        else if (pipe > 1)
        {
            g_tracker.vblank_pipe_bits = (pipe << _DRM_VBLANK_HIGH_CRTC_SHIFT) & _DRM_VBLANK_HIGH_CRTC_MASK;
        }
        g_tracker.drm_fd = fd;
        LOGI("Latency trace: KMS display times from {} CRTC {} (pipe {}) {}x{} period {:.3f} ms",
             path,
             crtc.crtc_id,
             pipe,
             crtc.mode.hdisplay,
             crtc.mode.vdisplay,
             std::chrono::duration<double, std::milli>(g_tracker.refresh_period).count());
        return true;
    }

    close(fd);
    return false;
}

//===================================================================================
//===================================================================================
// Finds the display's DRM device once. Runs on the tracker thread after the first swap, when
// SDL has already set the mode. It is not always card0: on the Raspberry Pi 4 the GPU and the
// display controller are separate devices, and either can come first.
void resolveDrm()
{
    if (g_tracker.drm_resolved)
    {
        return;
    }
    g_tracker.drm_resolved = true;
    for (int card = 0; card < 4; card++)
    {
        const std::string path = "/dev/dri/card" + std::to_string(card);
        if (openDisplayDevice(path.c_str()))
        {
            return;
        }
    }
    LOGW("Latency trace: no DRM device with an active display, display time = swap end");
}

//===================================================================================
//===================================================================================
// Waits for a vblank `relative` vblanks from now (0 = report the last one) and returns
// its CLOCK_MONOTONIC timestamp, the clock Clock (steady_clock) uses on Linux.
bool waitVblank(uint32_t relative, TimePoint& vblank_tp)
{
    drm_wait_vblank vblank = {};
    vblank.request.type = static_cast<drm_vblank_seq_type>(_DRM_VBLANK_RELATIVE | g_tracker.vblank_pipe_bits);
    vblank.request.sequence = relative;
    if (ioctl(g_tracker.drm_fd, DRM_IOCTL_WAIT_VBLANK, &vblank) != 0)
    {
        return false;
    }
    vblank_tp = TimePoint(std::chrono::seconds(vblank.reply.tval_sec) +
                          std::chrono::microseconds(vblank.reply.tval_usec));
    return true;
}

//===================================================================================
//===================================================================================
// Display time of a swap. With SDL's blocking page flip (Mali EGL on the Radxa ZERO 3
// has no EGL_ANDROID_native_fence_sync) the swap returns ~0.1 ms after the vblank that
// showed the frame, so that vblank is the display time. With the fenced non-blocking
// flip it is the first vblank after the flip was queued (swap end) and the GPU finished
// the frame (fence); if the tracker thread woke after that vblank already passed, it is
// reconstructed from the last vblank and the refresh period.
TimePoint estimateDisplayTime(const PendingSwap& swap)
{
    TimePoint ready = swap.swap_end;
    TimePoint gpu_done = swap.swap_end;
    if (swap.fence != nullptr)
    {
        g_tracker.client_wait_sync(g_tracker.display, swap.fence, 0, kFenceTimeoutNs);
        gpu_done = Clock::now();
        ready = std::max(ready, gpu_done);
        g_tracker.destroy_sync(g_tracker.display, swap.fence);
    }

    resolveDrm();
    if (g_tracker.drm_fd < 0)
    {
        return swap.swap_end;
    }

    TimePoint last_vblank{};
    if (!waitVblank(0, last_vblank))
    {
        return swap.swap_end;
    }

    // Vblank at or before the swap end.
    TimePoint vblank_before_swap_end = last_vblank;
    if (vblank_before_swap_end > swap.swap_end)
    {
        const auto back = (vblank_before_swap_end - swap.swap_end) / g_tracker.refresh_period + 1;
        vblank_before_swap_end -= back * g_tracker.refresh_period;
    }
    // Blocking page flip: the swap returned right after the vblank that showed the frame.
    if (g_tracker.swap_returns_after_flip)
    {
        return vblank_before_swap_end;
    }

    if (last_vblank >= ready)
    {
        const auto missed = (last_vblank - ready) / g_tracker.refresh_period;
        return last_vblank - missed * g_tracker.refresh_period;
    }
    TimePoint next_vblank{};
    if (!waitVblank(1, next_vblank))
    {
        return swap.swap_end;
    }
    return next_vblank;
}

//===================================================================================
//===================================================================================
// Tracker thread: turns queued swaps into display times for the latency trace.
void trackerThreadProc()
{
    while (true)
    {
        PendingSwap swap;
        {
            std::unique_lock<std::mutex> lock(g_tracker.mutex);
            g_tracker.cv.wait(lock, [] { return !g_tracker.queue.empty(); });
            swap = g_tracker.queue.front();
            g_tracker.queue.pop_front();
        }
        const TimePoint display_tp = estimateDisplayTime(swap);
        gs::latency::markDisplayed(swap.frame_id, swap.swap_end, display_tp);
    }
}

}

//===================================================================================
//===================================================================================
// Inserts an EGL fence after the frame's GL commands (render thread, before the swap).
void* createGpuFence()
{
    std::lock_guard<std::mutex> lock(g_tracker.mutex);
    resolveEglLocked();
    // A blocking flip has completed when the swap returns; no GPU fence is needed.
    if (g_tracker.create_sync == nullptr || g_tracker.swap_returns_after_flip)
    {
        return nullptr;
    }
    const EGLint attribs[] = {kEglNone};
    return g_tracker.create_sync(g_tracker.display, kEglSyncFenceKhr, attribs);
}

//===================================================================================
//===================================================================================
// Queues a swapped video frame for the tracker thread, which reports its display time.
void trackSwap(uint32_t frame_id, TimePoint swap_end, void* fence)
{
    {
        std::lock_guard<std::mutex> lock(g_tracker.mutex);
        if (!g_tracker.thread_started)
        {
            // Lives for the whole process, like the other GS worker threads.
            g_tracker.thread_started = true;
            std::thread(trackerThreadProc).detach();
        }
        constexpr size_t kMaxPendingSwaps = 8;
        if (g_tracker.queue.size() >= kMaxPendingSwaps)
        {
            if (fence != nullptr)
            {
                g_tracker.destroy_sync(g_tracker.display, fence);
            }
            return;
        }
        g_tracker.queue.push_back({frame_id, swap_end, static_cast<EGLSyncKHR>(fence)});
    }
    g_tracker.cv.notify_one();
}

}
