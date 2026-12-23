#pragma once

#include <cstdint>

//===================================================================================
//===================================================================================
// GL/EGL presentation backend for the Android-family ground stations.
//
// One interface, two implementations — pick exactly one per app in CMakeLists:
//   android_surface_backend_window.cpp  phone/tablet: ES2 context on an
//                                       ANativeWindow surface, presents with
//                                       eglSwapBuffers.
//   android_surface_backend_offscreen.cpp
//                                       headsets (GS_HEADSET, e.g. Quest): ES3
//                                       context created in the headset compositor
//                                       thread's share group on a small pbuffer.
//                                       Nothing is presented here; the renderer
//                                       draws into an FBO whose color texture the
//                                       compositor thread samples (see
//                                       headset_compositor_bridge.h).
//
// The two are not variants of one algorithm — every non-trivial method body
// differs — so they are deliberately separate translation units rather than one
// file behind #ifdefs. This header exists so the interface cannot drift between
// them.
class GsGlSurfaceBackend
{
public:
    GsGlSurfaceBackend();
    ~GsGlSurfaceBackend();

    // The window implementation takes ownership of an ANativeWindow reference.
    // The offscreen implementation ignores the pointer value entirely: any non-null
    // handle means "(re-)initialize EGL on the next applyPendingSurface()" and
    // null means "tear down".
    void setSurface(void* surface_handle);
    bool applyPendingSurface(bool vsync_enabled);
    // Render thread only: eglSwapInterval() needs the context current on the caller.
    void setVsync(bool enabled);
    bool swapBuffers();
    // Present-time measurement (EGL_ANDROID_get_frame_timestamps). nextFrameId()
    // returns the id the next swapBuffers() will get; presentTimeNs() later returns
    // when that frame actually reached the display (CLOCK_MONOTONIC ns), or false
    // while it is pending or when the extension is unavailable. The offscreen
    // implementation presents nothing and always returns false.
    bool nextFrameId(uint64_t& frame_id);
    bool presentTimeNs(uint64_t frame_id, int64_t& present_ns, bool& final_result);
    // Same contract as presentTimeNs(): when the compositor took the frame.
    bool latchTimeNs(uint64_t frame_id, int64_t& latch_ns, bool& final_result);
    // Compositor period, false when unknown (always for the offscreen implementation).
    bool compositeIntervalNs(int64_t& interval_ns);
    bool isReady() const;
    int surfaceWidth() const;
    int surfaceHeight() const;

private:
    bool initEgl(bool vsync_enabled);
    void destroyEgl();
    bool frameTimeNs(uint64_t frame_id, int32_t timestamp_name, int64_t& time_ns, bool& final_result);

    // Currently applied ANativeWindow. Unused by the offscreen implementation,
    // which never creates a window surface.
    void* m_window = nullptr;
    void* m_pending_window = nullptr;
    void* m_egl_display = nullptr;
    void* m_egl_surface = nullptr;
    void* m_egl_context = nullptr;
    // EGL_ANDROID_get_frame_timestamps entry points (window implementation only).
    void* m_get_next_frame_id = nullptr;
    void* m_get_frame_timestamps = nullptr;
    void* m_get_compositor_timing = nullptr;
    int m_surface_width = 0;
    int m_surface_height = 0;
};
