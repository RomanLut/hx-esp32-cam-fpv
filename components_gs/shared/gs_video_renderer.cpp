#include "gs_video_renderer.h"

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <android/native_window.h>

#include "Log.h"
#include "core/osd_menu_controller.h"
#include "core/osd_menu_imgui_shared.h"
#include "core/stats_panel_shared.h"
#include "gs_playback_manager.h"
#include "gs_runtime_config.h"
#include "gs_recordings_storage.h"
#include "gs_runtime_input.h"
#include "gs_runtime_state.h"
#include "gs_shared_state.h"
#include "gs_runtime_menu_ui.h"
#include "gs_top_overlay_shared.h"
#include "gs_no_video_background.h"
#include "gs_spectrum_screen.h"
#include "gs_analog_radio.h"
#include "gs_analog_search_screen.h"
#include "gs_stalled_picture.h"
#include "gs_camera_calibration_shared.h"
#include "gs_video_stabilization_shared.h"
#include "gs_video_layout_shared.h"
#include "gs_video_shader_renderer.h"
#include "gs_latency_trace.h"
#include "android_external_video.h"
#include "imgui.h"
#include "backends/imgui_impl_opengl3.h"
#include "utils/lodepng.h"
#include "../mcp/gs_mcp_server.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <vector>

#include "../../components/common/Clock.h"

namespace
{

constexpr float kLinuxMenuFontGlobalScale = 2.0f;
constexpr float kTouchNavLabelScale = 0.75f;

//===================================================================================
//===================================================================================
// True if two frame UI states draw the same picture. The runtime re-sends this state on
// every UI poll (~16 ms); only a real change may trigger an immediate redraw.
bool sameFrameUiState(const RuntimeFrameUiState& a, const RuntimeFrameUiState& b)
{
    return a.overlay_stats_visible == b.overlay_stats_visible &&
           a.menu_footer == b.menu_footer &&
           a.screen_mode == b.screen_mode &&
           a.vsync == b.vsync &&
           a.vr_mode == b.vr_mode &&
           a.image_flip == b.image_flip &&
           a.osd_flip == b.osd_flip &&
           a.flight_osd_is_16x9 == b.flight_osd_is_16x9 &&
           a.screen_zoom == b.screen_zoom &&
           a.vr_separation == b.vr_separation;
}

bool shouldReplacePendingFrame(uint32_t new_frame_id, uint32_t old_frame_id)
{
    return new_frame_id > old_frame_id ||
           (old_frame_id >= 10u && new_frame_id < old_frame_id - 10u);
}

bool pointInRect(float x, float y, const GsVideoRenderer::Rect& rect)
{
    return rect.width > 0.0f &&
           rect.height > 0.0f &&
           x >= rect.x &&
           x <= rect.x + rect.width &&
           y >= rect.y &&
           y <= rect.y + rect.height;
}

void logGlError(const char* stage)
{
    const GLenum error = glGetError();
    if (error != GL_NO_ERROR)
    {
        LOGE("{} glError=0x{:04x}", stage, static_cast<unsigned int>(error));
    }
}

// Weak hooks defined by headset builds in
// components_gs/android_shared/cpp/headset_compositor_bridge.cpp (the Quest OpenXR and
// Oculus Go VrApi builds); absent on android_gs and Linux. Their presence also acts as
// the "headset compositor build" sentinel.
//
// gsTryConsumeXrImGuiKey: returns the next pending ImGui key produced by the
// headset controller-input thread (or 0 when the queue is empty).
// gsPublishRendererTexture: receives the renderer's offscreen color texture id
// so the headset compositor thread can sample it directly into its head-locked layer.
extern "C" int gsTryConsumeXrImGuiKey() __attribute__((weak));
extern "C" void gsPublishRendererTexture(unsigned int gl_texture, int width, int height) __attribute__((weak));

} // namespace

//===================================================================================
//===================================================================================
// Constructor for GsVideoRenderer. Initializes the video rendering system.
GsVideoRenderer::GsVideoRenderer()
{
    gs::video::setExternalVideoRendererWake([this]()
    {
        notifyExternalVideo();
    });
    // run() uses the members, so the thread starts only once all of them exist (as a
    // member initializer it started before the later-declared members were built).
    m_thread = std::thread(&GsVideoRenderer::run, this);
}

//===================================================================================
//===================================================================================
// Destructor for GsVideoRenderer. Cleans up rendering resources.
GsVideoRenderer::~GsVideoRenderer()
{
    gs::video::setExternalVideoRendererWake({});
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_exit = true;
    }
    m_cv.notify_all();
    if (m_thread.joinable())
    {
        m_thread.join();
    }
    // The thread unregistered its frame listener on exit; callbacks copied before that
    // may still run and take m_mutex, so wait for them before the members go away.
    gs::video::setExternalVideoFrameListener(0, {});
    gs::video::waitForExternalVideoCallbacks();

    releaseFrameRefLocked(m_locked_frame);
    releaseFrameRefLocked(m_pending_frame);
}

//===================================================================================
//===================================================================================
// Sets the rendering surface handle for the video renderer.
void GsVideoRenderer::setSurface(void* surface_handle)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_surface_backend.setSurface(surface_handle);
    m_surface_dirty = true;
    m_cv.notify_all();
}

//===================================================================================
//===================================================================================
// Clears the current rendering surface.
void GsVideoRenderer::clearSurface()
{
    setSurface(nullptr);
}

//===================================================================================
//===================================================================================
// Submits a video frame for rendering using raw pixel data.
void GsVideoRenderer::submitFrame(const uint8_t* pixels,
                                       size_t size,
                                       int width,
                                       int height,
                                       int stride,
                                       uint32_t frame_id,
                                       PixelFormat pixel_format,
                                       const gs::render::VideoPostprocessingParams& postprocessing_params)
{
    const int min_stride = pixel_format == PixelFormat::RGB565
        ? width * 2
        : (pixel_format == PixelFormat::RGBA8888 ? width * 4 : width * 3);
    if (pixels == nullptr || size == 0 || width <= 0 || height <= 0 || stride < min_stride)
    {
        return;
    }

    PendingFrame frame;
    frame.pixels.assign(pixels, pixels + size);
    frame.width = width;
    frame.height = height;
    frame.stride = stride;
    frame.frame_id = frame_id;
    frame.pixel_format = pixel_format;
    frame.postprocessing_params = postprocessing_params;
    submitPendingFrame(std::move(frame));
}

//===================================================================================
//===================================================================================
// Submits a video frame for rendering with external frame reference management.
void GsVideoRenderer::submitFrame(std::shared_ptr<void> external_frame_ref,
                                       const uint8_t* pixels,
                                       size_t size,
                                       int width,
                                       int height,
                                       int stride,
                                       uint32_t frame_id,
                                       PixelFormat pixel_format,
                                       const gs::stabilization::StabilizationTransform& stabilization_transform,
                                       const gs::render::VideoPostprocessingParams& postprocessing_params)
{
    const int min_stride = pixel_format == PixelFormat::RGB565
        ? width * 2
        : (pixel_format == PixelFormat::RGBA8888 ? width * 4 : width * 3);
    if (!external_frame_ref ||
        pixels == nullptr ||
        size == 0 ||
        width <= 0 ||
        height <= 0 ||
        stride < min_stride)
    {
        return;
    }

    PendingFrame frame;
    frame.external_frame_ref = std::move(external_frame_ref);
    frame.external_pixels = pixels;
    frame.external_size = size;
    frame.width = width;
    frame.height = height;
    frame.stride = stride;
    frame.frame_id = frame_id;
    frame.pixel_format = pixel_format;
    frame.stabilization_transform = stabilization_transform;
    frame.postprocessing_params = postprocessing_params;
    submitPendingFrame(std::move(frame));
}

//===================================================================================
//===================================================================================
// The renderer thread draws, and also runs the menu, with m_mutex locked. A decoder thread that
// waited for it here could not be joined when the menu ends the mode. Therefore the picture waits
// in a slot with a lock of its own. A notify that races the predicate check of the renderer is made
// up for by the next picture or the 50 ms tick.
void GsVideoRenderer::offerFrame(std::shared_ptr<std::vector<uint8_t>> rgba, int width, int height, int shown_width, uint32_t frame_id)
{
    PendingFrame frame;
    if (rgba && width > 0 && height > 0)
    {
        frame.external_pixels = rgba->data();
        frame.external_size = rgba->size();
        frame.external_frame_ref = std::move(rgba);
        frame.width = width;
        frame.height = height;
        frame.shown_width = shown_width;
        frame.stride = width * 4;
        frame.frame_id = frame_id;
        frame.pixel_format = PixelFormat::RGBA8888;
        // The calibration calculates with square pixels. It gets them from the picture after its start on.
        if (shown_width == width)
        {
            gs::calibration::captureReadyFrame(frame.external_pixels, frame.external_size, width, height, frame.stride, GS_VISION_IMAGE_FORMAT_RGBA8);
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_offer_mutex);
        std::swap(m_offered_frame, frame);
        m_has_offered_frame = true;
    }
    m_frame_dirty.store(true);
    m_cv.notify_all();
}

//===================================================================================
//===================================================================================
// Takes what offerFrame() left for the renderer thread.
void GsVideoRenderer::takeOfferedFrameLocked()
{
    PendingFrame frame;
    {
        std::lock_guard<std::mutex> lock(m_offer_mutex);
        if (!m_has_offered_frame)
        {
            return;
        }
        frame = std::move(m_offered_frame);
        m_offered_frame = {};
        m_has_offered_frame = false;
    }
    if (frame.external_pixels == nullptr)
    {
        invalidateDisplayedFrameLocked();
        return;
    }
    if (m_has_pending_frame)
    {
        m_discarded_pending_count.fetch_add(1);
    }
    // Only analog cameras come this way.
    frame.postprocessing_params.picture = gs::render::buildAnalogPictureAdjustment();
    releaseFrameRefLocked(m_pending_frame);
    m_pending_frame = std::move(frame);
    m_has_pending_frame = true;
    m_frame_dirty.store(true);
}

//===================================================================================
//===================================================================================
// Queues a validated frame for the render thread, replacing older pending frames.
void GsVideoRenderer::submitPendingFrame(PendingFrame&& frame)
{
    const GsVisionImageFormat calibration_format = frame.pixel_format == PixelFormat::RGB565
        ? GS_VISION_IMAGE_FORMAT_RGB565
        : (frame.pixel_format == PixelFormat::RGBA8888
            ? GS_VISION_IMAGE_FORMAT_RGBA8
            : GS_VISION_IMAGE_FORMAT_RGB8);
    gs::calibration::captureReadyFrame(frame.external_pixels != nullptr ? frame.external_pixels : frame.pixels.data(),
                                       frame.external_pixels != nullptr ? frame.external_size : frame.pixels.size(),
                                       frame.width,
                                       frame.height,
                                       frame.stride,
                                       calibration_format);

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_has_pending_frame)
        {
            if (!shouldReplacePendingFrame(frame.frame_id, m_pending_frame.frame_id))
            {
                m_discarded_pending_count.fetch_add(1);
                releaseFrameRefLocked(frame);
                return;
            }
            m_discarded_pending_count.fetch_add(1);
        }
        releaseFrameRefLocked(m_pending_frame);
        m_pending_frame = std::move(frame);
        m_has_pending_frame = true;
        m_frame_dirty.store(true);
    }
    m_cv.notify_all();
}

//===================================================================================
//===================================================================================
// Sets the screen mode for video rendering.
void GsVideoRenderer::setScreenMode(int screen_mode)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const int clamped_mode = std::clamp(screen_mode, 0, 2);
    // Called on every UI poll; only a change needs a redraw.
    if (clamped_mode == m_screen_mode)
    {
        return;
    }
    m_screen_mode = clamped_mode;
    m_mode_dirty = true;
    m_cv.notify_all();
}

//===================================================================================
//===================================================================================
// Window builds: reports the EGL present time of swapped video frames to the latency
// trace once the compositor has shown them (usually 1-3 swaps later). Frames that never
// get a time (dropped by SurfaceFlinger, or out of the timestamp history) are discarded.
void GsVideoRenderer::trackPresentTimesLocked()
{
    constexpr size_t kMaxPendingPresents = 16;
    while (m_pending_presents.size() > kMaxPendingPresents)
    {
        m_pending_presents.pop_front();
    }
    for (auto it = m_pending_presents.begin(); it != m_pending_presents.end();)
    {
        int64_t present_ns = 0;
        bool final_result = false;
        if (m_surface_backend.presentTimeNs(it->egl_frame_id, present_ns, final_result))
        {
            const TimePoint present_tp{std::chrono::nanoseconds(present_ns)};
            gs::latency::markDisplayed(it->video_frame_id, it->swap_end, present_tp);
        }
        if (final_result)
        {
            it = m_pending_presents.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

//===================================================================================
//===================================================================================
// Feeds the compositor's reported latch times and current period to the pacer.
void GsVideoRenderer::updatePacerLocked()
{
    int64_t interval_ns = 0;
    m_pacer.setInterval(m_surface_backend.compositeIntervalNs(interval_ns) ? interval_ns : 0);
    // Newest first: a reported frame settles all earlier ones.
    const std::deque<uint64_t> frames = m_pacer.unreportedFrames();
    for (auto it = frames.rbegin(); it != frames.rend(); ++it)
    {
        int64_t latch_ns = 0;
        bool final_result = false;
        if (m_surface_backend.latchTimeNs(*it, latch_ns, final_result))
        {
            m_pacer.onLatched(*it, latch_ns);
            break;
        }
    }
}

//===================================================================================
//===================================================================================
// Decides whether a new live picture is left undrawn because it would only wait behind an
// earlier one. Never while something else has to be drawn: its wake flag stays set and the
// render loop would spin.
bool GsVideoRenderer::shouldSkipExternalFrameLocked()
{
    if (!m_external_video_active || m_frame_dirty.load() || m_mode_dirty || m_overlay_dirty ||
        !m_pending_key_presses.empty() || !gs::video::isExternalVideoLive() ||
        (m_external_image_held && Clock::now() >= m_held_until))
    {
        return false;
    }
    updatePacerLocked();
    return m_pacer.wouldQueue(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count());
}

//===================================================================================
//===================================================================================
// Enables or disables vertical sync for rendering. In headset builds (compositor
// bridge present) the SurfaceView is never visible, so we always force vsync off —
// otherwise eglSwapBuffers blocks on SurfaceFlinger throttling and pins the
// renderer thread to a few FPS. Only stores the setting; the render thread applies it
// (see applyVsyncLocked()).
void GsVideoRenderer::setVsync(bool enabled)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (gsPublishRendererTexture != nullptr)
    {
        enabled = false;
    }
    m_vsync = enabled;
}

//===================================================================================
//===================================================================================
// Render thread: applies a changed vsync setting to the current surface.
// eglSwapInterval() acts on the context that is current on the calling thread. Called
// from the UI thread it has no effect, and the setting then stays unused until the
// surface is recreated.
void GsVideoRenderer::applyVsyncLocked()
{
    if (m_vsync != m_applied_vsync)
    {
        m_surface_backend.setVsync(m_vsync);
        m_applied_vsync = m_vsync;
    }
}

//===================================================================================
//===================================================================================
// Enables or disables VR mode for video rendering.
void GsVideoRenderer::setVrMode(bool enabled)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (gsPublishRendererTexture != nullptr)
    {
        // The headset layer is already presented to both eyes; force single-eye render.
        enabled = false;
    }
    // Called on every UI poll; only a change needs a redraw.
    if (enabled == m_vr_mode)
    {
        return;
    }
    m_vr_mode = enabled;
    m_mode_dirty = true;
    m_cv.notify_all();
}

//===================================================================================
//===================================================================================
// Updates the flight OSD data for display. Like other periodic overlay data it does not
// wake the render thread: it is drawn with the next video frame or idle tick (see run()).
void GsVideoRenderer::updateFlightOsd(const uint8_t* data, uint16_t size)
{
    if (data == nullptr || size == 0)
    {
        return;
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    s_flightOSD.update(data, size);
}

//===================================================================================
//===================================================================================
// Clears the flight OSD display (drawn with the next video frame or idle tick).
void GsVideoRenderer::clearFlightOsd()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    s_flightOSD.clear();
}

//===================================================================================
//===================================================================================
// Sets the font for flight OSD display (called on every UI poll; a changed font is
// loaded and drawn with the next video frame or idle tick).
void GsVideoRenderer::setFlightOsdFont(const std::string& font_name)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    s_flightOSD.setFontName(font_name);
}


//===================================================================================
//===================================================================================
// Stores the top overlay payload separately from the frame UI state.
//===================================================================================
//===================================================================================
// Sets the overlay input data for display. It is re-sent on every UI poll (~16 ms) and
// always differs (timestamp, packet counters), so it does not wake the render thread:
// it is drawn with the next video frame or idle tick (see run()).
void GsVideoRenderer::setOverlayInput(const gs::imgui::TopOverlayData& overlay_input)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_overlay_input = overlay_input;
}

//===================================================================================
//===================================================================================
// Stores the shared frame UI state for the renderer thread.
//===================================================================================
//===================================================================================
// Sets the frame UI state for overlay rendering.
void GsVideoRenderer::setFrameUiState(const RuntimeFrameUiState& frame_ui_state)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_frame_ui_state_applied && sameFrameUiState(frame_ui_state, m_frame_ui_state))
    {
        return;
    }
    m_frame_ui_state_applied = true;
    m_frame_ui_state = frame_ui_state;
    m_screen_mode = std::clamp(static_cast<int>(frame_ui_state.screen_mode), 0, 2);
    // In headset builds (compositor bridge present) the SurfaceView is hidden behind
    // the head-locked layer; vsync on its EGL surface only blocks the renderer.
    m_vsync = (gsPublishRendererTexture != nullptr) ? false : frame_ui_state.vsync;
    // The headset compositor presents the same quad to both eyes natively, so the
    // renderer should output a single-eye view (otherwise the framebuffer is
    // 2x wider, doubling glReadPixels cost and stretching content on the quad).
    m_vr_mode = (gsPublishRendererTexture != nullptr) ? false : frame_ui_state.vr_mode;
    m_zoom = frame_ui_state.screen_zoom;
    m_vr_separation = frame_ui_state.vr_separation;
    m_menu_footer = frame_ui_state.menu_footer;
    m_overlay_dirty = true;
    m_cv.notify_all();
}

//===================================================================================
//===================================================================================
// Sets the statistics snapshot for overlay display.
void GsVideoRenderer::setOverlayStatsSnapshot(const gs::stats::FullscreenStatsSnapshot& snapshot)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_overlay_stats_snapshot = snapshot;
}

//===================================================================================
//===================================================================================
// Binds the menu controller and configuration for OSD menu handling.
void GsVideoRenderer::setMenuBinding(gs::menu::OSDMenuController* menu_controller,
                                          Ground2Air_Config_Packet* config_packet,
                                          std::mutex* menu_mutex)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_menu_controller = menu_controller;
    m_menu_config = config_packet;
    m_menu_mutex = menu_mutex;
}

//===================================================================================
//===================================================================================
// Invalidates the currently displayed video frame and discards any stale queued frame data.
void GsVideoRenderer::invalidateDisplayedFrame()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    invalidateDisplayedFrameLocked();
}

//===================================================================================
//===================================================================================
// The same with m_mutex held.
void GsVideoRenderer::invalidateDisplayedFrameLocked()
{
    releaseFrameRefLocked(m_locked_frame);
    m_locked_frame = {};
    releaseFrameRefLocked(m_pending_frame);
    m_pending_frame = {};
    m_has_pending_frame = false;
    m_frame_width = 0;
    m_frame_height = 0;
    m_uploaded_width = 0;
    m_uploaded_height = 0;
    m_has_uploaded_frame = false;
    m_frame_dirty.store(false);
    m_overlay_dirty = true;
    gs::stabilization::reset();
    m_cv.notify_all();
}

//===================================================================================
//===================================================================================
// Sets the footer text for the menu display.
void GsVideoRenderer::setMenuFooter(const std::string& footer)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_menu_footer = footer;
}

//===================================================================================
//===================================================================================
// Checks if the OSD menu is currently visible.
bool GsVideoRenderer::isMenuVisible()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_menu_visible;
}

//===================================================================================
//===================================================================================
// Queues a request to open the OSD menu.
void GsVideoRenderer::queueMenuOpen()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_open_menu_requested = true;
    m_open_playback_menu_requested = false;
    m_close_menu_requested = false;
    m_overlay_dirty = true;
    m_cv.notify_all();
}

//===================================================================================
//===================================================================================
// Queues a request to open the Playback menu with the previous file selection.
void GsVideoRenderer::queuePlaybackMenuOpen()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_open_playback_menu_requested = true;
    m_open_menu_requested = false;
    m_close_menu_requested = false;
    m_overlay_dirty = true;
    m_cv.notify_all();
}

//===================================================================================
//===================================================================================
// Queues a request to close the OSD menu.
void GsVideoRenderer::queueMenuClose()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_close_menu_requested = true;
    m_open_menu_requested = false;
    m_open_playback_menu_requested = false;
    m_overlay_dirty = true;
    m_cv.notify_all();
}

//===================================================================================
//===================================================================================
// Queues a key press event for menu navigation.
void GsVideoRenderer::queueKeyPress(ImGuiKey key)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    // Android/touch navigation can report the same logical key through more than one path before the next frame.
    if (std::find(m_pending_key_presses.begin(), m_pending_key_presses.end(), key) != m_pending_key_presses.end())
    {
        return;
    }
    m_pending_key_presses.push_back(key);
    m_cv.notify_all();
}

//===================================================================================
//===================================================================================
// Dispatches a touch tap against runtime overlay controls and returns
// the semantic menu action. Runtime controls intentionally do not rely on raw
// ImGui mouse routing: VR draws the canonical left-half ImGui UI into both eyes
// after layout, so final screen coordinates must be transformed back here before
// hit testing.
GsVideoRenderer::MenuAction GsVideoRenderer::dispatchTap(float x, float y)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_imgui_context == nullptr)
    {
        return {};
    }

    // OSD Flip turned the finished picture, both VR eyes included: turn the tap back first.
    if (m_frame_ui_state.osd_flip)
    {
        x = static_cast<float>(m_surface_width) - x;
        y = static_cast<float>(m_surface_height) - y;
    }

    // In VR mode the right half mirrors the left half; translate right-half taps
    // to their left-half equivalents so all bounds checks work for both eyes.
    // Also undo the VR separation offset so hit regions match the shifted visuals.
    if (m_vr_mode)
    {
        const float half_w = static_cast<float>(m_surface_width) * 0.5f;
        const float offset = m_vr_separation * half_w;
        if (x >= half_w)
        {
            x -= half_w;
            x += offset;  // right eye content shifted left by offset
        }
        else
        {
            x -= offset;  // left eye content shifted right by offset
        }
    }

    if (pointInRect(x, y, m_nav_up_bounds))
    {
        return {MenuActionKind::Up, -1};
    }
    if (pointInRect(x, y, m_nav_down_bounds))
    {
        return {MenuActionKind::Down, -1};
    }
    if (pointInRect(x, y, m_nav_left_bounds))
    {
        return {MenuActionKind::Back, -1};
    }
    if (pointInRect(x, y, m_nav_right_bounds))
    {
        return {MenuActionKind::Right, -1};
    }
    if (pointInRect(x, y, m_nav_center_bounds))
    {
        return {MenuActionKind::Activate, -1};
    }
    if (pointInRect(x, y, m_nav_gs_rec_bounds))
    {
        return {MenuActionKind::GsRec, -1};
    }
    if (pointInRect(x, y, m_nav_air_rec_bounds))
    {
        return {MenuActionKind::AirRec, -1};
    }

    for (size_t index = 0; index < m_menu_item_bounds.size(); ++index)
    {
        if (pointInRect(x, y, m_menu_item_bounds[index]))
        {
            return {MenuActionKind::SelectItem, static_cast<int>(index)};
        }
    }

    if (!pointInRect(x, y, m_menu_bounds))
    {
        return {MenuActionKind::Outside, -1};
    }

    return {};
}

//===================================================================================
//===================================================================================
// Consumes and returns the current renderer performance statistics.
GsVideoRenderer::RendererStats GsVideoRenderer::consumeStats()
{
    RendererStats stats;
    stats.upload_count = m_upload_count.exchange(0);
    stats.upload_total_ms = m_upload_total_ms.exchange(0);
    stats.upload_min_ms = m_upload_min_ms.exchange(99);
    stats.upload_max_ms = m_upload_max_ms.exchange(0);
    stats.discarded_pending_count = m_discarded_pending_count.exchange(0);
    stats.swap_count = m_swap_count.exchange(0);
    stats.swap_total_ms = m_swap_total_ms.exchange(0);
    stats.swap_min_ms = m_swap_min_ms.exchange(99);
    stats.swap_max_ms = m_swap_max_ms.exchange(0);
    stats.gpu_wait_last_ms = m_gpu_wait_last_ms.load();
    stats.gpu_wait_max_ms = stats.swap_count > 0 ? stats.swap_max_ms : 0;
    if (stats.upload_count == 0)
    {
        stats.upload_min_ms = 99;
    }
    if (stats.swap_count == 0)
    {
        stats.swap_min_ms = 99;
    }
    return stats;
}

//===================================================================================
//===================================================================================
// Main rendering thread function that processes frames and handles rendering.
void GsVideoRenderer::run()
{
    std::unique_lock<std::mutex> lock(m_mutex);
    while (!m_exit)
    {
        // Redraw policy: wake for a new video frame, a surface or mode change, menu
        // requests and key presses. Periodic overlay data (top status, stats, flight OSD,
        // link gauges) does not wake this thread; it is drawn with the next video frame,
        // or by the idle tick below when no video arrives. Waking for it made the headset
        // renderer draw ~115 times/s for 30 fps video (the Android UI poll re-sends the
        // overlay every ~16 ms), and at 1280x720 that extra GPU load made VrApi miss
        // ~10 of 60 compositor frames per second. Controller (XR) and MCP keys are read
        // during a draw, so they surface with the next frame or tick.
        // Cap the idle wait at 50 ms so the menu/UI keeps ticking at >= 20 FPS
        // even when no video frames are arriving. Mirrors processLinuxFrameTick().
        // A skipped picture that no newer one replaces is drawn at m_held_until.
        auto idle_wait = std::chrono::duration_cast<Clock::duration>(std::chrono::milliseconds(50));
        if (m_external_image_held)
        {
            idle_wait = std::clamp(std::chrono::duration_cast<Clock::duration>(m_held_until - Clock::now()),
                                   Clock::duration::zero(),
                                   idle_wait);
        }
        m_cv.wait_for(lock, idle_wait, [this] {
            return m_exit ||
                   m_surface_dirty ||
                   m_external_frames_pending.load() != 0 ||
                   m_external_video_dirty.load() ||
                   m_frame_dirty.load() ||
                   m_mode_dirty ||
                   m_overlay_dirty ||
                   // Keys are drawn only with a surface; without one they would keep
                   // the predicate true and the thread would spin holding m_mutex.
                   (!m_pending_key_presses.empty() && m_surface_backend.isReady());
        });

        if (m_exit)
        {
            break;
        }

        if (m_surface_dirty)
        {
            applyPendingSurfaceLocked();
        }

        if (!m_surface_backend.isReady())
        {
            // Consume every wake flag of the predicate above: one left set makes wait_for()
            // return at once without unlocking, and the thread spins holding m_mutex.
            // syncExternalVideoLocked() runs on every loop once the surface is ready, so a
            // decoder attached before that (OpenIPC as the startup mode) still gets its window.
            m_frame_dirty.store(false);
            m_external_video_dirty.store(false);
            m_external_frames_pending.store(0);
            m_mode_dirty = false;
            m_overlay_dirty = false;
            continue;
        }

        takeOfferedFrameLocked();
        applyVsyncLocked();
        syncExternalVideoLocked();
        syncDirectFramesLocked();
        syncDirectVideoLocked();
        // Always consume the count, also without an active surface: frames counted for a
        // surface that went away must not be latched from the next one, and a non-zero
        // count keeps the wait predicate true (the thread would spin holding m_mutex).
        // Late callbacks of an old surface are not counted (notifyExternalVideoFrame
        // checks the generation).
        const uint32_t external_frames_pending = m_external_frames_pending.exchange(0);
        bool external_frame = m_external_image_held;
        if (m_external_video_active && external_frames_pending != 0 &&
            latchExternalVideoFrameLocked(external_frames_pending))
        {
            // The image is latched before the decision, also when it is skipped: while one
            // waits in the SurfaceTexture, newer ones replace it without a frame-available
            // callback, and the next picture would come only at m_held_until.
            if (shouldSkipExternalFrameLocked())
            {
                if (!m_external_image_held)
                {
                    m_held_until = Clock::now() + std::chrono::milliseconds(25);
                }
                m_external_image_held = true;
                continue;
            }
            external_frame = true;
        }
        m_external_image_held = false;
        if (m_direct_video)
        {
            // A picture queued before the decoder moved to the compositor's window.
            external_frame = false;
        }
        if (external_frame)
        {
            external_frame = uploadExternalVideoFrameLocked();
        }

        if (external_frame)
        {
            drawFrameLocked();
            gs::mcp::noteExternalVideoFrameShown();
        }
        else if (m_frame_dirty.load())
        {
            bool have_new_frame = false;
            if (m_has_pending_frame)
            {
                releaseFrameRefLocked(m_locked_frame);
                m_locked_frame = std::move(m_pending_frame);
                m_pending_frame = {};
                m_has_pending_frame = false;
                m_frame_width = m_locked_frame.shown_width > 0 ? m_locked_frame.shown_width : m_locked_frame.width;
                m_frame_height = m_locked_frame.height;
                have_new_frame = true;
            }

            if (have_new_frame)
            {
                uploadFrameLocked();
            }
            else
            {
                drawFrameLocked();
            }

            m_frame_dirty.store(m_has_pending_frame);
        }
        else
        {
            // Always redraw on tick (event-driven OR 50 ms timeout) so the
            // menu animates and queued key presses surface without video.
            drawFrameLocked();
        }

        m_mode_dirty = false;
        m_overlay_dirty = m_redraw_after_current_frame;
        m_redraw_after_current_frame = false;
    }

    destroyExternalVideoLocked();
    destroyImGuiLocked();
    m_video_shader_renderer.release();
    if (m_texture != 0)
    {
        glDeleteTextures(1, &m_texture);
        m_texture = 0;
    }
    if (m_offscreen_fbo != 0)
    {
        glDeleteFramebuffers(1, &m_offscreen_fbo);
        m_offscreen_fbo = 0;
    }
    if (m_offscreen_tex != 0)
    {
        glDeleteTextures(1, &m_offscreen_tex);
        m_offscreen_tex = 0;
    }
    m_offscreen_w = 0;
    m_offscreen_h = 0;
    if (gsPublishRendererTexture != nullptr)
    {
        gsPublishRendererTexture(0, 0, 0);
    }
    // The external video surface attached this thread to the VM for its JNI calls.
    gs::video::detachExternalVideoThread();
}

//===================================================================================
//===================================================================================
// Applies any pending surface changes in a thread-safe manner.
void GsVideoRenderer::applyPendingSurfaceLocked()
{
    // The decoder must leave the SurfaceTexture before its GL context goes away;
    // syncExternalVideoLocked() recreates both on the new context.
    destroyExternalVideoLocked();
    destroyImGuiLocked();
    m_video_shader_renderer.release();
    if (m_texture != 0)
    {
        glDeleteTextures(1, &m_texture);
        m_texture = 0;
    }
    if (m_offscreen_fbo != 0)
    {
        glDeleteFramebuffers(1, &m_offscreen_fbo);
        m_offscreen_fbo = 0;
    }
    if (m_offscreen_tex != 0)
    {
        glDeleteTextures(1, &m_offscreen_tex);
        m_offscreen_tex = 0;
    }
    m_offscreen_w = 0;
    m_offscreen_h = 0;
    if (gsPublishRendererTexture != nullptr)
    {
        gsPublishRendererTexture(0, 0, 0);
    }
    m_surface_dirty = false;
    m_has_uploaded_frame = false;
    m_uploaded_pixel_format = PixelFormat::RGB24;
    m_uploaded_width = 0;
    m_uploaded_height = 0;
    m_surface_width = 0;
    m_surface_height = 0;

    if (m_surface_backend.applyPendingSurface(m_vsync))
    {
        m_applied_vsync = m_vsync;
        m_pacer.reset();
        glGenTextures(1, &m_texture);
        glBindTexture(GL_TEXTURE_2D, m_texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

        m_surface_width = m_surface_backend.surfaceWidth();
        m_surface_height = m_surface_backend.surfaceHeight();
        // In headset builds the SurfaceView's pixel size is irrelevant — we render
        // into an offscreen FBO sampled into the compositor's head-locked quad, which is
        // a fixed 1280x720 swapchain. Forcing the renderer's working size to
        // match avoids any scaling and keeps text/overlays pixel-perfect.
        if (gsPublishRendererTexture != nullptr)
        {
            m_surface_width = 1280;
            m_surface_height = 720;
        }

        glClearColor(0.04f, 0.05f, 0.08f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        m_surface_backend.swapBuffers();
        if (!initImGuiLocked())
        {
            return;
        }
        s_flightOSD.invalidateFontAtlas();

        if (!m_locked_frame.pixels.empty() || m_locked_frame.external_pixels != nullptr)
        {
            uploadFrameLocked();
        }
        else
        {
            drawFrameLocked();
        }
    }
}

//===================================================================================
//===================================================================================
// Releases frame reference and external resources.
void GsVideoRenderer::releaseFrameRefLocked(PendingFrame& frame)
{
    frame.external_frame_ref.reset();
    frame.external_pixels = nullptr;
    frame.external_size = 0;
    frame.pixels.clear();
}

//===================================================================================
//===================================================================================
// Initializes the ImGui context for overlay rendering.
bool GsVideoRenderer::initImGuiLocked()
{
    if (m_imgui_context != nullptr)
    {
        destroyImGuiLocked();
    }

    IMGUI_CHECKVERSION();
    ImGuiContext* context = ImGui::CreateContext();
    if (context == nullptr)
    {
        return false;
    }

    m_imgui_context = context;
    ImGui::SetCurrentContext(context);
    ImGui::StyleColorsDark();

    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_IsTouchScreen;
    io.KeyRepeatDelay = 1.0f;
    io.KeyRepeatRate = 0.1f;
    io.DisplaySize = ImVec2(static_cast<float>(m_surface_width), static_cast<float>(m_surface_height));

    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowBorderSize = 0.0f;
    style.ScrollbarSize = static_cast<float>(m_surface_width) / 80.0f;
    style.ItemInnerSpacing = ImVec2(style.ItemSpacing.x / 2.0f, style.ItemSpacing.y / 2.0f);
    io.FontGlobalScale = kLinuxMenuFontGlobalScale;

    // Android surface reattach can re-enter renderer setup while Dear ImGui's
    // GL backend still thinks it is live. Reset the backend before re-init so
    // the attach path does not trip the backend's double-init assertion.
    if (m_imgui_backend_initialized || io.BackendRendererUserData != nullptr)
    {
        ImGui_ImplOpenGL3_Shutdown();
        m_imgui_backend_initialized = false;
        io.BackendRendererUserData = nullptr;
        io.BackendRendererName = nullptr;
    }

    if (!ImGui_ImplOpenGL3_Init("#version 100"))
    {
        destroyImGuiLocked();
        return false;
    }

    m_imgui_backend_initialized = true;
#if defined(GS_ENABLE_SPECTRUM)
    // This runs for every new GL context.
    gs::imgui::forgetSpectrumTextures();
#endif
    return true;
}

//===================================================================================
//===================================================================================
// Destroys the ImGui context and cleans up resources.
void GsVideoRenderer::destroyImGuiLocked()
{
    if (m_imgui_context == nullptr)
    {
        if (m_imgui_backend_initialized)
        {
            ImGui_ImplOpenGL3_Shutdown();
            m_imgui_backend_initialized = false;
        }
        return;
    }

    ImGui::SetCurrentContext(static_cast<ImGuiContext*>(m_imgui_context));
    if (m_imgui_backend_initialized)
    {
        ImGui_ImplOpenGL3_Shutdown();
        m_imgui_backend_initialized = false;
    }
    ImGui::DestroyContext(static_cast<ImGuiContext*>(m_imgui_context));
    m_imgui_context = nullptr;
}

//===================================================================================
//===================================================================================
// Uploads the current frame to GPU texture memory.
void GsVideoRenderer::uploadFrameLocked()
{
    if (m_locked_frame.pixels.empty() && m_locked_frame.external_pixels == nullptr)
    {
        return;
    }

    const auto upload_begin = Clock::now();
    gs::latency::markRenderStart(m_locked_frame.frame_id, upload_begin);
    ensureTextureLocked();
    glBindTexture(GL_TEXTURE_2D, m_texture);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    const void* upload_pixels = m_locked_frame.external_pixels != nullptr
        ? static_cast<const void*>(m_locked_frame.external_pixels)
        : static_cast<const void*>(m_locked_frame.pixels.data());
    const GLenum upload_type = m_locked_frame.pixel_format == PixelFormat::RGB565
        ? GL_UNSIGNED_SHORT_5_6_5
        : GL_UNSIGNED_BYTE;
    const GLenum upload_format = m_locked_frame.pixel_format == PixelFormat::RGBA8888
        ? GL_RGBA
        : GL_RGB;
    glTexSubImage2D(
        GL_TEXTURE_2D,
        0,
        0,
        0,
        m_uploaded_width,
        m_uploaded_height,
        upload_format,
        upload_type,
        upload_pixels);
    logGlError("glTexSubImage2D");
    const uint32_t duration_ms = static_cast<uint32_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - upload_begin).count());
    m_upload_count.fetch_add(1);
    m_upload_total_ms.fetch_add(duration_ms);
    uint32_t current_min = m_upload_min_ms.load();
    while (duration_ms < current_min && !m_upload_min_ms.compare_exchange_weak(current_min, duration_ms))
    {
    }
    uint32_t current_max = m_upload_max_ms.load();
    while (duration_ms > current_max && !m_upload_max_ms.compare_exchange_weak(current_max, duration_ms))
    {
    }
    m_has_uploaded_frame = true;
    m_uploaded_pictures++;
    if (m_direct_frame_window != nullptr)
    {
        drawDirectFrameLocked();
    }
    drawFrameLocked();
}

//===================================================================================
//===================================================================================
// Ensures that a suitable OpenGL texture is available for frame rendering.
// Allocates (or re-allocates on size change) the offscreen FBO+texture used by
// headset builds. The texture id is published to the bridge so the compositor
// thread can sample it directly into its head-locked layer.
void GsVideoRenderer::ensureOffscreenTargetLocked()
{
    if (m_surface_width <= 0 || m_surface_height <= 0)
    {
        return;
    }
    if (m_offscreen_fbo != 0 &&
        m_offscreen_w == m_surface_width &&
        m_offscreen_h == m_surface_height)
    {
        return;
    }

    if (m_offscreen_fbo != 0)
    {
        glDeleteFramebuffers(1, &m_offscreen_fbo);
        m_offscreen_fbo = 0;
    }
    if (m_offscreen_tex != 0)
    {
        glDeleteTextures(1, &m_offscreen_tex);
        m_offscreen_tex = 0;
    }

    glGenTextures(1, &m_offscreen_tex);
    glBindTexture(GL_TEXTURE_2D, m_offscreen_tex);
    glTexImage2D(GL_TEXTURE_2D,
                 0,
                 GL_RGBA,
                 m_surface_width,
                 m_surface_height,
                 0,
                 GL_RGBA,
                 GL_UNSIGNED_BYTE,
                 nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, 0);

    glGenFramebuffers(1, &m_offscreen_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, m_offscreen_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_offscreen_tex, 0);
    const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (status != GL_FRAMEBUFFER_COMPLETE)
    {
        LOGE("Offscreen FBO incomplete: 0x{:04x}", static_cast<unsigned int>(status));
        glDeleteFramebuffers(1, &m_offscreen_fbo);
        glDeleteTextures(1, &m_offscreen_tex);
        m_offscreen_fbo = 0;
        m_offscreen_tex = 0;
        return;
    }

    m_offscreen_w = m_surface_width;
    m_offscreen_h = m_surface_height;

    if (gsPublishRendererTexture != nullptr)
    {
        gsPublishRendererTexture(m_offscreen_tex, m_offscreen_w, m_offscreen_h);
    }
    LOGI("renderer: offscreen FBO ready {}x{} tex={}", m_offscreen_w, m_offscreen_h, m_offscreen_tex);
}

//===================================================================================
//===================================================================================
void GsVideoRenderer::ensureTextureLocked()
{
    if (m_texture == 0 || m_locked_frame.width <= 0 || m_locked_frame.height <= 0)
    {
        return;
    }
    if (m_uploaded_width == m_locked_frame.width &&
        m_uploaded_height == m_locked_frame.height &&
        m_uploaded_pixel_format == m_locked_frame.pixel_format)
    {
        return;
    }

    glBindTexture(GL_TEXTURE_2D, m_texture);
    const GLenum texture_type = m_locked_frame.pixel_format == PixelFormat::RGB565
        ? GL_UNSIGNED_SHORT_5_6_5
        : GL_UNSIGNED_BYTE;
    const GLenum texture_internal_format = m_locked_frame.pixel_format == PixelFormat::RGB565
        ? GL_RGB565
        : (m_locked_frame.pixel_format == PixelFormat::RGBA8888 ? GL_RGBA : GL_RGB);
    const GLenum texture_format = m_locked_frame.pixel_format == PixelFormat::RGBA8888
        ? GL_RGBA
        : GL_RGB;
    glTexImage2D(
        GL_TEXTURE_2D,
        0,
        texture_internal_format,
        m_locked_frame.width,
        m_locked_frame.height,
        0,
        texture_format,
        texture_type,
        nullptr);
    logGlError("glTexImage2D");
    m_uploaded_width = m_locked_frame.width;
    m_uploaded_height = m_locked_frame.height;
    m_uploaded_pixel_format = m_locked_frame.pixel_format;
}

//===================================================================================
//===================================================================================
// Draws the OSD menu overlay.
void GsVideoRenderer::drawMenuLocked()
{
    if (m_menu_controller == nullptr || m_menu_config == nullptr)
    {
        return;
    }

    if (m_menu_mutex != nullptr)
    {
        std::lock_guard<std::mutex> menu_lock(*m_menu_mutex);
        if (m_open_menu_requested)
        {
            m_menu_controller->open();
        }
        if (m_open_playback_menu_requested)
        {
            m_menu_controller->openPlaybackMenu();
        }
        if (m_close_menu_requested)
        {
            m_menu_controller->close();
        }
        m_open_menu_requested = false;
        m_open_playback_menu_requested = false;
        m_close_menu_requested = false;
        const bool was_menu_visible = m_menu_controller->isVisible();
        m_menu_visible = was_menu_visible;
        handleImGuiKeysLocked();
        m_menu_visible = m_menu_controller->isVisible();
        if (!was_menu_visible && m_menu_visible)
        {
            // Opening from a queued ImGui key must redraw on the next frame so the
            // same key press cannot immediately activate the first visible item.
            m_redraw_after_current_frame = true;
            return;
        }
    }

    // A finished or cancelled calibration returns to the Lens Correction menu from the
    // menu draw, which otherwise only runs while the menu is visible.
    if (!m_menu_visible && gs::calibration::isFinishRequested())
    {
        drawMenuImGuiLocked();
        return;
    }

    if (!m_menu_visible)
    {
        if ((s_playbackManager != nullptr && s_playbackManager->status().active) ||
            gs::calibration::isActive())
        {
            drawRuntimeTouchControlsLocked(true, true);
        }
        return;
    }

    drawMenuImGuiLocked();
}

//===================================================================================
//===================================================================================
// Pauses the reception from the opening of the playback page until its closing. Looked at after the menu is drawn: the end
// of a playback and the opening of the page after it are one step then.
void GsVideoRenderer::followPlaybackMenuLocked()
{
    if (m_menu_controller == nullptr || m_menu_mutex == nullptr)
    {
        return;
    }
    std::lock_guard<std::mutex> menu_lock(*m_menu_mutex);
    setReceptionPaused(m_menu_controller->isPlaybackPageOpen() ||
                       (s_playbackManager != nullptr && s_playbackManager->status().active));
}

//===================================================================================
//===================================================================================
// Handles renderer-owned ImGui key actions after platform input has reached ImGui.
void GsVideoRenderer::handleImGuiKeysLocked()
{
    if (m_menu_controller == nullptr || m_menu_config == nullptr)
    {
        return;
    }

    const OSDMenuId active_menu_id = m_menu_controller->currentMenuId();
    const bool playback_active = s_playbackManager != nullptr && s_playbackManager->status().active;
    const bool in_playback_menu = m_menu_visible &&
        (active_menu_id == OSDMenuId::Playback || active_menu_id == OSDMenuId::PlaybackDelete);
    // The on-screen keyboard takes R (OK) and G (delete): no recording toggles there.
    const bool in_keyboard = m_menu_visible && active_menu_id == OSDMenuId::TextKeyboard;

    if (!m_menu_visible && !playback_active && currentTransportKind() == gs::core::TransportKind::Analog &&
        gs::runtime::handleAnalogSearchKeysFromImGui())
    {
        return;
    }

    if (!in_playback_menu && !in_keyboard && !playback_active &&
        gs::runtime::handleRecordingKeysFromImGui(*m_menu_config, "imgui_g"))
    {
        return;
    }

    if (!m_menu_visible &&
        gs::runtime::handlePlaybackKeysFromImGui(s_playbackManager,
                                                 [this]()
                                                 {
                                                     m_menu_controller->openPlaybackMenu();
                                                 },
                                                 [this]()
                                                 {
                                                     m_menu_controller->openPlaybackDeleteMenuForActivePlayback();
                                                 }))
    {
        return;
    }

#if defined(GS_ENABLE_SPECTRUM)
    // All arrow keys but up belong to the spectrum; up and Enter still open the menu below.
    if (!m_menu_visible && !playback_active && currentTransportKind() == gs::core::TransportKind::Spectrum &&
        gs::imgui::handleSpectrumKeysFromImGui())
    {
        return;
    }
#endif

    if (!m_menu_visible && !playback_active && currentTransportKind() == gs::core::TransportKind::Analog &&
        gs::runtime::handleAnalogChannelKeysFromImGui())
    {
        return;
    }

    if (!m_menu_visible)
    {
        if (gs::runtime::handleResolutionCycleKeysFromImGui(*m_menu_config))
        {
            return;
        }

        if (ImGui::IsKeyPressed(ImGuiKey_Menu, false) ||
            ImGui::IsKeyPressed(ImGuiKey_Enter, false) ||
            ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false) ||
            ImGui::IsKeyPressed(ImGuiKey_UpArrow, false) ||
            ImGui::IsKeyPressed(ImGuiKey_DownArrow, false))
        {
            m_menu_controller->open();
        }
        return;
    }

    if (ImGui::IsKeyPressed(ImGuiKey_Menu, false))
    {
        m_menu_controller->close();
    }
}

//===================================================================================
//===================================================================================
// Draws the menu using ImGui rendering system.
void GsVideoRenderer::drawMenuImGuiLocked()
{
    if (m_imgui_context == nullptr || m_menu_controller == nullptr || m_menu_config == nullptr)
    {
        return;
    }

    ImGui::SetCurrentContext(static_cast<ImGuiContext*>(m_imgui_context));
    RuntimeMenuUiState menu_ui = drawRuntimeTouchControlsLocked(m_menu_visible, false);
    drawRuntimeMenuOverlay(menu_ui);
    if (m_menu_mutex != nullptr)
    {
        std::lock_guard<std::mutex> menu_lock(*m_menu_mutex);
        m_menu_controller->draw(*m_menu_config);
        m_menu_visible = m_menu_controller->isVisible();
    }
    drawRuntimeMenuTouchNav(menu_ui);
}

//===================================================================================
//===================================================================================
// Draws Android-style touch DPAD and recording buttons independently of menu content.
RuntimeMenuUiState GsVideoRenderer::drawRuntimeTouchControlsLocked(bool visible, bool draw_controls)
{
    RuntimeMenuUiState menu_ui = {};
    menu_ui.visible = visible;
    menu_ui.vr_mode = m_vr_mode;
    menu_ui.touch_nav_enabled = true;
    menu_ui.surface_width = static_cast<float>(m_surface_width);
    menu_ui.surface_height = static_cast<float>(m_surface_height);
    menu_ui.gs_recording = (s_recordingsStorage != nullptr) && s_recordingsStorage->isRecording();
    menu_ui.air_recording = m_overlay_input.air_record;

    const float layout_width = m_vr_mode ? (menu_ui.surface_width * 0.5f) : menu_ui.surface_width;
    const gs::render::NavPadLayout nav =
        gs::render::buildTouchNavPadLayout(static_cast<int>(layout_width), static_cast<int>(menu_ui.surface_height));
    m_nav_up_bounds = {nav.center_x, nav.up_y, nav.size, nav.size};
    m_nav_down_bounds = {nav.center_x, nav.down_y, nav.size, nav.size};
    m_nav_left_bounds = {nav.left_x, nav.mid_y, nav.size, nav.size};
    m_nav_right_bounds = {nav.right_x, nav.mid_y, nav.size, nav.size};
    m_nav_center_bounds = {nav.center_x, nav.mid_y, nav.size, nav.size};
    m_nav_air_rec_bounds = {nav.margin, nav.mid_y, nav.size, nav.size};
    m_nav_gs_rec_bounds = {nav.margin, nav.down_y, nav.size, nav.size};
    if (draw_controls)
    {
        drawRuntimeMenuTouchNav(menu_ui);
    }

    return menu_ui;
}

//===================================================================================
//===================================================================================
// Renders one canonical left-eye ImGui frame into both VR eye regions.
void GsVideoRenderer::renderDrawDataWithVrReplication(ImDrawData* draw_data, float surface_width, float vr_separation)
{
    if (draw_data == nullptr || surface_width <= 0.0f)
    {
        ImGui_ImplOpenGL3_RenderDrawData(draw_data);
        return;
    }

    const float half_w = surface_width * 0.5f;
    const float full_w = surface_width;
    const float offset = vr_separation * half_w;

    struct SavedList
    {
        std::vector<ImVec2> positions;
        std::vector<ImVec4> clip_rects;
    };

    std::vector<SavedList> saved(draw_data->CmdListsCount);
    for (int n = 0; n < draw_data->CmdListsCount; n++)
    {
        const ImDrawList* cmd_list = draw_data->CmdLists[n];
        saved[n].positions.resize(cmd_list->VtxBuffer.Size);
        for (int i = 0; i < cmd_list->VtxBuffer.Size; i++)
        {
            saved[n].positions[i] = cmd_list->VtxBuffer[i].pos;
        }

        saved[n].clip_rects.resize(cmd_list->CmdBuffer.Size);
        for (int i = 0; i < cmd_list->CmdBuffer.Size; i++)
        {
            saved[n].clip_rects[i] = cmd_list->CmdBuffer[i].ClipRect;
        }
    }

    const auto apply_eye = [&](float dx, float x_min, float x_max)
    {
        for (int n = 0; n < draw_data->CmdListsCount; n++)
        {
            ImDrawList* cmd_list = draw_data->CmdLists[n];
            for (int i = 0; i < cmd_list->VtxBuffer.Size; i++)
            {
                cmd_list->VtxBuffer[i].pos.x = saved[n].positions[i].x + dx;
                cmd_list->VtxBuffer[i].pos.y = saved[n].positions[i].y;
            }

            for (int i = 0; i < cmd_list->CmdBuffer.Size; i++)
            {
                const ImVec4& source_clip = saved[n].clip_rects[i];
                ImVec4& clip = cmd_list->CmdBuffer[i].ClipRect;
                clip.y = source_clip.y;
                clip.w = source_clip.w;

                // VR authors one canonical left-eye frame and replays it into both
                // halves. Commands already outside the canonical eye are clipped so
                // stale full-screen windows cannot leak across.
                if (source_clip.x >= half_w)
                {
                    clip.x = x_min;
                    clip.z = x_min;
                }
                else
                {
                    clip.x = std::clamp(source_clip.x + dx, x_min, x_max);
                    clip.z = std::clamp(source_clip.z + dx, x_min, x_max);
                }
            }
        }

        if (m_frame_ui_state.osd_flip)
        {
            rotateDrawData180(draw_data, surface_width, static_cast<float>(m_surface_height));
        }
    };

    apply_eye(+offset, 0.0f, half_w);
    ImGui_ImplOpenGL3_RenderDrawData(draw_data);
    apply_eye(half_w - offset, half_w, full_w);
    ImGui_ImplOpenGL3_RenderDrawData(draw_data);
}

//===================================================================================
//===================================================================================
// Draws the current video frame directly with the shared video shader.
void GsVideoRenderer::drawVideoShaderLocked(float quad_x,
                                            float clip_x,
                                            float viewport_width,
                                            float viewport_height)
{
    if (!m_has_uploaded_frame || m_texture == 0 || viewport_width <= 0.0f || viewport_height <= 0.0f)
    {
        return;
    }

    gs::render::VideoQuad quad =
        gs::render::buildVideoQuad(quad_x,
                                   0.0f,
                                   viewport_width,
                                   viewport_height,
                                   m_frame_width,
                                   m_frame_height,
                                   m_screen_mode);
    std::swap(quad.v0, quad.v1);
    quad.rotated_180 = m_frame_ui_state.image_flip;

    if (m_zoom != 1.0f)
    {
        const float cx = quad.x + quad.width * 0.5f;
        const float cy = quad.y + quad.height * 0.5f;
        quad.width *= m_zoom;
        quad.height *= m_zoom;
        quad.x = cx - quad.width * 0.5f;
        quad.y = cy - quad.height * 0.5f;
    }

    gs::render::LensCorrectionParams lens_params =
        gs::render::buildLensCorrectionParams(s_lensCorrectionState);
    if (m_uploaded_width != m_frame_width && m_frame_height > 0)
    {
        gs::render::setShownAspect(lens_params, static_cast<float>(m_frame_width) / static_cast<float>(m_frame_height));
    }
    // The warp computed for the frame being drawn, not the decoder's latest one.
    const gs::stabilization::StabilizationTransform& stabilization_transform =
        m_locked_frame.stabilization_transform;
    const float image_brightness = m_menu_visible ? kRuntimeMenuImageBrightness : 1.0f;
    m_video_shader_renderer.draw(m_texture,
                                 quad,
                                 clip_x,
                                 0.0f,
                                 viewport_width,
                                 viewport_height,
                                 static_cast<float>(m_surface_width),
                                 static_cast<float>(m_surface_height),
                                 m_uploaded_width,
                                 m_uploaded_height,
                                 lens_params,
                                 stabilization_transform,
                                 m_locked_frame.postprocessing_params,
                                 image_brightness);
}

//===================================================================================
//===================================================================================
// Draws the statistics and flight overlay elements.
void GsVideoRenderer::drawOverlayLocked()
{
    if (m_imgui_context == nullptr)
    {
        return;
    }

    ImGui::SetCurrentContext(static_cast<ImGuiContext*>(m_imgui_context));
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(static_cast<float>(m_surface_width), static_cast<float>(m_surface_height));
    io.FontGlobalScale = kLinuxMenuFontGlobalScale * gs::menu::imgui::calcOsdScale(static_cast<float>(m_surface_height));
    io.DeltaTime = 1.0f / 60.0f;
    gs::mcp::drainInjectedKeysToImGui();
    if (gsTryConsumeXrImGuiKey != nullptr)
    {
        int xr_key = 0;
        while ((xr_key = gsTryConsumeXrImGuiKey()) != 0)
        {
            const ImGuiKey k = static_cast<ImGuiKey>(xr_key);
            io.AddKeyEvent(k, true);
            io.AddKeyEvent(k, false);
        }
    }
    for (const ImGuiKey key : m_pending_key_presses)
    {
        io.AddKeyEvent(key, true);
        io.AddKeyEvent(key, false);
    }
    m_pending_key_presses.clear();
    gs::menu::imgui::prepareFonts(static_cast<float>(m_surface_height));
    ImGui_ImplOpenGL3_NewFrame();
    ImGui::NewFrame();

    const float overlay_width = m_vr_mode ? (static_cast<float>(m_surface_width) * 0.5f) : static_cast<float>(m_surface_width);
    // Video is drawn before ImGui so lens correction can run in the video shader.
    // Overlay draw data is still authored once and replayed into both eyes in VR.
    // Direct video is shown below this picture by the headset compositor; an opaque
    // background would cover it. Its size is unknown until the first decoded picture.
    int direct_width = 0;
    int direct_height = 0;
    const bool have_video = m_direct_video ? gs::video::getExternalVideoFrameSize(direct_width, direct_height)
                                           : m_has_uploaded_frame;
    gs::imgui::drawNoVideoBackground(overlay_width, static_cast<float>(m_surface_height), have_video, m_menu_visible);
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(overlay_width, static_cast<float>(m_surface_height)), ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f, 0.0f));
    const bool overlay_window_open = ImGui::Begin("FULLSCREEN_OVERLAY",
                                                  nullptr,
                                                  ImGuiWindowFlags_NoDecoration |
                                                      ImGuiWindowFlags_NoResize |
                                                      ImGuiWindowFlags_NoBackground |
                                                      ImGuiWindowFlags_NoInputs |
                                                      ImGuiWindowFlags_NoNav |
                                                      ImGuiWindowFlags_NoFocusOnAppearing);

    if (overlay_window_open)
    {
        // Pictures of the decoder do not come to this thread in the direct way, but they are counted there too.
        const Clock::time_point now = Clock::now();
        m_picture_age.update(m_uploaded_pictures + gs::mcp::externalVideoFramesShown(), now);
        if (have_video && gs::imgui::isPictureStalled(m_picture_age, now))
        {
            const float overlay_height = static_cast<float>(m_surface_height);
            const gs::render::VideoQuad quad = gs::render::buildVideoQuad(0.0f, 0.0f, overlay_width, overlay_height,
                                                                          m_direct_video ? direct_width : m_frame_width,
                                                                          m_direct_video ? direct_height : m_frame_height, m_screen_mode);
            gs::imgui::drawStalledPictureFrame(*ImGui::GetWindowDrawList(), {quad.x, quad.y, quad.width, quad.height}, m_zoom, overlay_width, overlay_height);
        }
        // Its values are those of the last connection, not of the file.
        if (s_playbackManager == nullptr || !s_playbackManager->status().active)
        {
            s_flightOSD.draw(static_cast<int>(overlay_width), m_surface_height, m_frame_width, m_frame_height, m_screen_mode);
        }
        // The Wi-Fi scan and spectrum modes have no link: the link status would be meaningless
        // and cover the graph, which shows the transport message itself. A hot GS is still told.
        const bool show_link_overlays = !gs::core::isMeasurementTransportKind(currentTransportKind());
        if (s_groundstation_config.osdTopStatusLine)
        {
            if (show_link_overlays)
            {
                gs::imgui::drawTopOverlayStatus(m_overlay_input, overlay_width);
            }
            else
            {
                gs::imgui::drawMeasurementOverlayStatus(m_overlay_input, overlay_width);
            }
        }
        if (show_link_overlays)
        {
            gs::imgui::drawLinkQualityGauges(m_overlay_input,
                                             overlay_width,
                                             static_cast<float>(m_surface_height));
        }
        if (!m_menu_visible && currentTransportKind() == gs::core::TransportKind::Analog &&
            (s_playbackManager == nullptr || !s_playbackManager->status().active))
        {
            gs::imgui::drawAnalogSearch(*ImGui::GetWindowDrawList(), overlay_width, static_cast<float>(m_surface_height));
        }
        if (m_frame_ui_state.overlay_stats_visible)
        {
            gs::stats::drawFullscreenStatsPanel(m_overlay_stats_snapshot);
        }
        drawPlaybackProgressOverlay(overlay_width, static_cast<float>(m_surface_height));
        drawMenuLocked();
        followPlaybackMenuLocked();
        gs::stabilization::drawStabilizationRoiOverlay(0.0f,
                                                       overlay_width,
                                                       overlay_width,
                                                       static_cast<float>(m_surface_height),
                                                       m_frame_width,
                                                       m_frame_height,
                                                       m_screen_mode,
                                                       m_zoom);
        gs::calibration::drawCalibrationOverlay(overlay_width, static_cast<float>(m_surface_height));
    }

    if (m_imgui_context != nullptr)
    {
        ImGui::SetCurrentContext(static_cast<ImGuiContext*>(m_imgui_context));
        ImGui::End();
        ImGui::PopStyleVar(5);
        ImGui::Render();
        ImDrawData* draw_data = ImGui::GetDrawData();
        if (m_vr_mode && draw_data != nullptr)
        {
            renderDrawDataWithVrReplication(draw_data,
                                            static_cast<float>(m_surface_width),
                                            m_vr_separation);
        }
        else
        {
            if (m_frame_ui_state.osd_flip)
            {
                rotateDrawData180(draw_data,
                                  static_cast<float>(m_surface_width),
                                  static_cast<float>(m_surface_height));
            }
            ImGui_ImplOpenGL3_RenderDrawData(draw_data);
        }
    }
}

//===================================================================================
//===================================================================================
// Draws the current video frame and overlays to the screen.
void GsVideoRenderer::drawFrameLocked()
{
    if (m_surface_width <= 0 || m_surface_height <= 0)
    {
        return;
    }

    // In headset builds the SurfaceView is hidden behind the compositor layer;
    // render into an offscreen FBO whose texture is shared with the compositor
    // thread instead of into the SurfaceView's default framebuffer.
    const bool offscreen = (gsPublishRendererTexture != nullptr);
    if (offscreen)
    {
        ensureOffscreenTargetLocked();
        if (m_offscreen_fbo != 0)
        {
            glBindFramebuffer(GL_FRAMEBUFFER, m_offscreen_fbo);
        }
    }

    glViewport(0, 0, m_surface_width, m_surface_height);
    if (m_direct_video)
    {
        // The compositor blends this picture over the video as premultiplied alpha, which
        // is what ImGui's blending leaves on a transparent background.
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    }
    else
    {
        glClearColor(0.04f, 0.05f, 0.08f, 1.0f);
    }
    glClear(GL_COLOR_BUFFER_BIT);

    if (m_direct_video)
    {
        gs::video::setDirectVideoBrightness(m_menu_visible ? kRuntimeMenuImageBrightness : 1.0f);
    }
    else if (m_vr_mode)
    {
        const float half_w = static_cast<float>(m_surface_width) * 0.5f;
        const float offset = m_vr_separation * half_w;
        drawVideoShaderLocked(+offset, 0.0f, half_w, static_cast<float>(m_surface_height));
        drawVideoShaderLocked(half_w - offset, half_w, half_w, static_cast<float>(m_surface_height));
    }
    else
    {
        drawVideoShaderLocked(0.0f,
                              0.0f,
                              static_cast<float>(m_surface_width),
                              static_cast<float>(m_surface_height));
    }
    drawOverlayLocked();

    if (offscreen)
    {
        // Restore default framebuffer binding and let GL flush the queue so the
        // compositor thread can sample the fresh contents on its next iteration.
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
    }

    uint64_t egl_frame_id = 0;
    const bool have_egl_frame_id = !offscreen && m_surface_backend.nextFrameId(egl_frame_id);
    const auto swap_begin = Clock::now();
    // Headset builds: the offscreen backend's swapBuffers() presents nothing; it inserts
    // the GL fence the compositor thread waits on before sampling the shared texture and
    // flushes. A bare glFlush here (as before) never published that fence, so the
    // compositor sampled without sync.
    m_surface_backend.swapBuffers();
    const auto swap_end = Clock::now();
    if (have_egl_frame_id)
    {
        m_pacer.onSubmitted(egl_frame_id,
                            std::chrono::duration_cast<std::chrono::nanoseconds>(swap_end.time_since_epoch()).count());
    }
    if (m_has_uploaded_frame)
    {
        // Latency trace: the output now holds m_locked_frame. Headset builds report the
        // display time from the compositor thread. Window builds take the EGL present
        // time of the first swap that showed this frame (trackPresentTimesLocked); only
        // without EGL_ANDROID_get_frame_timestamps is the swap taken as the display time.
        gs::latency::markRenderEnd(m_locked_frame.frame_id, swap_end);
        const bool new_video_frame = !m_have_swapped_video_frame ||
                                     m_last_swapped_video_frame_id != m_locked_frame.frame_id;
        if (!offscreen && new_video_frame)
        {
            if (have_egl_frame_id)
            {
                m_pending_presents.push_back({egl_frame_id, m_locked_frame.frame_id, swap_end});
            }
            else
            {
                gs::latency::markDisplayed(m_locked_frame.frame_id, swap_end, swap_end);
            }
        }
        m_last_swapped_video_frame_id = m_locked_frame.frame_id;
        m_have_swapped_video_frame = true;
    }
    if (!offscreen)
    {
        trackPresentTimesLocked();
    }
    const uint32_t swap_duration_ms = static_cast<uint32_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(swap_end - swap_begin).count());
    m_gpu_wait_last_ms.store(swap_duration_ms);
    m_swap_count.fetch_add(1);
    m_swap_total_ms.fetch_add(swap_duration_ms);
    uint32_t swap_min = m_swap_min_ms.load();
    while (swap_duration_ms < swap_min && !m_swap_min_ms.compare_exchange_weak(swap_min, swap_duration_ms))
    {
    }
    uint32_t swap_max = m_swap_max_ms.load();
    while (swap_duration_ms > swap_max && !m_swap_max_ms.compare_exchange_weak(swap_max, swap_duration_ms))
    {
    }
}


//===================================================================================
//===================================================================================
// Wakes the renderer for an external video consumer change. It can come from the
// renderer thread itself: the OSD menu runs inside drawFrameLocked() with m_mutex held,
// and switching to OpenIPC attaches the decoder. It therefore only sets the atomic
// flag; a notify that races the predicate check is picked up by the 50 ms idle wait cap.
void GsVideoRenderer::notifyExternalVideo()
{
    m_external_video_dirty.store(true);
    m_cv.notify_all();
}

//===================================================================================
//===================================================================================
// Counts one decoded image queued on the external SurfaceTexture of generation. Called
// from the SurfaceTexture listener thread; it takes m_mutex so no wake-up is lost, and
// rechecks the generation under it: a callback that passed the registry's check can
// wait here while the surface is replaced, and its image belongs to the old surface.
void GsVideoRenderer::notifyExternalVideoFrame(uint64_t generation)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_external_video_active || generation != m_external_generation)
        {
            return;
        }
        m_external_frames_pending.fetch_add(1);
    }
    m_cv.notify_all();
}

//===================================================================================
//===================================================================================
// Creates the external video surface while a decoder is attached and releases it when
// none is. Runs on the renderer thread with the GL context current.
void GsVideoRenderer::syncExternalVideoLocked()
{
    m_external_video_dirty.store(false);
    const bool wanted = gs::video::hasExternalVideoConsumer();
    if (wanted)
    {
        // Returned before the decoder gets its first window below, so it can start in the
        // compositor's window at once instead of moving there and restarting.
        releaseDirectFramesLocked();
    }
    if (!wanted)
    {
        if (m_external_video_active)
        {
            destroyExternalVideoLocked();
        }
        return;
    }
    if (m_external_video_active || Clock::now() < m_external_retry_tp)
    {
        return;
    }

    glGenTextures(1, &m_external_oes_texture);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, m_external_oes_texture);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);

    m_external_generation++;
    const uint64_t generation = m_external_generation;
    gs::video::setExternalVideoFrameListener(generation, [this, generation]()
    {
        notifyExternalVideoFrame(generation);
    });
    if (!m_external_surface)
    {
        m_external_surface = std::make_unique<gs::video::AndroidExternalVideoSurface>();
    }
    if (!m_external_surface->create(m_external_oes_texture, m_external_generation))
    {
        LOGE("renderer: external video surface creation failed, retrying in 1 s");
        gs::video::setExternalVideoFrameListener(0, {});
        glDeleteTextures(1, &m_external_oes_texture);
        m_external_oes_texture = 0;
        m_external_retry_tp = Clock::now() + std::chrono::seconds(1);
        return;
    }
    m_external_video_active = true;
    m_external_frames_pending.store(0);
    m_external_image_held = false;
    LOGI("renderer: external video surface ready (generation {})", m_external_generation);
    gs::video::publishExternalVideoWindow(m_external_surface->window());
}

//===================================================================================
//===================================================================================
// Decides whether live video may bypass this renderer (direct video, headset compositor
// only) and follows the switch: the texture then holds no current picture, neither while
// the video is direct nor after it, until the decoder delivers one here again.
void GsVideoRenderer::syncDirectVideoLocked()
{
    gs::video::setDirectVideoAllowed(isDirectVideoAllowedLocked());

    const bool direct = gs::video::isDirectVideo();
    if (direct != m_direct_video)
    {
        m_direct_video = direct;
        if (gs::video::hasExternalVideoConsumer())
        {
            // The decoder restarts, and m_texture has an old picture. An ESP32 frame stays
            // valid: m_texture always has the newest one, on both paths.
            m_has_uploaded_frame = false;
        }
        m_external_image_held = false;
        LOGI("renderer: direct video {}", direct ? "on" : "off");
    }
    int width = 0;
    int height = 0;
    if (direct && gs::video::getExternalVideoFrameSize(width, height))
    {
        // The OSD layout follows the video size.
        m_frame_width = width;
        m_frame_height = height;
    }
}

//===================================================================================
//===================================================================================
// Lens correction, stabilization and calibration need the picture in this renderer.
bool GsVideoRenderer::isDirectVideoAllowedLocked() const
{
    return !gs::stabilization::isEnabled() &&
           !gs::calibration::isActive() &&
           !gs::render::isLensCorrectionEnabled(gs::render::buildLensCorrectionParams(s_lensCorrectionState));
}

//===================================================================================
//===================================================================================
// Moves uploaded (ESP32) frames to the headset compositor's window while they can be shown
// directly, and back. Called after syncExternalVideoLocked(): from then on
// m_has_uploaded_frame without a decoder means that m_texture holds an ESP32 frame.
void GsVideoRenderer::syncDirectFramesLocked()
{
    const bool wanted = m_has_uploaded_frame && !m_external_video_active && isDirectVideoAllowedLocked();
    if (!wanted)
    {
        m_direct_frames_failed = false;
    }
    if (!gs::video::wantRendererDirectVideo(wanted && !m_direct_frames_failed))
    {
        releaseDirectFramesLocked();
        return;
    }
    if (m_direct_frame_window != nullptr)
    {
        return;
    }
    ANativeWindow* window = gs::video::takeRendererDirectWindow();
    if (window == nullptr)
    {
        return;
    }
    ANativeWindow_acquire(window);
    m_direct_frame_window = window;
    // The frame on screen now, so the picture does not blink until the next one arrives.
    drawDirectFrameLocked();
}

//===================================================================================
//===================================================================================
// How many times larger than the frame it is drawn into the compositor's window. The compositor can
// only enlarge evenly, so a picture that shall follow its edges is enlarged here, to about the
// resolution of the lenses.
int GsVideoRenderer::directFrameScaleLocked() const
{
    return m_locked_frame.postprocessing_params.picture.follow_edges ? 3 : 1;
}

//===================================================================================
//===================================================================================
// Creates the EGL surface for frames of the current size on the compositor's window.
bool GsVideoRenderer::createDirectFrameSurfaceLocked()
{
    destroyDirectFrameSurfaceLocked();
    const EGLDisplay display = eglGetCurrentDisplay();
    const EGLContext context = eglGetCurrentContext();
    const EGLSurface pbuffer = eglGetCurrentSurface(EGL_DRAW);
    EGLint config_id = 0;
    eglQueryContext(display, context, EGL_CONFIG_ID, &config_id);
    const EGLint attribs[] = {EGL_CONFIG_ID, config_id, EGL_NONE};
    EGLConfig config = nullptr;
    EGLint config_count = 0;
    if (eglChooseConfig(display, attribs, &config, 1, &config_count) != EGL_TRUE || config_count != 1)
    {
        LOGE("renderer: no EGL config for direct frames: 0x{:X}", eglGetError());
        return false;
    }
    ANativeWindow* window = static_cast<ANativeWindow*>(m_direct_frame_window);
    const int scale = directFrameScaleLocked();
    ANativeWindow_setBuffersGeometry(window, scale * m_uploaded_width, scale * m_uploaded_height, WINDOW_FORMAT_RGBA_8888);
    const EGLSurface surface = eglCreateWindowSurface(display, config, window, nullptr);
    if (surface == EGL_NO_SURFACE)
    {
        LOGE("renderer: no EGL surface for direct frames: 0x{:X}", eglGetError());
        return false;
    }
    m_direct_frame_surface = surface;
    m_direct_frame_width = scale * m_uploaded_width;
    m_direct_frame_height = scale * m_uploaded_height;
    if (eglMakeCurrent(display, surface, surface, context) != EGL_TRUE)
    {
        LOGE("renderer: direct frame surface not usable: 0x{:X}", eglGetError());
        return false;
    }
    // The interval belongs to the current surface. 0: a new picture replaces one the
    // compositor has not taken yet, and eglSwapBuffers never waits for the display.
    eglSwapInterval(display, 0);
    eglMakeCurrent(display, pbuffer, pbuffer, context);
    LOGI("renderer: direct frames {}x{}", m_direct_frame_width, m_direct_frame_height);
    return true;
}

//===================================================================================
//===================================================================================
// Destroys the EGL surface on the compositor's window, which disconnects it: a decoder can
// connect to the window afterwards.
void GsVideoRenderer::destroyDirectFrameSurfaceLocked()
{
    if (m_direct_frame_surface != nullptr)
    {
        eglDestroySurface(eglGetCurrentDisplay(), static_cast<EGLSurface>(m_direct_frame_surface));
        m_direct_frame_surface = nullptr;
    }
}

//===================================================================================
//===================================================================================
// Draws the uploaded frame into the compositor's window with the normal video shader. The
// whole frame is drawn, unflipped and at a multiple of its own size: letterbox, zoom, Image Flip, the
// rows cut from 800x456 (buildScreenTextureMap) and the menu's dimming are applied by the
// compositor's layer.
void GsVideoRenderer::drawDirectFrameLocked()
{
    const int scale = directFrameScaleLocked();
    const bool same_size = m_direct_frame_width == scale * m_uploaded_width && m_direct_frame_height == scale * m_uploaded_height;
    bool drawn = (m_direct_frame_surface != nullptr && same_size) || createDirectFrameSurfaceLocked();
    if (drawn)
    {
        const EGLDisplay display = eglGetCurrentDisplay();
        const EGLContext context = eglGetCurrentContext();
        const EGLSurface pbuffer = eglGetCurrentSurface(EGL_DRAW);
        const EGLSurface surface = static_cast<EGLSurface>(m_direct_frame_surface);
        drawn = eglMakeCurrent(display, surface, surface, context) == EGL_TRUE;
        if (drawn)
        {
            const float width = static_cast<float>(m_direct_frame_width);
            const float height = static_cast<float>(m_direct_frame_height);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glViewport(0, 0, m_direct_frame_width, m_direct_frame_height);
            glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            gs::render::VideoQuad quad;
            quad.width = width;
            quad.height = height;
            std::swap(quad.v0, quad.v1);
            m_video_shader_renderer.draw(m_texture,
                                         quad,
                                         0.0f,
                                         0.0f,
                                         width,
                                         height,
                                         width,
                                         height,
                                         m_uploaded_width,
                                         m_uploaded_height,
                                         gs::render::LensCorrectionParams(),
                                         gs::stabilization::StabilizationTransform(),
                                         m_locked_frame.postprocessing_params,
                                         1.0f);
            drawn = eglSwapBuffers(display, surface) == EGL_TRUE;
        }
        if (!drawn)
        {
            LOGE("renderer: drawing a direct frame failed: 0x{:X}", eglGetError());
        }
        eglMakeCurrent(display, pbuffer, pbuffer, context);
    }
    if (!drawn)
    {
        m_direct_frames_failed = true;
        releaseDirectFramesLocked();
        return;
    }
    // Only their proportions count: the scale does not change them, and a 4:3 picture for 16:9 is stretched by the
    // compositor, which gets the size with square pixels.
    gs::video::setExternalVideoBufferSize(m_frame_width, m_frame_height);
    gs::video::setExternalVideoFrameSize(m_frame_width, m_frame_height);
    gs::video::showRendererDirectVideo();
    gs::latency::markRendered(m_locked_frame.frame_id);
}

//===================================================================================
//===================================================================================
// Stops drawing into the compositor's window and returns it.
void GsVideoRenderer::releaseDirectFramesLocked()
{
    if (m_direct_frame_window == nullptr)
    {
        return;
    }
    destroyDirectFrameSurfaceLocked();
    ANativeWindow_release(static_cast<ANativeWindow*>(m_direct_frame_window));
    m_direct_frame_window = nullptr;
    // The size belongs to these frames; a decoder reports its own.
    gs::video::setExternalVideoFrameSize(0, 0);
    gs::video::returnRendererDirectWindow();
}

//===================================================================================
//===================================================================================
// Detaches the decoder (synchronously) and releases the SurfaceTexture and OES texture, and
// the compositor's window if this renderer draws into it. Called before the GL context goes.
void GsVideoRenderer::destroyExternalVideoLocked()
{
    releaseDirectFramesLocked();
    if (!m_external_video_active)
    {
        return;
    }
    gs::video::publishExternalVideoWindow(nullptr);
    gs::video::setExternalVideoFrameListener(0, {});
    if (m_external_surface)
    {
        m_external_surface->destroy();
    }
    if (m_external_oes_texture != 0)
    {
        glDeleteTextures(1, &m_external_oes_texture);
        m_external_oes_texture = 0;
    }
    m_oes_blitter.release();
    m_analysis_blitter.release();
    if (m_analysis_texture != 0)
    {
        glDeleteTextures(1, &m_analysis_texture);
        m_analysis_texture = 0;
    }
    m_analysis_pixels.clear();
    m_analysis_pixels.shrink_to_fit();
    m_external_video_active = false;
    m_external_frames_pending.store(0);
    m_external_image_held = false;
    // The last external picture must not stay on screen after its source went away.
    m_has_uploaded_frame = false;
    LOGI("renderer: external video surface released");
}

//===================================================================================
//===================================================================================
// Feeds a latched external picture to the CPU analyses that esp32 frames get in their
// decoder: image stabilization on a downscaled read-back copy (the transform is scaled
// to the full frame), and a full-size read-back for lens calibration when a capture is
// requested. Nothing is read back while both are off.
void GsVideoRenderer::analyzeExternalVideoFrameLocked(const float st_transform[16], int width, int height)
{
    // Analysis size: about the esp32 frame sizes the stabilizer is tuned for.
    constexpr int kAnalysisWidth = 640;
    if (gs::stabilization::isEnabled())
    {
        const int analysis_width = std::min(kAnalysisWidth, width);
        const int analysis_height = std::max(2, (height * analysis_width / width) & ~1);
        if (m_analysis_texture == 0)
        {
            glGenTextures(1, &m_analysis_texture);
            glBindTexture(GL_TEXTURE_2D, m_analysis_texture);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        }
        const size_t size = static_cast<size_t>(analysis_width) * static_cast<size_t>(analysis_height) * 4;
        m_analysis_pixels.resize(size);
        if (m_analysis_blitter.blit(m_external_oes_texture, st_transform, m_analysis_texture, analysis_width, analysis_height, false) &&
            m_analysis_blitter.readPixels(m_analysis_pixels.data(), size))
        {
            const uint32_t frame_id = m_locked_frame.frame_id;
            gs::stabilization::estimateFrame(m_analysis_pixels.data(), size, analysis_width, analysis_height,
                                             analysis_width * 4, GS_VISION_IMAGE_FORMAT_RGBA8, true, frame_id);
            gs::stabilization::StabilizationTransform transform =
                gs::stabilization::updateRenderTrajectoryStateForFrame(frame_id,
                                                                       static_cast<uint32_t>(analysis_width),
                                                                       static_cast<uint32_t>(analysis_height));
            // Same aspect ratio: the linear part is scale-free, the shift scales.
            transform.m02 *= static_cast<float>(width) / static_cast<float>(analysis_width);
            transform.m12 *= static_cast<float>(height) / static_cast<float>(analysis_height);
            transform.width = width;
            transform.height = height;
            m_locked_frame.stabilization_transform = transform;
            // Features for the next estimate, as the esp32 decoder does after publishing.
            gs::stabilization::prepareFrameFeatures(m_analysis_pixels.data(), size, analysis_width, analysis_height,
                                                    analysis_width * 4, GS_VISION_IMAGE_FORMAT_RGBA8);
        }
    }
    else
    {
        gs::stabilization::resetRenderTrajectoryState();
    }

    if (gs::calibration::isCaptureRequested())
    {
        std::vector<uint8_t> pixels(static_cast<size_t>(width) * static_cast<size_t>(height) * 4);
        if (m_oes_blitter.readPixels(pixels.data(), pixels.size()))
        {
            gs::calibration::captureReadyFrame(pixels.data(), pixels.size(), width, height, width * 4,
                                               GS_VISION_IMAGE_FORMAT_RGBA8);
        }
    }
}

//===================================================================================
//===================================================================================
// Latches the newest of the frames pending decoded images into the OES texture (the older
// ones are consumed and skipped).
bool GsVideoRenderer::latchExternalVideoFrameLocked(uint32_t frames)
{
    if (!m_external_surface || m_texture == 0)
    {
        return false;
    }
    int64_t timestamp_ns = 0;
    return m_external_surface->latch(frames, m_external_transform, timestamp_ns);
}

//===================================================================================
//===================================================================================
// Copies the latched decoder image into the video texture; the regular shader passes then
// draw it like a CPU-uploaded frame.
bool GsVideoRenderer::uploadExternalVideoFrameLocked()
{
    if (!m_external_video_active || m_texture == 0)
    {
        return false;
    }
    const auto upload_begin = Clock::now();
    int width = 0;
    int height = 0;
    if (!gs::video::getExternalVideoFrameSize(width, height))
    {
        width = 1280;
        height = 720;
    }
    const bool allocate = m_uploaded_width != width ||
                          m_uploaded_height != height ||
                          m_uploaded_pixel_format != PixelFormat::RGBA8888;
    if (!m_oes_blitter.blit(m_external_oes_texture, m_external_transform, m_texture, width, height, allocate))
    {
        return false;
    }
    m_uploaded_width = width;
    m_uploaded_height = height;
    m_uploaded_pixel_format = PixelFormat::RGBA8888;

    releaseFrameRefLocked(m_locked_frame);
    m_locked_frame = {};
    m_locked_frame.width = width;
    m_locked_frame.height = height;
    m_locked_frame.pixel_format = PixelFormat::RGBA8888;
    m_locked_frame.frame_id = ++m_external_frame_id;
    // Decoder video (OpenIPC H.264/H.265) is deblocked in-loop: no JPEG deblocking or
    // dithering, only lens correction and stabilization, as on Linux.
    m_locked_frame.postprocessing_params = {};
    m_frame_width = width;
    m_frame_height = height;
    m_has_uploaded_frame = true;
    analyzeExternalVideoFrameLocked(m_external_transform, width, height);

    const uint32_t duration_ms = static_cast<uint32_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - upload_begin).count());
    m_upload_count.fetch_add(1);
    m_upload_total_ms.fetch_add(duration_ms);
    return true;
}
