#include "android_surface_backend.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <android/native_window.h>

#include <cstring>

namespace
{
//===================================================================================
//===================================================================================
// Converts opaque surface handle to ANativeWindow pointer
ANativeWindow* asNativeWindow(void* surface_handle)
{
    return static_cast<ANativeWindow*>(surface_handle);
}
}

//===================================================================================
//===================================================================================
// Default constructor for GL surface backend
GsGlSurfaceBackend::GsGlSurfaceBackend() = default;

//===================================================================================
//===================================================================================
// Destructor - cleans up EGL resources and native window references
GsGlSurfaceBackend::~GsGlSurfaceBackend()
{
    destroyEgl();
    if (m_pending_window != nullptr)
    {
        ANativeWindow_release(asNativeWindow(m_pending_window));
        m_pending_window = nullptr;
    }
    if (m_window != nullptr)
    {
        ANativeWindow_release(asNativeWindow(m_window));
        m_window = nullptr;
    }
}

//===================================================================================
//===================================================================================
// Sets new surface handle to be applied on next frame
void GsGlSurfaceBackend::setSurface(void* surface_handle)
{
    if (m_pending_window != nullptr)
    {
        ANativeWindow_release(asNativeWindow(m_pending_window));
    }
    m_pending_window = surface_handle;
}

//===================================================================================
//===================================================================================
// Applies pending surface and initializes EGL context with requested vsync mode
bool GsGlSurfaceBackend::applyPendingSurface(bool vsync_enabled)
{
    destroyEgl();
    if (m_window != nullptr)
    {
        ANativeWindow_release(asNativeWindow(m_window));
        m_window = nullptr;
    }

    m_window = m_pending_window;
    m_pending_window = nullptr;

    if (m_window == nullptr)
    {
        return false;
    }

    return initEgl(vsync_enabled);
}

//===================================================================================
//===================================================================================
// Enables or disables vertical synchronization for buffer swaps (render thread only)
void GsGlSurfaceBackend::setVsync(bool enabled)
{
    const EGLDisplay display = static_cast<EGLDisplay>(m_egl_display);
    if (display != nullptr && display != EGL_NO_DISPLAY)
    {
        eglSwapInterval(display, enabled ? 1 : 0);
    }
}

//===================================================================================
//===================================================================================
// Swaps front and back buffers to display rendered content
bool GsGlSurfaceBackend::swapBuffers()
{
    if (!isReady())
    {
        return false;
    }

    return eglSwapBuffers(static_cast<EGLDisplay>(m_egl_display),
                          static_cast<EGLSurface>(m_egl_surface)) == EGL_TRUE;
}

//===================================================================================
//===================================================================================
// Returns the EGL frame id the next swapBuffers() will present (frame timestamps).
bool GsGlSurfaceBackend::nextFrameId(uint64_t& frame_id)
{
    if (!isReady() || m_get_next_frame_id == nullptr)
    {
        return false;
    }
    EGLuint64KHR id = 0;
    const auto get_next = reinterpret_cast<PFNEGLGETNEXTFRAMEIDANDROIDPROC>(m_get_next_frame_id);
    if (get_next(static_cast<EGLDisplay>(m_egl_display), static_cast<EGLSurface>(m_egl_surface), &id) != EGL_TRUE)
    {
        return false;
    }
    frame_id = static_cast<uint64_t>(id);
    return true;
}

//===================================================================================
//===================================================================================
// Returns the display present time of an earlier swapped frame (see frameTimeNs()).
bool GsGlSurfaceBackend::presentTimeNs(uint64_t frame_id, int64_t& present_ns, bool& final_result)
{
    return frameTimeNs(frame_id, EGL_DISPLAY_PRESENT_TIME_ANDROID, present_ns, final_result);
}

//===================================================================================
//===================================================================================
// Returns when the compositor took an earlier swapped frame (see frameTimeNs()).
bool GsGlSurfaceBackend::latchTimeNs(uint64_t frame_id, int64_t& latch_ns, bool& final_result)
{
    return frameTimeNs(frame_id, EGL_COMPOSITION_LATCH_TIME_ANDROID, latch_ns, final_result);
}

//===================================================================================
//===================================================================================
// Returns the time between two compositor runs, which follows the display refresh rate.
bool GsGlSurfaceBackend::compositeIntervalNs(int64_t& interval_ns)
{
    if (!isReady() || m_get_compositor_timing == nullptr)
    {
        return false;
    }
    const EGLint names[] = {EGL_COMPOSITE_INTERVAL_ANDROID};
    EGLnsecsANDROID values[1] = {0};
    const auto get_timing = reinterpret_cast<PFNEGLGETCOMPOSITORTIMINGANDROIDPROC>(m_get_compositor_timing);
    if (get_timing(static_cast<EGLDisplay>(m_egl_display),
                   static_cast<EGLSurface>(m_egl_surface),
                   1,
                   names,
                   values) != EGL_TRUE ||
        values[0] <= 0)
    {
        return false;
    }
    interval_ns = static_cast<int64_t>(values[0]);
    return true;
}

//===================================================================================
//===================================================================================
// Returns one timestamp of an earlier swapped frame. time_ns is CLOCK_MONOTONIC, the
// clock std::chrono::steady_clock uses on Android. final_result is set when no time will
// ever arrive for that frame (dropped, or too old to query).
bool GsGlSurfaceBackend::frameTimeNs(uint64_t frame_id, int32_t timestamp_name, int64_t& time_ns, bool& final_result)
{
    final_result = false;
    if (!isReady() || m_get_frame_timestamps == nullptr)
    {
        final_result = true;
        return false;
    }
    const EGLint names[] = {timestamp_name};
    EGLnsecsANDROID values[1] = {EGL_TIMESTAMP_PENDING_ANDROID};
    const auto get_timestamps = reinterpret_cast<PFNEGLGETFRAMETIMESTAMPSANDROIDPROC>(m_get_frame_timestamps);
    if (get_timestamps(static_cast<EGLDisplay>(m_egl_display),
                       static_cast<EGLSurface>(m_egl_surface),
                       static_cast<EGLuint64KHR>(frame_id),
                       1,
                       names,
                       values) != EGL_TRUE)
    {
        // EGL_BAD_ACCESS: the frame fell out of the timestamp history.
        final_result = true;
        return false;
    }
    if (values[0] == EGL_TIMESTAMP_PENDING_ANDROID)
    {
        return false;
    }
    if (values[0] == EGL_TIMESTAMP_INVALID_ANDROID || values[0] <= 0)
    {
        final_result = true;
        return false;
    }
    time_ns = static_cast<int64_t>(values[0]);
    final_result = true;
    return true;
}

//===================================================================================
//===================================================================================
// Checks if surface backend is ready for rendering
bool GsGlSurfaceBackend::isReady() const
{
    return m_egl_display != nullptr && m_egl_surface != nullptr && m_egl_context != nullptr;
}

//===================================================================================
//===================================================================================
// Returns current surface width in pixels
int GsGlSurfaceBackend::surfaceWidth() const
{
    return m_surface_width;
}

//===================================================================================
//===================================================================================
// Returns current surface height in pixels
int GsGlSurfaceBackend::surfaceHeight() const
{
    return m_surface_height;
}

//===================================================================================
//===================================================================================
// Initializes EGL display, surface and OpenGL ES context for current window
bool GsGlSurfaceBackend::initEgl(bool vsync_enabled)
{
    const EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (display == EGL_NO_DISPLAY)
    {
        return false;
    }
    if (eglInitialize(display, nullptr, nullptr) != EGL_TRUE)
    {
        return false;
    }

    constexpr EGLint config_attribs[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };

    EGLConfig config = nullptr;
    EGLint num_configs = 0;
    if (eglChooseConfig(display, config_attribs, &config, 1, &num_configs) != EGL_TRUE || num_configs != 1)
    {
        eglTerminate(display);
        return false;
    }

    const EGLSurface surface = eglCreateWindowSurface(display, config, asNativeWindow(m_window), nullptr);
    if (surface == EGL_NO_SURFACE)
    {
        eglTerminate(display);
        return false;
    }

    constexpr EGLint context_attribs[] = {
        EGL_CONTEXT_CLIENT_VERSION, 2,
        EGL_NONE
    };
    const EGLContext context = eglCreateContext(display, config, EGL_NO_CONTEXT, context_attribs);
    if (context == EGL_NO_CONTEXT)
    {
        eglDestroySurface(display, surface);
        eglTerminate(display);
        return false;
    }

    if (eglMakeCurrent(display, surface, surface, context) != EGL_TRUE)
    {
        eglDestroyContext(display, context);
        eglDestroySurface(display, surface);
        eglTerminate(display);
        return false;
    }

    eglSwapInterval(display, vsync_enabled ? 1 : 0);

    // Frame timestamps let the latency trace report when a frame actually reached the
    // display instead of when eglSwapBuffers returned (which hides SurfaceFlinger's
    // queue, composition and scanout).
    m_get_next_frame_id = nullptr;
    m_get_frame_timestamps = nullptr;
    m_get_compositor_timing = nullptr;
    const char* extensions = eglQueryString(display, EGL_EXTENSIONS);
    if (extensions != nullptr && std::strstr(extensions, "EGL_ANDROID_get_frame_timestamps") != nullptr &&
        eglSurfaceAttrib(display, surface, EGL_TIMESTAMPS_ANDROID, EGL_TRUE) == EGL_TRUE)
    {
        m_get_next_frame_id = reinterpret_cast<void*>(eglGetProcAddress("eglGetNextFrameIdANDROID"));
        m_get_frame_timestamps = reinterpret_cast<void*>(eglGetProcAddress("eglGetFrameTimestampsANDROID"));
        m_get_compositor_timing = reinterpret_cast<void*>(eglGetProcAddress("eglGetCompositorTimingANDROID"));
    }

    m_surface_width = ANativeWindow_getWidth(asNativeWindow(m_window));
    m_surface_height = ANativeWindow_getHeight(asNativeWindow(m_window));
    m_egl_display = display;
    m_egl_surface = surface;
    m_egl_context = context;
    return true;
}

//===================================================================================
//===================================================================================
// Destroys EGL context, surface and terminates display connection
void GsGlSurfaceBackend::destroyEgl()
{
    const EGLDisplay display = static_cast<EGLDisplay>(m_egl_display);
    const EGLSurface surface = static_cast<EGLSurface>(m_egl_surface);
    const EGLContext context = static_cast<EGLContext>(m_egl_context);

    if (display != nullptr && display != EGL_NO_DISPLAY)
    {
        eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }

    if (display != nullptr && display != EGL_NO_DISPLAY)
    {
        if (context != nullptr && context != EGL_NO_CONTEXT)
        {
            eglDestroyContext(display, context);
        }
        if (surface != nullptr && surface != EGL_NO_SURFACE)
        {
            eglDestroySurface(display, surface);
        }
        eglTerminate(display);
    }

    m_egl_display = nullptr;
    m_egl_surface = nullptr;
    m_egl_context = nullptr;
    m_get_next_frame_id = nullptr;
    m_get_frame_timestamps = nullptr;
    m_get_compositor_timing = nullptr;
    m_surface_width = 0;
    m_surface_height = 0;
}
