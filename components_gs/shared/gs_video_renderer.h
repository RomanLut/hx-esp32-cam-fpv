#pragma once

#include "flight_osd.h"
#include "android_surface_backend.h"
#include "gs_runtime_frame_ui.h"
#include "gs_runtime_menu_ui.h"
#include "gs_top_overlay_shared.h"
#include "gs_video_shader_renderer.h"
#include "gs_oes_blit.h"
#include "gs_stalled_picture.h"
#include "gs_compositor_pacer.h"

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "packets.h"
#include "core/stats_panel_shared.h"
#include "../../components/common/Clock.h"

namespace gs::menu
{
class OSDMenuController;
}

namespace gs::video
{
class AndroidExternalVideoSurface;
}

//===================================================================================
//===================================================================================
// Main class for rendering video frames with overlays and menus in Ground Station.
class GsVideoRenderer
{
public:
//===================================================================================
//===================================================================================
// Enumeration of supported pixel formats for video frames.
    enum class PixelFormat
    {
        RGB24,
        RGB565,
        RGBA8888,
    };

//===================================================================================
//===================================================================================
// Enumeration of possible menu action types.
    enum class MenuActionKind
    {
        None,
        Outside,
        SelectItem,
        Up,
        Down,
        Back,
        Right,
        Activate,
        GsRec,
        AirRec,
    };

//===================================================================================
//===================================================================================
// Structure representing a menu action with its kind and associated item index.
    struct MenuAction
    {
        MenuActionKind kind = MenuActionKind::None;
        int item_index = -1;
    };

//===================================================================================
//===================================================================================
// Structure representing a rectangular area with position and dimensions.
    struct Rect
    {
        float x = 0.0f;
        float y = 0.0f;
        float width = 0.0f;
        float height = 0.0f;
    };

//===================================================================================
//===================================================================================
// Structure holding the current state of the overlay menu display.
    struct OverlayMenuState
    {
        bool visible = false;
        std::string title;
        std::vector<std::string> items;
        std::vector<std::string> statuses;
        std::vector<std::string> status_lines;
        int selected_index = 0;
        std::string footer;
    };

//===================================================================================
//===================================================================================
// Structure containing performance statistics for the video renderer.
    struct RendererStats
    {
        uint32_t upload_count = 0;
        uint32_t upload_total_ms = 0;
        uint32_t upload_min_ms = 99;
        uint32_t upload_max_ms = 0;
        uint32_t discarded_pending_count = 0;
        uint32_t swap_count = 0;
        uint32_t swap_total_ms = 0;
        uint32_t swap_min_ms = 99;
        uint32_t swap_max_ms = 0;
        uint32_t gpu_wait_last_ms = 0;
        uint32_t gpu_wait_max_ms = 0;
    };

//===================================================================================
//===================================================================================
// Constructor for GsVideoRenderer. Initializes the video rendering system.
    GsVideoRenderer();
//===================================================================================
//===================================================================================
// Destructor for GsVideoRenderer. Cleans up rendering resources.
    ~GsVideoRenderer();

    void setSurface(void* surface_handle);
    void clearSurface();
    void submitFrame(const uint8_t* pixels,
                     size_t size,
                     int width,
                     int height,
                     int stride,
                     uint32_t frame_id,
                     PixelFormat pixel_format = PixelFormat::RGB24,
                     const gs::render::VideoPostprocessingParams& postprocessing_params =
                         gs::render::VideoPostprocessingParams());
    void submitFrame(std::shared_ptr<void> external_frame_ref,
                     const uint8_t* pixels,
                     size_t size,
                     int width,
                     int height,
                     int stride,
                     uint32_t frame_id,
                     PixelFormat pixel_format = PixelFormat::RGB24,
                     const gs::stabilization::StabilizationTransform& stabilization_transform =
                         gs::stabilization::StabilizationTransform(),
                     const gs::render::VideoPostprocessingParams& postprocessing_params =
                         gs::render::VideoPostprocessingParams());
    // Shows an RGBA picture as soon as possible, nullptr: takes the last one from the screen. Never
    // waits for the renderer thread, so also threads that it joins may call it. shown_width: the width that
    // the picture would have with square pixels; the GPU or the compositor stretches it to that.
    void offerFrame(std::shared_ptr<std::vector<uint8_t>> rgba, int width, int height, int shown_width, uint32_t frame_id);
    void setVsync(bool enabled);
    void setVrMode(bool enabled);
    void setScreenMode(int screen_mode);
    void updateFlightOsd(const uint8_t* data, uint16_t size);
    void clearFlightOsd();
    void setFlightOsdFont(const std::string& font_name);
    void setOverlayInput(const gs::imgui::TopOverlayData& overlay_input);
    void setFrameUiState(const RuntimeFrameUiState& frame_ui_state);
    void setOverlayStatsSnapshot(const gs::stats::FullscreenStatsSnapshot& snapshot);
    void setMenuBinding(gs::menu::OSDMenuController* menu_controller,
                        Ground2Air_Config_Packet* config_packet,
                        std::mutex* menu_mutex);
    void invalidateDisplayedFrame();
    void setMenuFooter(const std::string& footer);
    bool isMenuVisible();
    void queueMenuOpen();
    void queuePlaybackMenuOpen();
    void queueMenuClose();
    void queueKeyPress(ImGuiKey key);
    MenuAction dispatchTap(float x, float y);
    RendererStats consumeStats();

private:
//===================================================================================
//===================================================================================
// Structure holding data for a frame pending rendering.
    struct PendingFrame
    {
        std::vector<uint8_t> pixels;
        std::shared_ptr<void> external_frame_ref;
        const uint8_t* external_pixels = nullptr;
        size_t external_size = 0;
        int width = 0;
        int height = 0;
        // With square pixels. 0: they are square.
        int shown_width = 0;
        int stride = 0;
        uint32_t frame_id = 0;
        PixelFormat pixel_format = PixelFormat::RGB24;
        // Stabilization warp computed for this frame (disabled when none); drawn only
        // with this frame.
        gs::stabilization::StabilizationTransform stabilization_transform = {};
        gs::render::VideoPostprocessingParams postprocessing_params = {};
    };

    void run();
    void applyPendingSurfaceLocked();
    bool initImGuiLocked();
    void destroyImGuiLocked();
    void drawFrameLocked();
    void uploadFrameLocked();
    void takeOfferedFrameLocked();
    void invalidateDisplayedFrameLocked();
    void ensureTextureLocked();
    void ensureOffscreenTargetLocked();
    void submitPendingFrame(PendingFrame&& frame);
    void renderDrawDataWithVrReplication(ImDrawData* draw_data, float surface_width, float vr_separation);
    void drawOverlayLocked();
    void drawVideoShaderLocked(float quad_x, float clip_x, float viewport_width, float viewport_height);
    void handleImGuiKeysLocked();
    void drawMenuLocked();
    void followPlaybackMenuLocked();
    void drawMenuImGuiLocked();
    RuntimeMenuUiState drawRuntimeTouchControlsLocked(bool visible, bool draw_controls);
    void releaseFrameRefLocked(PendingFrame& frame);
    void syncExternalVideoLocked();
    void syncDirectVideoLocked();
    bool isDirectVideoAllowedLocked() const;
    void syncDirectFramesLocked();
    bool createDirectFrameSurfaceLocked();
    void destroyDirectFrameSurfaceLocked();
    void drawDirectFrameLocked();
    int directFrameScaleLocked() const;
    void releaseDirectFramesLocked();
    void destroyExternalVideoLocked();
    bool latchExternalVideoFrameLocked(uint32_t frames);
    bool uploadExternalVideoFrameLocked();
    void analyzeExternalVideoFrameLocked(const float st_transform[16], int width, int height);
    void applyVsyncLocked();
    void notifyExternalVideo();
    void notifyExternalVideoFrame(uint64_t generation);

    std::mutex m_mutex;
    // Guards m_offered_frame and m_has_offered_frame only, and is never held while drawing.
    std::mutex m_offer_mutex;
    // From offerFrame(), without a picture to clear the screen.
    PendingFrame m_offered_frame;
    bool m_has_offered_frame = false;
    std::condition_variable m_cv;
    // Started at the end of the constructor body, after every member is initialized.
    std::thread m_thread;
    bool m_exit = false;

    bool m_surface_dirty = false;
    GsGlSurfaceBackend m_surface_backend;

    PendingFrame m_pending_frame;
    PendingFrame m_locked_frame;
    bool m_has_pending_frame = false;
    // The picture as it is laid out on the screen, with square pixels. The texture has m_uploaded_width columns.
    int m_frame_width = 0;
    int m_frame_height = 0;
    std::atomic<bool> m_frame_dirty = false;

    int m_screen_mode = 1;
    bool m_vsync = true;
    // Setting the current surface runs with (render thread only).
    bool m_applied_vsync = true;
    bool m_vr_mode = false;
    float m_zoom = 1.0f;
    float m_vr_separation = 0.0f;
    bool m_mode_dirty = true;
    bool m_overlay_dirty = true;
    bool m_redraw_after_current_frame = false;

    unsigned int m_texture = 0;
    // Offscreen FBO+texture used by headset builds to render directly into a GL
    // texture shared with the compositor thread (avoids glReadPixels CPU round-trip).
    unsigned int m_offscreen_fbo = 0;
    unsigned int m_offscreen_tex = 0;
    int m_offscreen_w = 0;
    int m_offscreen_h = 0;
    gs::render::VideoShaderRenderer m_video_shader_renderer;
    // Decoder output (OpenIPC live video, MP4 playback): a SurfaceTexture on an OES
    // texture, copied into m_texture by m_oes_blitter (android_external_video.h).
    std::unique_ptr<gs::video::AndroidExternalVideoSurface> m_external_surface;
    gs::render::OesBlitter m_oes_blitter;
    // Downscaled copy of each external picture for image stabilization, read back into
    // m_analysis_pixels (m_analysis_blitter draws into m_analysis_texture).
    gs::render::OesBlitter m_analysis_blitter;
    unsigned int m_analysis_texture = 0;
    std::vector<uint8_t> m_analysis_pixels;
    unsigned int m_external_oes_texture = 0;
    // Texture transform of the image latched in m_external_oes_texture.
    float m_external_transform[16] = {};
    bool m_external_video_active = false;
    // The video is on the headset compositor's own layer; m_offscreen_tex holds only the OSD.
    bool m_direct_video = false;
    // The compositor's window while this renderer draws uploaded (ESP32) frames into it, and
    // the EGL surface on it, of the size of those frames.
    void* m_direct_frame_window = nullptr;
    void* m_direct_frame_surface = nullptr;
    int m_direct_frame_width = 0;
    int m_direct_frame_height = 0;
    // Drawing into the window failed: the normal path is used until the source changes.
    bool m_direct_frames_failed = false;
    uint64_t m_external_generation = 0;
    uint32_t m_external_frame_id = 0;
    Clock::time_point m_external_retry_tp = Clock::time_point::min();
    // Frame-available callbacks since the last latch (each is one queued image).
    std::atomic<uint32_t> m_external_frames_pending = 0;
    std::atomic<bool> m_external_video_dirty = false;
    void* m_imgui_context = nullptr;
    bool m_imgui_backend_initialized = false;
    int m_surface_width = 0;
    int m_surface_height = 0;
    int m_uploaded_width = 0;
    int m_uploaded_height = 0;
    PixelFormat m_uploaded_pixel_format = PixelFormat::RGB24;
    bool m_has_uploaded_frame = false;
    // Latency trace on window builds: swapped video frames waiting for their EGL
    // present time (see trackPresentTimesLocked()).
    struct PendingPresent
    {
        uint64_t egl_frame_id = 0;
        uint32_t video_frame_id = 0;
        TimePoint swap_end{};
    };
    std::deque<PendingPresent> m_pending_presents;
    uint32_t m_last_swapped_video_frame_id = 0;
    bool m_have_swapped_video_frame = false;
    void trackPresentTimesLocked();
    // Live decoder video skips a picture that would queue behind an earlier one
    // (window builds with frame timestamps; see CompositorPacer).
    gs::render::CompositorPacer m_pacer;
    // The latched image was skipped: the next one is drawn instead, or this one at
    // m_held_until if none comes.
    bool m_external_image_held = false;
    TimePoint m_held_until{};
    void updatePacerLocked();
    bool shouldSkipExternalFrameLocked();
    gs::imgui::TopOverlayData m_overlay_input;
    RuntimeFrameUiState m_frame_ui_state;
    bool m_frame_ui_state_applied = false;
    gs::stats::FullscreenStatsSnapshot m_overlay_stats_snapshot;
    OverlayMenuState m_overlay_menu;
    gs::menu::OSDMenuController* m_menu_controller = nullptr;
    Ground2Air_Config_Packet* m_menu_config = nullptr;
    std::mutex* m_menu_mutex = nullptr;
    std::string m_menu_footer;
    Rect m_menu_bounds;
    std::vector<Rect> m_menu_item_bounds;
    Rect m_nav_up_bounds;
    Rect m_nav_down_bounds;
    Rect m_nav_left_bounds;
    Rect m_nav_right_bounds;
    Rect m_nav_center_bounds;
    Rect m_nav_gs_rec_bounds;
    Rect m_nav_air_rec_bounds;
    bool m_menu_visible = false;
    bool m_open_menu_requested = false;
    bool m_open_playback_menu_requested = false;
    bool m_close_menu_requested = false;
    std::vector<ImGuiKey> m_pending_key_presses;

    std::atomic<uint32_t> m_upload_count = 0;
    // Pictures drawn from memory, for m_picture_age.
    uint64_t m_uploaded_pictures = 0;
    gs::imgui::PictureAge m_picture_age;
    std::atomic<uint32_t> m_upload_total_ms = 0;
    std::atomic<uint32_t> m_upload_min_ms = 99;
    std::atomic<uint32_t> m_upload_max_ms = 0;
    std::atomic<uint32_t> m_discarded_pending_count = 0;
    std::atomic<uint32_t> m_swap_count = 0;
    std::atomic<uint32_t> m_swap_total_ms = 0;
    std::atomic<uint32_t> m_swap_min_ms = 99;
    std::atomic<uint32_t> m_swap_max_ms = 0;
    std::atomic<uint32_t> m_gpu_wait_last_ms = 0;
};
