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
//   - for live video gives the OpenIPC decoder, or the renderer for ESP32 frames, a
//     compositor surface to draw into and shows it on a second layer below the renderer's
//     picture (direct video, see android_external_video.h);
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
#include <sys/system_properties.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <vector>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

#include "Log.h"
#include "android_external_video.h"
#include "android_jni_shared.h"
#include "headset_compositor_bridge.h"
#include "gs_display_mode.h"
#include "gs_runtime_config.h"
#include "gs_shared_state.h"
#include "gs_video_layout_shared.h"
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

// Late latch (see renderFrame): the VrApi thread sleeps until `lead` before each frame's
// predicted display time, then copies the newest renderer texture and submits it, so a
// video frame finished just before that moment is shown at that display time.
//
// Measured on the Go (lead sweep, 1280x720, 60 Hz): the compositor repeats the previous
// frame (VrApi "Stale=") whenever the copy finishes on the GPU later than
//   one refresh period + VrApi's scanout latency  (16.7 + 8.4 = ~25.1 ms)
// before the predicted display time. Finishing earlier than that gains nothing: with a
// 24 ms lead the copy still finished 18-23 ms before display, yet every frame was stale
// and VrApi halved the app frame rate. That deadline is fixed by the display pipeline, so
// it is computed from VrApi's own timing (period between predicted display times, scanout
// latency status) instead of a constant, which also covers 72 Hz. What varies is the
// latch -> copy-done time: ~1.2 ms normally, up to ~6 ms at 1280x720 when the renderer is
// still drawing at the latch (the copy waits on its fence), more with heavier GPU load.
// A fixed 32 ms lead covered that worst case everywhere. The lead now follows the copy
// times seen recently:
//   lead = refresh period + scanout latency
//          + k_latch_copy_quantile of the copy times (last k_latch_copy_window_s)
//          + k_latch_margin_s + stale guard
// The stale guard grows by k_latch_guard_step_s for every second in which VrApi reports
// more stale frames than copies that finished past the deadline (causes the copy
// measurement cannot see) and decays slowly.
constexpr double k_latch_margin_s = 0.001;
// Long copies come in waves: the renderer is busy at the latch only while the video frame
// phase, drifting against the display refresh, puts its draw there. With a 2 s window the
// lead dropped between waves and the first long copy of the next wave was stale (3 stale
// frames per 40 s at 1280x720 vs 0 with a fixed 32 ms lead), so the window spans waves.
constexpr double k_latch_copy_window_s = 10.0;
// Rare isolated copies of ~8 ms (2 in 40 s at 1280x720, vs a usual maximum of ~5.5 ms)
// are stale with any lead that does not cover them, including the old fixed 32 ms. Sizing
// the lead by the window maximum kept it at ~35.5 ms for 10 s after each one, so it is
// sized by a high quantile that covers the busy-renderer waves (10-20% of frames) and
// leaves out such single outliers.
constexpr double k_latch_copy_quantile = 0.995;
constexpr double k_latch_guard_step_s = 0.001;
constexpr double k_latch_guard_max_s = 0.008;
// The guard decays by k_latch_guard_decay_s per second once no stale frame was reported
// for k_latch_guard_hold_s.
constexpr double k_latch_guard_hold_s = 10.0;
constexpr double k_latch_guard_decay_s = 0.00025;
// vrapi_SubmitFrame2 releases this thread ~40-46 ms before the display time anyway.
constexpr double k_latch_lead_max_s = 0.045;
// Used until the first frames and VrApi's status report the real values.
constexpr double k_default_refresh_period_s = 1.0 / 60.0;
// Interval of the "LATCH" log summary.
constexpr double k_latch_log_period_s = 2.0;
// The compositor takes the newest picture of the video surface this long before a predicted display time (atrace, 60 Hz:
// its updateTexImage always comes within 0.2 ms of that, right before vrapi_SubmitFrame2 lets renderFrame() go on).
constexpr double k_compositor_takes_s = 0.0064;

//===================================================================================
//===================================================================================
// Reads an Android system property as a number; returns 0 when unset or not a number.
double readDebugPropertyNumber(const char* name)
{
    char value[PROP_VALUE_MAX] = {};
    if (__system_property_get(name, value) <= 0)
    {
        return 0.0;
    }
    return atof(value);
}

//===================================================================================
//===================================================================================
// Adaptive late-latch lead (formula above), used by the VrApi thread only. Logs a "LATCH"
// summary every k_latch_log_period_s. Test hook for A/B measurements:
// `adb shell setprop debug.gs.latch_lead_ms <ms>` forces a fixed lead; 0 restores the
// adaptive lead.
class AdaptiveLatchLead
{
public:
    void reset();
    double leadSeconds() const;
    void addFrame(double done_vr, double refresh_period_s, double copy_s, bool renderer_busy, double lead_s);
    void tick(const ovrJava* java, double now_vr);

private:
    struct CopySample
    {
        double done_vr = 0.0;
        double copy_s = 0.0;
    };

    void logSummary(double now_vr);

    std::deque<CopySample> m_copies;
    std::vector<double> m_copy_scratch;
    double m_refresh_period_s = k_default_refresh_period_s;
    double m_scanout_s = k_default_refresh_period_s / 2.0;
    double m_copy_budget_s = 0.0;
    // Copies that finished after the deadline since the last tick (expected stale frames).
    int m_late_copies = 0;
    double m_guard_s = 0.0;
    double m_forced_lead_s = 0.0;
    double m_last_tick_vr = 0.0;
    double m_last_stale_vr = 0.0;

    // Current log window.
    double m_log_start_vr = 0.0;
    std::vector<float> m_log_copy_ms;
    std::vector<float> m_log_lead_ms;
    int m_log_busy = 0;
    int m_log_stale = 0;
    int m_log_late = 0;
};

//===================================================================================
//===================================================================================
// Forgets all measurements (VR mode re-entered: new compositor session).
void AdaptiveLatchLead::reset()
{
    *this = AdaptiveLatchLead();
}

//===================================================================================
//===================================================================================
// Returns the lead for the next frame: the debug override if set, else the adaptive value.
double AdaptiveLatchLead::leadSeconds() const
{
    if (m_forced_lead_s > 0.0)
    {
        return m_forced_lead_s;
    }
    const double deadline_s = m_refresh_period_s + m_scanout_s;
    const double lead_s = deadline_s + m_copy_budget_s + k_latch_margin_s + m_guard_s;
    return std::min(lead_s, k_latch_lead_max_s);
}

//===================================================================================
//===================================================================================
// Records one submitted frame: when its copy finished, how long the copy took after the
// latch (with the lead used for it), and the refresh period from VrApi's predicted
// display times; updates the copy budget of the lead.
void AdaptiveLatchLead::addFrame(double done_vr, double refresh_period_s, double copy_s, bool renderer_busy,
                                 double lead_s)
{
    // Predicted display times of consecutive frames are one refresh apart; ignore
    // anything that is not a plausible display period.
    if (refresh_period_s > 1.0 / 150.0 && refresh_period_s < 1.0 / 30.0)
    {
        m_refresh_period_s = refresh_period_s;
    }

    m_copies.push_back({done_vr, copy_s});
    while (!m_copies.empty() && done_vr - m_copies.front().done_vr > k_latch_copy_window_s)
    {
        m_copies.pop_front();
    }
    m_copy_scratch.clear();
    for (const CopySample& sample : m_copies)
    {
        m_copy_scratch.push_back(sample.copy_s);
    }
    const size_t budget_index = std::min(m_copy_scratch.size() - 1,
        static_cast<size_t>(k_latch_copy_quantile * static_cast<double>(m_copy_scratch.size() - 1) + 0.5));
    std::nth_element(m_copy_scratch.begin(), m_copy_scratch.begin() + static_cast<std::ptrdiff_t>(budget_index),
                     m_copy_scratch.end());
    m_copy_budget_s = m_copy_scratch[budget_index];

    if (copy_s > lead_s - (m_refresh_period_s + m_scanout_s))
    {
        m_late_copies++;
        m_log_late++;
    }

    m_log_copy_ms.push_back(static_cast<float>(copy_s * 1000.0));
    m_log_lead_ms.push_back(static_cast<float>(lead_s * 1000.0));
    if (renderer_busy)
    {
        m_log_busy++;
    }
}

//===================================================================================
//===================================================================================
// Once per second: reads VrApi's scanout latency and stale-frame rate, updates the stale
// guard and the debug override, and logs the summary when its window is complete.
void AdaptiveLatchLead::tick(const ovrJava* java, double now_vr)
{
    if (m_last_tick_vr == 0.0)
    {
        m_last_tick_vr = now_vr;
        m_last_stale_vr = now_vr;
        m_log_start_vr = now_vr;
        return;
    }
    if (now_vr - m_last_tick_vr < 1.0)
    {
        return;
    }
    m_last_tick_vr = now_vr;

    // Average vsync -> scanout time (8.4 ms on the Go at 60 Hz).
    const double scanout_s = vrapi_GetSystemStatusFloat(java, VRAPI_SYS_STATUS_SCANOUT_LATENCY_MILLISECONDS) / 1000.0;
    m_scanout_s = (scanout_s > 0.0 && scanout_s <= m_refresh_period_s) ? scanout_s : m_refresh_period_s / 2.0;

    const double forced_ms = readDebugPropertyNumber("debug.gs.latch_lead_ms");
    m_forced_lead_s = (forced_ms >= 4.0 && forced_ms <= 45.0) ? forced_ms / 1000.0 : 0.0;

    // Frames VrApi showed late during the last second. Those explained by a copy that
    // finished past the deadline are already in the copy budget; only the rest (causes
    // the copy measurement cannot see) raise the guard.
    const int stale = vrapi_GetSystemStatusInt(java, VRAPI_SYS_STATUS_STALE_FRAMES_PER_SECOND);
    const int unexplained_stale = stale - m_late_copies;
    m_late_copies = 0;
    m_log_stale += stale;
    if (stale > 0)
    {
        m_last_stale_vr = now_vr;
    }
    if (unexplained_stale > 0 && m_forced_lead_s == 0.0)
    {
        m_guard_s = std::min(m_guard_s + k_latch_guard_step_s, k_latch_guard_max_s);
    }
    if (stale == 0 && now_vr - m_last_stale_vr > k_latch_guard_hold_s)
    {
        m_guard_s = std::max(0.0, m_guard_s - k_latch_guard_decay_s);
    }

    if (now_vr - m_log_start_vr >= k_latch_log_period_s)
    {
        logSummary(now_vr);
    }
}

//===================================================================================
//===================================================================================
// Returns the q-quantile (0..1) of the values (sorts them), or 0 when empty.
float latchQuantile(std::vector<float>& values, float q)
{
    if (values.empty())
    {
        return 0.0f;
    }
    std::sort(values.begin(), values.end());
    const size_t index = static_cast<size_t>(q * static_cast<float>(values.size() - 1) + 0.5f);
    return values[std::min(values.size() - 1, index)];
}

//===================================================================================
//===================================================================================
// Logs the "LATCH" summary of the current window and starts a new one.
void AdaptiveLatchLead::logSummary(double now_vr)
{
    LOGI("LATCH {:.1f}s {:.1f} Hz deadline={:.1f} (refresh {:.1f} + scanout {:.1f}) frames={} renderer_busy={}"
         " | lead med/min/max {:.1f}/{:.1f}/{:.1f} | copy med/p95/max {:.2f}/{:.2f}/{:.2f} | guard={:.2f} stale={} late={}{}",
         now_vr - m_log_start_vr, 1.0 / m_refresh_period_s, (m_refresh_period_s + m_scanout_s) * 1000.0,
         m_refresh_period_s * 1000.0, m_scanout_s * 1000.0, m_log_copy_ms.size(), m_log_busy,
         latchQuantile(m_log_lead_ms, 0.5f), latchQuantile(m_log_lead_ms, 0.0f), latchQuantile(m_log_lead_ms, 1.0f),
         latchQuantile(m_log_copy_ms, 0.5f), latchQuantile(m_log_copy_ms, 0.95f), latchQuantile(m_log_copy_ms, 1.0f),
         m_guard_s * 1000.0, m_log_stale, m_log_late, m_forced_lead_s > 0.0 ? " (forced lead)" : "");
    m_log_copy_ms.clear();
    m_log_lead_ms.clear();
    m_log_busy = 0;
    m_log_stale = 0;
    m_log_late = 0;
    m_log_start_vr = now_vr;
}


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
// One head-locked screen layer: what it shows and how it is blended over the layers below.
struct ScreenLayer
{
    ovrTextureSwapChain* chain = nullptr;
    int chain_index = 0;
    gs::render::ScreenTextureMap map;
    float brightness = 1.0f;
    bool blended = false;
};

//===================================================================================
//===================================================================================
// Shape and place of the virtual screen, from VR Settings.
struct ScreenPose
{
    bool curved = false;
    float distance = 0.0f;
    float tilt_rad = 0.0f;
    float arc_rad = 0.0f;
    float ipd = 0.0f;
};

//===================================================================================
//===================================================================================
// Storage of one submitted layer; only the type for the selected screen shape is used.
struct LayerStorage
{
    ovrLayerProjection2 flat = vrapi_DefaultLayerProjection2();
    ovrLayerCylinder2 cylinder = vrapi_DefaultLayerCylinder2();
};

//===================================================================================
//===================================================================================
// Fills a VrApi layer: a projection layer mapping a flat screen, or a cylinder layer
// centred on the head. Both are FIXED_TO_VIEW (head-locked); CLIP_TO_TEXTURE_RECT shows
// nothing outside the texture rectangle instead of repeating its edge pixels. The
// texture map is applied after the screen's own mapping: in the projection layer's
// homography (s, t, q) and in the cylinder layer's TextureMatrix.
const ovrLayerHeader2* fillScreenLayer(LayerStorage& storage,
                                       const ScreenLayer& layer,
                                       const ScreenPose& pose,
                                       const ovrRigidBodyPosef& head_pose)
{
    const gs::render::ScreenTextureMap& map = layer.map;
    const ovrRectf rect = {map.rect_x, map.rect_y, map.rect_width, map.rect_height};
    for (int eye = 0; eye < VRAPI_FRAME_LAYER_EYE_MAX; eye++)
    {
        const float eye_x = (eye == VRAPI_EYE_LEFT ? -0.5f : 0.5f) * pose.ipd;
        if (pose.curved)
        {
            ovrMatrix4f matrix = cylinderTextureMatrix(pose.arc_rad);
            matrix.M[0][0] *= map.scale_u;
            matrix.M[0][2] = map.scale_u * matrix.M[0][2] + map.offset_u;
            matrix.M[1][1] *= map.scale_v;
            matrix.M[1][2] = map.scale_v * matrix.M[1][2] + map.offset_v;
            auto& texture = storage.cylinder.Textures[eye];
            texture.ColorSwapChain = layer.chain;
            texture.SwapChainIndex = layer.chain_index;
            texture.TexCoordsFromTanAngles = cylinderTexCoordsFromTanAngles(pose.distance, pose.tilt_rad, eye_x);
            texture.TextureMatrix = matrix;
            texture.TextureRect = rect;
        }
        else
        {
            ovrMatrix4f matrix = panelTexCoordsFromTanAngles(pose.distance, pose.tilt_rad, eye_x);
            for (int col = 0; col < 4; col++)
            {
                matrix.M[0][col] = map.scale_u * matrix.M[0][col] + map.offset_u * matrix.M[2][col];
                matrix.M[1][col] = map.scale_v * matrix.M[1][col] + map.offset_v * matrix.M[2][col];
            }
            auto& texture = storage.flat.Textures[eye];
            texture.ColorSwapChain = layer.chain;
            texture.SwapChainIndex = layer.chain_index;
            texture.TexCoordsFromTanAngles = matrix;
            texture.TextureRect = rect;
        }
    }

    ovrLayerHeader2& header = pose.curved ? storage.cylinder.Header : storage.flat.Header;
    header.Flags |= VRAPI_FRAME_LAYER_FLAG_FIXED_TO_VIEW | VRAPI_FRAME_LAYER_FLAG_CLIP_TO_TEXTURE_RECT;
    header.ColorScale = {layer.brightness, layer.brightness, layer.brightness, 1.0f};
    if (layer.blended)
    {
        // Premultiplied alpha.
        header.SrcBlend = VRAPI_FRAME_LAYER_BLEND_ONE;
        header.DstBlend = VRAPI_FRAME_LAYER_BLEND_ONE_MINUS_SRC_ALPHA;
    }
    if (pose.curved)
    {
        storage.cylinder.HeadPose = head_pose;
    }
    else
    {
        storage.flat.HeadPose = head_pose;
    }
    return &header;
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
    void publishRefreshRates();
    bool initSwapChain();
    bool initBlitPipeline();
    void runLoop();
    void enterVrModeIfWanted();
    void leaveVrMode();
    void renderFrame();
    void applyRefreshRateSetting();
    void prioritizeRendererThread();
    void updateDirectVideo();
    void withdrawDirectVideo();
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
    // Android surface swapchain for direct video, created when first wanted and kept
    // until shutdown. Its window is offered to the decoder or the renderer only while in
    // VR mode.
    ovrTextureSwapChain* m_video_chain = nullptr;
    ANativeWindow* m_video_window = nullptr;
    bool m_video_chain_failed = false;
    bool m_video_window_offered = false;
    double m_direct_video_check_vr = 0.0;
    bool m_direct_video_disabled = false;
    GLuint m_blit_fbo = 0;
    GLuint m_blit_program = 0;
    GLint m_blit_loc_tex = -1;
    GLuint m_blit_vbo = 0;
    long long m_frame_index = 1;
    // Screen shape of the last submitted frame, for a log line when it changes (-1 = none).
    int m_last_curved = -1;
    AdaptiveLatchLead m_latch;
    // Display refresh rate last requested in this VR mode session (0 = none yet).
    float m_refresh_hz_applied = 0.0f;
    int m_prioritized_thread = 0;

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
    publishRefreshRates();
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
// Publishes the display refresh rates the headset supports for the Screen menu
// "Refresh rate" item, ascending.
void GoVrApiRuntime::publishRefreshRates()
{
    float rates[HeadsetDisplayInfo::kMaxRefreshRates] = {};
    const int reported = vrapi_GetSystemPropertyInt(&m_java, VRAPI_SYS_PROP_NUM_SUPPORTED_DISPLAY_REFRESH_RATES);
    int count = 0;
    if (reported > 0)
    {
        count = vrapi_GetSystemPropertyFloatArray(&m_java, VRAPI_SYS_PROP_SUPPORTED_DISPLAY_REFRESH_RATES, rates,
                                                  HeadsetDisplayInfo::kMaxRefreshRates);
    }
    count = std::clamp(count, 0, HeadsetDisplayInfo::kMaxRefreshRates);
    std::sort(rates, rates + count);
    for (int i = 0; i < count; i++)
    {
        s_headsetDisplayInfo.refreshRatesHz[i].store(rates[i], std::memory_order_relaxed);
    }
    s_headsetDisplayInfo.refreshRateCount.store(count, std::memory_order_release);
    LOGI("VrApi: {} supported display refresh rates (reported {}): {:.0f} {:.0f} {:.0f} {:.0f}",
         count, reported, rates[0], rates[1], rates[2], rates[3]);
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
    // A new VR mode session starts at the default refresh rate with new compositor timing,
    // so the Screen menu rate is requested again on the first frame.
    m_latch.reset();
    m_refresh_hz_applied = 0.0f;
    m_prioritized_thread = 0;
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
        // Outside VR mode nothing takes pictures from the video surface: a decoder
        // would block on it. It moves back to the renderer until VR mode is entered again.
        withdrawDirectVideo();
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
// Applies the Screen menu "Refresh rate" (s_groundstation_config.screenVrRefreshHz) when it
// differs from the rate last requested in this VR mode session. Read every frame like the
// other VR settings; a rate the headset does not offer is replaced by the nearest one, and
// Auto depends on what is shown (headsetRefreshRateHz).
// The late latch follows the new rate by itself (AdaptiveLatchLead measures the period).
void GoVrApiRuntime::applyRefreshRateSetting()
{
    const int rate_count = s_headsetDisplayInfo.refreshRateCount.load(std::memory_order_acquire);
    if (rate_count < 2)
    {
        return;
    }
    const float requested_hz = headsetRefreshRateHz();
    if (requested_hz == m_refresh_hz_applied)
    {
        return;
    }
    const ovrResult result = vrapi_SetDisplayRefreshRate(m_ovr, requested_hz);
    LOGI("VrApi: display refresh rate {:.0f} Hz requested, result {}", requested_hz, static_cast<int>(result));
    m_refresh_hz_applied = requested_hz;
}

//===================================================================================
//===================================================================================
// Real-time priority for the thread that draws the pictures. Without it, it waits for the decoding threads:
// with an analog camera most pictures were drawn within 3 ms, but some took 7 to 18 ms, and the next one then
// replaced them within the same refresh (49 of 50 pictures per second shown, 46 at times).
// VrApi has room for one thread of this type, and a second call takes the priority from the first thread.
void GoVrApiRuntime::prioritizeRendererThread()
{
    const int thread = gs::headset::getRendererThreadId();
    if (thread == 0 || thread == m_prioritized_thread)
    {
        return;
    }
    m_prioritized_thread = thread;
    const ovrResult result = vrapi_SetPerfThread(m_ovr, VRAPI_PERF_THREAD_TYPE_RENDERER, static_cast<uint32_t>(thread));
    LOGI("VrApi: real-time priority for renderer thread {}, result {}", thread, static_cast<int>(result));
}

//===================================================================================
//===================================================================================
// Offers the compositor's video surface (see setDirectVideoWindow) when direct video is
// wanted. Test hook for A/B measurements: `adb shell setprop debug.gs.no_direct_video 1`
// shows all video through the renderer; 0 restores direct video.
void GoVrApiRuntime::updateDirectVideo()
{
    const double now_vr = vrapi_GetTimeInSeconds();
    if (now_vr - m_direct_video_check_vr >= 1.0)
    {
        m_direct_video_check_vr = now_vr;
        m_direct_video_disabled = readDebugPropertyNumber("debug.gs.no_direct_video") != 0.0;
    }
    if (m_direct_video_disabled)
    {
        withdrawDirectVideo();
        return;
    }
    if (m_video_window_offered || m_video_chain_failed || !gs::video::isDirectVideoWanted())
    {
        return;
    }
    if (m_video_window == nullptr)
    {
        // The size is only the default; the producer sets the size of its pictures.
        m_video_chain = vrapi_CreateAndroidSurfaceSwapChain(k_panel_width, k_panel_height);
        jobject surface = m_video_chain != nullptr ? vrapi_GetTextureSwapChainAndroidSurface(m_video_chain) : nullptr;
        m_video_window = surface != nullptr ? ANativeWindow_fromSurface(m_java.Env, surface) : nullptr;
        if (m_video_window == nullptr)
        {
            LOGE("VrApi: no Android surface swapchain, all video goes through the renderer");
            m_video_chain_failed = true;
            return;
        }
        LOGI("VrApi: direct video surface ready");
    }
    m_video_window_offered = true;
    gs::video::setDirectVideoWindow(m_video_window);
}

//===================================================================================
//===================================================================================
// Takes the video surface back; the decoder or the renderer has released it on return.
void GoVrApiRuntime::withdrawDirectVideo()
{
    if (m_video_window_offered)
    {
        gs::video::setDirectVideoWindow(nullptr);
        m_video_window_offered = false;
    }
}

//===================================================================================
//===================================================================================
// Waits until the late-latch moment (the adaptive lead before this frame's display time),
// then copies the renderer's latest texture into the next swapchain image and submits it as
// a FIXED_TO_VIEW (head-locked) layer: a projection layer mapping a flat virtual screen,
// or, when VR Settings select a curved screen, a cylinder layer (VRAPI_LAYER_TYPE_CYLINDER2)
// centred on the head. Each eye gets its own mapping at the configured distance, tilt and
// curvature, so the screen has correct stereo depth, like the Quest build's head-locked
// quad / cylinder layers.
// With direct video the video surface is a layer of the same shape below it, and the
// renderer's texture holds only the OSD. The compositor takes the newest decoded picture
// by itself at every refresh, later than any copy made here could.
void GoVrApiRuntime::renderFrame()
{
    const double display_time = vrapi_GetPredictedDisplayTime(m_ovr, m_frame_index);
    // Consecutive predicted display times are one refresh apart (60 or 72 Hz).
    const double refresh_period_s = vrapi_GetPredictedDisplayTime(m_ovr, m_frame_index + 1) - display_time;
    const double frame_start_vr = vrapi_GetTimeInSeconds();
    const double taken_s = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count() +
                           display_time - k_compositor_takes_s - frame_start_vr;
    const bool even_motion = s_groundstation_config.screenVrRefreshHz == gs::display::kRefreshAutoEvenMotion;
    gs::video::setDirectVideoRefresh({static_cast<int64_t>(refresh_period_s * 1e6), even_motion ? static_cast<int64_t>(taken_s * 1e6) : 0});
    // The compositor does not report which picture of the video surface it took. It was the newest one a moment ago.
    uint32_t direct_frame_id = 0;
    const bool has_direct_frame = gs::latency::renderedFrameId(direct_frame_id);
    m_latch.tick(&m_java, frame_start_vr);
    applyRefreshRateSetting();
    prioritizeRendererThread();
    updateDirectVideo();

    // Late latch. vrapi_SubmitFrame2 releases this thread about 40 ms before the next
    // frame's predicted display time (VrApi "Prd=40ms" on the Go), and the display time
    // of a frame index does not move when it is submitted later. Sampling the renderer
    // texture right away therefore showed a video frame finished a moment later only one
    // refresh later (~8 ms average wait measured). Instead, sample at the latch lead
    // before the display time (AdaptiveLatchLead): the latest safe moment always shows
    // the newest frame.
    // Waking early on "a new video frame arrived" was tried and is wrong: at 50 fps a
    // frame has usually arrived before the window opens, so the wait ended at once and
    // frames finishing inside the window missed it (no gain measured at 50 fps).
    // Without this sleep one app run was also seen to settle a whole refresh ahead of the
    // display (VrApi "Early=60,Prd=57ms"), adding 16.7 ms to every frame of that run.
    const double lead_s = m_latch.leadSeconds();
    const double latch_deadline_vr = display_time - lead_s;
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
    // Direct video is not in that texture and is not traced.
    const bool direct_video = gs::video::isDirectVideo();
    uint32_t rendered_frame_id = 0;
    const bool rendered = have_renderer_tex && gs::latency::renderedFrameId(rendered_frame_id);
    const bool traced = rendered && !direct_video;
    const TimePoint blit_tp = Clock::now();
    const double blit_vr_time = vrapi_GetTimeInSeconds();
    // Whether the copy will have to wait for the renderer's GPU work (LATCH log only).
    const bool renderer_busy = !gs::headset::isRendererFenceSignaled();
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

    // Wait until the copy (including its wait on the renderer fence) has finished on the
    // GPU and feed the latch -> done time to the adaptive lead. Blocking here costs
    // nothing: the compositor needs the copy finished by its deadline anyway, and this
    // thread has no other work before vrapi_SubmitFrame2.
    const GLsync copy_done = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    if (copy_done != nullptr)
    {
        glClientWaitSync(copy_done, GL_SYNC_FLUSH_COMMANDS_BIT, 50000000ull);
        glDeleteSync(copy_done);
        const double done_vr = vrapi_GetTimeInSeconds();
        m_latch.addFrame(done_vr, refresh_period_s, done_vr - blit_vr_time, renderer_busy, lead_s);
    }

    // Settings are read every frame so menu changes apply immediately (the Quest runtime
    // reads the same fields from its compositor thread the same way).
    ScreenPose pose;
    pose.curved = s_groundstation_config.screenVrCurved;
    pose.distance = std::clamp(s_groundstation_config.screenVrDistance,
                               k_panel_distance_min_m, k_panel_distance_max_m);
    pose.tilt_rad = std::clamp(s_groundstation_config.screenVrTiltDeg,
                               -k_panel_tilt_max_deg, k_panel_tilt_max_deg) *
                    static_cast<float>(M_PI) / 180.0f;
    pose.arc_rad = std::clamp(s_groundstation_config.screenVrCurvatureAngleDeg,
                              k_panel_curvature_min_deg, k_panel_curvature_max_deg) *
                   static_cast<float>(M_PI) / 180.0f;
    pose.ipd = vrapi_GetInterpupillaryDistance(&tracking);
    if (!(pose.ipd > 0.04f && pose.ipd < 0.09f))
    {
        pose.ipd = k_default_ipd_m;
    }

    if (pose.curved != m_last_curved)
    {
        LOGI("VrApi: screen shape {}", pose.curved ? "curved (cylinder layer)" : "flat (projection layer)");
        m_last_curved = pose.curved;
    }

    LayerStorage storage[2];
    const ovrLayerHeader2* layers[2] = {};
    uint32_t layer_count = 0;
    int video_width = 0;
    int video_height = 0;
    // The size is unknown until the first picture (also after a decoder restart).
    const bool show_direct_video = direct_video && m_video_chain != nullptr &&
                                   gs::video::getExternalVideoFrameSize(video_width, video_height);
    if (show_direct_video)
    {
        int buffer_width = 0;
        int buffer_height = 0;
        gs::video::getExternalVideoBufferSize(buffer_width, buffer_height);
        ScreenLayer video;
        video.chain = m_video_chain;
        video.map = gs::render::buildScreenTextureMap(
            k_panel_width, k_panel_height, video_width, video_height, buffer_width, buffer_height,
            std::clamp(static_cast<int>(s_groundstation_config.screenAspectRatio), 0, 2),
            s_groundstation_config.screenZoom, s_groundstation_config.imageFlip);
        video.brightness = gs::video::getDirectVideoBrightness();
        layers[layer_count] = fillScreenLayer(storage[layer_count], video, pose, tracking.HeadPose);
        layer_count++;
    }
    ScreenLayer panel;
    panel.chain = m_swapchain;
    panel.chain_index = image_index;
    panel.blended = show_direct_video;
    layers[layer_count] = fillScreenLayer(storage[layer_count], panel, pose, tracking.HeadPose);
    layer_count++;
    ovrSubmitFrameDescription2 frame_desc{};
    frame_desc.SwapInterval = 1;
    frame_desc.FrameIndex = static_cast<uint64_t>(m_frame_index);
    frame_desc.DisplayTime = display_time;
    frame_desc.LayerCount = layer_count;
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
        gs::latency::markDisplayed(rendered_frame_id, blit_tp, display_tp);
    }
    else if (has_direct_frame && show_direct_video)
    {
        // This loop runs once per refresh too: a picture that was replaced before the compositor took it is not counted.
        gs::latency::markShown(direct_frame_id);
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
// Home is a system button and never reaches the app. The headset volume buttons are not
// part of the VrApi controller state; they are handled in Kotlin by
// GoVolumeKeySurfaceView / MainActivity.onVolumePress.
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
    if (m_video_window != nullptr)
    {
        ANativeWindow_release(m_video_window);
        m_video_window = nullptr;
    }
    if (m_video_chain != nullptr)
    {
        vrapi_DestroyTextureSwapChain(m_video_chain);
        m_video_chain = nullptr;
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
