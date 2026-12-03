// Oculus Go headset runtime (VrApi).
//
// Owns one thread that:
//   - creates the master ES3 EGL context and publishes it through
//     headset_compositor_bridge, so the shared GS renderer (offscreen backend) creates its
//     own context in the same share group and draws into a texture this thread can sample;
//   - initializes VrApi and enters VR mode on the activity's Android Surface while the
//     activity is resumed and the surface exists (VrApi.h lifecycle rules);
//   - every display frame samples the renderer's 1280x720 texture into a VrApi swapchain
//     and submits it as a head-locked screen, flat (projection layer) or curved
//     (cylinder layer) as selected in VR Settings;
//   - reads the Go controller through the VrApi input API and forwards ImGui keys to the
//     renderer through the bridge's key queue.
//
// The Go cannot run OpenXR (no runtime) and its system driver only accepts VrApi requests
// up to ~1.1.35, so this file requests API 1.1.34 and links the Go's own 1.1.34 loader.
// See third_party/vrapi/README.md.

#include <jni.h>
#include <android/native_window_jni.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <GLES3/gl32.h>
#include <sys/prctl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "Log.h"
#include "android_jni_shared.h"
#include "headset_compositor_bridge.h"
#include "gs_shared_state.h"
#include "gs_latency_trace.h"
#include "imgui.h"
#include "mcp/gs_mcp_server.h"

#include "VrApi.h"
#include "VrApi_Helpers.h"
#include "VrApi_Input.h"

namespace
{

// Must equal the renderer's offscreen FBO size; the panel is a 1:1 copy of it.
constexpr int k_panel_width = 1280;
constexpr int k_panel_height = 720;

// Virtual screen size in metres, shared with the Quest build's quad and the VR Settings
// resolution estimate. Its distance, tilt, shape and curvature come from the GS
// "VR Settings" menu (screenVrDistance / screenVrTiltDeg / screenVrCurved /
// screenVrCurvatureAngleDeg), with the same limits as the Quest runtime.
constexpr float k_panel_size_x_m = kHeadsetScreenWidthM;
constexpr float k_panel_size_y_m = kHeadsetScreenHeightM;
constexpr float k_panel_distance_min_m = 1.0f;
constexpr float k_panel_distance_max_m = 3.0f;
constexpr float k_panel_tilt_max_deg = 20.0f;
// Curved screen arc limits, same as the menu and the Quest cylinder layer.
constexpr float k_panel_curvature_min_deg = 30.0f;
constexpr float k_panel_curvature_max_deg = 85.0f;
// Used when VrApi does not report an IPD (the Go's lens setup logs iad=0.063).
constexpr float k_default_ipd_m = 0.063f;

// VrApi version requested from the runtime. The bundled loader (the Go's own
// /system/lib64/libvrapi.so) aborts unless this equals its own version exactly, and the
// Go driver rejects anything newer than ~1.1.35.
constexpr int k_vrapi_minor_version = 34;

// Go CPU/GPU clock levels while in VR mode (the runtime reports levels 0..5).
// VrApi pins each cluster to one frequency (scaling_min = max). The CPU level only moves
// cpu0-1 (level 2: 1286 MHz, levels 3-4: 1593 MHz); cpu2-3, where the JPEG decoder
// mostly runs, stay at 1056 MHz at every level, so higher levels did not measurably
// speed up decode (within run-to-run noise) and only add heat.
constexpr int k_cpu_level = 2;
constexpr int k_gpu_level = 2;

// Latest moment, before a frame's predicted display time, at which renderFrame() still
// samples the renderer texture (late latch). Submitting later than VrApi's deadline makes
// the compositor repeat the previous frame (VrApi log "Stale="). Measured on the Go:
// 28 ms gave ~0.6 stale frames/s; 32 ms gave none at 50 fps and ~1 per minute at 30 fps.
// Each ms less lead is a ms less latency, so keep the margin for heavier GPU load.
constexpr double k_latch_lead_s = 0.032;


//===================================================================================
//===================================================================================
// Builds the VrApi TexCoordsFromTanAngles matrix that shows the 1280x720 image on a flat
// k_panel_size_x_m x k_panel_size_y_m screen centred `distance` metres in front of the
// head, pitched by `tilt_rad` about its horizontal axis (positive = top towards the
// viewer, as in the Quest quad's pose), seen from an eye at (eye_x, 0, 0) in head space.
//
// VrApi feeds each screen point to the layer as the eye-space vector (tanX, tanY, -1, 1)
// and samples texture2DProj() with (S, T, Q) = M * that vector, so a full homography is
// allowed. A panel point for panel coords (a, b) in [-1, 1] is
//   P = C + a * R + b * U,  C = (-eye_x, 0, -distance) relative to the eye,
//   R = (W/2, 0, 0),  U = (0, H/2 * cos(tilt), H/2 * sin(tilt)),
// whose homogeneous tan coords (P.x, P.y, -P.z) are G * (a, b, 1). Inverting G and
// mapping a, b to texture s, t = (a + 1) / 2, (b + 1) / 2 gives the matrix; its third
// column is negated because VrApi's input has z = -1. The per-eye eye_x offset gives
// the stereo disparity that makes the screen appear at `distance`.
ovrMatrix4f panelTexCoordsFromTanAngles(float distance, float tilt_rad, float eye_x)
{
    const float rx = 0.5f * k_panel_size_x_m;
    const float uy = 0.5f * k_panel_size_y_m * std::cos(tilt_rad);
    const float uz = 0.5f * k_panel_size_y_m * std::sin(tilt_rad);
    const float g[3][3] = {
        {rx, 0.0f, -eye_x},
        {0.0f, uy, 0.0f},
        {0.0f, -uz, distance},
    };

    // 3x3 inverse via the adjugate.
    const float c00 = g[1][1] * g[2][2] - g[1][2] * g[2][1];
    const float c01 = g[1][2] * g[2][0] - g[1][0] * g[2][2];
    const float c02 = g[1][0] * g[2][1] - g[1][1] * g[2][0];
    const float det = g[0][0] * c00 + g[0][1] * c01 + g[0][2] * c02;
    const float inv_det = 1.0f / det;
    float inv[3][3];
    inv[0][0] = c00 * inv_det;
    inv[0][1] = (g[0][2] * g[2][1] - g[0][1] * g[2][2]) * inv_det;
    inv[0][2] = (g[0][1] * g[1][2] - g[0][2] * g[1][1]) * inv_det;
    inv[1][0] = c01 * inv_det;
    inv[1][1] = (g[0][0] * g[2][2] - g[0][2] * g[2][0]) * inv_det;
    inv[1][2] = (g[0][2] * g[1][0] - g[0][0] * g[1][2]) * inv_det;
    inv[2][0] = c02 * inv_det;
    inv[2][1] = (g[0][1] * g[2][0] - g[0][0] * g[2][1]) * inv_det;
    inv[2][2] = (g[0][0] * g[1][1] - g[0][1] * g[1][0]) * inv_det;

    // (s, t, q) = T * inv * (tanX, tanY, 1), T = [[.5, 0, .5], [0, .5, .5], [0, 0, 1]].
    float k[3][3];
    for (int col = 0; col < 3; col++)
    {
        k[0][col] = 0.5f * inv[0][col] + 0.5f * inv[2][col];
        k[1][col] = 0.5f * inv[1][col] + 0.5f * inv[2][col];
        k[2][col] = inv[2][col];
    }

    ovrMatrix4f m{};
    for (int row = 0; row < 3; row++)
    {
        m.M[row][0] = k[row][0];
        m.M[row][1] = k[row][1];
        m.M[row][2] = -k[row][2];
        m.M[row][3] = 0.0f;
    }
    m.M[3][3] = 1.0f;
    return m;
}

//===================================================================================
//===================================================================================
// Builds the TexCoordsFromTanAngles matrix of a VRAPI_LAYER_TYPE_CYLINDER2 layer for a
// cylinder centred on the head with radius `distance`, its axis pitched by `tilt_rad`
// about the head's horizontal axis (same pose as the Quest cylinder layer: positive =
// top towards the viewer), seen from an eye at (eye_x, 0, 0) in head space.
//
// The Go runtime's hemicylinder shader (LAYER_HEMICYL in libvrapiimpl.so, VrDriver 18)
// uses the matrix like this:
//   dir    = mat3(M) * (tanX, tanY, -1)          ray direction in cylinder space
//   origin = (M[0][3], M[1][3], M[2][3])         eye position in cylinder space
//   radius = M[3][3]
//   hit    = origin + dir * f on the circle x^2 + z^2 = radius^2 (far intersection)
//   s = 0.5 + atan(hit.x, -hit.z) / pi           180 degrees of arc across s 0..1
//   t = 0.5 - hit.y                              one cylinder-space unit of height
// then applies TextureMatrix (see cylinderTextureMatrix). Cylinder space here is head
// space rotated by -tilt and scaled by 1 / distance, so the radius is 1.
ovrMatrix4f cylinderTexCoordsFromTanAngles(float distance, float tilt_rad, float eye_x)
{
    const float c = std::cos(tilt_rad);
    const float s = std::sin(tilt_rad);
    ovrMatrix4f m{};
    // Rotation by -tilt about x: head-space directions into cylinder space.
    m.M[0][0] = 1.0f;
    m.M[1][1] = c;
    m.M[1][2] = s;
    m.M[2][1] = -s;
    m.M[2][2] = c;
    // The eye's offset lies on the x axis, which the pitch rotation leaves unchanged.
    m.M[0][3] = eye_x / distance;
    m.M[1][3] = 0.0f;
    m.M[2][3] = 0.0f;
    m.M[3][3] = 1.0f;
    return m;
}

//===================================================================================
//===================================================================================
// Builds the cylinder layer's TextureMatrix that maps the runtime's hemicylinder
// coordinates (s: 180 degrees of arc, t: one radius of height, top at t = 0) onto the
// 1280x720 image spread over `arc_rad` of arc. The image keeps the panel's 16:9 shape:
// its height on the cylinder is arc length * k_panel_size_y_m / k_panel_size_x_m (the
// Quest's XrCompositionLayerCylinderKHR aspectRatio). The swapchain image is upright in
// GL convention (top row at t = 1), so the vertical mapping is flipped.
ovrMatrix4f cylinderTextureMatrix(float arc_rad)
{
    const float pi = static_cast<float>(M_PI);
    const float height_in_radii = arc_rad * k_panel_size_y_m / k_panel_size_x_m;
    const float scale_x = pi / arc_rad;
    const float scale_y = -1.0f / height_in_radii;
    ovrMatrix4f m{};
    m.M[0][0] = scale_x;
    m.M[0][2] = 0.5f - 0.5f * scale_x;
    m.M[1][1] = scale_y;
    m.M[1][2] = 0.5f - 0.5f * scale_y;
    m.M[2][2] = 1.0f;
    m.M[3][3] = 1.0f;
    return m;
}

//===================================================================================
//===================================================================================
// Auto-repeat state for one controller input mapped to an ImGui key.
struct KeyRepeat
{
    bool prev = false;
    std::chrono::steady_clock::time_point press_time{};
    std::chrono::steady_clock::time_point last_repeat{};
};

//===================================================================================
//===================================================================================
// VrApi compositor thread for the Oculus Go GS. One instance per process (g_runtime).
class GoVrApiRuntime
{
public:
    bool start(JNIEnv* env, jobject activity);
    void stop(JNIEnv* env);
    void setResumed(bool resumed);
    void setSurface(JNIEnv* env, jobject surface);
    bool isInVrMode() const;

private:
    void threadMain();
    bool initEgl();
    bool initVrApi(JNIEnv* env);
    void publishDisplayInfo();
    bool initSwapChain();
    bool initBlitPipeline();
    void runLoop();
    void enterVrModeIfWanted();
    void leaveVrMode();
    void renderFrame();
    void syncControllerInputs();
    void handleRepeat(bool current, KeyRepeat& repeat, ImGuiKey key);
    void shutdown();

    std::mutex m_start_mutex;
    std::thread m_thread;
    std::atomic<bool> m_stop_requested{false};
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_in_vr_mode{false};
    jobject m_activity_global = nullptr;

    // Activity state shared with the JNI (UI) thread, guarded by m_state_mutex.
    mutable std::mutex m_state_mutex;
    std::condition_variable m_state_cv;
    bool m_resumed = false;
    ANativeWindow* m_window = nullptr;
    // Window VrApi currently presents to. setSurface() waits until the runtime thread
    // has left VR mode on a window before releasing it.
    ANativeWindow* m_window_in_use = nullptr;

    ovrJava m_java{};
    bool m_vrapi_initialized = false;
    ovrMobile* m_ovr = nullptr;

    EGLDisplay m_egl_display = EGL_NO_DISPLAY;
    EGLConfig m_egl_config = nullptr;
    EGLContext m_egl_context = EGL_NO_CONTEXT;
    EGLSurface m_egl_surface = EGL_NO_SURFACE;

    ovrTextureSwapChain* m_swapchain = nullptr;
    int m_swapchain_length = 0;
    GLuint m_blit_fbo = 0;
    GLuint m_blit_program = 0;
    GLint m_blit_loc_tex = -1;
    GLuint m_blit_vbo = 0;
    long long m_frame_index = 1;
    // Screen shape of the last submitted frame, for a log line when it changes (-1 = none).
    int m_last_curved = -1;

    // Go controller state.
    bool m_remote_caps_known = false;
    ovrDeviceID m_remote_id = 0;
    uint16_t m_trackpad_max_x = 0;
    uint16_t m_trackpad_max_y = 0;
    // Arrow key chosen by the sector of the current touchpad click; latched at press.
    ImGuiKey m_touchpad_click_key = ImGuiKey_None;
    KeyRepeat m_repeat_trigger;
    KeyRepeat m_repeat_touchpad;
    KeyRepeat m_repeat_back;
};

GoVrApiRuntime g_runtime;

} // namespace

//===================================================================================
//===================================================================================
// Starts the VrApi thread. Called from MainActivity.onCreate before the GS native handle
// is created, so the shared EGL context is published before the renderer needs it.
bool GoVrApiRuntime::start(JNIEnv* env, jobject activity)
{
    std::lock_guard<std::mutex> lock(m_start_mutex);
    if (m_thread.joinable())
    {
        return true;
    }
    if (env == nullptr || activity == nullptr)
    {
        LOGE("VrApi start failed: null env/activity");
        return false;
    }
    m_activity_global = env->NewGlobalRef(activity);
    if (m_activity_global == nullptr)
    {
        LOGE("VrApi start failed: NewGlobalRef(activity) failed");
        return false;
    }
    m_stop_requested.store(false);
    gs::mcp::setInjectedInputEnabled(false);
    LOGI("VrApi: start requested");
    m_thread = std::thread(&GoVrApiRuntime::threadMain, this);
    return true;
}

//===================================================================================
//===================================================================================
// Stops the VrApi thread (leaving VR mode and releasing all VrApi/EGL resources) and
// waits for it to exit.
void GoVrApiRuntime::stop(JNIEnv* env)
{
    std::lock_guard<std::mutex> lock(m_start_mutex);
    m_stop_requested.store(true);
    m_state_cv.notify_all();
    LOGI("VrApi: stop requested");
    if (m_thread.joinable())
    {
        m_thread.join();
    }
    if (env != nullptr && m_activity_global != nullptr)
    {
        env->DeleteGlobalRef(m_activity_global);
        m_activity_global = nullptr;
    }
}

//===================================================================================
//===================================================================================
// Records the activity's resumed state; VR mode is entered only while resumed.
void GoVrApiRuntime::setResumed(bool resumed)
{
    std::lock_guard<std::mutex> lock(m_state_mutex);
    m_resumed = resumed;
    m_state_cv.notify_all();
}

//===================================================================================
//===================================================================================
// Hands the activity's Surface (or null when it is destroyed) to the VrApi thread.
// When a window is replaced or removed, this blocks until the VrApi thread has left VR
// mode on it: Android may free the surface as soon as surfaceDestroyed() returns, and
// VrApi's timewarp must not present to it after that.
void GoVrApiRuntime::setSurface(JNIEnv* env, jobject surface)
{
    ANativeWindow* new_window = (surface != nullptr) ? ANativeWindow_fromSurface(env, surface) : nullptr;
    ANativeWindow* old_window = nullptr;
    {
        std::unique_lock<std::mutex> lock(m_state_mutex);
        if (new_window != nullptr && new_window == m_window)
        {
            // surfaceChanged() for the same surface: drop the extra reference just taken.
            lock.unlock();
            ANativeWindow_release(new_window);
            return;
        }
        old_window = m_window;
        m_window = new_window;
        m_state_cv.notify_all();
        if (old_window != nullptr)
        {
            m_state_cv.wait(lock, [&]
            {
                return m_window_in_use != old_window || !m_running.load();
            });
        }
    }
    if (old_window != nullptr)
    {
        ANativeWindow_release(old_window);
    }
    LOGI("VrApi: surface {}", new_window != nullptr ? "set" : "cleared");
}

//===================================================================================
//===================================================================================
// True while VrApi is in VR mode (the GS is visible in the headset).
bool GoVrApiRuntime::isInVrMode() const
{
    return m_in_vr_mode.load();
}

//===================================================================================
//===================================================================================
// Thread body: attach to the JVM, initialize EGL and VrApi, run the frame loop, clean up.
void GoVrApiRuntime::threadMain()
{
    prctl(PR_SET_NAME, reinterpret_cast<long>("GoVrApi"), 0, 0, 0);
    JNIEnv* env = nullptr;
    JavaVM* vm = androidGetJavaVm();
    if (vm == nullptr || vm->AttachCurrentThread(&env, nullptr) != JNI_OK || env == nullptr)
    {
        LOGE("VrApi thread: failed to attach JVM");
        return;
    }
    m_running.store(true);
    LOGI("VrApi: thread attached");

    // EGL first: publishing the share context early lets the renderer create its context
    // (it waits for it) while VrApi is still initializing.
    if (initEgl() && initVrApi(env) && initSwapChain() && initBlitPipeline())
    {
        runLoop();
    }

    shutdown();
    {
        std::lock_guard<std::mutex> lock(m_state_mutex);
        m_running.store(false);
    }
    // Wake a setSurface() that may be waiting for this thread to release a window.
    m_state_cv.notify_all();
    vm->DetachCurrentThread();
    LOGI("VrApi: thread detached");
}

//===================================================================================
//===================================================================================
// Creates the master ES3 context on a 16x16 pbuffer and publishes it for the renderer's
// share group. VrApi presents to the window itself, so no window surface is created here.
bool GoVrApiRuntime::initEgl()
{
    m_egl_display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (m_egl_display == EGL_NO_DISPLAY)
    {
        LOGE("VrApi: eglGetDisplay failed: 0x{:X}", eglGetError());
        return false;
    }
    EGLint major = 0;
    EGLint minor = 0;
    if (eglInitialize(m_egl_display, &major, &minor) != EGL_TRUE)
    {
        LOGE("VrApi: eglInitialize failed: 0x{:X}", eglGetError());
        m_egl_display = EGL_NO_DISPLAY;
        return false;
    }

    const EGLint config_attribs[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_DEPTH_SIZE, 0,
        EGL_STENCIL_SIZE, 0,
        EGL_SAMPLES, 0,
        EGL_NONE
    };
    EGLint num = 0;
    if (eglChooseConfig(m_egl_display, config_attribs, &m_egl_config, 1, &num) != EGL_TRUE || num == 0)
    {
        LOGE("VrApi: eglChooseConfig found no ES3 pbuffer config: 0x{:X}", eglGetError());
        return false;
    }
    const EGLint ctx_attribs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    m_egl_context = eglCreateContext(m_egl_display, m_egl_config, EGL_NO_CONTEXT, ctx_attribs);
    if (m_egl_context == EGL_NO_CONTEXT)
    {
        LOGE("VrApi: eglCreateContext(ES3) failed: 0x{:X}", eglGetError());
        return false;
    }
    const EGLint surf_attribs[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
    m_egl_surface = eglCreatePbufferSurface(m_egl_display, m_egl_config, surf_attribs);
    if (m_egl_surface == EGL_NO_SURFACE)
    {
        LOGE("VrApi: eglCreatePbufferSurface failed: 0x{:X}", eglGetError());
        return false;
    }
    if (eglMakeCurrent(m_egl_display, m_egl_surface, m_egl_surface, m_egl_context) != EGL_TRUE)
    {
        LOGE("VrApi: eglMakeCurrent failed: 0x{:X}", eglGetError());
        return false;
    }
    const char* gl_version = reinterpret_cast<const char*>(glGetString(GL_VERSION));
    const char* gl_renderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
    LOGI("VrApi: EGL {}.{}, '{}' on '{}'", major, minor,
         gl_version != nullptr ? gl_version : "?", gl_renderer != nullptr ? gl_renderer : "?");

    gs::headset::setSharedEglContext(m_egl_context);
    LOGI("VrApi: shared EGL context published for renderer share group");
    return true;
}

//===================================================================================
//===================================================================================
// Initializes VrApi for this thread, requesting API 1.1.34 (see k_vrapi_minor_version).
bool GoVrApiRuntime::initVrApi(JNIEnv* env)
{
    m_java.Vm = androidGetJavaVm();
    m_java.Env = env;
    m_java.ActivityObject = m_activity_global;

    ovrInitParms init_parms = vrapi_DefaultInitParms(&m_java);
    init_parms.GraphicsAPI = VRAPI_GRAPHICS_API_OPENGL_ES_3;
    // The SDK 1.50 headers keep identical 64-bit struct sizes for every type that exists
    // in 1.1.23..1.1.50, so requesting 1.1.34 with them is binary-safe as long as nothing
    // newer than 1.1.34 is called.
    init_parms.MinorVersion = k_vrapi_minor_version;
    const int32_t result = vrapi_Initialize(&init_parms);
    if (result != VRAPI_INITIALIZE_SUCCESS)
    {
        LOGE("VrApi: vrapi_Initialize failed: {}", result);
        return false;
    }
    m_vrapi_initialized = true;
    LOGI("VrApi: initialized, runtime {}, device type {}, display {}x{} @ {:.0f} Hz",
         vrapi_GetVersionString(),
         vrapi_GetSystemPropertyInt(&m_java, VRAPI_SYS_PROP_DEVICE_TYPE),
         vrapi_GetSystemPropertyInt(&m_java, VRAPI_SYS_PROP_DISPLAY_PIXELS_WIDE),
         vrapi_GetSystemPropertyInt(&m_java, VRAPI_SYS_PROP_DISPLAY_PIXELS_HIGH),
         vrapi_GetSystemPropertyFloat(&m_java, VRAPI_SYS_PROP_DISPLAY_REFRESH_RATE));
    publishDisplayInfo();
    return true;
}

//===================================================================================
//===================================================================================
// Publishes the per-eye display density for the VR Settings resolution estimate. The Go
// has one landscape panel split between the eyes, and VrApi's suggested eye FOV is the
// field the compositor maps onto each half; the half's width is assumed to cover that
// FOV horizontally (its 1440 px height extends past the lens field, see HeadsetDisplayInfo).
void GoVrApiRuntime::publishDisplayInfo()
{
    constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;
    const int display_width = vrapi_GetSystemPropertyInt(&m_java, VRAPI_SYS_PROP_DISPLAY_PIXELS_WIDE);
    const int display_height = vrapi_GetSystemPropertyInt(&m_java, VRAPI_SYS_PROP_DISPLAY_PIXELS_HIGH);
    const float fov_x_deg = vrapi_GetSystemPropertyFloat(&m_java, VRAPI_SYS_PROP_SUGGESTED_EYE_FOV_DEGREES_X);
    const float fov_y_deg = vrapi_GetSystemPropertyFloat(&m_java, VRAPI_SYS_PROP_SUGGESTED_EYE_FOV_DEGREES_Y);
    if (display_width <= 0 || display_height <= 0 || fov_x_deg <= 0.0f || fov_y_deg <= 0.0f)
    {
        LOGW("VrApi: display info unavailable ({}x{}, fov {:.1f}x{:.1f})",
             display_width, display_height, fov_x_deg, fov_y_deg);
        return;
    }
    // The panel is landscape with the eyes side by side.
    const float eye_width_px = 0.5f * static_cast<float>(std::max(display_width, display_height));
    const float eye_height_px = static_cast<float>(std::min(display_width, display_height));
    const float fov_tan_x = 2.0f * std::tan(0.5f * fov_x_deg * kDegToRad);
    const float fov_tan_y = 2.0f * std::tan(0.5f * fov_y_deg * kDegToRad);
    s_headsetDisplayInfo.fovTanX.store(fov_tan_x, std::memory_order_relaxed);
    s_headsetDisplayInfo.fovTanY.store(fov_tan_y, std::memory_order_relaxed);
    s_headsetDisplayInfo.pixelsPerTan.store(eye_width_px / fov_tan_x, std::memory_order_relaxed);
    LOGI("VrApi: eye display {:.0f}x{:.0f} px over fov {:.1f}x{:.1f} deg",
         eye_width_px, eye_height_px, fov_x_deg, fov_y_deg);
}

//===================================================================================
//===================================================================================
// Creates the panel swapchain (one image set, used for both eyes) and the matrix that
// maps view tan-angles onto it, so the 1280x720 image covers exactly the panel area.
bool GoVrApiRuntime::initSwapChain()
{
    m_swapchain = vrapi_CreateTextureSwapChain3(VRAPI_TEXTURE_TYPE_2D, GL_RGBA8,
                                                k_panel_width, k_panel_height, 1, 3);
    if (m_swapchain == nullptr)
    {
        LOGE("VrApi: vrapi_CreateTextureSwapChain3 failed");
        return false;
    }
    m_swapchain_length = vrapi_GetTextureSwapChainLength(m_swapchain);
    for (int i = 0; i < m_swapchain_length; i++)
    {
        glBindTexture(GL_TEXTURE_2D, vrapi_GetTextureSwapChainHandle(m_swapchain, i));
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        // Outside the panel the layer must be black, not the smeared edge pixels.
        // CLIP_TO_TEXTURE_RECT handles that in the compositor; the black border is a
        // second line of defence.
        static const GLfloat k_black[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_BORDER);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_BORDER);
        glTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, k_black);
    }
    glBindTexture(GL_TEXTURE_2D, 0);
    glGenFramebuffers(1, &m_blit_fbo);
    LOGI("VrApi: panel swapchain {}x{} x{}", k_panel_width, k_panel_height, m_swapchain_length);
    return true;
}

//===================================================================================
//===================================================================================
// Compiles the fullscreen-quad shader that samples the renderer's shared texture into
// the current swapchain image.
bool GoVrApiRuntime::initBlitPipeline()
{
    static const char* k_vs = R"(#version 300 es
layout(location = 0) in vec2 a_pos;
out vec2 v_uv;
void main()
{
    v_uv = vec2((a_pos.x + 1.0) * 0.5, (a_pos.y + 1.0) * 0.5);
    gl_Position = vec4(a_pos, 0.0, 1.0);
}
)";
    static const char* k_fs = R"(#version 300 es
precision mediump float;
in vec2 v_uv;
uniform sampler2D u_tex;
out vec4 frag;
void main() { frag = texture(u_tex, v_uv); }
)";

    auto compile = [](GLenum stage, const char* src) -> GLuint
    {
        const GLuint shader = glCreateShader(stage);
        glShaderSource(shader, 1, &src, nullptr);
        glCompileShader(shader);
        GLint ok = 0;
        glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
        if (ok == GL_FALSE)
        {
            char log[512] = {};
            glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
            LOGE("VrApi: shader compile failed: {}", log);
            glDeleteShader(shader);
            return 0;
        }
        return shader;
    };

    const GLuint vs = compile(GL_VERTEX_SHADER, k_vs);
    const GLuint fs = compile(GL_FRAGMENT_SHADER, k_fs);
    if (vs == 0 || fs == 0)
    {
        if (vs != 0)
        {
            glDeleteShader(vs);
        }
        if (fs != 0)
        {
            glDeleteShader(fs);
        }
        return false;
    }
    const GLuint program = glCreateProgram();
    glAttachShader(program, vs);
    glAttachShader(program, fs);
    glLinkProgram(program);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint linked = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (linked == GL_FALSE)
    {
        char log[512] = {};
        glGetProgramInfoLog(program, sizeof(log), nullptr, log);
        LOGE("VrApi: program link failed: {}", log);
        glDeleteProgram(program);
        return false;
    }
    m_blit_program = program;
    m_blit_loc_tex = glGetUniformLocation(program, "u_tex");

    static const float k_verts[] = {
        -1.0f, -1.0f,
         1.0f, -1.0f,
        -1.0f,  1.0f,
         1.0f,  1.0f,
    };
    glGenBuffers(1, &m_blit_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, m_blit_vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(k_verts), k_verts, GL_STATIC_DRAW);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    LOGI("VrApi: blit pipeline ready");
    return true;
}

//===================================================================================
//===================================================================================
// Main loop: follows the activity state into and out of VR mode and, while in VR mode,
// renders one frame per display refresh (vrapi_SubmitFrame2 paces the loop).
void GoVrApiRuntime::runLoop()
{
    while (!m_stop_requested.load())
    {
        enterVrModeIfWanted();
        if (m_ovr == nullptr)
        {
            std::unique_lock<std::mutex> lock(m_state_mutex);
            m_state_cv.wait_for(lock, std::chrono::milliseconds(100));
            continue;
        }
        syncControllerInputs();
        renderFrame();
    }
    leaveVrMode();
}

//===================================================================================
//===================================================================================
// Enters VR mode when the activity is resumed with a surface, and leaves it when either
// goes away or the surface changes (VrApi.h: VR mode lives between onResume/surface
// created and onPause/surface destroyed, whichever comes first).
void GoVrApiRuntime::enterVrModeIfWanted()
{
    ANativeWindow* window = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_state_mutex);
        const bool want = m_resumed && m_window != nullptr;
        if (m_ovr != nullptr && want && m_window == m_window_in_use)
        {
            return;
        }
        if (m_ovr == nullptr && !want)
        {
            return;
        }
        if (want && m_ovr == nullptr)
        {
            // Claimed under the lock so setSurface() cannot release it before we are done.
            m_window_in_use = m_window;
            window = m_window;
        }
    }

    if (window == nullptr)
    {
        leaveVrMode();
        return;
    }

    ovrModeParms parms = vrapi_DefaultModeParms(&m_java);
    // The activity sets its own fullscreen window flags.
    parms.Flags &= ~VRAPI_MODE_FLAG_RESET_WINDOW_FULLSCREEN;
    parms.Flags |= VRAPI_MODE_FLAG_NATIVE_WINDOW;
    parms.Display = reinterpret_cast<size_t>(m_egl_display);
    parms.WindowSurface = reinterpret_cast<size_t>(window);
    parms.ShareContext = reinterpret_cast<size_t>(m_egl_context);
    m_ovr = vrapi_EnterVrMode(&parms);
    if (m_ovr == nullptr)
    {
        LOGE("VrApi: vrapi_EnterVrMode failed");
        {
            std::lock_guard<std::mutex> lock(m_state_mutex);
            m_window_in_use = nullptr;
        }
        m_state_cv.notify_all();
        return;
    }
    vrapi_SetClockLevels(m_ovr, k_cpu_level, k_gpu_level);
    vrapi_SetPerfThread(m_ovr, VRAPI_PERF_THREAD_TYPE_MAIN, static_cast<uint32_t>(gettid()));
    m_in_vr_mode.store(true);
    gs::mcp::setInjectedInputEnabled(true);
    LOGI("VrApi: entered VR mode");
}

//===================================================================================
//===================================================================================
// Leaves VR mode if active and releases the claim on the window.
void GoVrApiRuntime::leaveVrMode()
{
    if (m_ovr != nullptr)
    {
        vrapi_LeaveVrMode(m_ovr);
        m_ovr = nullptr;
        m_in_vr_mode.store(false);
        gs::mcp::setInjectedInputEnabled(false);
        LOGI("VrApi: left VR mode");
    }
    {
        std::lock_guard<std::mutex> lock(m_state_mutex);
        m_window_in_use = nullptr;
    }
    m_state_cv.notify_all();
}

//===================================================================================
//===================================================================================
// Waits until the late-latch deadline (k_latch_lead_s before this frame's display time),
// then copies the renderer's latest texture into the next swapchain image and submits it as
// a FIXED_TO_VIEW (head-locked) layer: a projection layer mapping a flat virtual screen,
// or, when VR Settings select a curved screen, a cylinder layer (VRAPI_LAYER_TYPE_CYLINDER2)
// centred on the head. Each eye gets its own mapping at the configured distance, tilt and
// curvature, so the screen has correct stereo depth, like the Quest build's head-locked
// quad / cylinder layers.
void GoVrApiRuntime::renderFrame()
{
    const double display_time = vrapi_GetPredictedDisplayTime(m_ovr, m_frame_index);

    // Late latch. vrapi_SubmitFrame2 releases this thread about 40 ms before the next
    // frame's predicted display time (VrApi "Prd=40ms" on the Go), and the display time
    // of a frame index does not move when it is submitted later. Sampling the renderer
    // texture right away therefore showed a video frame finished a moment later only one
    // refresh later (~8 ms average wait measured). Instead, sample at k_latch_lead_s
    // before the display time: the latest safe moment always shows the newest frame.
    // Waking early on "a new video frame arrived" was tried and is wrong: at 50 fps a
    // frame has usually arrived before the window opens, so the wait ended at once and
    // frames finishing inside the window missed it (no gain measured at 50 fps).
    // Without this sleep one app run was also seen to settle a whole refresh ahead of the
    // display (VrApi "Early=60,Prd=57ms"), adding 16.7 ms to every frame of that run.
    const double latch_deadline_vr = display_time - k_latch_lead_s;
    const double latch_now_vr = vrapi_GetTimeInSeconds();
    if (latch_deadline_vr > latch_now_vr)
    {
        std::this_thread::sleep_for(std::chrono::duration<double>(latch_deadline_vr - latch_now_vr));
    }

    const ovrTracking2 tracking = vrapi_GetPredictedTracking2(m_ovr, display_time);
    const int image_index = static_cast<int>(m_frame_index % m_swapchain_length);
    const GLuint swapchain_tex = vrapi_GetTextureSwapChainHandle(m_swapchain, image_index);

    unsigned int renderer_tex = 0;
    int renderer_w = 0;
    int renderer_h = 0;
    bool have_renderer_tex = gs::headset::getRendererTexture(renderer_tex, renderer_w, renderer_h);
    // A texture id from outside this share group names a different object here.
    if (have_renderer_tex && !gs::headset::isRendererContextShared())
    {
        have_renderer_tex = false;
    }
    // Latency trace: which video frame the renderer texture holds at the moment it is
    // sampled, and the VrApi clock at that moment to convert the predicted display time.
    uint32_t traced_frame_id = 0;
    const bool traced = have_renderer_tex && gs::latency::renderedFrameId(traced_frame_id);
    const TimePoint blit_tp = Clock::now();
    const double blit_vr_time = vrapi_GetTimeInSeconds();
    // The renderer writes from another context in the share group; a GL fence orders
    // its writes before this context samples them.
    gs::headset::waitForRendererFence();

    glBindFramebuffer(GL_FRAMEBUFFER, m_blit_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, swapchain_tex, 0);
    glViewport(0, 0, k_panel_width, k_panel_height);
    if (have_renderer_tex)
    {
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_BLEND);
        glDisable(GL_CULL_FACE);
        glDisable(GL_SCISSOR_TEST);
        glUseProgram(m_blit_program);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(renderer_tex));
        if (m_blit_loc_tex >= 0)
        {
            glUniform1i(m_blit_loc_tex, 0);
        }
        glBindBuffer(GL_ARRAY_BUFFER, m_blit_vbo);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glDisableVertexAttribArray(0);
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        glBindTexture(GL_TEXTURE_2D, 0);
        glUseProgram(0);
    }
    else
    {
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glFlush();

    // Settings are read every frame so menu changes apply immediately (the Quest runtime
    // reads the same fields from its compositor thread the same way).
    const float distance = std::clamp(s_groundstation_config.screenVrDistance,
                                      k_panel_distance_min_m, k_panel_distance_max_m);
    const float tilt_rad = std::clamp(s_groundstation_config.screenVrTiltDeg,
                                      -k_panel_tilt_max_deg, k_panel_tilt_max_deg) *
                           static_cast<float>(M_PI) / 180.0f;
    float ipd = vrapi_GetInterpupillaryDistance(&tracking);
    if (!(ipd > 0.04f && ipd < 0.09f))
    {
        ipd = k_default_ipd_m;
    }

    const bool curved = s_groundstation_config.screenVrCurved;
    if (curved != m_last_curved)
    {
        LOGI("VrApi: screen shape {}", curved ? "curved (cylinder layer)" : "flat (projection layer)");
        m_last_curved = curved;
    }

    // Both layers are FIXED_TO_VIEW (head-locked). CLIP_TO_TEXTURE_RECT makes everything
    // outside the image black instead of repeating its edge pixels.
    const uint32_t layer_flags = VRAPI_FRAME_LAYER_FLAG_FIXED_TO_VIEW | VRAPI_FRAME_LAYER_FLAG_CLIP_TO_TEXTURE_RECT;
    ovrLayerProjection2 flat_layer = vrapi_DefaultLayerProjection2();
    ovrLayerCylinder2 cylinder_layer = vrapi_DefaultLayerCylinder2();
    const ovrLayerHeader2* layer_header = nullptr;
    if (curved)
    {
        const float arc_rad = std::clamp(s_groundstation_config.screenVrCurvatureAngleDeg,
                                         k_panel_curvature_min_deg, k_panel_curvature_max_deg) *
                              static_cast<float>(M_PI) / 180.0f;
        const ovrMatrix4f texture_matrix = cylinderTextureMatrix(arc_rad);
        cylinder_layer.HeadPose = tracking.HeadPose;
        cylinder_layer.Header.Flags |= layer_flags;
        for (int eye = 0; eye < VRAPI_FRAME_LAYER_EYE_MAX; eye++)
        {
            const float eye_x = (eye == VRAPI_EYE_LEFT ? -0.5f : 0.5f) * ipd;
            cylinder_layer.Textures[eye].ColorSwapChain = m_swapchain;
            cylinder_layer.Textures[eye].SwapChainIndex = image_index;
            cylinder_layer.Textures[eye].TexCoordsFromTanAngles = cylinderTexCoordsFromTanAngles(distance, tilt_rad, eye_x);
            cylinder_layer.Textures[eye].TextureMatrix = texture_matrix;
        }
        layer_header = &cylinder_layer.Header;
    }
    else
    {
        flat_layer.HeadPose = tracking.HeadPose;
        flat_layer.Header.Flags |= layer_flags;
        for (int eye = 0; eye < VRAPI_FRAME_LAYER_EYE_MAX; eye++)
        {
            const float eye_x = (eye == VRAPI_EYE_LEFT ? -0.5f : 0.5f) * ipd;
            flat_layer.Textures[eye].ColorSwapChain = m_swapchain;
            flat_layer.Textures[eye].SwapChainIndex = image_index;
            flat_layer.Textures[eye].TexCoordsFromTanAngles = panelTexCoordsFromTanAngles(distance, tilt_rad, eye_x);
        }
        layer_header = &flat_layer.Header;
    }
    const ovrLayerHeader2* layers[] = {layer_header};
    ovrSubmitFrameDescription2 frame_desc{};
    frame_desc.SwapInterval = 1;
    frame_desc.FrameIndex = static_cast<uint64_t>(m_frame_index);
    frame_desc.DisplayTime = display_time;
    frame_desc.LayerCount = 1;
    frame_desc.Layers = layers;
    const ovrResult result = vrapi_SubmitFrame2(m_ovr, &frame_desc);
    if (result != ovrSuccess)
    {
        LOGE("VrApi: vrapi_SubmitFrame2 failed: {}", static_cast<int>(result));
    }
    else if (traced)
    {
        const TimePoint display_tp = blit_tp + std::chrono::duration_cast<Clock::duration>(
                                                   std::chrono::duration<double>(display_time - blit_vr_time));
        gs::latency::markDisplayed(traced_frame_id, blit_tp, display_tp);
    }
    m_frame_index++;
}

//===================================================================================
//===================================================================================
// Publishes ImGui key presses for one input with Linux-like auto-repeat (250 ms delay,
// 33 ms period), matching the Quest controller and GPIO button cadence.
void GoVrApiRuntime::handleRepeat(bool current, KeyRepeat& repeat, ImGuiKey key)
{
    constexpr auto k_repeat_delay = std::chrono::milliseconds(250);
    constexpr auto k_repeat_period = std::chrono::milliseconds(33);
    const auto now = std::chrono::steady_clock::now();
    if (current && !repeat.prev && key != ImGuiKey_None)
    {
        gs::headset::publishImGuiKey(static_cast<int>(key));
        repeat.press_time = now;
        repeat.last_repeat = now;
    }
    else if (current && repeat.prev && key != ImGuiKey_None)
    {
        if (now - repeat.press_time >= k_repeat_delay && now - repeat.last_repeat >= k_repeat_period)
        {
            gs::headset::publishImGuiKey(static_cast<int>(key));
            repeat.last_repeat = now;
        }
    }
    repeat.prev = current;
}

//===================================================================================
//===================================================================================
// Maps the Go controller to GS menu keys:
//   trigger                      -> Enter (open menu / select)
//   touchpad click, 4 sectors    -> Up / Down / Left / Right arrow (D-pad); the pad is
//                                   split along its diagonals, auto-repeat while held
//   Back (short press)           -> Escape (menu back: always leaves the current menu,
//                                   unlike LeftArrow, which adjustable rows consume)
// Home and volume are system buttons and never reach the app.
// Swipe gestures were tried and dropped: on the Go touchpad they did not trigger
// reliably enough for menu navigation.
void GoVrApiRuntime::syncControllerInputs()
{
    ovrInputStateTrackedRemote state{};
    bool have_state = false;
    for (uint32_t i = 0;; i++)
    {
        ovrInputCapabilityHeader caps{};
        if (vrapi_EnumerateInputDevices(m_ovr, i, &caps) < 0)
        {
            break;
        }
        if (caps.Type != ovrControllerType_TrackedRemote)
        {
            continue;
        }
        if (!m_remote_caps_known || m_remote_id != caps.DeviceID)
        {
            ovrInputTrackedRemoteCapabilities remote_caps{};
            remote_caps.Header = caps;
            if (vrapi_GetInputDeviceCapabilities(m_ovr, &remote_caps.Header) >= 0)
            {
                m_remote_caps_known = true;
                m_remote_id = caps.DeviceID;
                m_trackpad_max_x = remote_caps.TrackpadMaxX;
                m_trackpad_max_y = remote_caps.TrackpadMaxY;
                LOGI("VrApi: controller {} connected, trackpad {}x{}",
                     caps.DeviceID, m_trackpad_max_x, m_trackpad_max_y);
            }
        }
        state.Header.ControllerType = ovrControllerType_TrackedRemote;
        if (vrapi_GetCurrentInputState(m_ovr, caps.DeviceID, &state.Header) >= 0)
        {
            have_state = true;
        }
        break;
    }
    if (!have_state)
    {
        handleRepeat(false, m_repeat_trigger, ImGuiKey_Enter);
        handleRepeat(false, m_repeat_touchpad, m_touchpad_click_key);
        handleRepeat(false, m_repeat_back, ImGuiKey_Escape);
        return;
    }

    const bool trigger = (state.Buttons & ovrButton_A) != 0 || state.IndexTrigger > 0.5f;
    handleRepeat(trigger, m_repeat_trigger, ImGuiKey_Enter);

    const bool touchpad_click = (state.Buttons & ovrButton_Enter) != 0;
    if (touchpad_click && !m_repeat_touchpad.prev)
    {
        // Sector of the press, relative to the pad centre. Trackpad x grows to the right,
        // y towards the bottom of the pad (towards the user's palm). The key is latched
        // for the whole press so a thumb drifting across a diagonal keeps the same key.
        const float max_x = m_trackpad_max_x > 0 ? static_cast<float>(m_trackpad_max_x) : 1.0f;
        const float max_y = m_trackpad_max_y > 0 ? static_cast<float>(m_trackpad_max_y) : 1.0f;
        const float nx = 2.0f * state.TrackpadPosition.x / max_x - 1.0f;
        const float ny_down = 2.0f * state.TrackpadPosition.y / max_y - 1.0f;
        if (std::fabs(ny_down) >= std::fabs(nx))
        {
            m_touchpad_click_key = ny_down < 0.0f ? ImGuiKey_UpArrow : ImGuiKey_DownArrow;
        }
        else
        {
            m_touchpad_click_key = nx < 0.0f ? ImGuiKey_LeftArrow : ImGuiKey_RightArrow;
        }
    }
    handleRepeat(touchpad_click, m_repeat_touchpad, m_touchpad_click_key);

    // VrApi reports Back only for a single frame after a short press, so no repeat applies.
    const bool back = (state.Buttons & ovrButton_Back) != 0;
    handleRepeat(back, m_repeat_back, ImGuiKey_Escape);
}

//===================================================================================
//===================================================================================
// Releases VrApi, GL and EGL resources in reverse order of creation. Runs on the VrApi
// thread with its context current.
void GoVrApiRuntime::shutdown()
{
    leaveVrMode();
    if (m_egl_display != EGL_NO_DISPLAY && m_egl_context != EGL_NO_CONTEXT)
    {
        if (m_blit_vbo != 0)
        {
            glDeleteBuffers(1, &m_blit_vbo);
            m_blit_vbo = 0;
        }
        if (m_blit_program != 0)
        {
            glDeleteProgram(m_blit_program);
            m_blit_program = 0;
        }
        if (m_blit_fbo != 0)
        {
            glDeleteFramebuffers(1, &m_blit_fbo);
            m_blit_fbo = 0;
        }
    }
    if (m_swapchain != nullptr)
    {
        vrapi_DestroyTextureSwapChain(m_swapchain);
        m_swapchain = nullptr;
    }
    if (m_vrapi_initialized)
    {
        vrapi_Shutdown();
        m_vrapi_initialized = false;
    }
    gs::headset::setSharedEglContext(nullptr);
    if (m_egl_display != EGL_NO_DISPLAY)
    {
        eglMakeCurrent(m_egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (m_egl_surface != EGL_NO_SURFACE)
        {
            eglDestroySurface(m_egl_display, m_egl_surface);
            m_egl_surface = EGL_NO_SURFACE;
        }
        if (m_egl_context != EGL_NO_CONTEXT)
        {
            eglDestroyContext(m_egl_display, m_egl_context);
            m_egl_context = EGL_NO_CONTEXT;
        }
        // No eglTerminate: EGL_DEFAULT_DISPLAY is shared with the renderer thread and the
        // Android UI; terminating it would destroy their contexts too.
        m_egl_display = EGL_NO_DISPLAY;
    }
}

//===================================================================================
//===================================================================================
// JNI: starts the VrApi thread for the given activity.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_esp32camfpv_gogs_GoVrApi_start(JNIEnv* env, jobject /*thiz*/, jobject activity)
{
    return g_runtime.start(env, activity) ? JNI_TRUE : JNI_FALSE;
}

//===================================================================================
//===================================================================================
// JNI: stops the VrApi thread and releases its resources.
extern "C" JNIEXPORT void JNICALL
Java_com_esp32camfpv_gogs_GoVrApi_stop(JNIEnv* env, jobject /*thiz*/)
{
    g_runtime.stop(env);
}

//===================================================================================
//===================================================================================
// JNI: reports the activity's resumed state (onResume / onPause).
extern "C" JNIEXPORT void JNICALL
Java_com_esp32camfpv_gogs_GoVrApi_setResumed(JNIEnv* /*env*/, jobject /*thiz*/, jboolean resumed)
{
    g_runtime.setResumed(resumed == JNI_TRUE);
}

//===================================================================================
//===================================================================================
// JNI: hands the activity's Surface to VrApi, or null when it is destroyed. Blocks until
// VrApi stopped presenting to a surface that is being removed.
extern "C" JNIEXPORT void JNICALL
Java_com_esp32camfpv_gogs_GoVrApi_setSurface(JNIEnv* env, jobject /*thiz*/, jobject surface)
{
    g_runtime.setSurface(env, surface);
}

//===================================================================================
//===================================================================================
// JNI: true while the GS is shown in VR mode.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_esp32camfpv_gogs_GoVrApi_isInVrMode(JNIEnv* /*env*/, jobject /*thiz*/)
{
    return g_runtime.isInVrMode() ? JNI_TRUE : JNI_FALSE;
}
