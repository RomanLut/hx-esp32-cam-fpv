#include "core/osd_menu_controller.h"
#include <algorithm>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <sstream>
#include "util.h"
#include "flight_osd.h"
#include "lodepng.h"
#include "gs_recordings_storage.h"
#include "gs_playback_manager.h"
#include "gs_runtime_platform_services.h"
#include "gs_shared_runtime.h"
#include "gs_runtime_config.h"
#include "gs_analog_radio.h"
#include "gs_analog_search.h"
#include "gs_avatar_settings.h"
#include "gs_camera_calibration_shared.h"
#include "core/transport_manager.h"
#include "core/transport_manager_base.h"
#include "frame_packets_debug.h"
#include "gs_runtime_core.h"
#include "gs_runtime_osd_font_storage.h"
#include "gs_runtime_state.h"
#include "gs_lens_correction_shared.h"
#include "gs_video_stabilization_shared.h"
#include "gs_image_histogram.h"
#include "gs_openipc_config.h"

#define SEARCH_TIME_STEP_MS 1000

namespace
{

constexpr int kScrollableMenuVisibleItems = 7;
constexpr uint32_t kMavlinkBaudrates[] = {115200, 57600, 38400, 19200, 9600, 4800};
// Goggles can take ~3 s to show a new mode; the rest is for reaching "Keep".
constexpr auto kVideoModeTestTime = std::chrono::seconds(15);
constexpr float kScreenZoomStep = 0.01f;
constexpr float kScreenZoomStepScale = 100.0f;
constexpr float kScreenVrSeparationMin = -0.30f;
constexpr float kScreenVrSeparationMax = 0.30f;
constexpr float kScreenVrSeparationStep = 0.02f;
constexpr float kScreenVrSeparationStepScale = 50.0f;
constexpr float kScreenVrSeparationDisplayScale = 100.0f;
constexpr float kScreenVrDistanceMin = 1.0f;
constexpr float kScreenVrDistanceMax = 3.0f;
constexpr float kScreenVrDistanceStep = 0.1f;
constexpr float kScreenVrDistanceStepScale = 10.0f;
constexpr float kScreenVrCurvatureMinDeg = 30.0f;
constexpr float kScreenVrCurvatureMaxDeg = 85.0f;
constexpr float kScreenVrCurvatureStepDeg = 5.0f;
constexpr float kScreenVrTiltMinDeg = -20.0f;
constexpr float kScreenVrTiltMaxDeg = 20.0f;
constexpr float kScreenVrTiltStepDeg = 1.0f;
constexpr double kLensCorrectionNormalizedStep = 0.001;
constexpr double kLensCorrectionNormalizedDefaultFocal = 0.5;
constexpr double kLensCorrectionNormalizedDefaultCenter = 0.5;
constexpr double kLensCorrectionMinimumNormalizedFocal = 0.000001;
constexpr double kLensCorrectionRadialStep = 0.00001;
constexpr double kLensCorrectionTangentialStep = 0.000001;
constexpr double kLensCorrectionDisplayScale = 1000000.0;
constexpr int kLensCorrectionRepeatResetMs = 200;
constexpr int kLensCorrectionAccelerationStepMs = 3000;
constexpr int kLensCorrectionMaxStepMultiplier = 256;
constexpr int kImageStabilizationRepeatResetMs = 200;
constexpr int kImageStabilizationAccelerationStepMs = 3000;
constexpr int kImageStabilizationMaxStepMultiplier = 64;
constexpr float kImageStabilizationRoiDivisorStep = 0.1f;
constexpr float kImageStabilizationZoomStep = 0.01f;
constexpr float kImageStabilizationDecayStep = 0.01f;
constexpr float kImageStabilizationLimitReleaseBoostStep = 0.1f;

//===================================================================================
//===================================================================================
// Transport modes listed in Search -> Mode, in display order (Test mode last). The OpenIPC
// modes are only offered when the GS was built with the OpenIPC module (s_openipcControl
// set).
std::vector<gs::core::TransportKind> visibleTransportKinds()
{
    std::vector<gs::core::TransportKind> kinds = {
        gs::core::TransportKind::RawBroadcast,
        gs::core::TransportKind::APFPV,
    };
    if (s_openipcControl != nullptr)
    {
        kinds.push_back(gs::core::TransportKind::OpenIpcWfb);
        kinds.push_back(gs::core::TransportKind::OpenIpcApfpv);
    }
#if defined(GS_ENABLE_AVATAR)
    kinds.push_back(gs::core::TransportKind::Avatar);
#endif
#if defined(GS_ENABLE_ANALOG)
    kinds.push_back(gs::core::TransportKind::Analog);
#endif
    kinds.push_back(gs::core::TransportKind::WifiChannelScan);
#if defined(GS_ENABLE_SPECTRUM)
    kinds.push_back(gs::core::TransportKind::Spectrum);
#endif
    kinds.push_back(gs::core::TransportKind::TestTransport);
    return kinds;
}

//===================================================================================
//===================================================================================
// Formats one Wi-Fi channel menu row with its band and regulatory notes.
void formatWifiChannelLabel(char* buf, size_t size, int channel)
{
    if (channel >= 36 && channel <= 48)
    {
        snprintf(buf, size, "%d  (5.8GHz,ETSI,FCC)", channel);
    }
    else if (channel >= 52 && channel <= 144)
    {
        snprintf(buf, size, "%d  (5.8GHz,ETSI,FCC,DFS)", channel);
    }
    else if (channel >= 149 && channel <= 165)
    {
        snprintf(buf, size, "%d  (5.8GHz,FCC)", channel);
    }
    else if (channel == 12 || channel == 13)
    {
        snprintf(buf, size, "%d  (2.4GHz,ETSI)", channel);
    }
    else
    {
        snprintf(buf, size, "%d  (2.4GHz,ETSI,FCC)", channel);
    }
}

//===================================================================================
//===================================================================================
// Returns true for Image Settings and each direct image-adjustment child menu.
bool isImageHistogramMenu(OSDMenuId menu_id)
{
    return menu_id == OSDMenuId::Image ||
           menu_id == OSDMenuId::Brightness ||
           menu_id == OSDMenuId::Contrast ||
           menu_id == OSDMenuId::Exposure ||
           menu_id == OSDMenuId::Saturation ||
           menu_id == OSDMenuId::Sharpness;
}
}

using OSDMenuController = gs::menu::OSDMenuController;

namespace gs::menu
{

OSDMenuController g_osdMenuController;

}

namespace
{
//===================================================================================
//===================================================================================
// Caption of one adapter to choose, with its model at the right end of the row. models is
// ITransport::copyInterfaceModels().
std::string adapterChoiceCaption(const std::string& name, size_t index, const std::vector<std::string>& models)
{
    std::string caption = name;
    if (index < models.size())
    {
        caption += ": " + (models[index].empty() ? std::string("not connected") : models[index]);
    }
    return caption + "##adapter_choice_" + std::to_string(index);
}

//===================================================================================
//===================================================================================
// Builds one storage status line from already formatted label, state, and capacities.
std::string formatStorageLine(const char* label,
                              const char* status,
                              double free_gb,
                              double total_gb,
                              const char* suffix = "")
{
    std::ostringstream out;
    out << label << ": " << status;
    if (suffix != nullptr && suffix[0] != 0)
    {
        out << suffix;
    }
    out << ' ' << std::fixed << std::setprecision(2) << free_gb << "GB of " << total_gb << "GB";
    return out.str();
}

//===================================================================================
//===================================================================================
// Returns a lens correction menu value rounded to the displayed six-decimal precision.
double roundLensCorrectionMenuValue(double value)
{
    return std::round(value * kLensCorrectionDisplayScale) / kLensCorrectionDisplayScale;
}

//===================================================================================
//===================================================================================
// Reads a normalized focal length, falling back to the manual-edit default.
double getLensCorrectionNormalizedFocal(double focal, int image_size)
{
    if (image_size > 0 && focal > 0.0)
    {
        return focal / static_cast<double>(image_size);
    }
    return kLensCorrectionNormalizedDefaultFocal;
}

//===================================================================================
//===================================================================================
// Reads a normalized principal point, falling back to image center.
double getLensCorrectionNormalizedCenter(double center, int image_size)
{
    if (image_size > 0)
    {
        return center / static_cast<double>(image_size);
    }
    return kLensCorrectionNormalizedDefaultCenter;
}

//===================================================================================
//===================================================================================
// Stores a normalized horizontal intrinsic while preserving calibrated image width.
void setLensCorrectionNormalizedX(LensCorrectionState& state, double fx_norm, double cx_norm)
{
    if (state.image_width <= 0)
    {
        state.image_width = 1;
    }
    state.fx = std::max(fx_norm, kLensCorrectionMinimumNormalizedFocal) *
               static_cast<double>(state.image_width);
    state.cx = cx_norm * static_cast<double>(state.image_width);
}

//===================================================================================
//===================================================================================
// Stores a normalized vertical intrinsic while preserving calibrated image height.
void setLensCorrectionNormalizedY(LensCorrectionState& state, double fy_norm, double cy_norm)
{
    if (state.image_height <= 0)
    {
        state.image_height = 1;
    }
    state.fy = std::max(fy_norm, kLensCorrectionMinimumNormalizedFocal) *
               static_cast<double>(state.image_height);
    state.cy = cy_norm * static_cast<double>(state.image_height);
}
}

//===================================================================================
//===================================================================================
// Calculates the accelerated lens coefficient step multiplier for repeated input.
int OSDMenuController::getLensCorrectionStepMultiplier(int item_index, int direction)
{
    const Clock::time_point now = Clock::now();
    const bool same_repeat =
        this->m_lens_correction_last_adjust_tp != Clock::time_point{} &&
        this->m_lens_correction_repeat_item == item_index &&
        this->m_lens_correction_repeat_direction == direction &&
        std::chrono::duration_cast<std::chrono::milliseconds>(
            now - this->m_lens_correction_last_adjust_tp).count() < kLensCorrectionRepeatResetMs;

    if (!same_repeat)
    {
        this->m_lens_correction_repeat_start_tp = now;
        this->m_lens_correction_repeat_item = item_index;
        this->m_lens_correction_repeat_direction = direction;
        this->m_lens_correction_last_adjust_tp = now;
        return 1;
    }

    this->m_lens_correction_last_adjust_tp = now;
    const int acceleration_stage = static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            now - this->m_lens_correction_repeat_start_tp).count() / kLensCorrectionAccelerationStepMs);
    return std::min(kLensCorrectionMaxStepMultiplier, 1 << std::min(acceleration_stage, 8));
}

//===================================================================================
//===================================================================================
// Resets lens coefficient repeat acceleration after a pause or menu transition.
void OSDMenuController::resetLensCorrectionStepMultiplier()
{
    this->m_lens_correction_last_adjust_tp = {};
    this->m_lens_correction_repeat_start_tp = {};
    this->m_lens_correction_repeat_item = -1;
    this->m_lens_correction_repeat_direction = 0;
}

//===================================================================================
//===================================================================================
// Calculates the accelerated image stabilization parameter step multiplier.
int OSDMenuController::getImageStabilizationStepMultiplier(int item_index, int direction)
{
    const Clock::time_point now = Clock::now();
    const bool same_repeat =
        this->m_image_stabilization_last_adjust_tp != Clock::time_point{} &&
        this->m_image_stabilization_repeat_item == item_index &&
        this->m_image_stabilization_repeat_direction == direction &&
        std::chrono::duration_cast<std::chrono::milliseconds>(
            now - this->m_image_stabilization_last_adjust_tp).count() < kImageStabilizationRepeatResetMs;

    if (!same_repeat)
    {
        this->m_image_stabilization_repeat_start_tp = now;
        this->m_image_stabilization_repeat_item = item_index;
        this->m_image_stabilization_repeat_direction = direction;
        this->m_image_stabilization_last_adjust_tp = now;
        return 1;
    }

    this->m_image_stabilization_last_adjust_tp = now;
    const int acceleration_stage = static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            now - this->m_image_stabilization_repeat_start_tp).count() / kImageStabilizationAccelerationStepMs);
    return std::min(kImageStabilizationMaxStepMultiplier, 1 << std::min(acceleration_stage, 6));
}

//===================================================================================
//===================================================================================
// Resets image stabilization parameter repeat acceleration after a pause or transition.
void OSDMenuController::resetImageStabilizationStepMultiplier()
{
    this->m_image_stabilization_last_adjust_tp = {};
    this->m_image_stabilization_repeat_start_tp = {};
    this->m_image_stabilization_repeat_item = -1;
    this->m_image_stabilization_repeat_direction = 0;
}

//===================================================================================
//===================================================================================
// Formats the Air Storage status line from raw status flags and capacity values.
std::string OSDMenuController::formatAirStorageStatusLine(bool detected,
                                                          bool error,
                                                          bool slow,
                                                          uint16_t free_space_gb16,
                                                          uint16_t total_space_gb16,
                                                          const char* detected_label,
                                                          const char* missing_label,
                                                          const char* trailing_suffix) const
{
    const char* suffix = error ? " Error" : (slow ? " Slow" : "");
    std::string line = formatStorageLine(
        "Air Storage",
        detected && !error ? detected_label : missing_label,
        free_space_gb16 / 16.0,
        total_space_gb16 / 16.0,
        suffix);
    if (trailing_suffix != nullptr && trailing_suffix[0] != 0)
    {
        line += ' ';
        line += trailing_suffix;
    }
    return line;
}

//===================================================================================
//===================================================================================
// Formats the GS Storage status line from the current ground storage snapshot.
std::string OSDMenuController::formatGroundStorageStatusLine(const GroundStorageStatus& status) const
{
    return formatStorageLine(
        "GS Storage",
        status.free_space_bytes >= kGSMinFreeSpaceBytes ? "Ok" : "Low space",
        static_cast<double>(status.free_space_bytes) / (1024.0 * 1024.0 * 1024.0),
        static_cast<double>(status.total_space_bytes) / (1024.0 * 1024.0 * 1024.0));
}

//===================================================================================
//===================================================================================
// A storage line of the menu, red when little space is left.
void OSDMenuController::drawStorageStatus(const std::string& line, bool low)
{
    if (low)
    {
        this->drawStatusError(line.c_str());
        return;
    }
    this->drawStatus(line.c_str());
}

//===================================================================================
//===================================================================================
// The GS Storage line, the same in all modes. The ID only has to differ from the other lines of the page.
void OSDMenuController::drawGroundStorageStatus(const char* id)
{
    const GroundStorageStatus status = s_recordingsStorage->groundStorageStatus();
    const bool low = status.free_space_bytes < kGSMinFreeSpaceBytes || isStorageLow(status.free_space_bytes, status.total_space_bytes);
    this->drawStorageStatus(this->formatGroundStorageStatusLine(status) + "##" + id, low);
}

//===================================================================================
//===================================================================================
// Constructor - initializes the OSD menu controller with hidden state.
OSDMenuController::OSDMenuController()
{
    this->visible = false;
    this->m_close_menu_requested = false;
    resetCapturedMenuBuffer();
}

//===================================================================================
//===================================================================================
// Maps a transport kind to the corresponding mode-menu item index.
int OSDMenuController::getTransportModeMenuIndex(gs::core::TransportKind kind)
{
    const std::vector<gs::core::TransportKind> kinds = visibleTransportKinds();
    const auto it = std::find(kinds.begin(), kinds.end(), kind);
    return it == kinds.end() ? 0 : static_cast<int>(std::distance(kinds.begin(), it));
}

//===================================================================================
//===================================================================================
// Maps a mode-menu item index to the corresponding transport kind.
gs::core::TransportKind OSDMenuController::getTransportKindForMenuIndex(int menu_index)
{
    const std::vector<gs::core::TransportKind> kinds = visibleTransportKinds();
    if (menu_index < 0 || menu_index >= static_cast<int>(kinds.size()))
    {
        return gs::core::TransportKind::RawBroadcast;
    }
    return kinds[static_cast<size_t>(menu_index)];
}

//===================================================================================
//===================================================================================
// Maps the configured screen aspect ratio to the visible menu selection index.
int OSDMenuController::getVisibleScreenAspectSelection(ScreenAspectRatio ratio)
{
    if (s_RuntimePlatformServices != nullptr && !s_RuntimePlatformServices->supportsCustomScreenAspectModes())
    {
        return ratio == ScreenAspectRatio::STRETCH ? 0 : 1;
    }
    return clamp(static_cast<int>(ratio), 0, 5);
}

//===================================================================================
//===================================================================================
// Returns true when the current frame contains a menu activate action.
bool OSDMenuController::isMenuItemActivatePressed()
{
    return ImGui::IsKeyPressed(ImGuiKey_Enter) ||
           ImGui::IsKeyPressed(ImGuiKey_KeypadEnter) ||
           ImGui::IsKeyPressed(ImGuiKey_RightArrow) ||
           ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight, false);
}

//===================================================================================
//===================================================================================
// Returns true when the current frame contains an increase action for an inline value.
bool OSDMenuController::isMenuAdjustIncreasePressed()
{
    // Keep ImGui repeat enabled here. Adjustable rows such as screen zoom must
    // consume held arrow repeats before the generic back handler sees Left.
    return ImGui::IsKeyPressed(ImGuiKey_RightArrow) ||
           ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight);
}

//===================================================================================
//===================================================================================
// Returns true when the current frame contains a decrease action for an inline value.
bool OSDMenuController::isMenuAdjustDecreasePressed()
{
    // Keep ImGui repeat enabled here. Adjustable rows such as screen zoom must
    // consume held arrow repeats before the generic back handler sees Left.
    return ImGui::IsKeyPressed(ImGuiKey_LeftArrow) ||
           ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft);
}

//===================================================================================
//===================================================================================
// Returns true when the current frame contains an upward navigation action.
bool OSDMenuController::isMenuUpPressed()
{
    return ImGui::IsKeyPressed(ImGuiKey_UpArrow) ||
           ImGui::IsKeyPressed(ImGuiKey_GamepadDpadUp);
}

//===================================================================================
//===================================================================================
// Returns true when the current frame contains a downward navigation action.
bool OSDMenuController::isMenuDownPressed()
{
    return ImGui::IsKeyPressed(ImGuiKey_DownArrow) ||
           ImGui::IsKeyPressed(ImGuiKey_GamepadDpadDown);
}

//===================================================================================
//===================================================================================
// Returns true when the current frame contains a menu open action.
bool OSDMenuController::isMenuOpenPressed()
{
    return ImGui::IsKeyPressed(ImGuiKey_Enter) ||
           ImGui::IsKeyPressed(ImGuiKey_KeypadEnter);
}

//===================================================================================
//===================================================================================
// Returns true when the current frame contains a right mouse click.
bool OSDMenuController::isMenuRightClickPressed()
{
    return ImGui::IsMouseClicked(ImGuiMouseButton_Right, false);
}

//===================================================================================
//===================================================================================
// Returns the user-facing label for the current screen aspect ratio selection.
const char* OSDMenuController::getVisibleScreenAspectLabel(ScreenAspectRatio ratio)
{
    if (s_RuntimePlatformServices != nullptr && !s_RuntimePlatformServices->supportsCustomScreenAspectModes())
    {
        return ratio == ScreenAspectRatio::STRETCH ? "Stretch" : "Letterbox";
    }

    const char* modes[] = {"Stretch", "Letterbox", "Screen is 5:4", "Screen is 4:3", "Screen is 16:9", "Screen is 16:10"};
    return modes[clamp(static_cast<int>(ratio), 0, 5)];
}

//===================================================================================
//===================================================================================
// Opens the OSD menu, navigating to the main menu with the first item selected. After a search for
// analog cameras it is the page with the search, so that two presses of Enter look for the next one.
void OSDMenuController::open()
{
    this->visible = true;
    this->m_close_menu_requested = false;
    this->menuId = OSDMenuId::Main;
    this->selectedItem = 0;
    this->backMenuIds.clear();
    this->backMenuItems.clear();
    if (this->m_analog_searched && currentTransportKind() == gs::core::TransportKind::Analog)
    {
        this->goForward(OSDMenuId::Search, kAnalogSearchItem);
    }
    this->m_analog_searched = false;
}

//===================================================================================
//===================================================================================
// Opens the Playback menu without changing its current selected file.
void OSDMenuController::openPlaybackMenu()
{
    this->visible = true;
    this->m_close_menu_requested = false;
    this->menuId = OSDMenuId::Playback;
    this->backMenuIds.clear();
    this->backMenuItems.clear();
    this->backMenuIds.push_back(OSDMenuId::GSSettings);
    this->backMenuItems.push_back(0);
}

//===================================================================================
//===================================================================================
// Stops active playback and opens delete confirmation for the file being played.
void OSDMenuController::openPlaybackDeleteMenuForActivePlayback()
{
    if (s_playbackManager == nullptr)
    {
        return;
    }

    const PlaybackStatus status = s_playbackManager->status();
    if (!status.active || status.source_path.empty())
    {
        return;
    }

    int playback_index = 0;
    if (s_recordingsStorage != nullptr)
    {
        const auto recordings = s_recordingsStorage->listRecordings();
        for (int index = 0; index < static_cast<int>(recordings.size()); ++index)
        {
            if (recordings[index].path == status.source_path)
            {
                playback_index = index;
                break;
            }
        }
    }

    s_playbackManager->stopPlayback();
    this->visible = true;
    this->m_close_menu_requested = false;
    this->menuId = OSDMenuId::PlaybackDelete;
    this->selectedItem = 0;
    this->m_playback_delete_index = playback_index;
    this->m_playback_delete_path = status.source_path;
    this->backMenuIds.clear();
    this->backMenuItems.clear();
    this->backMenuIds.push_back(OSDMenuId::Playback);
    this->backMenuItems.push_back(playback_index);
}

//===================================================================================
//===================================================================================
// Closes the OSD menu.
void OSDMenuController::close()
{
    this->visible = false;
    gs::image_histogram::setCollectionEnabled(false);
    this->m_close_menu_requested = false;
    this->m_lens_correction_draft_active = false;
    resetCapturedMenuBuffer();
}

//===================================================================================
//===================================================================================
// Returns true if the OSD menu is currently visible.
bool OSDMenuController::isVisible() const
{
    return this->visible;
}

//===================================================================================
//===================================================================================
// Supplies roi_divisor for drawing the stabilization tracking ROI when the GS
// image stabilization menus are open.
bool OSDMenuController::tryGetImageStabilizationRoiOverlaySettings(float& out_roi_divisor) const
{
    if (!this->visible)
    {
        return false;
    }
    if (this->menuId != OSDMenuId::GSImageStabilization &&
        this->menuId != OSDMenuId::GSImageStabilizationParameters)
    {
        return false;
    }
    out_roi_divisor = this->m_image_stabilization_draft_active
        ? this->m_image_stabilization_draft.roi_divisor
        : s_imageStabilizationState.roi_divisor;
    return true;
}

//===================================================================================
//===================================================================================
// Returns a thread-safe copy of the last menu buffer captured during rendering.
gs::menu::CapturedMenuBuffer OSDMenuController::copyCapturedMenuBuffer() const
{
    std::lock_guard<std::mutex> lock(m_capture_mutex);
    return m_captured_menu_buffer;
}

//===================================================================================
//===================================================================================
// Clears the cached rendered menu lines before capturing a new interactive frame.
void OSDMenuController::resetCapturedMenuBuffer()
{
    std::lock_guard<std::mutex> lock(m_capture_mutex);
    m_captured_menu_buffer.visible = visible;
    m_captured_menu_buffer.menu_id = menuId;
    m_captured_menu_buffer.selected_item = selectedItem;
    m_captured_menu_buffer.title.clear();
    m_captured_menu_buffer.lines.clear();
}

//===================================================================================
//===================================================================================
// Appends one sanitized line to the cached rendered menu buffer.
void OSDMenuController::appendCapturedLine(const std::string& line)
{
    std::lock_guard<std::mutex> lock(m_capture_mutex);
    m_captured_menu_buffer.lines.push_back(line);
}

//===================================================================================
//===================================================================================
// Strips the hidden ImGui identifier suffix from a menu caption before exposing it.
std::string OSDMenuController::sanitizeCapturedCaption(const char* caption)
{
    if (caption == nullptr)
    {
        return {};
    }

    std::string sanitized = caption;
    const size_t id_separator = sanitized.find("##");
    if (id_separator != std::string::npos)
    {
        sanitized.erase(id_separator);
    }
    return sanitized;
}

//===================================================================================
//===================================================================================
// Draws the menu title bar and refreshes interactive capture/key tracking state.
void OSDMenuController::drawMenuTitle( const char* caption )
{
    gs::menu::imgui::drawMenuTitle(caption, m_imgui_layout);
    this->itemsCount = 0;
    if (m_draw_mode == DrawMode::Interactive)
    {
        this->keyHandled = false;
        std::lock_guard<std::mutex> lock(m_capture_mutex);
        m_captured_menu_buffer.visible = visible;
        m_captured_menu_buffer.menu_id = menuId;
        m_captured_menu_buffer.selected_item = selectedItem;
        m_captured_menu_buffer.title = sanitizeCapturedCaption(caption);
    }
    drawLargeGapIfTallScreen();
}

//===================================================================================
//===================================================================================
// Draws a status text line in the menu.
void OSDMenuController::drawStatus( const char* caption )
{
    gs::menu::imgui::drawMenuStatus(caption, m_imgui_layout);
    if (m_draw_mode == DrawMode::Interactive)
    {
        appendCapturedLine("    " + sanitizeCapturedCaption(caption));
    }
}

//===================================================================================
//===================================================================================
// Draws a red error status text line in the menu.
void OSDMenuController::drawStatusError( const char* caption )
{
    gs::menu::imgui::drawMenuStatusError(caption, m_imgui_layout);
    if (m_draw_mode == DrawMode::Interactive)
    {
        appendCapturedLine("    " + sanitizeCapturedCaption(caption));
    }
}

//===================================================================================
//===================================================================================
// Draws a small vertical gap between menu items.
void OSDMenuController::drawSpacing()
{
    gs::menu::imgui::drawSmallGap(m_imgui_layout);
}

//===================================================================================
//===================================================================================
// Draws a large vertical gap, used on tall screens to pad menu content.
void OSDMenuController::drawLargeGapIfTallScreen()
{
    gs::menu::imgui::drawLargeGap(m_imgui_layout);
}

//===================================================================================
//===================================================================================
// Draws a single menu item and returns true if it was activated this frame.
bool OSDMenuController::drawMenuItem( const char* caption, int itemIndex, bool clip )
{
    // A page of choices has a tick on the option in use.
    const bool current = this->menuId == m_choices_menu_id && itemIndex == m_choices_current_item;
    return drawMarkedMenuItem(caption,
                              itemIndex,
                              clip,
                              current ? gs::menu::imgui::MenuItemMark::Current : gs::menu::imgui::MenuItemMark::None);
}

//===================================================================================
//===================================================================================
// Draws a menu item that shows a setting and opens the page with its choices (see
// goToChoices). Returns true if it was activated this frame.
bool OSDMenuController::drawMenuChoiceItem( const char* caption, int itemIndex )
{
    return drawMarkedMenuItem(caption, itemIndex, false, gs::menu::imgui::MenuItemMark::Opens);
}

//===================================================================================
//===================================================================================
// Returns the first visible row of a scrolled list: the selected row is in the middle,
// except at both ends of the list, where the list stays filled.
int OSDMenuController::firstVisibleItem() const
{
    // The length is known from the previous time this page was drawn. The very first frame
    // of a page draws only the rows up to the end of a window around the selection.
    const auto size = m_list_sizes.find(this->menuId);
    const int first = std::max(0, this->selectedItem - kScrollableMenuVisibleItems / 2);
    return size == m_list_sizes.end() ? first
                                      : std::min(first, std::max(0, size->second - kScrollableMenuVisibleItems));
}

//===================================================================================
//===================================================================================
// Draws a menu item with a mark at its right end and handles its activation. A clipped
// item outside the visible part of a scrolled list is only counted.
bool OSDMenuController::drawMarkedMenuItem(const char* caption,
                                           int itemIndex,
                                           bool clip,
                                           gs::menu::imgui::MenuItemMark mark)
{
    // Count every item, even ones clipped out of the visible scroll window below,
    // so up/down wrapping spans the whole list instead of just the visible page.
    this->itemsCount = std::max(this->itemsCount, itemIndex + 1);

    if (clip)
    {
        m_clip_total_items++;
        if (itemIndex < m_clip_first_item || itemIndex >= m_clip_first_item + kScrollableMenuVisibleItems)
        {
            return false;
        }

        if (!m_clip_y_started)
        {
            m_clip_y_start = ImGui::GetCursorScreenPos().y;
            m_clip_y_started = true;
        }
    }

    bool focused = this->selectedItem == itemIndex;
    if (m_draw_mode == DrawMode::Interactive)
    {
        appendCapturedLine(std::string(focused ? "[*] " : "[ ] ") + sanitizeCapturedCaption(caption));
    }
    bool res = false;

    if (m_draw_mode == DrawMode::Interactive)
    {
        res = focused && isMenuItemActivatePressed() && !this->keyHandled;
    }

    if (gs::menu::imgui::drawMenuItem(caption, m_imgui_layout, focused, mark))
    {
        res = true;
    }

    this->keyHandled |= res;

    if ( res )
    {
        this->selectedItem = itemIndex;
    }

    return res;
}

//===================================================================================
//===================================================================================
// Draws the entire menu in an ImGui window using the given layout and mode.
void OSDMenuController::drawMenuWindow(const char* window_name,
                                       const gs::menu::imgui::MenuFrameLayout& layout,
                                       Ground2Air_Config_Packet& config,
                                       DrawMode mode,
                                       ImGuiWindowFlags extra_flags)
{
    m_imgui_layout = layout;

    this->itemsCount = 0;
    if (mode == DrawMode::Interactive)
    {
        this->keyHandled = false;
    }
    this->m_draw_mode = mode;
    if (mode == DrawMode::Interactive)
    {
        resetCapturedMenuBuffer();
    }

    const OSDMenuId drawn_menu_id = this->menuId;
    m_clip_y_started = false;
    m_clip_y_start = 0.0f;
    m_clip_total_items = 0;
    m_clip_first_item = firstVisibleItem();

    gs::menu::imgui::beginMenuWindow(window_name, m_imgui_layout, extra_flags);
    drawCurrentMenu(config);
    if (m_clip_y_started)
    {
        m_list_sizes[drawn_menu_id] = m_clip_total_items;
        gs::menu::imgui::drawScrollbar(m_clip_y_start,
                                       m_clip_first_item,
                                       m_clip_total_items,
                                       kScrollableMenuVisibleItems,
                                       m_imgui_layout);
    }
    gs::menu::imgui::endMenuWindow(m_imgui_layout);

    this->m_draw_mode = DrawMode::Interactive;
    if (mode == DrawMode::Interactive && !this->visible)
    {
        // A key closed the menu while this page was drawn. Nothing draws a closed menu again, so
        // its lines would stay in the buffer and MCP would report old values, such as the number
        // of WiFi adapters.
        resetCapturedMenuBuffer();
    }
    else if (mode == DrawMode::Interactive)
    {
        std::lock_guard<std::mutex> lock(m_capture_mutex);
        m_captured_menu_buffer.visible = visible;
        m_captured_menu_buffer.menu_id = menuId;
        m_captured_menu_buffer.selected_item = selectedItem;
    }
}

//===================================================================================
//===================================================================================
// Main draw entry point; handles menu open/close logic and draws one canonical UI copy.
void OSDMenuController::draw(Ground2Air_Config_Packet& config)
{
    this->updateVideoModeTest();

    const bool image_histogram_visible = this->visible && isImageHistogramMenu(this->menuId);
    gs::image_histogram::setCollectionEnabled(image_histogram_visible);

    // While Mavlink Elements or one of its element pages is open, the MAVLink elements are
    // drawn in place of the flight OSD (an MSP screen is hidden), with sample values where
    // no telemetry arrives, so their positions can be set without a flight controller.
    const bool openipc_osd_preview =
        this->visible && gs::core::isOpenIpcTransportKind(currentTransportKind()) &&
        (this->menuId == OSDMenuId::OpenIpcOsdElements || this->menuId == OSDMenuId::OpenIpcOsdElement);
    if (openipc_osd_preview != this->m_openipc_osd_preview && s_openipcControl != nullptr)
    {
        this->m_openipc_osd_preview = openipc_osd_preview;
        s_openipcControl->setOpenIpcOsdPreview(openipc_osd_preview);
    }

    if (gs::calibration::isActive())
    {
        this->visible = false;
        gs::image_histogram::setCollectionEnabled(false);
        resetCapturedMenuBuffer();
        return;
    }

    bool calibration_completed = false;
    if (gs::calibration::consumeFinishRequest(calibration_completed))
    {
        this->visible = true;
        this->menuId = OSDMenuId::GSLensCorrection;
        this->selectedItem = 2;
        if (calibration_completed)
        {
            if (gs::calibration::applyCapturedCalibrationToLensCorrection(s_lensCorrectionState))
            {
                this->m_lens_correction_original = s_lensCorrectionState;
                this->commitLensCorrection(config);
            }
            else
            {
                s_lensCorrectionState = this->m_lens_correction_original;
            }
        }
        else
        {
            s_lensCorrectionState = this->m_lens_correction_original;
        }
        this->resetLensCorrectionStepMultiplier();
    }

    if (!this->visible)
    {
        const bool playback_active = s_playbackManager != nullptr && s_playbackManager->status().active;
        // Linux draws the menu before its render hotkeys are consumed, so active
        // playback owns Enter for 0x/1x speed toggling and must not open Main.
        if (playback_active && (ImGui::IsKeyPressed(ImGuiKey_Enter, false) ||
                                ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false)))
        {
            return;
        }

        if (isMenuOpenPressed() || isMenuRightClickPressed())
        {
            this->open();
            return;
        }
        else
        {
            return;
        }
    }

    ImVec2 screenSize = ImGui::GetIO().DisplaySize;
    const bool vr_mode = s_groundstation_config.vrMode;
    const float primary_width = vr_mode ? (screenSize.x * 0.5f) : screenSize.x;
    const auto primary_layout = gs::menu::imgui::buildMenuFrameLayout(primary_width, screenSize.y);

    const OSDMenuId drawn_menu_id = this->menuId;
    drawMenuWindow("OSD_MENU", primary_layout, config, DrawMode::Interactive);
    if (this->menuId == drawn_menu_id && this->itemsCount > 0)
    {
        this->selectedItem = std::clamp(this->selectedItem, 0, this->itemsCount - 1);
    }

    if ( isMenuUpPressed() && this->itemsCount > 0 )
    {
        this->selectedItem = (this->selectedItem + this->itemsCount - 1) % this->itemsCount;
    }

    if ( isMenuDownPressed() && this->itemsCount > 0 )
    {
        this->selectedItem = (this->selectedItem + 1) % this->itemsCount;
    }
}

//===================================================================================
//===================================================================================
// Dispatches rendering to the appropriate menu page based on the current menu ID.
void OSDMenuController::drawCurrentMenu(Ground2Air_Config_Packet& config)
{
    const OSDMenuId drawn_menu_id = this->menuId;
    switch (this->menuId)
    {
        case OSDMenuId::Main: this->drawMainMenu(config); break;
        case OSDMenuId::CameraSettings: this->drawCameraSettingsMenu(config); break;
        case OSDMenuId::CameraMode: this->drawCameraModeMenu(config); break;
        case OSDMenuId::Resolution: this->drawResolutionMenu(config); break;
        case OSDMenuId::Brightness: this->drawBrightnessMenu(config); break;
        case OSDMenuId::Contrast: this->drawContrastMenu(config); break;
        case OSDMenuId::Exposure: this->drawExposureMenu(config); break;
        case OSDMenuId::Saturation: this->drawSaturationMenu(config); break;
        case OSDMenuId::Sharpness: this->drawSharpnessMenu(config); break;
        case OSDMenuId::ExitToShell: this->drawExitToShellMenu(config); break;
        case OSDMenuId::Letterbox: this->drawLetterboxMenu(config); break;
        case OSDMenuId::WifiRate: this->drawWifiRateMenu(config); break;
        case OSDMenuId::WifiChannel: this->drawWifiChannelMenu(config); break;
        case OSDMenuId::Restart: this->drawRestartMenu(config); break;
        case OSDMenuId::FEC: this->drawFECMenu(config); break;
        case OSDMenuId::GSSettings: this->drawGSSettingsMenu(config); break;
        case OSDMenuId::GSOSD: this->drawGSOSDMenu(config); break;
        case OSDMenuId::GSWifiSettings: this->drawGSWifiSettingsMenu(config); break;
        case OSDMenuId::GSScreen: this->drawGSScreenMenu(config); break;
        case OSDMenuId::GSDisplayScreen: this->drawGSDisplayScreenMenu(config); break;
        case OSDMenuId::GSRefreshRate: this->drawGSRefreshRateMenu(); break;
        case OSDMenuId::GSVideoModeConfirm: this->drawGSVideoModeConfirmMenu(); break;
        case OSDMenuId::GSPostprocessing: this->drawGSPostprocessingMenu(config); break;
        case OSDMenuId::GSVRMode: this->drawGSVRModeMenu(config); break;
        case OSDMenuId::GSVRSettings: this->drawGSVRSettingsMenu(config); break;
        case OSDMenuId::GSImageStabilization: this->drawGSImageStabilizationMenu(config); break;
        case OSDMenuId::GSImageStabilizationParameters: this->drawGSImageStabilizationParametersMenu(config); break;
        case OSDMenuId::GSLensCorrection: this->drawGSLensCorrectionMenu(config); break;
        case OSDMenuId::GSLensCorrectionCoefficients: this->drawGSLensCorrectionCoefficientsMenu(config); break;
        case OSDMenuId::OSDFont: this->drawOSDFontMenu(config); break;
        case OSDMenuId::Search: this->drawConnectMenu(config); break;
        case OSDMenuId::SearchMode: this->drawSearchModeMenu(config); break;
        case OSDMenuId::SearchRun: this->drawSearchRunMenu(config); break;
        case OSDMenuId::GSTxPower: this->drawGSTxPowerMenu(config, 1); break;
        case OSDMenuId::GSTxPower2: this->drawGSTxPowerMenu(config, 2); break;
        case OSDMenuId::GSTxInterface: this->drawGSTxInterfaceMenu(config); break;
        case OSDMenuId::OpenIpcApfpvAdapter: this->drawOpenIpcApfpvAdapterMenu(); break;
        case OSDMenuId::GSApfpvInterface: this->drawGSApfpvInterfaceMenu(config); break;
        case OSDMenuId::GSTelemetry: this->drawGSTelemetryMenu(config); break;
        case OSDMenuId::GSTelemetryUart: this->drawGSTelemetryUartMenu(config); break;
        case OSDMenuId::GSHxrcBleKey: this->drawGSHxrcBleKeyMenu(config); break;
        case OSDMenuId::Image: this->drawImageSettingsMenu(config); break;
        case OSDMenuId::CameraRC: this->drawCameraRCMenu(config); break;
        case OSDMenuId::CameraStopCH: this->drawCameraStopCHMenu(config); break;
        case OSDMenuId::ImageStabilizationCH: this->drawImageStabilizationCHMenu(config); break;
        case OSDMenuId::MavlinkBaudrate: this->drawMavlinkBaudrateMenu(config); break;
        case OSDMenuId::Debug: this->drawDebugMenu(config); break;
        case OSDMenuId::Playback: this->drawPlaybackMenu(config); break;
        case OSDMenuId::PlaybackRun: this->drawPlaybackRunMenu(config); break;
        case OSDMenuId::PlaybackDelete: this->drawPlaybackDeleteMenu(config); break;
        case OSDMenuId::OpenIpcChannel: this->drawOpenIpcChannelMenu(config); break;
        case OSDMenuId::OpenIpcLink: this->drawOpenIpcLinkMenu(config); break;
        case OSDMenuId::OpenIpcKey: this->drawOpenIpcKeyMenu(false); break;
        case OSDMenuId::OpenIpcRestoreKey: this->drawOpenIpcKeyMenu(true); break;
        case OSDMenuId::OpenIpcCameraSettings: this->drawOpenIpcCameraSettingsMenu(config); break;
        case OSDMenuId::OpenIpcOsd: this->drawOpenIpcOsdMenu(config); break;
        case OSDMenuId::OpenIpcOsdElements: this->drawOpenIpcOsdElementsMenu(config); break;
        case OSDMenuId::OpenIpcOsdElement: this->drawOpenIpcOsdElementMenu(config); break;
        case OSDMenuId::OpenIpcCameraChoice: this->drawOpenIpcCameraChoiceMenu(config); break;
        case OSDMenuId::OpenIpcCameraPassword: this->drawOpenIpcCameraPasswordMenu(config); break;
        case OSDMenuId::OpenIpcCameraPicture: this->drawOpenIpcCameraPictureMenu(config); break;
        case OSDMenuId::OpenIpcCameraLink: this->drawOpenIpcCameraLinkMenu(config); break;
        case OSDMenuId::TextKeyboard: this->drawTextKeyboardMenu(config); break;
        case OSDMenuId::AnalogChannel: this->drawAnalogChannelMenu(); break;
        case OSDMenuId::AnalogPicture: this->drawAnalogPictureMenu(); break;
        case OSDMenuId::AvatarPicture: this->drawAvatarPictureMenu(); break;
        case OSDMenuId::AvatarPictureFormat: this->drawAvatarPictureFormatMenu(); break;
        case OSDMenuId::AvatarVtx: this->drawAvatarVtxMenu(); break;
        case OSDMenuId::AvatarVtxPower: this->drawAvatarVtxPowerMenu(); break;
        case OSDMenuId::AvatarUnpair: this->drawAvatarUnpairMenu(); break;
        case OSDMenuId::AvatarFormatStorage: this->drawAvatarFormatStorageMenu(); break;
        case OSDMenuId::AvatarChannel: this->drawAvatarChannelMenu(); break;
    }

    if (isImageHistogramMenu(drawn_menu_id))
    {
        gs::menu::imgui::drawImageHistogram(gs::image_histogram::copyLatest(), m_imgui_layout);
    }
}

//===================================================================================
//===================================================================================
// Rows 1-5 of the main menu: the settings of the ESP32 camera and of the link to it.
void OSDMenuController::drawMainMenuCameraItems(Ground2Air_Config_Packet& config)
{
    const auto& gs_config = s_groundstation_config;

    {
        char buf[256];
        sprintf(buf,
                "Resolution: %s##0",
                gs::menu::getResolutionSummary(config, s_isOV5640, s_isOV3660, s_isEsp32).c_str());
        if ( this->drawMenuChoiceItem( buf, 1) )
        {
            int item = gs::menu::getResolutionMenuIndex(config.camera.resolution);
            this->goToChoices( OSDMenuId::Resolution, item );
        }
    }

    {
        char buf[256];
        const bool apfpv = currentTransportKind() == gs::core::TransportKind::APFPV;
        // Once APFPV is connected, the air config is authoritative because managed-mode
        // discovery is independent of the GS raw-broadcast band filter.
        int channel = apfpv && isSelectedTransportConnected()
            ? getValidWifiChannel(config.dataChannel.wifi_channel)
            : getBandAwareWifiChannel(gs_config.wifi_channel, gs_config.wifiBand);
        if (apfpv && !isWifiChannelSupportedForApfpv(channel))
        {
            channel = DEFAULT_WIFI_CHANNEL_5_8_GHZ;
        }
        sprintf(buf, "Wifi Channel: %d##1", channel);
        if ( this->drawMenuChoiceItem( buf, 2) )
        {
            int channelIndex = getBandAwareWifiChannelMenuIndex(channel, gs_config.wifiBand, apfpv);
            this->goToChoices( OSDMenuId::WifiChannel, channelIndex);
        }
    }

    {
        char buf[256];
        const bool apfpv = currentTransportKind() == gs::core::TransportKind::APFPV;
        int i = gs::menu::getWifiRateMenuIndex(config.dataChannel.wifi_rate);
        // APFPV leaves PHY rate selection to the SoftAP driver, so fixed-rate choices
        // are intentionally unavailable until returning to RAW Broadcast transport.
        const std::string rate_summary = apfpv ? "Auto" : gs::menu::getWifiRateSummary(config);
        sprintf(buf, "Wifi Rate: %s##2", rate_summary.c_str());
        if ( apfpv ? this->drawMenuItem( buf, 3) : this->drawMenuChoiceItem( buf, 3) )
        {
            if ( !apfpv )
            {
                this->goToChoices( OSDMenuId::WifiRate, i );
            }
        }
    }

    {
        char buf[256];
        int i = gs::menu::getFecMenuIndex(config);
        sprintf(buf, "FEC: %s##3", gs::menu::getFecSummary(config).c_str());
        if ( this->drawMenuChoiceItem( buf, 4) )
        {
            this->goToChoices( OSDMenuId::FEC, i );
        }
    }

    if ( this->drawMenuItem( "Camera Settings...", 5) )
    {
        this->goForward( OSDMenuId::CameraSettings, 0 );

        if ( s_isOV5640 && config.camera.vflip )
        {
            config.camera.vflip = false;
            commitGround2AirConfig(config);
        }
    }
}

//===================================================================================
//===================================================================================
// Draws the main top-level OSD menu with connection, resolution, and settings options.
void OSDMenuController::drawMainMenu(Ground2Air_Config_Packet& config)
{
    if (gs::core::isOpenIpcTransportKind(currentTransportKind()) && s_openipcControl != nullptr)
    {
        // OpenIPC cameras have nothing of the esp32 air-unit settings: the whole menu
        // structure is OpenIPC's, sharing Search & Connect and Ground Station.
        drawOpenIpcMainMenu(config);
        return;
    }
    if (currentTransportKind() == gs::core::TransportKind::Analog)
    {
        drawAnalogMainMenu();
        return;
    }
    if (currentTransportKind() == gs::core::TransportKind::Avatar)
    {
        drawAvatarMainMenu();
        return;
    }
    {
        char buf[256];
        sprintf(buf,
                "ESP32-CAM-FPV v%s.%d %s%s##title0",
                FW_VERSION,
                PACKET_VERSION,
                s_isDual ? "D " : "",
                gs::menu::getCameraName(s_isOV5640, s_isOV3660));
        this->drawMenuTitle( buf );
    }

    {
        if ( this->drawMenuItem( "Search & Connect...", 0) )
        {
            const gs::core::TransportKind transport_kind = currentTransportKind();
            // RAW Broadcast and APFPV both expose Search as the second row, so focus
            // the action users normally enter this menu to run instead of Mode.
            const int initial_item =
                transport_kind == gs::core::TransportKind::RawBroadcast ||
                transport_kind == gs::core::TransportKind::APFPV ||
                gs::core::isOpenIpcTransportKind(transport_kind)
                    ? 1
                    : 0;
            this->goForward(OSDMenuId::Search, initial_item);
        }
    }

    // The spectrum analyzer and the channel scan have no camera to set up.
    const bool has_camera =
        currentTransportKind() != gs::core::TransportKind::Spectrum &&
        currentTransportKind() != gs::core::TransportKind::WifiChannelScan;
    if (has_camera)
    {
        this->drawMainMenuCameraItems(config);
    }

    if ( this->drawMenuItem( "Ground Station Settings...", has_camera ? 6 : 1) )
    {
        this->goForward( OSDMenuId::GSSettings, 0 );
    }

    //this->drawMenuItem( "OSD...", 5);

    drawLargeGapIfTallScreen();

    if (has_camera)
    {
        std::string line = this->formatAirStorageStatusLine(
            s_SDDetected,
            s_SDError,
            s_SDSlow,
            s_SDFreeSpaceGB16,
            s_SDTotalSpaceGB16);
        line += "##status0";
        this->drawStorageStatus(line, s_SDDetected && isStorageLow(s_SDFreeSpaceGB16, s_SDTotalSpaceGB16));
    }

    this->drawGroundStorageStatus("status1");

    if ( this->exitKeyPressed())
    {
        this->visible = false;
    }
}

//===================================================================================
//===================================================================================
// Draws the image settings sub-menu (brightness, contrast, exposure, etc.).
void OSDMenuController::drawImageSettingsMenu(Ground2Air_Config_Packet& config)
{
    this->drawMenuTitle( "Menu -> Image Settings" );

    {
        char buf[256];
        sprintf(buf, "Brightness: %d##0", config.camera.brightness);
        if ( this->drawMenuChoiceItem( buf, 0) )
        {
            this->goToChoices( OSDMenuId::Brightness, config.camera.brightness + 2 );
        }
    }

    {
        char buf[256];
        sprintf(buf, "Contrast: %d##1", config.camera.contrast);
        if ( this->drawMenuChoiceItem( buf, 1) )
        {
            this->goToChoices( OSDMenuId::Contrast, config.camera.contrast + 2 );
        }
    }

    {
        char buf[256];
        sprintf(buf, "Exposure: %d##2", config.camera.ae_level);
        if ( this->drawMenuChoiceItem( buf, 2) )
        {
            this->goToChoices( OSDMenuId::Exposure, config.camera.ae_level + 2);
        }
    }

    {
        char buf[256];
        sprintf(buf, "Saturation: %d##3", config.camera.saturation);
        if ( this->drawMenuChoiceItem( buf, 3) )
        {
            this->goToChoices( OSDMenuId::Saturation, config.camera.saturation + 2 );
        }
    }

    {
        char buf[256];
        const char* sharpnessLevels[] = {"Blur more", "Blur", "Normal", "Sharpen", "Sharpen more"};
        sprintf(buf, "Sharpness: %s##4", sharpnessLevels[clamp((int)config.camera.sharpness,-2,2)+2]);
        if ( this->drawMenuChoiceItem( buf, 4) )
        {
            this->goToChoices( OSDMenuId::Sharpness, config.camera.sharpness + 2 );
        }
    }

    if (!s_isOV5640)  // OV5640 vertical flip drops frame rate by half, so do not expose it.
    {
        if ( this->drawMenuItem( config.camera.vflip ? "Vertical Flip: Enabled##5" : "Vertical Flip: Disabled##5", 5) )
        {
            config.camera.vflip = !config.camera.vflip;
            config.camera.hmirror = config.camera.vflip;
            commitGround2AirConfig(config);
        }
    }

    if (s_isOV5640)
    {
        if ( this->drawMenuItem( config.camera.ov5640HighFPS ? "Higher FPS Modes: Enabled##5" : "Higher FPS Modes: Disabled##5", 5) )
        {
            config.camera.ov5640HighFPS = !config.camera.ov5640HighFPS;
            commitGround2AirConfig(config);
        }
    }
    else if (s_isOV3660)
    {
        // Classic ESP32 OV3660 high-FPS timing corrupts frames, so only expose
        // this setting for the ESP32-S3/C5 implementations.
        if (!s_isEsp32 && this->drawMenuItem( config.camera.ov3660HighFPS ? "Higher FPS Modes: Enabled##6" : "Higher FPS Modes: Disabled##6", 6) )
        {
            config.camera.ov3660HighFPS = !config.camera.ov3660HighFPS;
            commitGround2AirConfig(config);
        }
    }
    else
    {
        if ( this->drawMenuItem( config.camera.ov2640HighFPS ? "Higher FPS (overclock): Enabled##6" : "Higher FPS (overclock): Disabled##6", 6) )
        {
            config.camera.ov2640HighFPS = !config.camera.ov2640HighFPS;
            commitGround2AirConfig(config);
        }
    }

    if ( this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Draws the camera settings sub-menu, including the air-unit transport and RC submenus.
void OSDMenuController::drawCameraSettingsMenu(Ground2Air_Config_Packet& config)
{
    this->drawMenuTitle( "Menu -> Camera Settings" );

    {
        char buf[256];
        sprintf(buf, "Mode: %s##0", config.misc.apfpv != 0 ? "APFPV" : "RAW Broadcast");
        if ( this->drawMenuChoiceItem( buf, 0 ) )
        {
            this->goToChoices( OSDMenuId::CameraMode, config.misc.apfpv != 0 ? 1 : 0 );
        }
    }

    {
        if ( this->drawMenuItem( "Image Settings...", 1 ) )
        {
            this->goForward( OSDMenuId::Image, 0 );
        }
    }

    {
        if ( this->drawMenuItem( "Lens Correction...##lens_correction", 2) )
        {
            this->m_lens_correction_original = s_lensCorrectionState;
            this->goForward( OSDMenuId::GSLensCorrection, 0 );
        }
    }

    {
        char buf[512];
        sprintf(buf, "OSD Font: %s", s_flightOSD.currentFontName().c_str());
        strcat(buf, "##1");
        if ( this->drawMenuChoiceItem( buf, 3) )
        {
            const auto& fonts = s_OSDFontStorage->osdFontsList();
            auto it = std::find(fonts.begin(), fonts.end(), s_flightOSD.currentFontName());
            this->goToChoices( OSDMenuId::OSDFont, it != fonts.end() ? static_cast<int>(std::distance(fonts.begin(), it)) : -1 );
        }
    }


    {
        char buf[256];
        sprintf(buf, "Autostart recording: %s", config.misc.autostartRecord == 1? "On" : "Off");
        if ( this->drawMenuItem( buf, 4) )
        {
            config.misc.autostartRecord ^= 1;

        }
    }

    {
        if ( this->drawMenuItem( "RC...", 5 ) )
        {
            this->goForward( OSDMenuId::CameraRC, 0 );
        }
    }

    if ( this->exitKeyPressed())
    {
        this->goBack();
    }

}

//===================================================================================
//===================================================================================
// Draws the camera RC settings submenu.
void OSDMenuController::drawCameraRCMenu(Ground2Air_Config_Packet& config)
{
    this->drawMenuTitle( "Camera Settings -> RC" );

    {
        char buf[256];
        if ( config.misc.cameraStopChannel == 0 )
        {
            sprintf(buf, "Camera Off RC Channel: None" );
        }
        else
        {
            sprintf(buf, "Camera Off RC Channel: %d", (int)config.misc.cameraStopChannel );
        }
        if ( this->drawMenuChoiceItem( buf, 0) )
        {
            this->goToChoices( OSDMenuId::CameraStopCH, (int)config.misc.cameraStopChannel );
        }
    }

    {
        char buf[256];
        if ( config.misc.stabilizationChannel == 0 )
        {
            sprintf(buf, "Image Stabiliz. RC Ch.: None" );
        }
        else
        {
            sprintf(buf, "Image Stabiliz. RC Ch.: %d", (int)config.misc.stabilizationChannel );
        }
        if ( this->drawMenuChoiceItem( buf, 1) )
        {
            this->goToChoices(OSDMenuId::ImageStabilizationCH, (int)config.misc.stabilizationChannel);
        }
    }

    {
        char buf[256];
        sprintf(buf, "Mavlink2 to Msp RC: %s", config.misc.mavlink2mspRC == 1? "On" : "Off");
        if ( this->drawMenuItem( buf, 2) )
        {
            config.misc.mavlink2mspRC ^= 1;
        }
    }

    {
        char buf[256];
        sprintf(buf,
                "Inject Mav2 Radio Status: %s",
                config.misc.mavlinkInjectRadioStatus == 1 ? "On" : "Off");
        if (this->drawMenuItem(buf, 3))
        {
            config.misc.mavlinkInjectRadioStatus ^= 1;
        }
    }

    {
        char buf[256];
        sprintf(buf,
                "Inject Mav2 RSSI to CH16: %s",
                config.misc.mavlinkInjectRssiCh16 == 1 ? "On" : "Off");
        if (this->drawMenuItem(buf, 4))
        {
            config.misc.mavlinkInjectRssiCh16 ^= 1;
        }
    }

    {
        const uint8_t setting = config.misc.mavlinkBaudrate <= 5 ?
            config.misc.mavlinkBaudrate : 0;
        char buf[256];
        sprintf(buf, "Mavlink Port Baudrate: %u", (unsigned int)kMavlinkBaudrates[setting]);
        if (this->drawMenuChoiceItem(buf, 5))
        {
            this->goToChoices(OSDMenuId::MavlinkBaudrate, setting);
        }
    }

    if ( this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Draws the camera mode submenu backed by the air config packet APFPV flag.
void OSDMenuController::drawCameraModeMenu(Ground2Air_Config_Packet& config)
{
    this->drawMenuTitle("Camera Settings -> Mode");

    if (this->drawMenuItem("RAW Broadcast", 0))
    {
        config.misc.apfpv = 0;
        commitGround2AirConfig(config);
        this->goBack();
        return;
    }

    if (this->drawMenuItem("APFPV", 1))
    {
        config.misc.apfpv = 1;
        commitGround2AirConfig(config);
        this->goBack();
        return;
    }

    if (this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Draws the resolution selection menu.
void OSDMenuController::drawResolutionMenu(Ground2Air_Config_Packet& config)
{
    this->drawMenuTitle( "Menu -> Resolution" );

    bool saveAndExit = false;

    if ( this->drawMenuItem( gs::menu::getResolutionOptionLabel(config, s_isOV5640, s_isOV3660, s_isEsp32, 0, true), 0) )
    {
        config.camera.resolution = Resolution::VGA16;
        saveAndExit = true;
    }

    if ( this->drawMenuItem( gs::menu::getResolutionOptionLabel(config, s_isOV5640, s_isOV3660, s_isEsp32, 1, true), 1) )
    {
        config.camera.resolution = Resolution::VGA;
        saveAndExit = true;
    }


    if ( this->drawMenuItem( gs::menu::getResolutionOptionLabel(config, s_isOV5640, s_isOV3660, s_isEsp32, 2, true), 2) )
    {
        config.camera.resolution = Resolution::SVGA16;
        saveAndExit = true;
    }

    if ( this->drawMenuItem( gs::menu::getResolutionOptionLabel(config, s_isOV5640, s_isOV3660, s_isEsp32, 3, true), 3) )
    {
        config.camera.resolution = Resolution::SVGA;
        saveAndExit = true;
    }

    if (this->drawMenuItem( gs::menu::getResolutionOptionLabel(config, s_isOV5640, s_isOV3660, s_isEsp32, 4, true), 4) )
    {
        config.camera.resolution = Resolution::XGA16;
        saveAndExit = true;
    }

    if ( this->drawMenuItem( gs::menu::getResolutionOptionLabel(config, s_isOV5640, s_isOV3660, s_isEsp32, 5, true), 5) )
    {
        config.camera.resolution = Resolution::HD;
        saveAndExit = true;
    }

    if ( saveAndExit )
    {
        commitGround2AirConfig(config);
    }

    if ( saveAndExit || this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Returns true if the user pressed a back/exit key during an interactive frame. Not R and G: they start and stop a
// recording, also while the menu is open, and a key does only one thing.
// E requests a full menu close regardless of current submenu depth.
bool OSDMenuController::exitKeyPressed()
{
    if (m_draw_mode != DrawMode::Interactive)
    {
        return false;
    }

    const bool close_menu_now = ImGui::IsKeyPressed(ImGuiKey_E, false);
    if (close_menu_now)
    {
        this->m_close_menu_requested = true;
    }

    return close_menu_now ||
           ImGui::IsKeyPressed(ImGuiKey_LeftArrow) ||
           ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft, false) ||
           ImGui::IsKeyPressed(ImGuiKey_Escape) ||
           isMenuRightClickPressed();
}

//===================================================================================
//===================================================================================
// Draws the brightness selection menu.
void OSDMenuController::drawBrightnessMenu(Ground2Air_Config_Packet& config)
{
    this->drawMenuTitle( "Camera Settings -> Brightness" );

    bool saveAndExit = false;

    if ( this->drawMenuItem( "-2", 0) )
    {
        config.camera.brightness = -2;
        saveAndExit = true;
    }

    if ( this->drawMenuItem( "-1", 1) )
    {
        config.camera.brightness = -1;
        saveAndExit = true;
    }

    if ( this->drawMenuItem( "0", 2) )
    {
        config.camera.brightness = 0;
        saveAndExit = true;
    }

    if ( this->drawMenuItem( "1", 3) )
    {
        config.camera.brightness = 1;
        saveAndExit = true;
    }

    if ( this->drawMenuItem( "2", 4) )
    {
        config.camera.brightness = 2;
        saveAndExit = true;
    }

    if ( saveAndExit )
    {
        commitGround2AirConfig(config);
    }

    if ( saveAndExit || this->exitKeyPressed())
    {
        this->goBack();
    }
}


//===================================================================================
//===================================================================================
// Draws the contrast selection menu.
void OSDMenuController::drawContrastMenu(Ground2Air_Config_Packet& config)
{
    this->drawMenuTitle( "Camera Settings -> Contrast" );

    bool saveAndExit = false;

    if ( this->drawMenuItem( "-2", 0) )
    {
        config.camera.contrast = -2;
        saveAndExit = true;
    }

    if ( this->drawMenuItem( "-1", 1) )
    {
        config.camera.contrast = -1;
        saveAndExit = true;
    }

    if ( this->drawMenuItem( "0", 2) )
    {
        config.camera.contrast = 0;
        saveAndExit = true;
    }

    if ( this->drawMenuItem( "1", 3) )
    {
        config.camera.contrast = 1;
        saveAndExit = true;
    }

    if ( this->drawMenuItem( "2", 4) )
    {
        config.camera.contrast = 2;
        saveAndExit = true;
    }

    if ( saveAndExit )
    {
        commitGround2AirConfig(config);
    }

    if ( saveAndExit || this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Draws the exposure selection menu.
void OSDMenuController::drawExposureMenu(Ground2Air_Config_Packet& config)
{
    this->drawMenuTitle( "Camera Settings -> Exposure" );

    bool saveAndExit = false;

    if ( this->drawMenuItem( "-2", 0) )
    {
        config.camera.ae_level = -2;
        saveAndExit = true;
    }

    if ( this->drawMenuItem( "-1", 1) )
    {
        config.camera.ae_level = -1;
        saveAndExit = true;
    }

    if ( this->drawMenuItem( "0", 2) )
    {
        config.camera.ae_level = 0;
        saveAndExit = true;
    }

    if ( this->drawMenuItem( "1", 3) )
    {
        config.camera.ae_level = 1;
        saveAndExit = true;
    }

    if ( this->drawMenuItem( "2", 4) )
    {
        config.camera.ae_level = 2;
        saveAndExit = true;
    }

    if ( saveAndExit )
    {
        commitGround2AirConfig(config);
    }

    if ( saveAndExit || this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Draws the saturation selection menu.
void OSDMenuController::drawSaturationMenu(Ground2Air_Config_Packet& config)
{
    this->drawMenuTitle( "Camera Settings -> Saturation" );

    bool saveAndExit = false;

    if ( this->drawMenuItem( "-2", 0) )
    {
        config.camera.saturation = -2;
        saveAndExit = true;
    }

    if ( this->drawMenuItem( "-1", 1) )
    {
        config.camera.saturation = -1;
        saveAndExit = true;
    }

    if ( this->drawMenuItem( "0", 2) )
    {
        config.camera.saturation = 0;
        saveAndExit = true;
    }

    if ( this->drawMenuItem( "1", 3) )
    {
        config.camera.saturation = 1;
        saveAndExit = true;
    }

    if ( this->drawMenuItem( "2", 4) )
    {
        config.camera.saturation = 2;
        saveAndExit = true;
    }

    if ( saveAndExit )
    {
        commitGround2AirConfig(config);
    }

    if ( saveAndExit || this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Draws the sharpness selection menu.
void OSDMenuController::drawSharpnessMenu(Ground2Air_Config_Packet& config)
{
    this->drawMenuTitle( "Camera Settings -> Sharpness" );

    bool saveAndExit = false;

    if ( this->drawMenuItem( "Blur more", 0) )
    {
        config.camera.sharpness = -2;
        saveAndExit = true;
    }

    if ( this->drawMenuItem( "Blur", 1) )
    {
        config.camera.sharpness = -1;
        saveAndExit = true;
    }

    if ( this->drawMenuItem( "Normal", 2) )
    {
        config.camera.sharpness = 0;
        saveAndExit = true;
    }

    if ( this->drawMenuItem( "Sharpen", 3) )
    {
        config.camera.sharpness = 1;
        saveAndExit = true;
    }

    if ( this->drawMenuItem( "Sharpen more", 4) )
    {
        config.camera.sharpness = 2;
        saveAndExit = true;
    }

    if ( saveAndExit )
    {
        commitGround2AirConfig(config);
    }

    if ( saveAndExit || this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Draws the "Exit to Shell" confirmation menu.
void OSDMenuController::drawExitToShellMenu(Ground2Air_Config_Packet& config)
{
    this->drawMenuTitle( "Exit To Shell ?" );

    if ( this->drawMenuItem( "Exit", 0) )
    {
        s_RuntimePlatformServices->exitApp();
    }

    bool b = false;
    if ( this->drawMenuItem( "Cancel", 1) )
    {
        b= true;
    }

    if ( b || this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Draws the screen aspect ratio (letterbox) selection menu.
void OSDMenuController::drawLetterboxMenu(Ground2Air_Config_Packet& config)
{
    auto& gs_config = s_groundstation_config;
    this->drawMenuTitle( "Screen -> Letterbox" );

    bool saveAndExit = false;

    if ( this->drawMenuItem( "Stretch", 0) )
    {
        gs_config.screenAspectRatio = ScreenAspectRatio::STRETCH;
        saveAndExit = true;
    }

    if ( this->drawMenuItem( "Letterbox", 1) )
    {
        gs_config.screenAspectRatio = ScreenAspectRatio::LETTERBOX;
        saveAndExit = true;
    }

    if (s_RuntimePlatformServices == nullptr || s_RuntimePlatformServices->supportsCustomScreenAspectModes())
    {
        if ( this->drawMenuItem( "Letterbox, Screen is 5:4", 2) )
        {
            gs_config.screenAspectRatio = ScreenAspectRatio::ASPECT5X4;
            saveAndExit = true;
        }

        if ( this->drawMenuItem( "Letterbox, Screen is 4:3", 3) )
        {
            gs_config.screenAspectRatio = ScreenAspectRatio::ASPECT4X3;
            saveAndExit = true;
        }

        if ( this->drawMenuItem( "Letterbox, Screen is 16:9", 4) )
        {
            gs_config.screenAspectRatio = ScreenAspectRatio::ASPECT16X9;
            saveAndExit = true;
        }

        if ( this->drawMenuItem( "Letterbox, Screen is 16:10", 5) )
        {
            gs_config.screenAspectRatio = ScreenAspectRatio::ASPECT16X10;
            saveAndExit = true;
        }
    }

    if ( saveAndExit )
    {
        s_settingsStorage.saveGroundStationConfig();
    }

    if ( saveAndExit || this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Draws the WiFi rate selection menu.
void OSDMenuController::drawWifiRateMenu(Ground2Air_Config_Packet& config)
{
    this->drawMenuTitle( "Menu -> Wifi Rate" );

    bool saveAndExit = false;

    if ( this->drawMenuItem( "OFDM 18Mbps", 0) )
    {
        config.dataChannel.wifi_rate = WIFI_Rate::RATE_G_18M_ODFM;
        saveAndExit = true;
    }

    if ( this->drawMenuItem( "OFDM 24Mbps", 1) )
    {
        config.dataChannel.wifi_rate = WIFI_Rate::RATE_G_24M_ODFM;
        saveAndExit = true;
    }

    if ( this->drawMenuItem( "OFDM 36Mbps", 2) )
    {
        config.dataChannel.wifi_rate = WIFI_Rate::RATE_G_36M_ODFM;
        saveAndExit = true;
    }

    if ( this->drawMenuItem( "MCS2L 19.5Mbps", 3) )
    {
        config.dataChannel.wifi_rate = WIFI_Rate::RATE_N_19_5M_MCS2;
        saveAndExit = true;
    }

    if ( this->drawMenuItem( "MCS3L 26Mbps", 4) )
    {
        config.dataChannel.wifi_rate = WIFI_Rate::RATE_N_26M_MCS3;
        saveAndExit = true;
    }

    if ( this->drawMenuItem( "MCS4L 39Mbps", 5) )
    {
        config.dataChannel.wifi_rate = WIFI_Rate::RATE_N_39M_MCS4;
        saveAndExit = true;
    }

    if ( saveAndExit )
    {
        commitGround2AirConfig(config);
    }

    if ( saveAndExit || this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Draws the WiFi channel selection menu.
void OSDMenuController::drawWifiChannelMenu(Ground2Air_Config_Packet& config)
{
    auto& gs_config = s_groundstation_config;
    const bool apfpv = currentTransportKind() == gs::core::TransportKind::APFPV;
    this->drawMenuTitle( "Menu -> Wifi Channel" );

    bool bExit = false;
    int itemIndex = 0;

    for ( int i = 0; i < WIFI_CHANNELS_COUNT; i++ )
    {
        int channel = WIFI_CHANNELS_BY_INDEX[i];
        if ( !isWifiChannelAllowedByBand(channel, gs_config.wifiBand) ||
             (apfpv && !isWifiChannelSupportedForApfpv(channel)) )
        {
            continue;
        }

        char buf[32];
        formatWifiChannelLabel(buf, sizeof(buf), channel);
        if ( this->drawMenuItem( buf, itemIndex, true) )
        {
            if ( gs_config.wifi_channel != channel )
            {
                gs_config.wifi_channel = channel;
                s_settingsStorage.saveGroundStationConfig();
                s_RuntimePlatformServices->applyGroundStationWifiChannel(config);
            }
            bExit = true;
        }

        itemIndex++;
    }

    if ( bExit || this->exitKeyPressed() )
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Draws the camera stop RC channel selection menu.
void OSDMenuController::drawCameraStopCHMenu(Ground2Air_Config_Packet& config)
{
    this->drawMenuTitle( "Menu -> Camera Stop Channel" );

    bool bExit = false;

    for ( int i = 0; i <= 18; i++ )
    {
        char buf[12];
        if ( i == 0 )
        {
            sprintf(buf, "None" );
        }
        else
        {
            sprintf(buf, "%d", i );
        }
        if ( this->drawMenuItem( buf, i, true) )
        {
            config.misc.cameraStopChannel = i;
            bExit = true;
        }
    }

    if ( bExit || this->exitKeyPressed() )
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Draws the camera-owned image stabilization RC channel selection menu.
void OSDMenuController::drawImageStabilizationCHMenu(Ground2Air_Config_Packet& config)
{
    this->drawMenuTitle( "Menu -> Image Stabilization Channel" );

    bool bExit = false;

    for ( int i = 0; i <= 18; i++ )
    {
        char buf[12];
        if ( i == 0 )
        {
            sprintf(buf, "None" );
        }
        else
        {
            sprintf(buf, "%d", i );
        }
        if ( this->drawMenuItem( buf, i, true) )
        {
            config.misc.stabilizationChannel = i;
            s_imageStabilizationState.rc_channel = static_cast<uint8_t>(i);
            bExit = true;
        }
    }

    if ( bExit || this->exitKeyPressed() )
    {
        this->goBack();
    }

}

//===================================================================================
//===================================================================================
// Draws the camera MAVLink UART baudrate selection menu.
void OSDMenuController::drawMavlinkBaudrateMenu(Ground2Air_Config_Packet& config)
{
    this->drawMenuTitle("Menu -> Mavlink Port Baudrate");

    bool exit = false;
    for (int i = 0; i < static_cast<int>(sizeof(kMavlinkBaudrates) / sizeof(kMavlinkBaudrates[0])); i++)
    {
        char buf[16];
        sprintf(buf, "%u", (unsigned int)kMavlinkBaudrates[i]);
        if (this->drawMenuItem(buf, i, true))
        {
            config.misc.mavlinkBaudrate = i;
            exit = true;
        }
    }

    if (exit || this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Draws the TX power selection menu of one adapter.
void OSDMenuController::drawGSTxPowerMenu(Ground2Air_Config_Packet& config, int adapter)
{
    int& power = s_groundstation_config.txPower.of(adapter);
    this->drawMenuTitle( adapter == 1 ? "Menu -> Adapter 1 TX Power" : "Menu -> Adapter 2 TX Power" );

    bool bExit = false;

    for ( int i = 0; i <= gs::menu::kMaxTxPower - gs::menu::kMinTxPower; i++ )
    {
        char buf[12];
        sprintf(buf, "%d", i + gs::menu::kMinTxPower);
        if ( this->drawMenuItem( buf, i, true) )
        {
            if ( power != (i + gs::menu::kMinTxPower) )
            {
                power = ( i + gs::menu::kMinTxPower );
                s_settingsStorage.saveGroundStationConfig();
                s_RuntimePlatformServices->applyGroundStationTxPower(config);
            }
            bExit = true;
        }
    }

    if ( bExit || this->exitKeyPressed() )
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// The same setting as a row of the OpenIPC pages, changed with Left and Right. Returns whether the key was used: Left
// does not leave the page then.
bool OSDMenuController::drawTxPowerItem(int item_index, int adapter)
{
    int& power = s_groundstation_config.txPower.of(adapter);
    const int before = power;
    const bool adjusted = this->adjustSelectedValue(item_index, power, gs::menu::kMinTxPower, gs::menu::kMaxTxPower);
    if (power != before)
    {
        s_settingsStorage.saveGroundStationConfig();
        if (s_transport != nullptr)
        {
            applyGSTxPowerToTransport(*s_transport);
        }
    }
    char buf[48];
    snprintf(buf, sizeof(buf), "<>Adapter %d TX Power: %d##tx_power%d", adapter, power, adapter);
    this->drawMenuItem(buf, item_index);
    return adjusted;
}

//===================================================================================
//===================================================================================
// Says that the mode ignores the chosen adapter: Analog and Walksnail Avatar work with some chips only.
void OSDMenuController::drawTxAdapterNote()
{
    const std::string& chosen = s_groundstation_config.txInterface;
    if (s_transport != nullptr && !s_transport->canUseInterface(chosen))
    {
        this->drawStatus((adapterDisplayName(chosen) + " cannot be used in this mode##tx_adapter_note").c_str());
    }
}

//===================================================================================
//===================================================================================
// Draws the TX Adapter menu, the same in all modes: "auto", then each adapter with its model. Returns the chosen item, 0 =
// auto, or -1 for none.
int OSDMenuController::drawTxAdapterChoice(const std::vector<std::string>& names)
{
    this->drawMenuTitle("Menu -> TX Adapter");
    const auto models = s_transport != nullptr ? s_transport->copyInterfaceModels() : std::vector<std::string>{};
    int chosen = this->drawMenuItem("auto", 0) ? 0 : -1;
    for (size_t i = 0; i < names.size(); i++)
    {
        if (this->drawMenuItem(adapterChoiceCaption(names[i], i, models).c_str(), static_cast<int>(i) + 1))
        {
            chosen = static_cast<int>(i) + 1;
        }
    }
    return chosen;
}

//===================================================================================
//===================================================================================
// Chooses the adapter to transmit with (esp32 RAW, Avatar and Analog Wifi settings and the OpenIPC WFB-ng Link page). In
// the Avatar mode it receives as well, in the Analog mode it only receives.
void OSDMenuController::drawGSTxInterfaceMenu(Ground2Air_Config_Packet& config)
{
    auto& gs_config = s_groundstation_config;
    const auto interfaces = copyCurrentTransportInterfaces();
    std::vector<std::string> names;
    for (const std::string& interface : interfaces)
    {
        names.push_back(adapterDisplayName(interface));
    }

    const int chosen = this->drawTxAdapterChoice(names);
    this->drawTxAdapterNote();
    const bool saveAndExit = chosen >= 0;
    if ( saveAndExit )
    {
        gs_config.txInterface = chosen == 0 ? "auto" : interfaces[chosen - 1];
        applySelectedTxInterfaceToTransport();
        s_settingsStorage.saveGroundStationConfig();
    }

    if ( saveAndExit || this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Draws the APFPV interface selection menu and applies the new interface immediately.
void OSDMenuController::drawGSApfpvInterfaceMenu(Ground2Air_Config_Packet& config)
{
    auto& gs_config = s_groundstation_config;
    this->drawMenuTitle( "GS Settings -> APFPV Interface" );

    bool saveAndExit = false;
    const auto interfaces = copyCurrentTransportInterfaces();

    if ( this->drawMenuItem( "auto", 0) )
    {
        gs_config.apfpvInterface = "auto";
        saveAndExit = true;
    }

    for ( unsigned int i = 0; i < interfaces.size(); i++ )
    {
        if ( this->drawMenuItem( interfaces[i].c_str(), i+1) )
        {
            gs_config.apfpvInterface = interfaces[i];
            saveAndExit = true;
        }
    }

    if ( saveAndExit )
    {
        s_settingsStorage.saveGroundStationConfig();
        if (gs_config.transportKind == gs::core::TransportKind::APFPV)
        {
            queueSelectedTransportReconnect();
        }
    }

    if ( saveAndExit || this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Draws the telemetry link rows shared by GS Wifi Settings (esp32 modes) and Telemetry
// (OpenIPC modes): Telemetry UART, HXRC BLE Key and BLE Telemetry Share. Returns the
// next item index.
int OSDMenuController::drawTelemetryLinkItems(int item_index)
{
    auto& gs_config = s_groundstation_config;
    {
        char buf[512];
        const std::string& uart = gs_config.telemetryUart;
        const char* label =
            uart == "none" ? "None" :
            uart == "auto" ? "Auto" :
            uart.c_str();
        const std::string display = (uart == "none" || uart == "auto")
            ? std::string(label)
            : getTelemetryUartDisplayLabel(uart);
        snprintf(buf, sizeof(buf), "Telemetry UART: %s##tu0", display.c_str());
        if ( this->drawMenuChoiceItem( buf, item_index) )
        {
            // Pre-select the current item index in the submenu: 0=None, 1=Auto,
            // 2..N = available UARTs, with the saved value pre-selected when present.
            int preselect = 0;
            if ( uart == "auto" )
            {
                preselect = 1;
            }
            else if ( uart != "none" )
            {
                const auto uarts = listAvailableTelemetryUarts();
                preselect = -1; // the saved UART is not present now
                for ( size_t i = 0; i < uarts.size(); i++ )
                {
                    if ( uarts[i] == uart ) { preselect = static_cast<int>(2 + i); break; }
                }
            }
            this->goToChoices( OSDMenuId::GSTelemetryUart, preselect );
        }
        item_index++;
    }

    if ( gs_config.telemetryUart == gs::menu::kHxrcBleTelemetryUart )
    {
        char buf[64];
        snprintf(buf, sizeof(buf), "HXRC BLE Key: %d##hxk", (int)gs_config.hxrcBleKey);
        if ( this->drawMenuChoiceItem( buf, item_index) )
        {
            this->goToChoices( OSDMenuId::GSHxrcBleKey, gs_config.hxrcBleKey );
        }
        item_index++;
    }

    if ( isBleTelemetryShareSupported() )
    {
        // The GS advertises as "HXGS" for phone telemetry apps; see BleTelemetryShare.kt.
        // Off -> Read-only -> On: Read-only serves the telemetry but refuses the phone's
        // writes, On also merges the phone's MAVLink packets into the uplink.
        const char* mode_text = "Off";
        BleTelemetryShareMode next_mode = BleTelemetryShareMode::ReadOnly;
        if ( gs_config.bleTelemetryShare == BleTelemetryShareMode::ReadOnly )
        {
            mode_text = "Read-only";
            next_mode = BleTelemetryShareMode::On;
        }
        else if ( gs_config.bleTelemetryShare == BleTelemetryShareMode::On )
        {
            mode_text = "On";
            next_mode = BleTelemetryShareMode::Off;
        }
        char buf[64];
        snprintf(buf, sizeof(buf), "BLE Telemetry Share: %s##bts", mode_text);
        if ( this->drawMenuItem( buf, item_index) )
        {
            gs_config.bleTelemetryShare = next_mode;
            s_settingsStorage.saveGroundStationConfig();
            publishTelemetryLinkConfig();
        }
        item_index++;
    }

    return item_index;
}

//===================================================================================
//===================================================================================
// "12.3 KB" style byte count for the telemetry status lines.
static std::string formatTelemetryBytes(uint64_t bytes)
{
    char buf[32];
    if (bytes < 1024)
    {
        snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
    }
    else if (bytes < 1024ull * 1024ull)
    {
        snprintf(buf, sizeof(buf), "%.1f KB", static_cast<double>(bytes) / 1024.0);
    }
    else
    {
        snprintf(buf, sizeof(buf), "%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    }
    return buf;
}

//===================================================================================
//===================================================================================
// Draws the OpenIPC Telemetry page: where the camera's telemetry stream goes (GS UART,
// BLE share) and where GS telemetry (UART, HXRC, BLE share) comes from, with counters.
void OSDMenuController::drawGSTelemetryMenu(Ground2Air_Config_Packet& /*config*/)
{
    this->drawMenuTitle( "GS Settings -> Telemetry" );

    this->drawTelemetryLinkItems(0);

    drawLargeGapIfTallScreen();

    OpenIpcTelemetryCounters counters;
    std::string protocol = "-";
    if (s_openipcControl != nullptr)
    {
        counters = s_openipcControl->openIpcTelemetryCounters();
        protocol = s_openipcControl->openIpcTelemetryProtocol();
    }
    char buf[160];
    snprintf(buf, sizeof(buf), "Camera Telemetry: %s##tlm_protocol", protocol.c_str());
    this->drawStatus(buf);
    snprintf(buf, sizeof(buf), "Camera -> GS: %s##tlm_down", formatTelemetryBytes(counters.down_bytes).c_str());
    this->drawStatus(buf);
    if (counters.uplink_supported)
    {
        if (counters.up_dropped_bytes > 0)
        {
            snprintf(buf,
                     sizeof(buf),
                     "GS -> Camera: %s (%s not sent)##tlm_up",
                     formatTelemetryBytes(counters.up_bytes).c_str(),
                     formatTelemetryBytes(counters.up_dropped_bytes).c_str());
        }
        else
        {
            snprintf(buf, sizeof(buf), "GS -> Camera: %s##tlm_up", formatTelemetryBytes(counters.up_bytes).c_str());
        }
    }
    else
    {
        snprintf(buf, sizeof(buf), "GS -> Camera: not supported in this mode yet##tlm_up");
    }
    this->drawStatus(buf);

    if (this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Draws the GS-side telemetry UART selection menu (None / Auto / detected UARTs).
void OSDMenuController::drawGSTelemetryUartMenu(Ground2Air_Config_Packet& /*config*/)
{
    auto& gs_config = s_groundstation_config;
    this->drawMenuTitle( gs::core::isOpenIpcTransportKind(currentTransportKind())
        ? "Telemetry -> Telemetry UART"
        : "GS Wifi Settings -> Telemetry UART" );

    bool saveAndExit = false;
    int item_index = 0;

    if ( this->drawMenuItem( "None", item_index++, true) )
    {
        if ( gs_config.telemetryUart != "none" )
        {
            gs_config.telemetryUart = "none";
        }
        saveAndExit = true;
    }

    if ( this->drawMenuItem( "Auto", item_index++, true) )
    {
        if ( gs_config.telemetryUart != "auto" )
        {
            gs_config.telemetryUart = "auto";
        }
        saveAndExit = true;
    }

    const auto uarts = listAvailableTelemetryUarts();
    for ( size_t i = 0; i < uarts.size(); i++ )
    {
        char buf[512];
        const std::string display = getTelemetryUartDisplayLabel(uarts[i]);
        snprintf(buf, sizeof(buf), "%s##tu_dev_%zu", display.c_str(), i);
        if ( this->drawMenuItem( buf, item_index++, true) )
        {
            gs_config.telemetryUart = uarts[i];
            saveAndExit = true;
        }
    }

    if ( saveAndExit )
    {
        s_settingsStorage.saveGroundStationConfig();
        applySelectedTelemetryUart();
        publishTelemetryLinkConfig();
    }

    if ( saveAndExit || this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Draws the key selection menu of the BLE link to an hx_espnow_rc transmitter.
// The transmitter accepts the GS only when the key matches "ble_key" in its profile.
void OSDMenuController::drawGSHxrcBleKeyMenu(Ground2Air_Config_Packet& /*config*/)
{
    auto& gs_config = s_groundstation_config;
    this->drawMenuTitle( "Telemetry UART -> HXRC BLE Key" );

    bool bExit = false;

    for ( int i = 0; i <= gs::menu::kMaxHxrcBleKey; i++ )
    {
        char buf[24];
        snprintf(buf, sizeof(buf), "%d##hxk%d", i, i);
        if ( this->drawMenuItem( buf, i, true) )
        {
            if ( gs_config.hxrcBleKey != i )
            {
                gs_config.hxrcBleKey = static_cast<uint8_t>(i);
                s_settingsStorage.saveGroundStationConfig();
                publishTelemetryLinkConfig();
            }
            bExit = true;
        }
    }

    if ( bExit || this->exitKeyPressed() )
    {
        this->goBack();
    }
}


//===================================================================================
//===================================================================================
// Draws the FEC (Forward Error Correction) strength selection menu.
void OSDMenuController::drawFECMenu(Ground2Air_Config_Packet& config)
{
    this->drawMenuTitle( "Menu -> FEC" );

    bool saveAndExit = false;

    if ( this->drawMenuItem( "Weak (6/8)", 0) )
    {
        config.dataChannel.fec_codec_n = 8;
        saveAndExit = true;
    }

    if ( this->drawMenuItem( "Medium (6/10)", 1) )
    {
        config.dataChannel.fec_codec_n = 10;
        saveAndExit = true;
    }

    if ( this->drawMenuItem( "Strong (6/12)", 2) )
    {
        config.dataChannel.fec_codec_n = 12;
        saveAndExit = true;
    }

    if ( saveAndExit )
    {
        commitGround2AirConfig(config);
    }

    if ( saveAndExit || this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Draws the ground station settings menu.
void OSDMenuController::drawGSSettingsMenu(Ground2Air_Config_Packet& config)
{
    auto& gs_config = s_groundstation_config;
    this->drawMenuTitle( "Menu -> GS Settings" );

    if ( this->drawMenuItem( "Playback...", 0) )
    {
        this->goForward( OSDMenuId::Playback, 0 );
    }

    {
        char buf[256];
        sprintf(buf, "Display Settings...##1");
        if ( this->drawMenuItem( buf, 1) )
        {
            this->goForward( OSDMenuId::GSScreen, 0 );
        }
    }

    if ( this->drawMenuItem( "GS OSD...", 2) )
    {
        this->goForward( OSDMenuId::GSOSD, 0 );
    }

    int next_item_index = 3;
    // OpenIPC modes: the GS radio settings of the camera link (OpenIPC Link and Wifi
    // Settings page) and the telemetry rows take the place of the esp32 Wifi and UART page.
    if (gs::core::isOpenIpcTransportKind(currentTransportKind()))
    {
        if ( this->drawMenuItem( "Link and Wifi Settings...##openipc_link", next_item_index++) )
        {
            this->goForward( OSDMenuId::OpenIpcLink, 0 );
        }
        if ( this->drawMenuItem( "Telemetry...##gs_telemetry", next_item_index++) )
        {
            this->goForward( OSDMenuId::GSTelemetry, 0 );
        }
    }
    else
    {
        char buf[256];
        sprintf(buf, "Wifi and UART Settings...##3");
        if ( this->drawMenuItem( buf, next_item_index++) )
        {
            this->goForward( OSDMenuId::GSWifiSettings, 0 );
        }
    }

    if ( this->drawMenuItem( "Debugging...", next_item_index++) )
    {
        this->goForward( OSDMenuId::Debug, 0 );
    }

    if (s_RuntimePlatformServices->supportsGPIOKeys())
    {
        char buf[256];
        const char* const layouts[] = {"DIY VRX", "Runcam VRX", "DIY VRX 2"};
        const uint8_t layout_index = std::min<uint8_t>(gs_config.GPIOKeysLayout, 2);
        const char* layout = layouts[layout_index];
        sprintf(buf, "GPIO Keys Layout: %s##gpio_keys", layout);
        if ( this->drawMenuItem( buf, next_item_index) )
        {
            gs_config.GPIOKeysLayout = static_cast<uint8_t>((layout_index + 1) % 3);
            s_settingsStorage.saveGroundStationConfig();
            s_RuntimePlatformServices->restartGPIOButtons();
        }
        next_item_index++;
    }

    // Keep indices contiguous when GPIO controls are hidden, otherwise up/down can focus an invisible slot.
    if ( this->drawMenuItem( "Exit To Shell##exit_shell", next_item_index) )
    {
        this->goForward( OSDMenuId::ExitToShell, 0 );
    }

    drawLargeGapIfTallScreen();

    {
        char buf[256];
        sprintf(buf,
                "IP: %s##status_ip",
                s_RuntimePlatformServices->getSystemIPv4().c_str());
        this->drawStatus( buf );
        // The ESP32 air unit knows this ground station by its ID; an analog camera knows none, and an Avatar VTX
        // that of the goggles.
        if (currentTransportKind() != gs::core::TransportKind::Analog &&
            currentTransportKind() != gs::core::TransportKind::Avatar)
        {
            sprintf(buf, "GS ID: 0x%04X##status_id", s_runtimeCore.gs_device_id);
            this->drawStatus( buf );
        }
    }

    if ( this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Draws ground station OSD visibility settings.
void OSDMenuController::drawGSOSDMenu(Ground2Air_Config_Packet& /*config*/)
{
    auto& gs_config = s_groundstation_config;
    this->drawMenuTitle( "GS Settings -> GS OSD" );

    char buf[256];
    snprintf(buf,
             sizeof(buf),
             "Top Status line: %s##top_status_line",
             gs_config.osdTopStatusLine ? "On" : "Off");
    if ( this->drawMenuItem( buf, 0) )
    {
        gs_config.osdTopStatusLine = !gs_config.osdTopStatusLine;
        s_settingsStorage.saveGroundStationConfig();
    }

    snprintf(buf,
             sizeof(buf),
             "Video Link Quality Gauge: %s##video_lq_gauge",
             gs_config.osdVideoLqGauge ? "On" : "Off");
    if ( this->drawMenuItem( buf, 1) )
    {
        gs_config.osdVideoLqGauge = !gs_config.osdVideoLqGauge;
        s_settingsStorage.saveGroundStationConfig();
    }

    snprintf(buf,
             sizeof(buf),
             "RC Link Quality Gauge: %s##rc_lq_gauge",
             gs_config.osdRcLqGauge ? "On" : "Off");
    if ( this->drawMenuItem( buf, 2) )
    {
        gs_config.osdRcLqGauge = !gs_config.osdRcLqGauge;
        s_settingsStorage.saveGroundStationConfig();
    }

    bool adjust_handled = false;
    if (m_draw_mode == DrawMode::Interactive && selectedItem == 3 && !keyHandled)
    {
        if (isMenuAdjustIncreasePressed())
        {
            gs_config.osdMargin = static_cast<uint8_t>(std::min<int>(32, gs_config.osdMargin + 1));
            s_settingsStorage.saveGroundStationConfig();
            keyHandled = true;
            adjust_handled = true;
        }
        else if (isMenuAdjustDecreasePressed())
        {
            gs_config.osdMargin = static_cast<uint8_t>(std::max<int>(0, gs_config.osdMargin - 1));
            s_settingsStorage.saveGroundStationConfig();
            keyHandled = true;
            adjust_handled = true;
        }
    }
    snprintf(buf, sizeof(buf), "<>Margin: %u##osd_margin", static_cast<unsigned>(gs_config.osdMargin));
    this->drawMenuItem(buf, 3);

    if (!adjust_handled && this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Draws the ground station display settings menu.
void OSDMenuController::drawGSScreenMenu(Ground2Air_Config_Packet& config)
{
    (void)config;
    this->drawMenuTitle( "Menu -> GS Display" );

    int next_screen_item_index = 0;
    if ( this->drawMenuItem( "Screen...##screen", next_screen_item_index++) )
    {
        this->goForward( OSDMenuId::GSDisplayScreen, 0 );
        return;
    }

    // Postprocessing (deblocking, dithering) applies to ESP32 JPEG video only: OpenIPC
    // and Avatar H.264/H.265 video and analog video get lens correction and stabilization only,
    // so hide the entry.
    if (!gs::core::isOpenIpcTransportKind(currentTransportKind()) &&
        currentTransportKind() != gs::core::TransportKind::Analog &&
        currentTransportKind() != gs::core::TransportKind::Avatar)
    {
        if ( this->drawMenuItem( "Postprocessing...##postprocessing", next_screen_item_index) )
        {
            this->goForward( OSDMenuId::GSPostprocessing, 0 );
            return;
        }
        next_screen_item_index++;
    }

#ifndef GS_HEADSET
    {
        char buf[256];
        sprintf(buf, "VR Mode...##vr_mode");
        if ( this->drawMenuItem( buf, next_screen_item_index) )
        {
            this->goForward( OSDMenuId::GSVRMode, 0 );
            return;
        }
        next_screen_item_index++;
    }
#else
    if ( this->drawMenuItem( "VR Settings...##vr_settings", next_screen_item_index++) )
    {
        this->goForward( OSDMenuId::GSVRSettings, 0 );
        return;
    }
#endif

    if ( this->drawMenuItem( "Image Stabilization...##image_stabilization", next_screen_item_index++) )
    {
        this->m_image_stabilization_draft = s_imageStabilizationState;
        this->m_image_stabilization_original = s_imageStabilizationState;
        this->m_image_stabilization_draft_active = true;
        this->resetImageStabilizationStepMultiplier();
        this->goForward( OSDMenuId::GSImageStabilization, 0 );
        return;
    }

    if (this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Refresh rates the display offers in the size of a mode, ascending.
static std::vector<int> refreshRatesOf(const std::vector<DisplayVideoMode>& modes, const DisplayVideoMode& size)
{
    std::vector<int> rates;
    for (const DisplayVideoMode& mode : modes)
    {
        if (mode.width == size.width && mode.height == size.height)
        {
            rates.push_back(mode.refresh_hz);
        }
    }
    std::sort(rates.begin(), rates.end());
    return rates;
}

//===================================================================================
//===================================================================================
// Name of a refresh rate setting that is one of the Autos.
static const char* autoRefreshLabel(int setting_hz)
{
    return setting_hz == gs::display::kRefreshAutoEvenMotion ? "Auto / Even motion" : "Auto / Min latency";
}

//===================================================================================
//===================================================================================
// Draws the output screen settings: video mode (Linux GS only), how the picture fits the
// screen, display refresh rate (headsets, and Linux GS displays with several rates), its orientation
// and presentation, and the display mode in use.
void OSDMenuController::drawGSDisplayScreenMenu(Ground2Air_Config_Packet& config)
{
    (void)config;
    auto& gs_config = s_groundstation_config;
    this->drawMenuTitle( "GS Display -> Screen" );

    int next_screen_item_index = 0;
    // Not empty where the display can switch while the GS runs (Radxa, Raspberry Pi 4).
    const std::vector<DisplayVideoMode> video_modes = s_RuntimePlatformServices != nullptr
        ? s_RuntimePlatformServices->getVideoModes()
        : std::vector<DisplayVideoMode>();
    const DisplayVideoMode active_mode = video_modes.empty()
        ? DisplayVideoMode()
        : s_RuntimePlatformServices->getActiveVideoMode();
    if (!video_modes.empty())
    {
        const bool full_hd = active_mode.height != 1080;
        const int other = gs::display::pickDisplayMode(video_modes,
                                                       full_hd ? 1920 : 1280,
                                                       full_hd ? 1080 : 720,
                                                       gs_config.videoModeRefreshHz);
        char buf[256];
        snprintf(buf, sizeof(buf), "Video Mode: %dx%d%s##video_mode",
                 active_mode.width, active_mode.height, other < 0 ? " (the only one)" : "");
        if ( this->drawMenuItem( buf, next_screen_item_index++) && other >= 0 )
        {
            DisplayVideoMode wanted = video_modes[static_cast<size_t>(other)];
            wanted.refresh_hz = gs::display::isAutoRefresh(gs_config.videoModeRefreshHz) ? gs_config.videoModeRefreshHz : wanted.refresh_hz;
            this->startVideoModeTest(wanted, gs_config.videoModeRefreshHz);
            return;
        }
    }
    else if (s_RuntimePlatformServices != nullptr && s_RuntimePlatformServices->supportsVideoModeSelection())
    {
        if (m_start_video_mode_width == 0)
        {
            m_start_video_mode_width = gs_config.videoModeWidth;
            m_start_video_mode_height = gs_config.videoModeHeight;
        }
        char buf[256];
        sprintf(buf, "Video Mode: %dx%d##video_mode", gs_config.videoModeWidth, gs_config.videoModeHeight);
        if ( this->drawMenuItem( buf, next_screen_item_index++) )
        {
            const bool full_hd = gs_config.videoModeHeight != 1080;
            gs_config.videoModeWidth = full_hd ? 1920 : 1280;
            gs_config.videoModeHeight = full_hd ? 1080 : 720;
            s_settingsStorage.saveGroundStationConfig();
        }
    }

    {
        char buf[256];
        sprintf(buf, "Letterbox: %s##1", getVisibleScreenAspectLabel(gs_config.screenAspectRatio));
        if ( this->drawMenuChoiceItem( buf, next_screen_item_index++) )
        {
            this->goToChoices( OSDMenuId::Letterbox, getVisibleScreenAspectSelection(gs_config.screenAspectRatio) );
            return;
        }
    }

    const int zoom_item_index = next_screen_item_index++;
    bool zoom_handled = false;
    {
        const bool zoom_focused = (this->selectedItem == zoom_item_index);
        if (m_draw_mode == DrawMode::Interactive && zoom_focused && !this->keyHandled)
        {
            if (isMenuAdjustIncreasePressed())
            {
                gs_config.screenZoom = std::roundf(std::clamp(gs_config.screenZoom + kScreenZoomStep, 0.5f, 1.5f) * kScreenZoomStepScale) / kScreenZoomStepScale;
                s_settingsStorage.saveGroundStationConfig();
                this->keyHandled = true;
                zoom_handled = true;
            }
            else if (isMenuAdjustDecreasePressed())
            {
                gs_config.screenZoom = std::roundf(std::clamp(gs_config.screenZoom - kScreenZoomStep, 0.5f, 1.5f) * kScreenZoomStepScale) / kScreenZoomStepScale;
                s_settingsStorage.saveGroundStationConfig();
                this->keyHandled = true;
                zoom_handled = true;
            }
        }
        char buf[256];
        sprintf(buf, "<>Zoom: %d%%##5", static_cast<int>(std::roundf(gs_config.screenZoom * 100.0f)));
        this->drawMenuItem( buf, zoom_item_index);
    }

    if (std::count_if(video_modes.begin(), video_modes.end(), [&active_mode](const DisplayVideoMode& mode)
        {
            return mode.width == active_mode.width && mode.height == active_mode.height;
        }) > 1)
    {
        char buf[256];
        const bool automatic = gs::display::isAutoRefresh(gs_config.videoModeRefreshHz);
        if (automatic)
        {
            snprintf(buf, sizeof(buf), "Refresh rate: %s##video_refresh", autoRefreshLabel(gs_config.videoModeRefreshHz));
        }
        else
        {
            snprintf(buf, sizeof(buf), "Refresh rate: %d Hz##video_refresh", active_mode.refresh_hz);
        }
        if ( this->drawMenuChoiceItem( buf, next_screen_item_index++) )
        {
            const std::vector<int> rates = refreshRatesOf(video_modes, active_mode);
            // The Autos come after the rates.
            const auto rate = std::find(rates.begin(), rates.end(), active_mode.refresh_hz);
            const int min_latency = static_cast<int>(rates.size());
            const int current = !automatic ? static_cast<int>(rate - rates.begin())
                              : gs_config.videoModeRefreshHz == gs::display::kRefreshAutoEvenMotion ? min_latency + 1 : min_latency;
            this->goToChoices( OSDMenuId::GSRefreshRate, current );
            return;
        }
    }

    bool refresh_handled = false;
#if defined(GS_HEADSET)
    // Shown only when the headset runtime publishes more than one display refresh rate
    // (Oculus Go: 60 / 72 Hz, Quest 2: 60 / 72 / 80 / 90 / 120 Hz). Left/Right step through
    // the rates and the two Autos, which come after them; Enter cycles them.
    [[maybe_unused]] bool refresh_focused = false;
    {
        float rates[HeadsetDisplayInfo::kMaxRefreshRates] = {};
        const int rate_count = std::min(s_headsetDisplayInfo.refreshRateCount.load(std::memory_order_acquire),
                                        HeadsetDisplayInfo::kMaxRefreshRates);
        for (int i = 0; i < rate_count; i++)
        {
            rates[i] = s_headsetDisplayInfo.refreshRatesHz[i].load(std::memory_order_relaxed);
        }
        if (rate_count > 1)
        {
            // The saved rate may not be one this headset offers; show the nearest.
            const int min_latency = rate_count;
            const int even_motion = rate_count + 1;
            int current = gs_config.screenVrRefreshHz == gs::display::kRefreshAutoMinLatency ? min_latency
                        : gs_config.screenVrRefreshHz == gs::display::kRefreshAutoEvenMotion ? even_motion : 0;
            for (int i = 1; i < rate_count && current < rate_count; i++)
            {
                if (std::fabs(rates[i] - gs_config.screenVrRefreshHz) < std::fabs(rates[current] - gs_config.screenVrRefreshHz))
                {
                    current = i;
                }
            }
            int selected = current;
            const int item = next_screen_item_index++;
            refresh_focused = (this->selectedItem == item);
            if (m_draw_mode == DrawMode::Interactive && refresh_focused && !this->keyHandled)
            {
                if (isMenuAdjustIncreasePressed())
                {
                    selected = std::min(current + 1, even_motion);
                    this->keyHandled = true;
                    refresh_handled = true;
                }
                else if (isMenuAdjustDecreasePressed())
                {
                    selected = std::max(current - 1, 0);
                    this->keyHandled = true;
                    refresh_handled = true;
                }
            }
            char buf[256];
            const auto rateOf = [&](int index)
            {
                return index == min_latency ? gs::display::kRefreshAutoMinLatency
                     : index == even_motion ? gs::display::kRefreshAutoEvenMotion : static_cast<int>(std::lround(rates[index]));
            };
            if (selected >= rate_count)
            {
                snprintf(buf, sizeof(buf), "<>Refresh rate: %s##vr_refresh", autoRefreshLabel(rateOf(selected)));
            }
            else
            {
                snprintf(buf, sizeof(buf), "<>Refresh rate: %d Hz##vr_refresh", rateOf(selected));
            }
            if ( this->drawMenuItem( buf, item) )
            {
                selected = (current + 1) % (even_motion + 1);
            }
            const int selected_hz = rateOf(selected);
            if (selected_hz != gs_config.screenVrRefreshHz)
            {
                gs_config.screenVrRefreshHz = selected_hz;
                s_settingsStorage.saveGroundStationConfig();
            }
        }
    }
#endif

    {
        char buf[256];
        sprintf(buf, "Image Flip: %s##4", gs_config.imageFlip ? "ON" : "OFF");
        if ( this->drawMenuItem( buf, next_screen_item_index++) )
        {
            gs_config.imageFlip = !gs_config.imageFlip;
            s_settingsStorage.saveGroundStationConfig();
        }
    }

    {
        char buf[256];
        sprintf(buf, "OSD Flip: %s##6", gs_config.osdFlip ? "ON" : "OFF");
        if ( this->drawMenuItem( buf, next_screen_item_index++) )
        {
            gs_config.osdFlip = !gs_config.osdFlip;
            s_settingsStorage.saveGroundStationConfig();
        }
    }

#ifndef GS_HEADSET
    {
        char buf[256];
        sprintf(buf, "Vertical Sync: %s##3", gs_config.vsync ? "Enabled" :"Disabled");
        if ( this->drawMenuItem( buf, next_screen_item_index++) )
        {
            gs_config.vsync = !gs_config.vsync;
            s_RuntimePlatformServices->setVsync(gs_config.vsync);
            s_settingsStorage.saveGroundStationConfig();
        }
    }
#endif

    if (s_RuntimePlatformServices != nullptr)
    {
        const std::string display_mode = s_RuntimePlatformServices->getDisplayModeSummary();
        if (!display_mode.empty())
        {
            drawLargeGapIfTallScreen();
            char buf[256];
            sprintf(buf, "Display: %s##status_display_mode", display_mode.c_str());
            this->drawStatus( buf );
        }
        if (video_modes.empty() && s_RuntimePlatformServices->supportsVideoModeSelection() &&
            (gs_config.videoModeWidth != m_start_video_mode_width ||
             gs_config.videoModeHeight != m_start_video_mode_height))
        {
            this->drawStatus( "Video Mode applies on next restart##status_video_mode_restart" );
        }
    }

#if defined(GS_HEADSET_PASSTHROUGH)
    // Measured on the Go: 72 Hz shows video ~5 ms sooner than 60 Hz (shorter display
    // pipeline), but 30 fps video no longer divides the refresh rate, so its frames
    // are shown for 2 and 3 refreshes in turn. Quest 2 at 30 fps (median/p95 last
    // packet -> display): 72 Hz 26/32 ms, 90 Hz 23/28 ms, 120 Hz 20/24 ms; 90 and
    // 120 Hz divide 30 fps evenly. The Go menu shows no hint; its guide explains the
    // choice.
    if (refresh_focused)
    {
        drawLargeGapIfTallScreen();
        this->drawStatus("Higher rate: lower latency, video may judder##vr_refresh_hint");
    }
#endif

    if (!zoom_handled && !refresh_handled && this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Draws the refresh rates of the display in the current size (Linux GS), and the two Autos. A choice is switched to at once
// and has to be confirmed, except the Autos and the rate in use.
void OSDMenuController::drawGSRefreshRateMenu()
{
    this->drawMenuTitle( "Screen -> Refresh rate" );

    const DisplayVideoMode active_mode = s_RuntimePlatformServices->getActiveVideoMode();
    int item = 0;
    for (const int rate : refreshRatesOf(s_RuntimePlatformServices->getVideoModes(), active_mode))
    {
        char buf[64];
        snprintf(buf, sizeof(buf), "%d Hz##refresh_%d", rate, rate);
        if ( this->drawMenuItem( buf, item++) )
        {
            // Keep and Go back lead to the Screen page, not to this one.
            this->goBack();
            const DisplayVideoMode wanted = {active_mode.width, active_mode.height, rate};
            if (rate != active_mode.refresh_hz)
            {
                this->startVideoModeTest(wanted, rate);
            }
            else if (s_groundstation_config.videoModeRefreshHz != rate)
            {
                s_RuntimePlatformServices->requestVideoMode(wanted);
                s_groundstation_config.videoModeRefreshHz = rate;
                s_settingsStorage.saveGroundStationConfig();
            }
            return;
        }
    }
    for (const int setting : {gs::display::kRefreshAutoMinLatency, gs::display::kRefreshAutoEvenMotion})
    {
        char buf[64];
        snprintf(buf, sizeof(buf), "%s##refresh_auto_%d", autoRefreshLabel(setting), setting);
        if ( this->drawMenuItem( buf, item++) )
        {
            this->goBack();
            if (s_groundstation_config.videoModeRefreshHz != setting)
            {
                s_RuntimePlatformServices->requestVideoMode({active_mode.width, active_mode.height, setting});
                s_groundstation_config.videoModeRefreshHz = setting;
                s_settingsStorage.saveGroundStationConfig();
            }
            return;
        }
    }

    if (this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Switches the display to a mode for a trial and asks whether to keep it.
// refresh_setting_hz is saved as the refresh rate setting with it.
void OSDMenuController::startVideoModeTest(const DisplayVideoMode& mode, int refresh_setting_hz)
{
    m_video_mode_test = true;
    m_video_mode_wanted = mode;
    m_video_mode_previous = s_RuntimePlatformServices->getActiveVideoMode();
    if (gs::display::isAutoRefresh(s_groundstation_config.videoModeRefreshHz))
    {
        m_video_mode_previous.refresh_hz = s_groundstation_config.videoModeRefreshHz;
    }
    m_video_mode_refresh_setting_hz = refresh_setting_hz;
    m_video_mode_deadline = {};
    s_RuntimePlatformServices->requestVideoMode(mode);
    // "Go back" is selected: a key pressed on a dark screen must not keep the mode.
    this->goForward( OSDMenuId::GSVideoModeConfirm, 1 );
}

//===================================================================================
//===================================================================================
// Returns to the previous mode at the end of the trial, also when the menu was closed or
// left meanwhile. Called every frame.
void OSDMenuController::updateVideoModeTest()
{
    if (!m_video_mode_test || s_RuntimePlatformServices->isVideoModeChangePending())
    {
        return;
    }
    if (m_video_mode_deadline == Clock::time_point{})
    {
        // The switch itself blocks the frame, so the time starts after it.
        m_video_mode_deadline = Clock::now() + kVideoModeTestTime;
        // Refused: nothing to return from. The page says so.
        DisplayVideoMode active = s_RuntimePlatformServices->getActiveVideoMode();
        active.refresh_hz = gs::display::isAutoRefresh(m_video_mode_wanted.refresh_hz) ? m_video_mode_wanted.refresh_hz : active.refresh_hz;
        m_video_mode_test = active == m_video_mode_wanted;
    }
    else if (Clock::now() >= m_video_mode_deadline)
    {
        this->revertVideoMode();
    }
}

//===================================================================================
//===================================================================================
// Ends the trial and switches the display back.
void OSDMenuController::revertVideoMode()
{
    m_video_mode_test = false;
    s_RuntimePlatformServices->requestVideoMode(m_video_mode_previous);
    if (this->menuId == OSDMenuId::GSVideoModeConfirm)
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// "1280x720 60 Hz", or only the size when the refresh rate is on Auto.
static std::string describeVideoMode(const DisplayVideoMode& mode)
{
    const std::string size = std::to_string(mode.width) + "x" + std::to_string(mode.height);
    return gs::display::isAutoRefresh(mode.refresh_hz) ? size : size + " " + std::to_string(mode.refresh_hz) + " Hz";
}

//===================================================================================
//===================================================================================
// Draws the question whether to keep the mode the display was just switched to.
void OSDMenuController::drawGSVideoModeConfirmMenu()
{
    this->drawMenuTitle( "Keep this video mode ?" );
    char buf[128];

    if (s_RuntimePlatformServices->isVideoModeChangePending())
    {
        this->drawStatus( "Switching...##video_mode_switching" );
        return;
    }

    if (!m_video_mode_test)
    {
        const bool leave = this->drawMenuItem( "Back##video_mode_back", 0);
        this->drawLargeGapIfTallScreen();
        snprintf(buf, sizeof(buf), "The display refused %s##video_mode_refused", describeVideoMode(m_video_mode_wanted).c_str());
        this->drawStatusError( buf );
        if (leave || this->exitKeyPressed())
        {
            this->goBack();
        }
        return;
    }

    if ( this->drawMenuItem( "Keep##video_mode_keep", 0) )
    {
        m_video_mode_test = false;
        s_groundstation_config.videoModeWidth = m_video_mode_wanted.width;
        s_groundstation_config.videoModeHeight = m_video_mode_wanted.height;
        s_groundstation_config.videoModeRefreshHz = m_video_mode_refresh_setting_hz;
        s_settingsStorage.saveGroundStationConfig();
        this->goBack();
        return;
    }
    const bool revert = this->drawMenuItem( "Go back##video_mode_revert", 1);

    this->drawLargeGapIfTallScreen();
    snprintf(buf, sizeof(buf), "%s##video_mode_tested", describeVideoMode(m_video_mode_wanted).c_str());
    this->drawStatus( buf );
    const auto left = std::chrono::duration_cast<std::chrono::seconds>(m_video_mode_deadline - Clock::now()).count();
    snprintf(buf, sizeof(buf), "Goes back by itself in %d s##video_mode_time_left", std::max(0, static_cast<int>(left) + 1));
    this->drawStatus( buf );

    if (revert || this->exitKeyPressed())
    {
        this->revertVideoMode();
    }
}

//===================================================================================
//===================================================================================
// Draws GS video postprocessing controls (ESP32 JPEG video only: GS Display hides the
// entry in OpenIPC modes, whose decoder video gets lens correction and stabilization only).
void OSDMenuController::drawGSPostprocessingMenu(Ground2Air_Config_Packet& config)
{
    (void)config;
    this->drawMenuTitle( "GS Screen -> Postprocessing" );
    int item_index = 0;

    const char* level_names[] = { "OFF", "LOW", "MED", "HIGH" };
    const auto next_level = [](uint8_t level)
    {
        return static_cast<uint8_t>((level + 1) % 4);
    };

#ifndef GS_HEADSET
    if (s_RuntimePlatformServices != nullptr &&
        s_RuntimePlatformServices->supportsPipelineModeSelection())
    {
        const bool is_rgb565 = s_postprocessingState.pipeline_mode == PostprocessingState::PipelineMode::RGB565;
        char buf[256];
        sprintf(buf,
                "Pipeline: %s##pipeline_mode",
                is_rgb565 ? "RGB565 (faster)" : "RGB888 (quality)");
        if ( this->drawMenuItem( buf, item_index++) )
        {
            s_postprocessingState.pipeline_mode = is_rgb565
                ? PostprocessingState::PipelineMode::RGB888
                : PostprocessingState::PipelineMode::RGB565;
            s_settingsStorage.saveGroundStationConfig();
        }
    }
#endif

    {
        char buf[256];
        sprintf(buf,
                "JPEG Deblocking: %s##jpeg_deblocking",
                s_postprocessingState.jpeg_deblocking_enabled ? "ON" : "OFF");
        if ( this->drawMenuItem( buf, item_index++) )
        {
            s_postprocessingState.jpeg_deblocking_enabled =
                !s_postprocessingState.jpeg_deblocking_enabled;
            s_settingsStorage.saveGroundStationConfig();
        }
    }

    if (s_RuntimePlatformServices != nullptr &&
        s_RuntimePlatformServices->supportsCpuPostprocessing())
    {
        char buf[256];
        const char* location_names[] = { "GPU", "CPU" };
        const uint8_t location = std::min<uint8_t>(s_postprocessingState.postprocessing_location, 1);
        sprintf(buf, "Postprocessing on: %s##postprocessing_location", location_names[location]);
        if ( this->drawMenuItem( buf, item_index++) )
        {
            s_postprocessingState.postprocessing_location = static_cast<uint8_t>((location + 1) % 2);
            s_settingsStorage.saveGroundStationConfig();
        }
    }

    {
        char buf[256];
        const uint8_t level = std::min<uint8_t>(s_postprocessingState.adaptive_dithering_level, 3);
        sprintf(buf, "Adaptive dithering: %s##adaptive_dithering", level_names[level]);
        if ( this->drawMenuItem( buf, item_index++) )
        {
            s_postprocessingState.adaptive_dithering_level = next_level(level);
            s_settingsStorage.saveGroundStationConfig();
        }
    }

    if ( this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Draws the VR mode submenu with the VR toggle and separation adjustment.
void OSDMenuController::drawGSVRModeMenu(Ground2Air_Config_Packet& config)
{
    (void)config;
    auto& gs_config = s_groundstation_config;
    this->drawMenuTitle( "Menu -> GS Screen -> VR Mode" );

    {
        char buf[256];
        sprintf(buf, "VR Mode: %s##2", gs_config.vrMode ? "ON" : "OFF");
        if ( this->drawMenuItem( buf, 0) )
        {
            gs_config.vrMode = !gs_config.vrMode;
            s_settingsStorage.saveGroundStationConfig();
        }
    }

    bool vr_separation_handled = false;
    {
        const bool vr_sep_focused = (this->selectedItem == 1);
        if (m_draw_mode == DrawMode::Interactive && vr_sep_focused && !this->keyHandled)
        {
            if (isMenuAdjustIncreasePressed())
            {
                gs_config.screenVrSeparation = std::roundf(std::clamp(gs_config.screenVrSeparation + kScreenVrSeparationStep, kScreenVrSeparationMin, kScreenVrSeparationMax) * kScreenVrSeparationStepScale) / kScreenVrSeparationStepScale;
                s_settingsStorage.saveGroundStationConfig();
                this->keyHandled = true;
                vr_separation_handled = true;
            }
            else if (isMenuAdjustDecreasePressed())
            {
                gs_config.screenVrSeparation = std::roundf(std::clamp(gs_config.screenVrSeparation - kScreenVrSeparationStep, kScreenVrSeparationMin, kScreenVrSeparationMax) * kScreenVrSeparationStepScale) / kScreenVrSeparationStepScale;
                s_settingsStorage.saveGroundStationConfig();
                this->keyHandled = true;
                vr_separation_handled = true;
            }
        }
        char buf[256];
        sprintf(buf, "<>Stereo Separation: %+d%%##6", static_cast<int>(std::roundf(gs_config.screenVrSeparation * kScreenVrSeparationDisplayScale)));
        this->drawMenuItem( buf, 1);
    }

    if (!vr_separation_handled && this->exitKeyPressed())
    {
        this->goBack();
    }
}

#if defined(GS_HEADSET)
//===================================================================================
//===================================================================================
// Estimates how many per-eye display pixels the headset virtual screen covers, from the
// display density published by the headset runtime and the current VR settings.
// Display pixels are assumed evenly spread in view-tangent space over the eye's field of
// view (lens distortion is ignored), so the result is an estimate, not an exact count.
// Flat: a kHeadsetScreenWidthM x kHeadsetScreenHeightM quad at `distance`.
// Curved: a cylinder of radius `distance` whose arc spans the curvature angle; its height
// keeps the quad aspect ratio. Tilt foreshortens the vertical span. Spans larger than the
// field of view are clipped to it. Returns false until the runtime has published.
static bool estimateHeadsetScreenPixels(const TGroundstationConfig& gs_config, bool curved, int& out_width, int& out_height)
{
    const float pixels_per_tan = s_headsetDisplayInfo.pixelsPerTan.load(std::memory_order_relaxed);
    const float fov_tan_x = s_headsetDisplayInfo.fovTanX.load(std::memory_order_relaxed);
    const float fov_tan_y = s_headsetDisplayInfo.fovTanY.load(std::memory_order_relaxed);
    if (pixels_per_tan <= 0.0f || fov_tan_x <= 0.0f || fov_tan_y <= 0.0f)
    {
        return false;
    }

    constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;
    const float distance = std::clamp(gs_config.screenVrDistance, kScreenVrDistanceMin, kScreenVrDistanceMax);
    const float tilt_rad = std::clamp(gs_config.screenVrTiltDeg, kScreenVrTiltMinDeg, kScreenVrTiltMaxDeg) * kDegToRad;

    float tan_width = 0.0f;
    float half_height_m = 0.0f;
    if (curved)
    {
        const float arc_rad = std::clamp(gs_config.screenVrCurvatureAngleDeg, kScreenVrCurvatureMinDeg, kScreenVrCurvatureMaxDeg) * kDegToRad;
        tan_width = 2.0f * std::tan(0.5f * arc_rad);
        half_height_m = 0.5f * distance * arc_rad * (kHeadsetScreenHeightM / kHeadsetScreenWidthM);
    }
    else
    {
        tan_width = kHeadsetScreenWidthM / distance;
        half_height_m = 0.5f * kHeadsetScreenHeightM;
    }

    // Tilted about its horizontal centre line, the top/bottom edges sit at height
    // h*cos(t) and depth distance -/+ h*sin(t).
    const float edge_y = half_height_m * std::cos(tilt_rad);
    const float edge_z = half_height_m * std::sin(tilt_rad);
    const float tan_height = edge_y / (distance - edge_z) + edge_y / (distance + edge_z);

    out_width = static_cast<int>(std::lround(std::min(tan_width, fov_tan_x) * pixels_per_tan));
    out_height = static_cast<int>(std::lround(std::min(tan_height, fov_tan_y) * pixels_per_tan));
    return true;
}
#endif

//===================================================================================
//===================================================================================
// Draws the headset VR settings submenu: screen shape/curvature (curved-capable
// runtimes), distance, tilt, passthrough (passthrough-capable runtimes) and a gray
// estimate of the display pixels the screen covers.
void OSDMenuController::drawGSVRSettingsMenu(Ground2Air_Config_Packet& config)
{
    (void)config;
    auto& gs_config = s_groundstation_config;
    this->drawMenuTitle( "Menu -> GS Display -> VR Settings" );

    bool adjust_handled = false;
    // Items are numbered as they are drawn because some are compiled out per headset.
    int next_item = 0;

#if defined(GS_HEADSET_CURVED_SCREEN)
    // Only runtimes with a curved (cylinder) layer define GS_HEADSET_CURVED_SCREEN
    // (Quest via XR_KHR_composition_layer_cylinder, Oculus Go via the VrApi cylinder
    // layer). Elsewhere the shape item is hidden and a saved "Curved" is ignored.
    const bool curved = gs_config.screenVrCurved;
    {
        char buf[256];
        sprintf(buf, "Screen shape: %s##vr_shape", gs_config.screenVrCurved ? "Curved" : "Flat");
        if ( this->drawMenuItem( buf, next_item++) )
        {
            gs_config.screenVrCurved = !gs_config.screenVrCurved;
            s_settingsStorage.saveGroundStationConfig();
        }
    }
#else
    const bool curved = false;
#endif

    if (curved)
    {
        const int item = next_item++;
        const bool focused = (this->selectedItem == item);
        if (m_draw_mode == DrawMode::Interactive && focused && !this->keyHandled)
        {
            if (isMenuAdjustIncreasePressed())
            {
                gs_config.screenVrCurvatureAngleDeg = std::clamp(gs_config.screenVrCurvatureAngleDeg + kScreenVrCurvatureStepDeg, kScreenVrCurvatureMinDeg, kScreenVrCurvatureMaxDeg);
                s_settingsStorage.saveGroundStationConfig();
                this->keyHandled = true;
                adjust_handled = true;
            }
            else if (isMenuAdjustDecreasePressed())
            {
                gs_config.screenVrCurvatureAngleDeg = std::clamp(gs_config.screenVrCurvatureAngleDeg - kScreenVrCurvatureStepDeg, kScreenVrCurvatureMinDeg, kScreenVrCurvatureMaxDeg);
                s_settingsStorage.saveGroundStationConfig();
                this->keyHandled = true;
                adjust_handled = true;
            }
        }
        char buf[256];
        sprintf(buf, "<>Curvature: %d deg##vr_curvature", static_cast<int>(std::roundf(gs_config.screenVrCurvatureAngleDeg)));
        this->drawMenuItem( buf, item);
    }
    else
    {
        const int item = next_item++;
        const bool focused = (this->selectedItem == item);
        if (m_draw_mode == DrawMode::Interactive && focused && !this->keyHandled)
        {
            if (isMenuAdjustIncreasePressed())
            {
                gs_config.screenVrDistance = std::roundf(std::clamp(gs_config.screenVrDistance + kScreenVrDistanceStep, kScreenVrDistanceMin, kScreenVrDistanceMax) * kScreenVrDistanceStepScale) / kScreenVrDistanceStepScale;
                s_settingsStorage.saveGroundStationConfig();
                this->keyHandled = true;
                adjust_handled = true;
            }
            else if (isMenuAdjustDecreasePressed())
            {
                gs_config.screenVrDistance = std::roundf(std::clamp(gs_config.screenVrDistance - kScreenVrDistanceStep, kScreenVrDistanceMin, kScreenVrDistanceMax) * kScreenVrDistanceStepScale) / kScreenVrDistanceStepScale;
                s_settingsStorage.saveGroundStationConfig();
                this->keyHandled = true;
                adjust_handled = true;
            }
        }
        char buf[256];
        sprintf(buf, "<>Screen distance: %.1f m##vr_distance", gs_config.screenVrDistance);
        this->drawMenuItem( buf, item);
    }

    {
        const int item = next_item++;
        const bool focused = (this->selectedItem == item);
        if (m_draw_mode == DrawMode::Interactive && focused && !this->keyHandled)
        {
            if (isMenuAdjustIncreasePressed())
            {
                gs_config.screenVrTiltDeg = std::clamp(gs_config.screenVrTiltDeg + kScreenVrTiltStepDeg, kScreenVrTiltMinDeg, kScreenVrTiltMaxDeg);
                s_settingsStorage.saveGroundStationConfig();
                this->keyHandled = true;
                adjust_handled = true;
            }
            else if (isMenuAdjustDecreasePressed())
            {
                gs_config.screenVrTiltDeg = std::clamp(gs_config.screenVrTiltDeg - kScreenVrTiltStepDeg, kScreenVrTiltMinDeg, kScreenVrTiltMaxDeg);
                s_settingsStorage.saveGroundStationConfig();
                this->keyHandled = true;
                adjust_handled = true;
            }
        }
        char buf[256];
        sprintf(buf, "<>Tilt: %+d deg##vr_tilt", static_cast<int>(std::roundf(gs_config.screenVrTiltDeg)));
        this->drawMenuItem( buf, item);
    }

#if defined(GS_HEADSET_PASSTHROUGH)
    // Only headsets with camera passthrough define GS_HEADSET_PASSTHROUGH (Quest via
    // XR_FB_passthrough); the Oculus Go has no cameras, so the item is hidden there.
    {
        const char* passthrough_labels[] = { "Off", "2%", "5%", "10%", "20%", "50%", "75%", "100%" };
        const uint8_t level = std::min<uint8_t>(gs_config.screenVrPassthroughLevel, 7);
        char buf[256];
        sprintf(buf, "Passthrough: %s##vr_passthrough", passthrough_labels[level]);
        if ( this->drawMenuItem( buf, next_item++) )
        {
            gs_config.screenVrPassthroughLevel = static_cast<uint8_t>((level + 1) % 8);
            s_settingsStorage.saveGroundStationConfig();
        }
    }
#endif

#if defined(GS_HEADSET)
    {
        int width = 0;
        int height = 0;
        char buf[128];
        if (estimateHeadsetScreenPixels(gs_config, curved, width, height))
        {
            snprintf(buf, sizeof(buf), "Resolution: %dx%d##vr_resolution", width, height);
        }
        else
        {
            snprintf(buf, sizeof(buf), "Resolution: unknown##vr_resolution");
        }
        drawLargeGapIfTallScreen();
        this->drawStatus(buf);
    }
#endif

    if (!adjust_handled && this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Draws GS image stabilization controls with draft settings until Apply or Back.
void OSDMenuController::drawGSImageStabilizationMenu(Ground2Air_Config_Packet& config)
{
    (void)config;

    if (!this->m_image_stabilization_draft_active)
    {
        this->m_image_stabilization_draft = s_imageStabilizationState;
        this->m_image_stabilization_original = s_imageStabilizationState;
        this->m_image_stabilization_draft_active = true;
        this->resetImageStabilizationStepMultiplier();
    }

    this->drawMenuTitle( "GS Screen -> Image Stabilization" );

    {
        char buf[256];
        snprintf(buf, sizeof(buf), "Enabled: %s##enabled", this->m_image_stabilization_draft.enabled ? "ON" : "OFF");
        if ( this->drawMenuItem( buf, 0) )
        {
            this->m_image_stabilization_draft.enabled = !this->m_image_stabilization_draft.enabled;
            s_imageStabilizationState.enabled = this->m_image_stabilization_draft.enabled;
            this->m_image_stabilization_original.enabled = this->m_image_stabilization_draft.enabled;
            s_settingsStorage.saveGroundStationConfig();
            gs::stabilization::reset();
        }
    }

    {
        char buf[256];
        snprintf(buf, sizeof(buf), "Debug: %s##debug", this->m_image_stabilization_draft.debug ? "ON" : "OFF");
        if ( this->drawMenuItem( buf, 1) )
        {
            this->m_image_stabilization_draft.debug = !this->m_image_stabilization_draft.debug;
            s_imageStabilizationState.debug = this->m_image_stabilization_draft.debug;
            this->m_image_stabilization_original.debug = this->m_image_stabilization_draft.debug;
            s_settingsStorage.saveGroundStationConfig();
        }
    }

    if ( this->drawMenuItem( "Parameters...##parameters", 2) )
    {
        this->resetImageStabilizationStepMultiplier();
        this->goForward( OSDMenuId::GSImageStabilizationParameters, 0 );
        return;
    }

    if (this->exitKeyPressed())
    {
        this->m_image_stabilization_draft = this->m_image_stabilization_original;
        s_imageStabilizationState = this->m_image_stabilization_original;
        gs::stabilization::reset();
        this->m_image_stabilization_draft_active = false;
        this->resetImageStabilizationStepMultiplier();
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Draws GS image stabilization parameter controls; only Apply commits changes.
void OSDMenuController::drawGSImageStabilizationParametersMenu(Ground2Air_Config_Packet& config)
{
    (void)config;

    if (!this->m_image_stabilization_draft_active)
    {
        this->m_image_stabilization_draft = s_imageStabilizationState;
        this->m_image_stabilization_original = s_imageStabilizationState;
        this->m_image_stabilization_draft_active = true;
        this->resetImageStabilizationStepMultiplier();
    }

    this->drawMenuTitle( "Image Stabilization -> Parameters" );

    bool parameter_handled = false;
    auto draw_float_parameter = [&](const char* label,
                                    const char* imgui_id,
                                    int item_index,
                                    float& value,
                                    float step,
                                    float min_value,
                                    float max_value,
                                    int precision)
    {
        const bool focused = (this->selectedItem == item_index);
        if (m_draw_mode == DrawMode::Interactive && focused && !this->keyHandled)
        {
            if (isMenuAdjustIncreasePressed())
            {
                value = std::clamp(
                    value + step * static_cast<float>(this->getImageStabilizationStepMultiplier(item_index, +1)),
                    min_value,
                    max_value);
                this->keyHandled = true;
                parameter_handled = true;
            }
            else if (isMenuAdjustDecreasePressed())
            {
                value = std::clamp(
                    value - step * static_cast<float>(this->getImageStabilizationStepMultiplier(item_index, -1)),
                    min_value,
                    max_value);
                this->keyHandled = true;
                parameter_handled = true;
            }
        }

        char format[64];
        snprintf(format, sizeof(format), "<>%%s: %%.%df##%%s", precision);
        char buf[256];
        snprintf(buf, sizeof(buf), format, label, value, imgui_id);
        this->drawMenuItem(buf, item_index);
    };

    draw_float_parameter("roi_divisor",
                         "roi_divisor",
                         0,
                         this->m_image_stabilization_draft.roi_divisor,
                         kImageStabilizationRoiDivisorStep,
                         3.0f,
                         10.0f,
                         1);
    draw_float_parameter("zoom",
                         "zoom",
                         1,
                         this->m_image_stabilization_draft.zoom,
                         kImageStabilizationZoomStep,
                         1.0f,
                         2.0f,
                         2);
    draw_float_parameter("stabilization_decay",
                         "stabilization_decay",
                         2,
                         this->m_image_stabilization_draft.stabilization_decay,
                         kImageStabilizationDecayStep,
                         0.01f,
                         1.0f,
                         2);
    draw_float_parameter("limit_release_boost",
                         "limit_release_boost",
                         3,
                         this->m_image_stabilization_draft.limit_release_boost,
                         kImageStabilizationLimitReleaseBoostStep,
                         0.0f,
                         10.0f,
                         1);

    if ( this->drawMenuItem( "Apply##apply", 4) )
    {
        s_imageStabilizationState = this->m_image_stabilization_draft;
        s_settingsStorage.saveGroundStationConfig();
        gs::stabilization::reset();
        this->m_image_stabilization_draft_active = false;
        this->resetImageStabilizationStepMultiplier();
        this->goBack();
        return;
    }

    if ( this->drawMenuItem( "Reset to Defaults##reset", 5) )
    {
        const bool enabled = this->m_image_stabilization_draft.enabled;
        const bool debug = this->m_image_stabilization_draft.debug;
        const uint8_t rc_channel = this->m_image_stabilization_draft.rc_channel;
        this->m_image_stabilization_draft = {};
        this->m_image_stabilization_draft.enabled = enabled;
        this->m_image_stabilization_draft.debug = debug;
        this->m_image_stabilization_draft.rc_channel = rc_channel;
        s_imageStabilizationState = this->m_image_stabilization_draft;
        s_settingsStorage.saveGroundStationConfig();
        gs::stabilization::reset();
        this->m_image_stabilization_draft_active = false;
        this->resetImageStabilizationStepMultiplier();
        this->goBack();
        return;
    }

    if ( this->drawMenuItem( "Discard##discard", 6) )
    {
        this->m_image_stabilization_draft = this->m_image_stabilization_original;
        s_imageStabilizationState = this->m_image_stabilization_original;
        gs::stabilization::reset();
        this->resetImageStabilizationStepMultiplier();
        this->goBack();
        return;
    }

    if (parameter_handled)
    {
        s_imageStabilizationState = this->m_image_stabilization_draft;
        gs::stabilization::reset();
    }

    if (!parameter_handled && this->exitKeyPressed())
    {
        this->m_image_stabilization_draft = this->m_image_stabilization_original;
        s_imageStabilizationState = this->m_image_stabilization_original;
        gs::stabilization::reset();
        this->resetImageStabilizationStepMultiplier();
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Draws GS lens correction controls with live preview until Apply or Back.
void OSDMenuController::drawGSLensCorrectionMenu(Ground2Air_Config_Packet& config)
{
    // Under Camera Settings in both the esp32 and the OpenIPC menu.
    this->drawMenuTitle( "Camera Settings -> Lens Correction" );

    {
        char buf[256];
        snprintf(buf, sizeof(buf), "Enabled: %s##enabled", s_lensCorrectionState.enabled ? "On" : "Off");
        if ( this->drawMenuItem( buf, 0) )
        {
            s_lensCorrectionState.enabled = !s_lensCorrectionState.enabled;
            this->commitLensCorrection(config);
        }
    }

    if ( this->drawMenuItem( "Coefficients...##coefficients", 1) )
    {
        this->m_lens_correction_draft = s_lensCorrectionState;
        this->m_lens_correction_original = s_lensCorrectionState;
        this->m_lens_correction_draft_active = true;
        this->resetLensCorrectionStepMultiplier();
        this->goForward( OSDMenuId::GSLensCorrectionCoefficients, 0 );
        return;
    }

    if ( this->drawMenuItem( "Calibrate...##calibrate", 2) )
    {
        // A failed or cancelled calibration restores this state; Enabled may have been
        // toggled on this page since it was entered.
        this->m_lens_correction_original = s_lensCorrectionState;
        gs::calibration::begin();
        this->visible = false;
        resetCapturedMenuBuffer();
        return;
    }

    if (this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Draws GS lens correction normalized intrinsics and coefficient controls with live preview.
void OSDMenuController::drawGSLensCorrectionCoefficientsMenu(Ground2Air_Config_Packet& config)
{
    if (!this->m_lens_correction_draft_active)
    {
        this->m_lens_correction_draft = s_lensCorrectionState;
        this->m_lens_correction_original = s_lensCorrectionState;
        this->m_lens_correction_draft_active = true;
        this->resetLensCorrectionStepMultiplier();
    }

    this->drawMenuTitle( "Lens Correction -> Coefficients" );

    bool coefficient_handled = false;
    int coefficient_handled_item = -1;
    auto draw_coefficient = [&](const char* label, const char* imgui_id, int item_index, double& value, double step)
    {
        const bool focused = (this->selectedItem == item_index);
        if (m_draw_mode == DrawMode::Interactive && focused && !this->keyHandled)
        {
            if (isMenuAdjustIncreasePressed())
            {
                value = roundLensCorrectionMenuValue(
                    value + step * this->getLensCorrectionStepMultiplier(item_index, +1));
                this->keyHandled = true;
                coefficient_handled = true;
                coefficient_handled_item = item_index;
            }
            else if (isMenuAdjustDecreasePressed())
            {
                value = roundLensCorrectionMenuValue(
                    value - step * this->getLensCorrectionStepMultiplier(item_index, -1));
                this->keyHandled = true;
                coefficient_handled = true;
                coefficient_handled_item = item_index;
            }
        }

        char buf[256];
        snprintf(buf, sizeof(buf), "<>%s: %.6f##%s", label, value, imgui_id);
        this->drawMenuItem(buf, item_index, true);
    };

    double fx_norm = getLensCorrectionNormalizedFocal(this->m_lens_correction_draft.fx,
                                                      this->m_lens_correction_draft.image_width);
    double fy_norm = getLensCorrectionNormalizedFocal(this->m_lens_correction_draft.fy,
                                                      this->m_lens_correction_draft.image_height);
    double cx_norm = getLensCorrectionNormalizedCenter(this->m_lens_correction_draft.cx,
                                                       this->m_lens_correction_draft.image_width);
    double cy_norm = getLensCorrectionNormalizedCenter(this->m_lens_correction_draft.cy,
                                                       this->m_lens_correction_draft.image_height);

    draw_coefficient("fxnorm", "fxnorm", 0, fx_norm, kLensCorrectionNormalizedStep);
    draw_coefficient("fynorm", "fynorm", 1, fy_norm, kLensCorrectionNormalizedStep);
    draw_coefficient("cxnorm", "cxnorm", 2, cx_norm, kLensCorrectionNormalizedStep);
    draw_coefficient("cynorm", "cynorm", 3, cy_norm, kLensCorrectionNormalizedStep);
    draw_coefficient("k1", "k1", 4, this->m_lens_correction_draft.k1, kLensCorrectionRadialStep);
    draw_coefficient("k2", "k2", 5, this->m_lens_correction_draft.k2, kLensCorrectionRadialStep);
    draw_coefficient("k3", "k3", 6, this->m_lens_correction_draft.k3, kLensCorrectionRadialStep);
    draw_coefficient("p1", "p1", 7, this->m_lens_correction_draft.p1, kLensCorrectionTangentialStep);
    draw_coefficient("p2", "p2", 8, this->m_lens_correction_draft.p2, kLensCorrectionTangentialStep);

    if (coefficient_handled && coefficient_handled_item >= 0 && coefficient_handled_item <= 3)
    {
        setLensCorrectionNormalizedX(this->m_lens_correction_draft, fx_norm, cx_norm);
        setLensCorrectionNormalizedY(this->m_lens_correction_draft, fy_norm, cy_norm);
    }

    if ( this->drawMenuItem( "Apply##apply", 9, true) )
    {
        s_lensCorrectionState = this->m_lens_correction_draft;
        this->commitLensCorrection(config);
        this->m_lens_correction_draft_active = false;
        this->resetLensCorrectionStepMultiplier();
        this->goBack();
        this->goBack();
        return;
    }

    if ( this->drawMenuItem( "Reset to Defaults##reset", 10, true) )
    {
        gs::lens::applyConfigToState(LensCorrectionConfig{}, s_lensCorrectionState);
        this->commitLensCorrection(config);
        this->m_lens_correction_draft_active = false;
        this->resetLensCorrectionStepMultiplier();
        this->goBack();
        this->goBack();
        return;
    }

    if ( this->drawMenuItem( "Discard##discard", 11, true) )
    {
        s_lensCorrectionState = this->m_lens_correction_original;
        this->m_lens_correction_draft_active = false;
        this->resetLensCorrectionStepMultiplier();
        this->goBack();
        return;
    }

    if (coefficient_handled)
    {
        s_lensCorrectionState = this->m_lens_correction_draft;
    }

    if (!coefficient_handled && this->exitKeyPressed())
    {
        s_lensCorrectionState = this->m_lens_correction_original;
        this->m_lens_correction_draft_active = false;
        this->resetLensCorrectionStepMultiplier();
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Draws the ground station WiFi settings menu (esp32 modes; OpenIPC modes have the
// Telemetry page and the OpenIPC Link and Wifi Settings page instead).
void OSDMenuController::drawGSWifiSettingsMenu(Ground2Air_Config_Packet& config)
{
    auto& gs_config = s_groundstation_config;
    this->drawMenuTitle( "Menu -> GS Wifi Settings" );
    const auto interfaces = copyCurrentTransportInterfaces();
    int item_index = 0;

    {
        char buf[256];
        const char* bands[] = {"2.4GHz", "5.8GHz", "2.4GHz & 5.8GHz"};
        int band_index = clamp((int)gs_config.wifiBand, 0, 2);
        sprintf(buf, "Band: %s##0", bands[band_index]);
        if ( this->drawMenuItem( buf, item_index) )
        {
            gs_config.wifiBand = (uint8_t)((band_index + 1) % 3);

            int channel = getValidWifiChannel(gs_config.wifi_channel);
            if ( !isWifiChannelAllowedByBand(channel, gs_config.wifiBand) )
            {
                channel = gs_config.wifiBand == GS_WIFI_BAND_5_8_GHZ
                    ? DEFAULT_WIFI_CHANNEL_5_8_GHZ
                    : DEFAULT_WIFI_CHANNEL_2_4GHZ;
            }

            bool channelChanged = gs_config.wifi_channel != channel;
            gs_config.wifi_channel = channel;
            s_settingsStorage.saveGroundStationConfig();
            if ( channelChanged )
            {
                s_RuntimePlatformServices->applyGroundStationWifiChannel(config);
            }
        }
        item_index++;
    }

    if (gs_config.transportKind == gs::core::TransportKind::RawBroadcast ||
        gs_config.transportKind == gs::core::TransportKind::Avatar ||
        gs_config.transportKind == gs::core::TransportKind::Analog)
    {
        char buf[256];
        sprintf(buf, "TX Adapter: %s##1", adapterDisplayName(gs_config.txInterface).c_str());
        if ( this->drawMenuChoiceItem( buf, item_index) )
        {
            int index = gs_config.txInterface == "auto" ? 0 : -1;
            for( size_t i = 0; i < interfaces.size(); i++ )
            {
                if ( interfaces[i] == gs_config.txInterface )
                {
                    index = static_cast<int>(i) + 1;
                }
            }
            this->goToChoices( OSDMenuId::GSTxInterface, index );
        }
        item_index++;
    }
    else if (gs_config.transportKind == gs::core::TransportKind::APFPV &&
             (!s_transport || s_transport->supportsApfpvInterfaceSelection()))
    {
        char buf[256];
        sprintf(buf, "APFPV Interface: %s##1", gs_config.apfpvInterface.c_str());
        if ( this->drawMenuChoiceItem( buf, item_index) )
        {
            int index = gs_config.apfpvInterface == "auto" ? 0 : -1;
            for( size_t i = 0; i < interfaces.size(); i++ )
            {
                if ( interfaces[i] == gs_config.apfpvInterface )
                {
                    index = static_cast<int>(i) + 1;
                }
            }
            this->goToChoices( OSDMenuId::GSApfpvInterface, index );
        }
        item_index++;
    }

    if (!s_transport || s_transport->supportsTxPowerControl())
    {
        for (const int adapter : {1, 2})
        {
            const int power = gs_config.txPower.of(adapter);
            char buf[48];
            snprintf(buf, sizeof(buf), "Adapter %d TX Power: %d##tx_power%d", adapter, power, adapter);
            if ( this->drawMenuChoiceItem( buf, item_index) )
            {
                this->goToChoices( adapter == 1 ? OSDMenuId::GSTxPower : OSDMenuId::GSTxPower2, power - gs::menu::kMinTxPower);
            }
            item_index++;
        }
    }

    item_index = this->drawTelemetryLinkItems(item_index);

    drawLargeGapIfTallScreen();
    this->drawTxAdapterNote();

    const auto transport_status_lines = s_transport != nullptr
        ? s_transport->copyInterfaceStatusLines()
        : std::vector<std::string>{};
    if (!transport_status_lines.empty())
    {
        for (size_t i = 0; i < transport_status_lines.size(); i++)
        {
            char buf[512];
            snprintf(buf, sizeof(buf), "%s##if_transport_status_%zu", transport_status_lines[i].c_str(), i);
            this->drawStatus(buf);
        }
    }
    else if (!s_transport || s_transport->supportsNetworkInterfaceStatus())
    {
        if ( interfaces.empty() )
        {
            this->drawStatus("No network interfaces detected##if_status_empty");
        }
        else
        {
            for (size_t i = 0; i < interfaces.size(); i++)
            {
                std::string summary = getInterfaceSummary(interfaces[i]);
                char buf[512];
                snprintf(buf, sizeof(buf), "%s##if_status_%zu", summary.c_str(), i);
                this->drawStatus(buf);
            }
        }
    }

    if ( this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Draws the restarting status screen.
void OSDMenuController::drawRestartMenu(Ground2Air_Config_Packet& config)
{
    this->drawMenuTitle( "Restarting..." );
}

//===================================================================================
//===================================================================================
// Identity of the current OpenIPC camera for its own settings ("link_<id>", "ap_<bssid>");
// empty outside the OpenIPC modes and while the camera is not known yet.
static std::string currentOpenIpcCameraKey()
{
    return gs::core::isOpenIpcTransportKind(currentTransportKind()) && s_openipcControl != nullptr
               ? s_openipcControl->openIpcCameraKey()
               : std::string();
}

//===================================================================================
//===================================================================================
// One choice of a camera setting: the value the camera takes.
struct OpenIpcCameraChoice
{
    std::string value;
};

//===================================================================================
//===================================================================================
// How the menu shows a value: codecs in capitals.
static std::string openIpcCameraValueLabel(OpenIpcCameraSetting setting, const std::string& value)
{
    if (setting == OpenIpcCameraSetting::Codec)
    {
        std::string upper = value;
        std::transform(upper.begin(), upper.end(), upper.begin(), [](char c)
        {
            return static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        });
        return upper;
    }
    return value.empty() ? std::string("-") : value;
}

//===================================================================================
//===================================================================================
// Choices of a camera setting (an APFPV camera's own list of video modes); the camera's
// current value is added when it is not one of them.
static std::vector<OpenIpcCameraChoice> openIpcCameraChoices(OpenIpcCameraSetting setting,
                                                             const OpenIpcCameraSettings& camera)
{
    std::vector<OpenIpcCameraChoice> choices;
    switch (setting)
    {
        case OpenIpcCameraSetting::Size:
            for (const char* size : {"1280x720", "1920x1080", "2560x1440"})
            {
                choices.push_back({size});
            }
            break;
        case OpenIpcCameraSetting::Fps:
            for (int fps : {30, 60, 90, 120})
            {
                choices.push_back({std::to_string(fps)});
            }
            break;
        case OpenIpcCameraSetting::Bitrate:
            // Set by the camera's alink, not from the menu.
            break;
        case OpenIpcCameraSetting::Codec:
            choices.push_back({"h264"});
            choices.push_back({"h265"});
            break;
        case OpenIpcCameraSetting::VideoMode:
            for (const std::string& mode : camera.video_modes)
            {
                choices.push_back({mode});
            }
            break;
        case OpenIpcCameraSetting::Flip:
        case OpenIpcCameraSetting::Mirror:
        case OpenIpcCameraSetting::FlipImage:
        case OpenIpcCameraSetting::Records:
        case OpenIpcCameraSetting::Stbc:
        case OpenIpcCameraSetting::Ldpc:
            break;
    }
    const std::string current = openIpcCameraSettingValue(setting, camera.values);
    const bool listed = std::any_of(choices.begin(), choices.end(), [&](const OpenIpcCameraChoice& choice)
    {
        return choice.value == current;
    });
    if (!listed && !current.empty() && current != "0")
    {
        choices.push_back({current});
    }
    return choices;
}

//===================================================================================
//===================================================================================
// Draws the OSD font selection menu.
void OSDMenuController::drawOSDFontMenu(Ground2Air_Config_Packet& config)
{
    this->drawMenuTitle( "GS -> Displayport OSD Font" );

    bool bExit = false;

    const auto& fonts = s_OSDFontStorage->osdFontsList();
    for ( unsigned int i = 0; i < fonts.size(); i++ )
    {
        char buf[512];
        sprintf(buf, "%s", fonts[i].c_str());
        if ( this->drawMenuItem( buf, i, true) )
        {
            // In OpenIPC mode the stored per-camera choice is compared: the font shown
            // can be the GS default while this camera has no choice of its own yet.
            // An APFPV camera that has not been joined yet is not known: the choice is
            // then the GS default.
            const std::string camera_key = currentOpenIpcCameraKey();
            const bool openipc_camera = !camera_key.empty();
            const std::string chosen = openipc_camera ? s_settingsStorage.openIpcOsdFont(camera_key)
                                                      : s_flightOSD.currentFontName();
            if (chosen != fonts[i])
            {
                // An esp32 air unit keeps the choice in its own config (and the GS
                // remembers it as its default); an OpenIPC camera's choice is stored per
                // camera in the GS settings (processPendingOsdFontReload).
                if (openipc_camera)
                {
                    s_settingsStorage.setOpenIpcOsdFont(camera_key, fonts[i]);
                }
                else
                {
                    s_flightOSD.setSelectedFontName(fonts[i]);
                    // An Avatar VTX has no such config; that of the ESP32 air unit stays as it is.
                    if (currentTransportKind() != gs::core::TransportKind::Avatar)
                    {
                        config.misc.osdFontCRC32 = lodepng_crc32(reinterpret_cast<const unsigned char*>(fonts[i].c_str()),
                                                                 fonts[i].length());
                    }
                }
                s_settingsStorage.save();
                pendingOsdFontReload();
            }
            bExit = true;
        }
    }

    if ( bExit || this->exitKeyPressed() )
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Draws the connection mode and channel search menu.
void OSDMenuController::drawConnectMenu(Ground2Air_Config_Packet& config)
{
    const gs::core::TransportKind transport_kind = currentTransportKind();
    const bool uses_channel_search = gs::core::TransportManagerBase::transportKindUsesChannelSearch(transport_kind);
    const ApfpvCameraStateSnapshot apfpv_camera_state = copyApfpvCameraState();
    this->drawMenuTitle("Menu -> Connect");

    {
        char buf[256];
        sprintf(buf, "Mode: %s##0", gs::core::TransportManagerBase::transportModeLabel(transport_kind));
        if (this->drawMenuChoiceItem(buf, 0))
        {
            this->goToChoices(OSDMenuId::SearchMode, getTransportModeMenuIndex(transport_kind));
            return;
        }
    }

    if (transport_kind == gs::core::TransportKind::APFPV)
    {
        int item_index = 1;

        if (this->drawMenuItem("Search...##apfpv_search", item_index))
        {
            if (apfpv_camera_state.wifi_scan_permission_error)
            {
                requestApfpvWifiScanPermissionPrompt();
                return;
            }
            this->searchDone = false;
            beginSelectedTransportSearchOrConnect(config, this->search_tp);
            resetSearchPacketGraph();
            this->goForward(OSDMenuId::SearchRun, 0);
            return;
        }
        item_index++;

        if (apfpv_camera_state.wifi_scan_permission_error)
        {
            this->drawStatusError("No Permissions for Wifi scanning##apfpv_perm_err");
        }

        for (const ApfpvCameraDescriptor& camera : apfpv_camera_state.discovered_cameras)
        {
            if (camera.device_id == 0 || camera.device_id == apfpv_camera_state.active_camera_id)
            {
                continue;
            }

            const std::string connect_caption =
                "Connect to: " + formatApfpvCameraId(camera.device_id) + "##apfpv_connect_" + std::to_string(camera.device_id);
            if (this->drawMenuItem(connect_caption.c_str(), item_index))
            {
                s_groundstation_config.apfpvPreferredCameraId = camera.device_id;
                setApfpvPreferredCameraId(camera.device_id);
                s_settingsStorage.saveGroundStationConfig();
                this->close();
                queueSelectedTransportReconnect();
                return;
            }
            item_index++;
        }

        if (apfpv_camera_state.active_camera_id == 0 && apfpv_camera_state.discovered_cameras.empty())
        {
            drawLargeGapIfTallScreen();
            this->drawStatus("No APFPV cameras found##apfpv_empty");
        }
    }

    if (gs::core::isOpenIpcTransportKind(transport_kind) && s_openipcControl != nullptr)
    {
        if (this->drawMenuItem("Search...##openipc_search", 1))
        {
            this->searchDone = false;
            m_openipc_search_done_tp = Clock::time_point::min();
            beginSelectedTransportSearchOrConnect(config, this->search_tp);
            this->goForward(OSDMenuId::SearchRun, 0);
            return;
        }
        drawLargeGapIfTallScreen();
        char buf[128];
        snprintf(buf,
                 sizeof(buf),
                 "Channel: %d##openipc_channel_status",
                 transport_kind == gs::core::TransportKind::OpenIpcApfpv ? s_openipcConfig.apfpv_channel
                                                                         : s_openipcConfig.wifi_channel);
        this->drawStatus(buf);
        const std::string result = s_openipcControl->openIpcSearchResult();
        if (!result.empty())
        {
            this->drawStatus((result + "##openipc_search_result").c_str());
        }
    }

    if (transport_kind == gs::core::TransportKind::Analog)
    {
        this->drawAnalogChannelItem(1);
        // The space keeps the dots in the text: at the end they would be the mark of a page.
        if (this->drawMenuItem("Search... ##analog_search", kAnalogSearchItem))
        {
            gs::analog::startSearch();
            this->m_analog_searched = true;
            this->close();
            return;
        }
    }

    if (transport_kind == gs::core::TransportKind::Avatar)
    {
        this->drawAvatarConnectItems();
    }

    if (uses_channel_search)
    {
        {
            char buf[256];
            // RAW search excludes the currently selected camera for the entire round,
            // so make that behavior explicit before the user starts it.
            const bool searches_for_other_camera =
                s_runtimeCore.session.connectedAirDeviceId() != 0;
            sprintf(buf, "%s##1", searches_for_other_camera ? "Search other..." : "Search...");
            if (this->drawMenuItem(buf, 1))
            {
                if (!switchActiveTransport(transport_kind))
                {
                    return;
                }

                this->searchDone = false;
                beginSelectedTransportSearchOrConnect(config, this->search_tp);
                resetSearchPacketGraph();

                this->goForward(OSDMenuId::SearchRun, 0);
            }
        }
    }

    uint16_t active_air_id = 0;
    if (transport_kind == gs::core::TransportKind::APFPV)
    {
        active_air_id = apfpv_camera_state.active_camera_id;
    }
    else if (uses_channel_search && isSelectedTransportConnected())
    {
        active_air_id = s_runtimeCore.session.connectedAirDeviceId();
    }

    if (active_air_id != 0)
    {
        drawLargeGapIfTallScreen();
        const std::string active_caption =
            "Active Air Id: " + formatApfpvCameraId(active_air_id) + "##active_air_id";
        this->drawStatus(active_caption.c_str());
    }

    if (!uses_channel_search &&
        transport_kind != gs::core::TransportKind::APFPV &&
        !gs::core::isOpenIpcTransportKind(transport_kind) &&
        transport_kind != gs::core::TransportKind::Analog &&
        transport_kind != gs::core::TransportKind::Avatar &&
        this->selectedItem > 0)
    {
        this->selectedItem = 0;
    }

    if (this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Draws the transport mode selection menu.
void OSDMenuController::drawSearchModeMenu(Ground2Air_Config_Packet& config)
{
    this->drawMenuTitle("Search -> Mode");

    const std::vector<gs::core::TransportKind> kinds = visibleTransportKinds();
    for (int item_index = 0; item_index < static_cast<int>(kinds.size()); ++item_index)
    {
        const gs::core::TransportKind kind = kinds[static_cast<size_t>(item_index)];
        if (this->drawMenuItem(gs::core::TransportManagerBase::transportModeLabel(kind), item_index))
        {
            if (!switchActiveTransport(kind))
            {
                return;
            }

            // OpenIPC searches only on request: right after the switch the adapters are
            // still being reopened, so an automatic sweep would hear nothing.
            if (!gs::core::TransportManagerBase::transportKindUsesChannelSearch(kind) &&
                kind != gs::core::TransportKind::APFPV &&
                !gs::core::isOpenIpcTransportKind(kind))
            {
                this->searchDone = false;
                beginSelectedTransportSearchOrConnect(config, this->search_tp);
            }

            // These modes have nothing to set in the menu, which would only cover their picture.
            if (kind == gs::core::TransportKind::Spectrum || kind == gs::core::TransportKind::TestTransport)
            {
                this->close();
                return;
            }

            this->goBack();
            return;
        }
    }

    if (this->exitKeyPressed())
    {
        if (this->backMenuIds.empty())
        {
            this->menuId = OSDMenuId::Main;
            this->selectedItem = 0;
        }
        else
        {
            this->goBack();
        }
    }
}

//===================================================================================
//===================================================================================
// Resets the RAW-search histogram and assigns one fixed bar to every channel in the selected band.
void OSDMenuController::resetSearchPacketGraph()
{
    m_search_packet_channels.clear();
    m_search_packet_rates.clear();
    m_search_packet_graph_active = currentTransportKind() == gs::core::TransportKind::RawBroadcast;
    if (!m_search_packet_graph_active)
    {
        return;
    }

    for (int i = 0; i < WIFI_CHANNELS_COUNT; i++)
    {
        const int channel = WIFI_CHANNELS_BY_INDEX[i];
        if (isWifiChannelAllowedByBand(channel, s_groundstation_config.wifiBand))
        {
            m_search_packet_channels.push_back(channel);
            m_search_packet_rates.push_back(0.0f);
        }
    }

    m_search_packet_channel = s_groundstation_config.wifi_channel;
    m_search_last_capture_packet_count =
        s_runtimeCore.raw_capture_packets_seen.load(std::memory_order_relaxed);
    m_search_channel_capture_packet_count = 0;
    m_search_channel_sample_tp = Clock::now();
}

//===================================================================================
//===================================================================================
// Samples all captured frames as packets/second and applies the WiFi scanner's 50/50 EMA.
void OSDMenuController::updateSearchPacketGraph()
{
    if (!m_search_packet_graph_active || currentTransportKind() != gs::core::TransportKind::RawBroadcast)
    {
        return;
    }

    const uint64_t current_packet_count =
        s_runtimeCore.raw_capture_packets_seen.load(std::memory_order_relaxed);
    const int configured_channel = s_groundstation_config.wifi_channel;
    const Clock::time_point now = Clock::now();

    if (configured_channel != m_search_packet_channel)
    {
        const auto channel_it = std::find(m_search_packet_channels.begin(),
                                          m_search_packet_channels.end(),
                                          m_search_packet_channel);
        const auto sample_us = std::chrono::duration_cast<std::chrono::microseconds>(
            now - m_search_channel_sample_tp).count();
        if (channel_it != m_search_packet_channels.end() && sample_us > 0)
        {
            const size_t channel_index = static_cast<size_t>(
                std::distance(m_search_packet_channels.begin(), channel_it));
            const float packets_per_second =
                static_cast<float>(m_search_channel_capture_packet_count) * 1000000.0f /
                static_cast<float>(sample_us);
            m_search_packet_rates[channel_index] =
                m_search_packet_rates[channel_index] * 0.5f + packets_per_second * 0.5f;
        }

        // The channel change is the sampling boundary. Discard frames captured during
        // reconfiguration so they cannot be attributed to either adjacent channel.
        m_search_packet_channel = configured_channel;
        m_search_last_capture_packet_count = current_packet_count;
        m_search_channel_capture_packet_count = 0;
        m_search_channel_sample_tp = now;
        return;
    }

    m_search_channel_capture_packet_count +=
        current_packet_count - m_search_last_capture_packet_count;
    m_search_last_capture_packet_count = current_packet_count;
}

//===================================================================================
//===================================================================================
// Draws the non-scrolling RAW-search packet graph below the current search status.
void OSDMenuController::drawSearchPacketGraph()
{
    if (m_search_packet_graph_active && currentTransportKind() == gs::core::TransportKind::RawBroadcast)
    {
        const auto channel_it = std::find(m_search_packet_channels.begin(),
                                          m_search_packet_channels.end(),
                                          s_groundstation_config.wifi_channel);
        const int current_channel_index = channel_it == m_search_packet_channels.end()
            ? -1
            : static_cast<int>(std::distance(m_search_packet_channels.begin(), channel_it));
        gs::menu::imgui::drawMenuPacketHistogram(m_search_packet_channels,
                                                  m_search_packet_rates,
                                                  current_channel_index,
                                                  m_imgui_layout);
    }
}

//===================================================================================
//===================================================================================
// Draws the active channel search or connect progress screen.
void OSDMenuController::drawSearchRunMenu(Ground2Air_Config_Packet& config)
{
    auto& gs_config = s_groundstation_config;
    const bool uses_channel_search = gs::core::TransportManagerBase::transportKindUsesChannelSearch(currentTransportKind());
    const bool is_apfpv = currentTransportKind() == gs::core::TransportKind::APFPV;

    if (gs::core::isOpenIpcTransportKind(currentTransportKind()) && s_openipcControl != nullptr)
    {
        this->drawMenuTitle("Menu -> Search (OpenIPC)");
        char status[160];
        if (this->searchDone)
        {
            snprintf(status, sizeof(status), "%s", s_openipcControl->openIpcSearchResult().c_str());
        }
        else
        {
            snprintf(status, sizeof(status), "%s", s_openipcControl->openIpcSearchProgress().c_str());
        }
        this->drawStatus(status);
        if (!this->searchDone)
        {
            advanceSelectedTransportSearchOrConnect(config, this->search_tp, this->searchDone);
            if (this->searchDone)
            {
                m_openipc_search_done_tp = Clock::now();
            }
        }
        // The result stays readable for a moment before returning to Connect.
        const bool show_done = this->searchDone &&
            Clock::now() - m_openipc_search_done_tp > std::chrono::milliseconds(SEARCH_TIME_STEP_MS);
        if (show_done || this->exitKeyPressed())
        {
            cancelSelectedTransportSearchOrConnect();
            this->goBack();
        }
        return;
    }

    if (uses_channel_search)
    {
        char title[128];
        const char* band = gs_config.wifiBand == GS_WIFI_BAND_2_4_GHZ ? "2.4GHz" :
                           gs_config.wifiBand == GS_WIFI_BAND_5_8_GHZ ? "5.8GHz" :
                           "2.4 & 5.8 GHz";
        sprintf(title, "Menu -> Search (%s)...", band);
        this->drawMenuTitle(title);
    }
    else
    {
        this->drawMenuTitle(is_apfpv ? "Menu -> Search" : "Menu -> Connect");
    }

    bool bExit = false;
    bool apfpv_permission_error = false;

    char buf[512];
    if (uses_channel_search)
    {
        sprintf(buf, searchDone ? "Found Channel: %d" : "Searching: Channel %d...", gs_config.wifi_channel);
    }
    else if (is_apfpv)
    {
        const ApfpvCameraStateSnapshot apfpv_camera_state = copyApfpvCameraState();
        if (apfpv_camera_state.wifi_scan_permission_error)
        {
            this->drawStatusError("No Permissions for Wifi scanning##apfpv_perm_err_run");
            apfpv_permission_error = true;
        }
        if (apfpv_camera_state.discovered_cameras.size() >= 2)
        {
            sprintf(buf, "Found %d APFPV cameras.", static_cast<int>(apfpv_camera_state.discovered_cameras.size()));
        }
        else if (apfpv_camera_state.active_camera_id != 0 || isSelectedTransportConnected())
        {
            sprintf(buf, "Connected.");
        }
        else if (apfpv_camera_state.discovered_cameras.size() == 1)
        {
            sprintf(buf, "Found APFPV camera.");
        }
        else
        {
            sprintf(buf, "Searching for APFPV cameras...");
        }
    }
    else
    {
        sprintf(buf, "%s", isSelectedTransportConnected() ? "Connected." : "Connecting...");
    }
    if (!(is_apfpv && std::strcmp(buf, "Connected.") == 0))
    {
        this->drawStatus(buf);
    }

    updateSearchPacketGraph();
    drawSearchPacketGraph();
    advanceSelectedTransportSearchOrConnect(config, this->search_tp, this->searchDone);
    updateSearchPacketGraph();

    if (uses_channel_search)
    {
        if (std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - this->search_tp).count() > SEARCH_TIME_STEP_MS &&
            this->searchDone)
        {
            bExit = true;
        }
    }
    else if (is_apfpv)
    {
        bExit = this->searchDone || apfpv_permission_error;
    }
    else if (isSelectedTransportConnected())
    {
        bExit = true;
    }

    if ( bExit || this->exitKeyPressed() )
    {
        cancelSelectedTransportSearchOrConnect();
        if (uses_channel_search)
        {
            s_settingsStorage.saveGroundStationConfig();
        }
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Reads the list of files when the page is opened or returned to, and when a recording begins or ends. Not at every frame:
// with 70 files a Galaxy S20 FE showed only 20 to 50 pictures per second of a video with 60 while the page was open.
void OSDMenuController::updateRecordingList()
{
    const int frame = ImGui::GetFrameCount();
    const bool recording = s_recordingsStorage->isRecording();
    const bool stayed = m_recordings_frame >= 0 && frame - m_recordings_frame <= 1;
    m_recordings_frame = frame;
    if (!stayed || recording != m_recordings_while_recording)
    {
        m_recordings_while_recording = recording;
        m_recordings = s_recordingsStorage->listRecordings();
    }
}

//===================================================================================
//===================================================================================
// Draws the playback menu listing recordings in the GS recordings directory.
void OSDMenuController::drawPlaybackMenu(Ground2Air_Config_Packet& /*config*/)
{
    this->drawMenuTitle("Menu -> Playback");

    updateRecordingList();
    const std::vector<RecordingEntry>& recordings = m_recordings;

    if (recordings.empty())
    {
        this->drawStatus("No recordings found");
    }

    for (unsigned int i = 0; i < recordings.size(); i++)
    {
        char buf[256];
        snprintf(buf, sizeof(buf), "%s (%zu KB)", recordings[i].name.c_str(), recordings[i].size_kb);
        if (this->drawMenuItem(buf, static_cast<int>(i), true))
        {
            if (s_playbackManager != nullptr)
            {
                s_playbackManager->play(recordings[i]);
                this->close();
            }
        }
    }

    if (!recordings.empty())
    {
        if (m_clip_y_started)
        {
            const float row_h = m_imgui_layout.row_height + m_imgui_layout.row_gap;
            const float target_y = m_clip_y_start + static_cast<float>(kScrollableMenuVisibleItems) * row_h;
            const float current_y = ImGui::GetCursorScreenPos().y;
            // Subtract one row_gap because ImGui adds ItemSpacing after the Dummy too,
            // which would otherwise push the next item one gap below the 7-items baseline.
            const float pad_y = target_y - current_y - m_imgui_layout.row_gap;
            if (pad_y > 0.0f)
            {
                ImGui::Dummy(ImVec2(0.0f, pad_y));
            }
        }
        drawLargeGapIfTallScreen();
#if defined(GS_VOLUME_BUTTONS)
        // The Oculus Go has no AIR REC button: its R key is Vol+ held for 5 s. A shorter hold plays the file.
        this->drawStatus("Hold Vol+ 5 s: Delete file");
#else
        this->drawStatus("AIR REC: Delete file");
#endif

        this->drawGroundStorageStatus("playback_gs_status");

        if (ImGui::IsKeyPressed(ImGuiKey_R, false) && s_recordingsStorage != nullptr)
        {
            const int index = std::clamp(this->selectedItem, 0, static_cast<int>(recordings.size()) - 1);
            this->m_playback_delete_index = index;
            this->m_playback_delete_path = recordings[index].path;
            this->goForward(OSDMenuId::PlaybackDelete, 0);
            return;
        }
    }

    if (this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Confirms deletion of the selected recording file and returns to the file list.
void OSDMenuController::drawPlaybackDeleteMenu(Ground2Air_Config_Packet& /*config*/)
{
    this->drawMenuTitle("Delete recording?");

    bool cancel = false;

    if (this->drawMenuItem("Yes", 0))
    {
        if (s_recordingsStorage != nullptr && !this->m_playback_delete_path.empty())
        {
            s_recordingsStorage->deleteRecording(this->m_playback_delete_path);
        }
        this->goBack();
        const auto recordings = (s_recordingsStorage != nullptr)
            ? s_recordingsStorage->listRecordings()
            : std::vector<RecordingEntry>{};
        if (recordings.empty())
        {
            this->selectedItem = 0;
        }
        else
        {
            this->selectedItem = std::min(this->m_playback_delete_index,
                                          static_cast<int>(recordings.size()) - 1);
        }
        this->m_playback_delete_path.clear();
        return;
    }

    if (this->drawMenuItem("No", 1))
    {
        cancel = true;
    }

    if (cancel || this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Draws the active playback screen and lets Up/Down return to the Playback file list.
void OSDMenuController::drawPlaybackRunMenu(Ground2Air_Config_Packet& /*config*/)
{
    this->drawMenuTitle("Menu -> Playback");

    PlaybackStatus status = {};
    if (s_playbackManager != nullptr)
    {
        status = s_playbackManager->status();
    }

    if (status.broken)
    {
        this->drawStatus("Broken Video Sequence");
    }
    else
    {
        this->drawStatus("Playing...");
    }

    if (isMenuUpPressed() || isMenuDownPressed() || this->exitKeyPressed())
    {
        if (s_playbackManager != nullptr)
        {
            s_playbackManager->stopPlayback();
        }
        this->keyHandled = true;
        this->goBack();
    }
}

//===================================================================================
// Draws the debugging tools menu.
void OSDMenuController::drawDebugMenu(Ground2Air_Config_Packet& config)
{
    auto& gs_config = s_groundstation_config;
    this->drawMenuTitle( "Menu -> Debugging" );

    {
        char buf[256];
        sprintf(buf, "Toggle Statistics##0");
        if ( this->drawMenuItem( buf, 0) )
        {
            gs_config.stats = !gs_config.stats;
        }
    }

    // The packet map shows esp32 FEC blocks; OpenIPC has the Statistics overlay only.
    if (gs::core::isOpenIpcTransportKind(currentTransportKind()))
    {
        if ( this->exitKeyPressed())
        {
            this->goBack();
        }
        return;
    }

    {
        char buf[256];
        sprintf(buf, "Draw packets##1");
        if ( this->drawMenuItem( buf, 1) )
        {
            g_framePacketsDebug.captureFrame(false);
        }
    }

    {
        char buf[256];
        sprintf(buf, "Draw packets till loss##2");
        if ( this->drawMenuItem( buf, 2) )
        {
            g_framePacketsDebug.captureFrame(true);
        }
    }

    {
        char buf[256];
        sprintf(buf, "Hide packets##3");
        if ( this->drawMenuItem( buf, 3) )
        {
            g_framePacketsDebug.off();
        }
    }

    if ( this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Saves s_openipcConfig and pushes it into the running OpenIPC link.
void OSDMenuController::commitOpenIpcConfig()
{
    sanitizeOpenIpcConfig(s_openipcConfig);
    s_settingsStorage.saveOpenIpcConfig();
    if (s_openipcControl != nullptr)
    {
        s_openipcControl->applyOpenIpcConfig();
    }
}

//===================================================================================
//===================================================================================
// Saves the OSD settings (on/off, MAVLink element layout) as the current camera's (the
// layout for cameras without their own while it is not known yet) and pushes them into
// the telemetry renderer.
void OSDMenuController::commitOpenIpcCameraOsd()
{
    sanitizeOpenIpcConfig(s_openipcConfig);
    s_settingsStorage.saveOpenIpcCameraOsd(currentOpenIpcCameraKey());
    if (s_openipcControl != nullptr)
    {
        s_openipcControl->applyOpenIpcOsdConfig();
    }
}

//===================================================================================
//===================================================================================
// Stores s_lensCorrectionState as the profile of the current camera: the esp32 air
// config, or the GS-side settings of the OpenIPC camera (OpenIPC cameras have no lens
// config; while the camera is not known yet, the profile for cameras without their own).
void OSDMenuController::commitLensCorrection(Ground2Air_Config_Packet& config)
{
    const LensCorrectionConfig lens = gs::lens::makeConfigFromState(s_lensCorrectionState);
    if (gs::core::isOpenIpcTransportKind(currentTransportKind()))
    {
        s_openipcConfig.lens_correction = lens;
        s_settingsStorage.saveOpenIpcCameraLens(currentOpenIpcCameraKey());
        return;
    }
    config.camera.lens_correction = lens;
    commitGround2AirConfig(config);
}

//===================================================================================
//===================================================================================
// Left/Right adjustment of an integer row (drawn with a "<>" caption); returns true when
// the key was consumed, so Left does not also leave the menu.
bool OSDMenuController::adjustSelectedValue(int item_index, int& value, int minimum, int maximum)
{
    if (m_draw_mode != DrawMode::Interactive || selectedItem != item_index || keyHandled)
    {
        return false;
    }
    int next = value;
    if (isMenuAdjustIncreasePressed())
    {
        next = std::min(maximum, value + 1);
    }
    else if (isMenuAdjustDecreasePressed())
    {
        next = std::max(minimum, value - 1);
    }
    else
    {
        return false;
    }
    keyHandled = true;
    value = next;
    return true;
}

//===================================================================================
//===================================================================================
// Row with the analog channel, which opens the list of them.
void OSDMenuController::drawAnalogChannelItem(int item_index)
{
    const gs::analog::Channel& channel = gs::analog::channels()[static_cast<size_t>(gs::analog::selectedChannel())];
    char buf[64];
    snprintf(buf, sizeof(buf), "Channel: %s  %d MHz##analog_channel", channel.name.c_str(), channel.mhz);
    if (this->drawMenuChoiceItem(buf, item_index))
    {
        this->goToChoices(OSDMenuId::AnalogChannel, gs::analog::selectedChannel());
    }
}

//===================================================================================
//===================================================================================
// Top-level menu of the analog mode: the camera has no settings that could be changed from here.
void OSDMenuController::drawAnalogMainMenu()
{
    {
        char buf[128];
        snprintf(buf, sizeof(buf), "Analog  (GS v%s.%d)##analog_title", FW_VERSION, PACKET_VERSION);
        this->drawMenuTitle(buf);
    }

    if (this->drawMenuItem("Search & Connect...##analog_connect", 0))
    {
        this->goForward(OSDMenuId::Search, kAnalogSearchItem);
        return;
    }

    if (this->drawMenuItem("Picture...##analog_picture", 1))
    {
        this->goForward(OSDMenuId::AnalogPicture, 0);
        return;
    }

    if (this->drawMenuItem("Ground Station Settings...##analog_gs", 2))
    {
        this->goForward(OSDMenuId::GSSettings, 0);
        return;
    }

    drawLargeGapIfTallScreen();
    this->drawGroundStorageStatus("analog_status_gs");

    if (this->exitKeyPressed())
    {
        this->visible = false;
    }
}

//===================================================================================
//===================================================================================
// How the picture of the analog camera is drawn. The picture behind the menu follows at once.
void OSDMenuController::drawAnalogPictureMenu()
{
    this->drawMenuTitle("Analog -> Picture");

    char buf[64];
    snprintf(buf, sizeof(buf), "Aspect: %s##analog_aspect", gs::analog::widePicture() ? "16:9" : "4:3");
    if (this->drawMenuItem(buf, 0))
    {
        gs::analog::setWidePicture(!gs::analog::widePicture());
        s_settingsStorage.saveGroundStationConfig();
    }

    using gs::analog::Detail;
    const Detail detail = gs::analog::detail();
    const bool no_usb3 = gs::analog::highDetailState() == gs::analog::HighDetailState::NoUsb3;
    const char* label = detail == Detail::Smooth ? "Smooth" : detail == Detail::Normal ? "Normal" :
                        no_usb3 ? "High (needs USB 3)" : "High (USB 3)";
    snprintf(buf, sizeof(buf), "Detail: %s##analog_detail", label);
    if (this->drawMenuItem(buf, 1))
    {
        gs::analog::setDetail(detail == Detail::Smooth ? Detail::Normal : detail == Detail::Normal ? Detail::High : Detail::Smooth);
        s_settingsStorage.saveGroundStationConfig();
    }

    int item = 2;
    // High has them over USB 3.
    if (detail != Detail::High)
    {
        const char* state = !gs::analog::finerDetails() ? "Off" : gs::analog::finerDetailsPossible() ? "On" : "On (not with this adapter)";
        snprintf(buf, sizeof(buf), "Finer Details: %s##analog_finer_details", state);
        if (this->drawMenuItem(buf, item))
        {
            gs::analog::setFinerDetails(!gs::analog::finerDetails());
            s_settingsStorage.saveGroundStationConfig();
        }
        item++;
    }

    gs::analog::PictureSettings picture = gs::analog::pictureSettings();
    // Left on a value lowers it and does not leave the page.
    bool adjusted = false;
    for (const auto& [name, value] : {std::pair{"Sharpness", &picture.sharpness},
                                      std::pair{"Brightness", &picture.brightness},
                                      std::pair{"Contrast", &picture.contrast},
                                      std::pair{"Saturation", &picture.saturation}})
    {
        const int before = *value;
        adjusted |= this->adjustSelectedValue(item, *value, -gs::analog::PictureSettings::kSteps, gs::analog::PictureSettings::kSteps);
        if (*value != before)
        {
            gs::analog::setPictureSettings(picture);
            s_settingsStorage.saveGroundStationConfig();
        }
        snprintf(buf, sizeof(buf), *value == 0 ? "<>%s: %d##analog_%s" : "<>%s: %+d##analog_%s", name, *value, name);
        this->drawMenuItem(buf, item);
        item++;
    }

    if (!adjusted && this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Selection of the analog channel. The picture behind the menu changes with the choice.
void OSDMenuController::drawAnalogChannelMenu()
{
    this->drawMenuTitle("Analog -> Channel");

    bool exit = false;
    const std::vector<gs::analog::Channel>& channels = gs::analog::channels();
    for (int i = 0; i < static_cast<int>(channels.size()); i++)
    {
        const gs::analog::Channel& channel = channels[static_cast<size_t>(i)];
        char buf[48];
        snprintf(buf, sizeof(buf), "%s  %d MHz", channel.name.c_str(), channel.mhz);
        if (this->drawMenuItem(buf, i, true))
        {
            gs::analog::selectChannel(i);
            s_settingsStorage.saveGroundStationConfig();
            exit = true;
        }
    }

    if (exit || this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// The choice that a setting of the Avatar VTX has.
static int avatarChoice(const gs::avatar::Settings& settings, const gs::avatar::VtxSetting& setting)
{
    const int value = settings.vtxValue(setting);
    for (size_t n = 0; n < setting.choices.size(); n++)
    {
        if (setting.choices[n].value == value)
        {
            return static_cast<int>(n);
        }
    }
    return setting.usual;
}

//===================================================================================
//===================================================================================
// For the menu.
static const char* avatarValueName(const gs::avatar::Settings& settings, const gs::avatar::VtxSetting& setting)
{
    return setting.choices[static_cast<size_t>(avatarChoice(settings, setting))].name.c_str();
}

//===================================================================================
//===================================================================================
static const gs::avatar::VtxSetting& avatarSetting(uint8_t number)
{
    const std::vector<gs::avatar::VtxSetting>& all = gs::avatar::vtxSettings();
    return *std::find_if(all.begin(), all.end(), [number](const gs::avatar::VtxSetting& setting) { return setting.number == number; });
}

//===================================================================================
//===================================================================================
// Top-level menu of the Walksnail Avatar mode. Its link chooses the best video by itself.
void OSDMenuController::drawAvatarMainMenu()
{
    char buf[128];
    snprintf(buf, sizeof(buf), "Walksnail Avatar  (GS v%s.%d)##avatar_title", FW_VERSION, PACKET_VERSION);
    this->drawMenuTitle(buf);

    if (this->drawMenuItem("Search & Connect...##avatar_connect", 0))
    {
        this->goForward(OSDMenuId::Search, 1);
        return;
    }

    if (this->drawMenuItem("Picture...##avatar_picture", 1))
    {
        this->goForward(OSDMenuId::AvatarPicture, 0);
        return;
    }

    if (this->drawMenuItem("VTX Settings...##avatar_vtx", 2))
    {
        this->goForward(OSDMenuId::AvatarVtx, 0);
        return;
    }

    if (this->drawMenuItem("Ground Station Settings...##avatar_gs", 3))
    {
        this->goForward(OSDMenuId::GSSettings, 0);
        return;
    }

    drawLargeGapIfTallScreen();
    this->drawGroundStorageStatus("avatar_status_gs");
    // Only a connected VTX tells it.
    const gs::avatar::VtxReport report = gs::avatar::vtxReport();
    if (!report.storage.empty())
    {
        const bool formatting = gs::avatar::waitingRequests().format_storage;
        this->drawStorageStatus("VTX Storage: " + (formatting ? "Formatting" : report.storage) + "##avatar_status_vtx", report.storage_low && !formatting);
    }

    if (this->exitKeyPressed())
    {
        this->visible = false;
    }
}

//===================================================================================
//===================================================================================
// The rows of all settings of a page, beginning with this one, and the one that resets them. Returns whether Left or Right
// changed one: Left does not leave the page then.
bool OSDMenuController::drawAvatarVtxSettings(gs::avatar::VtxSetting::Page page, int item)
{
    gs::avatar::Settings settings = gs::avatar::settings();
    const gs::avatar::Settings before = settings;
    bool adjusted = false;
    for (const gs::avatar::VtxSetting& setting : gs::avatar::vtxSettings())
    {
        // The power has a page of its own: on the way to another value, the ones between are not sent.
        if (setting.page != page || setting.number == gs::avatar::kVtxPowerSetting)
        {
            continue;
        }
        const int chosen = avatarChoice(settings, setting);
        const int last = static_cast<int>(setting.choices.size()) - 1;
        int next = chosen;
        const bool pressed = this->adjustSelectedValue(item, next, 0, last);
        adjusted |= pressed;
        char buf[96];
        snprintf(buf, sizeof(buf), "<>%s: %s##%s", setting.name, avatarValueName(settings, setting), setting.key);
        const bool entered = this->drawMenuItem(buf, item, true);
        if (pressed || entered)
        {
            next = entered ? (chosen + 1) % (last + 1) : next;
            settings.vtx_values[setting.number] = setting.choices[static_cast<size_t>(next)].value;
        }
        item++;
    }
    if (this->drawMenuItem("Reset to Defaults##avatar_reset", item, true))
    {
        settings.resetVtxValues(page);
    }
    if (settings != before)
    {
        gs::avatar::setSettings(settings);
        s_settingsStorage.saveGroundStationConfig();
    }
    return adjusted;
}

//===================================================================================
//===================================================================================
// Whether the VTX took what was changed.
void OSDMenuController::drawAvatarVtxReport()
{
    const gs::avatar::VtxReport::Progress progress = gs::avatar::vtxReport().progress;
    if (progress == gs::avatar::VtxReport::Progress::Waiting)
    {
        this->drawStatus("Waiting for the VTX##avatar_report");
    }
    else if (progress == gs::avatar::VtxReport::Progress::Ignored)
    {
        this->drawStatusError("The VTX did not confirm all settings##avatar_report");
    }
}

//===================================================================================
//===================================================================================
// The settings of the camera in the VTX.
void OSDMenuController::drawAvatarPictureMenu()
{
    this->drawMenuTitle("Walksnail Avatar -> Picture");

    const gs::avatar::VtxReport report = gs::avatar::vtxReport();
    const std::optional<gs::avatar::PictureFormat> wanted = gs::avatar::waitingRequests().format;
    char buf[96];
    const std::string format = wanted ? wanted->name() + " (changing)" : report.format ? report.format->name() : "Unknown";
    snprintf(buf, sizeof(buf), "Resolution: %s##avatar_format", format.c_str());
    // Not among the settings below: the video stops while it changes.
    if (this->drawMarkedMenuItem(buf, 0, true, gs::menu::imgui::MenuItemMark::Opens))
    {
        const auto chosen = std::find(gs::avatar::kPictureFormats.begin(), gs::avatar::kPictureFormats.end(),
                                      wanted ? *wanted : report.format.value_or(gs::avatar::PictureFormat()));
        this->goToChoices(OSDMenuId::AvatarPictureFormat,
                          chosen == gs::avatar::kPictureFormats.end() ? -1 : static_cast<int>(chosen - gs::avatar::kPictureFormats.begin()));
        return;
    }
    const bool adjusted = this->drawAvatarVtxSettings(gs::avatar::VtxSetting::Page::Picture, 1);
    this->drawAvatarVtxReport();

    if (!adjusted && this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Selection of the size and rate of the picture. Which one the VTX sends is known only while it is connected.
void OSDMenuController::drawAvatarPictureFormatMenu()
{
    this->drawMenuTitle("Picture -> Resolution");

    bool exit = false;
    for (int i = 0; i < static_cast<int>(gs::avatar::kPictureFormats.size()); i++)
    {
        const gs::avatar::PictureFormat& format = gs::avatar::kPictureFormats[static_cast<size_t>(i)];
        if (this->drawMenuItem(format.name().c_str(), i))
        {
            // The same again would only stop the video. The Linux GS is built as C++17, which makes no != of ==.
            if (!(gs::avatar::vtxReport().format == format))
            {
                gs::avatar::askVtx({format, std::nullopt});
            }
            exit = true;
        }
    }
    this->drawStatus("The video stops for some seconds##avatar_format_status");

    if (exit || this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// The settings of the VTX itself: how strongly it sends, and how it records. The recording is started with R.
void OSDMenuController::drawAvatarVtxMenu()
{
    this->drawMenuTitle("Walksnail Avatar -> VTX Settings");

    const gs::avatar::VtxSetting& power = avatarSetting(gs::avatar::kVtxPowerSetting);
    const gs::avatar::Settings settings = gs::avatar::settings();
    const int chosen = avatarChoice(settings, power);
    char buf[96];
    snprintf(buf, sizeof(buf), "%s: %s##avatar_vtx_power", power.name, avatarValueName(settings, power));
    if (this->drawMarkedMenuItem(buf, 0, true, gs::menu::imgui::MenuItemMark::Opens))
    {
        this->goToChoices(OSDMenuId::AvatarVtxPower, chosen);
        return;
    }
    const bool adjusted = this->drawAvatarVtxSettings(gs::avatar::VtxSetting::Page::Vtx, 1);
    // Behind the settings, among which the power is counted too, and the row that resets them.
    const std::vector<gs::avatar::VtxSetting>& all = gs::avatar::vtxSettings();
    const auto item = 1 + std::count_if(all.begin(), all.end(), [](const gs::avatar::VtxSetting& setting) { return setting.page == gs::avatar::VtxSetting::Page::Vtx; });
    if (gs::avatar::vtxReport().has_storage && this->drawMenuItem("Format Storage...##avatar_format_storage", static_cast<int>(item), true))
    {
        this->goForward(OSDMenuId::AvatarFormatStorage, 1);
        return;
    }
    this->drawAvatarVtxReport();

    if (!adjusted && this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
void OSDMenuController::drawAvatarVtxPowerMenu()
{
    this->drawMenuTitle("VTX Settings -> VTX Power");

    const gs::avatar::VtxSetting& power = avatarSetting(gs::avatar::kVtxPowerSetting);
    bool exit = false;
    for (int i = 0; i < static_cast<int>(power.choices.size()); i++)
    {
        const gs::avatar::VtxSetting::Choice& choice = power.choices[static_cast<size_t>(i)];
        if (this->drawMenuItem(choice.name.c_str(), i))
        {
            gs::avatar::Settings settings = gs::avatar::settings();
            settings.vtx_values[power.number] = choice.value;
            gs::avatar::setSettings(settings);
            s_settingsStorage.saveGroundStationConfig();
            exit = true;
        }
    }
    this->drawStatus("More power needs more cooling##avatar_power_status");

    if (exit || this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// The channel, the two ways to a VTX (bind it to this ground station, or take over the pairing of its goggles), and
// forgetting it.
void OSDMenuController::drawAvatarConnectItems()
{
    const gs::avatar::Settings settings = gs::avatar::settings();
    char buf[96];
    snprintf(buf, sizeof(buf), "Channel: %s##avatar_channel", gs::avatar::channelName(settings.channel_mhz).c_str());
    if (this->drawMenuChoiceItem(buf, 1))
    {
        const auto chosen = std::find(gs::avatar::kChannelsMhz.begin(), gs::avatar::kChannelsMhz.end(), settings.channel_mhz);
        this->goToChoices(OSDMenuId::AvatarChannel, static_cast<int>(chosen - gs::avatar::kChannelsMhz.begin()));
        return;
    }

    const bool pairing = gs::avatar::pairingWanted();
    const bool binding = gs::avatar::bindingId() != 0;
    // Needs no question before it: the saved link stays until the bind button on the VTX is pressed and the VTX confirms.
    // The space keeps the dots in the text: at the end they would be the mark of a page.
    if (this->drawMenuItem(binding ? "Cancel Binding##avatar_bind" : "Bind VTX... ##avatar_bind", 2))
    {
        if (binding)
        {
            gs::avatar::cancelPairing();
        }
        else
        {
            gs::avatar::startBinding();
        }
        this->close();
        return;
    }

    if (this->drawMenuItem(pairing ? "Cancel Cloning##avatar_pair" : "Clone Goggles Pairing... ##avatar_pair", 3))
    {
        if (pairing)
        {
            gs::avatar::cancelPairing();
        }
        else
        {
            gs::avatar::startPairing();
        }
        this->close();
        return;
    }

    if (settings.isPaired() && this->drawMenuItem("Unpair this GS...##avatar_unpair", 4))
    {
        this->goForward(OSDMenuId::AvatarUnpair, 1);
        return;
    }

    drawLargeGapIfTallScreen();
    if (const std::string error = gs::avatar::bindingError(); !error.empty())
    {
        this->drawStatusError(error.c_str());
    }
    if (settings.isPaired())
    {
        snprintf(buf, sizeof(buf), "Goggles %08X, VTX %08X##avatar_ids", static_cast<unsigned>(settings.goggles), static_cast<unsigned>(settings.vtx));
        this->drawStatus(buf);
    }
    else
    {
        this->drawStatus("Not paired##avatar_ids");
    }
}

//===================================================================================
//===================================================================================
// Begins at Cancel: a VTX that was bound to this ground station needs its bind button afterwards.
void OSDMenuController::drawAvatarUnpairMenu()
{
    this->drawMenuTitle("Unpair this GS?");
    if (this->drawMenuItem("Unpair", 0))
    {
        gs::avatar::unpair();
        s_settingsStorage.saveGroundStationConfig();
        this->close();
        return;
    }
    if (this->drawMenuItem("Cancel", 1) || this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Begins at Cancel: nothing brings the recordings back.
void OSDMenuController::drawAvatarFormatStorageMenu()
{
    this->drawMenuTitle("Format VTX Storage?");
    if (this->drawMenuItem("Format", 0))
    {
        gs::avatar::formatVtxStorage();
        this->goBack();
        return;
    }
    const bool cancelled = this->drawMenuItem("Cancel", 1);
    if (gs::avatar::vtxReport().connected)
    {
        this->drawStatus("Deletes all recordings in the VTX##avatar_format_storage_status");
    }
    else
    {
        this->drawStatusError("The VTX is not connected##avatar_format_storage_status");
    }
    if (cancelled || this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Selection of the channel, named by its number and frequency.
void OSDMenuController::drawAvatarChannelMenu()
{
    this->drawMenuTitle("Walksnail Avatar -> Channel");

    bool exit = false;
    for (int i = 0; i < static_cast<int>(gs::avatar::kChannelsMhz.size()); i++)
    {
        const int mhz = gs::avatar::kChannelsMhz[static_cast<size_t>(i)];
        if (this->drawMenuItem(gs::avatar::channelName(mhz).c_str(), i, true))
        {
            gs::avatar::Settings settings = gs::avatar::settings();
            settings.channel_mhz = mhz;
            gs::avatar::setSettings(settings);
            s_settingsStorage.saveGroundStationConfig();
            exit = true;
        }
    }

    if (exit || this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Top-level menu of the OpenIPC modes (WFB-ng and APFPV share its structure).
void OSDMenuController::drawOpenIpcMainMenu(Ground2Air_Config_Packet& /*config*/)
{
    auto& oc = s_openipcConfig;
    const bool apfpv = currentTransportKind() == gs::core::TransportKind::OpenIpcApfpv;
    {
        char buf[128];
        snprintf(buf,
                 sizeof(buf),
                 "%s  (GS v%s.%d)##openipc_title",
                 apfpv ? "OpenIPC APFPV" : "OpenIPC WFB-ng",
                 FW_VERSION,
                 PACKET_VERSION);
        this->drawMenuTitle(buf);
    }

    if (this->drawMenuItem("Search & Connect...##openipc_connect", 0))
    {
        this->goForward(OSDMenuId::Search, 1);
        return;
    }

    {
        // APFPV: the channel of the camera's access point (changed on the camera).
        const int channel = apfpv ? oc.apfpv_channel : oc.wifi_channel;
        char buf[64];
        snprintf(buf, sizeof(buf), "Wifi Channel: %d##openipc_ch", channel);
        if (this->drawMenuChoiceItem(buf, 1))
        {
            this->goToChoices(OSDMenuId::OpenIpcChannel, getWifiChannelIndex(channel));
            return;
        }
    }

    if (this->drawMenuItem("Camera Settings...##openipc_camera", 2))
    {
        this->loadOpenIpcCameraSettings();
        this->goForward(OSDMenuId::OpenIpcCameraSettings, 0);
        return;
    }

    if (this->drawMenuItem("Ground Station Settings...##openipc_gs", 3))
    {
        this->goForward(OSDMenuId::GSSettings, 0);
        return;
    }

    drawLargeGapIfTallScreen();

    if (s_openipcControl != nullptr)
    {
        // Short lines (key error, WFB-ng adapter count, APFPV search progress); the counters are
        // on the Statistics overlay.
        const std::vector<std::string> lines = s_openipcControl->openIpcStatusLines();
        for (size_t i = 0; i < lines.size(); i++)
        {
            this->drawStatus((lines[i] + "##openipc_main_status" + std::to_string(i)).c_str());
        }
    }

    this->drawGroundStorageStatus("openipc_status_gs");

    if (this->exitKeyPressed())
    {
        this->visible = false;
    }
}

//===================================================================================
//===================================================================================
// OpenIPC channel selection (both bands). WFB-ng: the channel the adapters listen on
// (the camera's own channel is set on the camera). APFPV: the camera is asked to move its
// access point there, or, while it is not joined, the search starts there.
void OSDMenuController::drawOpenIpcChannelMenu(Ground2Air_Config_Packet& /*config*/)
{
    this->drawMenuTitle("OpenIPC -> Wifi Channel");

    const bool apfpv = currentTransportKind() == gs::core::TransportKind::OpenIpcApfpv;
    bool exit = false;
    for (int i = 0; i < WIFI_CHANNELS_COUNT; i++)
    {
        const int channel = WIFI_CHANNELS_BY_INDEX[i];
        char buf[48];
        formatWifiChannelLabel(buf, sizeof(buf), channel);
        if (this->drawMenuItem(buf, i, true))
        {
            if (apfpv)
            {
                if (s_openipcControl != nullptr)
                {
                    s_openipcControl->requestOpenIpcCameraChannel(channel);
                }
            }
            else if (s_openipcConfig.wifi_channel != channel)
            {
                s_openipcConfig.wifi_channel = channel;
                commitOpenIpcConfig();
            }
            exit = true;
        }
    }

    if (exit || this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// OpenIPC link settings: TX adapter, channel width, FEC adaptation, uplink radio parameters, key, link id
// and a short link status (the counters are on the Statistics overlay). APFPV has no
// wfb-ng uplink: its adapter carries both TX and RX.
void OSDMenuController::drawOpenIpcLinkMenu(Ground2Air_Config_Packet& /*config*/)
{
    auto& oc = s_openipcConfig;
    this->drawMenuTitle("GS Settings -> Link and Wifi Settings");

    char buf[96];
    if (currentTransportKind() == gs::core::TransportKind::OpenIpcApfpv)
    {
        drawOpenIpcApfpvLinkRows();
        return;
    }

    // The adapter that transmits (uplink, adaptive link, telemetry); all adapters receive.
    // The same GS setting as the TX Adapter of the esp32 RAW, Avatar and Analog modes.
    {
        const std::string& tx_interface = s_groundstation_config.txInterface;
        snprintf(buf, sizeof(buf), "TX Adapter: %s##openipc_tx_interface", adapterDisplayName(tx_interface).c_str());
        if (this->drawMenuChoiceItem(buf, 0))
        {
            const std::vector<std::string> interfaces = copyCurrentTransportInterfaces();
            const auto it = std::find(interfaces.begin(), interfaces.end(), tx_interface);
            this->goToChoices(OSDMenuId::GSTxInterface,
                            it != interfaces.end() ? static_cast<int>(std::distance(interfaces.begin(), it)) + 1
                              : tx_interface == "auto"  ? 0
                                                        : -1);
        }
    }

    // The GS side only: the camera's width is set on the camera, and both must match.
    snprintf(buf, sizeof(buf), "GS Bandwidth: %d MHz##openipc_bw", oc.bandwidth_mhz);
    if (this->drawMenuItem(buf, 1))
    {
        oc.bandwidth_mhz = oc.bandwidth_mhz >= 40 ? 20 : 40;
        commitOpenIpcConfig();
    }

    snprintf(buf, sizeof(buf), "FEC Adaptation: %s##openipc_fec", oc.fec_adaptation ? "On" : "Off");
    if (this->drawMenuItem(buf, 2))
    {
        oc.fec_adaptation = !oc.fec_adaptation;
        commitOpenIpcConfig();
    }

    bool adjusted = this->drawTxPowerItem(3, 1);
    adjusted |= this->drawTxPowerItem(4, 2);

    const int old_tx_mcs = oc.tx_mcs;
    if (adjustSelectedValue(5, oc.tx_mcs, 0, 7))
    {
        adjusted = true;
        if (oc.tx_mcs != old_tx_mcs)
        {
            commitOpenIpcConfig();
        }
    }
    snprintf(buf, sizeof(buf), "<>TX MCS: %d##openipc_mcs", oc.tx_mcs);
    this->drawMenuItem(buf, 5);

    // What the GS sends; the camera's STBC and LDPC are on Camera Settings -> Link.
    snprintf(buf, sizeof(buf), "GS TX STBC: %s##openipc_stbc", oc.tx_stbc ? "On" : "Off");
    if (this->drawMenuItem(buf, 6))
    {
        oc.tx_stbc = !oc.tx_stbc;
        commitOpenIpcConfig();
    }

    snprintf(buf, sizeof(buf), "GS TX LDPC: %s##openipc_ldpc", oc.tx_ldpc ? "On" : "Off");
    if (this->drawMenuItem(buf, 7))
    {
        oc.tx_ldpc = !oc.tx_ldpc;
        commitOpenIpcConfig();
    }

    if (s_openipcControl != nullptr)
    {
        const char* key = s_openipcControl->usesCustomWfbKey() ? "Custom" : "Default";
        snprintf(buf, sizeof(buf), "WFB-ng Key: %s##openipc_key", key);
        if (this->drawMenuChoiceItem(buf, 8))
        {
            this->goForward(OSDMenuId::OpenIpcKey, 0);
        }
    }
    drawLargeGapIfTallScreen();
    snprintf(buf, sizeof(buf), "Link ID: %u##openipc_link_id", static_cast<unsigned>(oc.link_id));
    this->drawStatus(buf);
    if (s_openipcControl != nullptr)
    {
        const std::vector<std::string> lines = s_openipcControl->openIpcStatusLines();
        for (size_t i = 0; i < lines.size(); i++)
        {
            this->drawStatus((lines[i] + "##openipc_link_status" + std::to_string(i)).c_str());
        }
    }

    if (!adjusted && this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Import a WFB-ng ground key or confirm removal of the local override.
void OSDMenuController::drawOpenIpcKeyMenu(bool confirm_restore)
{
    if (!s_openipcControl || currentTransportKind() != gs::core::TransportKind::OpenIpcWfb)
    {
        this->goBack();
        return;
    }
    this->drawMenuTitle("WFB-ng Key");
    if (confirm_restore)
    {
        this->drawStatus("Remove the saved key and use the default?");
        if (this->drawMenuItem("Cancel", 0) || this->exitKeyPressed())
        {
            this->goBack();
        }
        else if (this->drawMenuItem("Restore Default Key", 1))
        {
            s_openipcControl->restoreWfbKey();
            this->goBack();
        }
        return;
    }
    this->drawStatus(s_openipcControl->usesCustomWfbKey() ? "Current key: Custom" : "Current key: Default");
#ifdef __ANDROID__
    this->drawStatus("Choose the camera's matching gs.key");
#else
    this->drawStatus("Put gs.key at the root of a FAT32 USB drive");
#endif
    if (this->drawMenuItem("Import Key", 0))
    {
        s_openipcControl->importWfbKey();
    }
    if (this->drawMenuChoiceItem("Restore Default Key", 1))
    {
        this->goForward(OSDMenuId::OpenIpcRestoreKey, 0);
    }
    const auto message = s_openipcControl->wfbKeyMessage();
    if (!message.empty())
    {
        this->drawStatus(message.c_str());
    }
    if (this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// APFPV uses one USB slot for both directions, independently of the RAW TX interface.
void OSDMenuController::drawOpenIpcApfpvAdapterMenu()
{
    std::vector<std::string> names;
    for (int slot = 1; slot <= OpenIpcConfig::kApfpvAdapterCount; ++slot)
    {
        names.push_back(OpenIpcConfig::apfpvAdapterLabel(slot));
    }
    const int chosen = this->drawTxAdapterChoice(names);
    if (chosen >= 0 && s_openipcConfig.apfpv_adapter != chosen)
    {
        s_openipcConfig.apfpv_adapter = chosen;
        commitOpenIpcConfig();
    }
    if (chosen >= 0 || this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// APFPV link settings: the station adapter, the TX power of both, the channel width, whether a lost
// camera is looked for on every channel, the SSID and the join state.
void OSDMenuController::drawOpenIpcApfpvLinkRows()
{
    auto& oc = s_openipcConfig;
    char buf[96];

    const std::string adapter = OpenIpcConfig::apfpvAdapterLabel(oc.apfpv_adapter);
    snprintf(buf, sizeof(buf), "TX Adapter: %s##openipc_apfpv_adapter", adapter.c_str());
    if (this->drawMenuChoiceItem(buf, 0))
    {
        this->goToChoices(OSDMenuId::OpenIpcApfpvAdapter, oc.apfpv_adapter);
        return;
    }

    bool adjusted = this->drawTxPowerItem(1, 1);
    adjusted |= this->drawTxPowerItem(2, 2);

    // The station follows the camera's channel width up to this.
    snprintf(buf, sizeof(buf), "Max Width: %d MHz##openipc_apfpv_width", oc.apfpv_max_width_mhz);
    if (this->drawMenuItem(buf, 3))
    {
        oc.apfpv_max_width_mhz = oc.apfpv_max_width_mhz >= 80 ? 20 : oc.apfpv_max_width_mhz * 2;
        commitOpenIpcConfig();
    }

    snprintf(buf, sizeof(buf), "Full Scan on Loss: %s##openipc_apfpv_scan", oc.apfpv_full_scan ? "On" : "Off");
    if (this->drawMenuItem(buf, 4))
    {
        oc.apfpv_full_scan = !oc.apfpv_full_scan;
        commitOpenIpcConfig();
    }

    // Addresses, packets and the other counters are on the Statistics overlay.
    drawLargeGapIfTallScreen();
    snprintf(buf, sizeof(buf), "SSID: %s##openipc_apfpv_ssid", oc.apfpv_ssid.c_str());
    this->drawStatus(buf);
    if (s_openipcControl != nullptr)
    {
        const std::vector<std::string> lines = s_openipcControl->openIpcStatusLines();
        for (size_t i = 0; i < lines.size(); i++)
        {
            this->drawStatus((lines[i] + "##openipc_apfpv_status" + std::to_string(i)).c_str());
        }
    }

    if (!adjusted && this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// A row that shows a camera setting and opens its choices. Before the settings are read it
// shows "-" and opens nothing, so the rows keep their places.
bool OSDMenuController::drawOpenIpcCameraChoiceItem(const OpenIpcCameraSettings& camera,
                                                    OpenIpcCameraSetting setting,
                                                    int item)
{
    const std::string current = openIpcCameraSettingValue(setting, camera.values);
    std::string label = camera.loaded ? openIpcCameraValueLabel(setting, current) : std::string("-");
    if (camera.loaded && setting == OpenIpcCameraSetting::VideoMode && current.empty())
    {
        // No mode of the camera's list was set yet.
        label = camera.values.size + " " + std::to_string(camera.values.fps) + " fps";
    }
    const std::string caption = std::string(openIpcCameraSettingName(setting)) + ": " + label + "##openipc_cam_" +
                                std::to_string(static_cast<int>(setting));
    if (!this->drawMenuChoiceItem(caption.c_str(), item) || !camera.loaded ||
        (setting == OpenIpcCameraSetting::VideoMode && camera.video_modes.empty()))
    {
        return false;
    }
    this->m_camera_choice_setting = setting;
    const std::vector<OpenIpcCameraChoice> options = openIpcCameraChoices(setting, camera);
    int selected = -1;
    for (size_t i = 0; i < options.size(); i++)
    {
        selected = options[i].value == current ? static_cast<int>(i) : selected;
    }
    this->goToChoices(OSDMenuId::OpenIpcCameraChoice, selected);
    return true;
}

//===================================================================================
//===================================================================================
// A row that switches a camera setting on and off, "-" while its value is not known. The
// radio settings are only sent when nothing else is on the way: a restart takes long.
void OSDMenuController::drawOpenIpcCameraSwitchItem(const OpenIpcCameraSettings& camera,
                                                    OpenIpcCameraSetting setting,
                                                    int item)
{
    const bool radio = setting == OpenIpcCameraSetting::Stbc || setting == OpenIpcCameraSetting::Ldpc;
    const bool known = camera.loaded && (!radio || camera.values.radio == OpenIpcCameraRadioState::Available);
    const bool on = openIpcCameraSettingValue(setting, camera.values) == "true";
    const std::string caption = std::string(openIpcCameraSettingName(setting)) + ": " +
                                (!known ? "-" : (on ? "On" : "Off")) + "##openipc_cam_" +
                                std::to_string(static_cast<int>(setting));
    if (this->drawMenuItem(caption.c_str(), item) && known &&
        (!radio || camera.state == OpenIpcCameraSettingsState::Ready))
    {
        s_openipcControl->applyOpenIpcCameraSetting(setting, on ? "false" : "true");
    }
}

//===================================================================================
//===================================================================================
// "Saving...", "Saved" or the error of the last request to the camera.
void OSDMenuController::drawOpenIpcCameraMessage(const OpenIpcCameraSettings& camera)
{
    if (camera.state == OpenIpcCameraSettingsState::Unsupported || camera.message.empty())
    {
        return;
    }
    const std::string line = camera.message + "##openipc_cam_status";
    if (camera.state == OpenIpcCameraSettingsState::Unreachable ||
        camera.state == OpenIpcCameraSettingsState::Error ||
        camera.state == OpenIpcCameraSettingsState::NeedPassword)
    {
        this->drawStatusError(line.c_str());
    }
    else
    {
        this->drawStatus(line.c_str());
    }
}

//===================================================================================
//===================================================================================
// Camera Settings -> Picture: the camera's video settings and the lens profile.
void OSDMenuController::drawOpenIpcCameraPictureMenu(Ground2Air_Config_Packet& /*config*/)
{
    this->drawMenuTitle("Camera Settings -> Picture");

    const OpenIpcCameraSettings camera =
        s_openipcControl != nullptr ? s_openipcControl->openIpcCameraSettings() : OpenIpcCameraSettings();
    int item = 0;
    if (camera.state != OpenIpcCameraSettingsState::Unsupported)
    {
        if (camera.api == OpenIpcCameraApi::Apfpv)
        {
            // APFPV firmware: its video modes and Flip Image.
            if (this->drawOpenIpcCameraChoiceItem(camera, OpenIpcCameraSetting::VideoMode, item++))
            {
                return;
            }
            this->drawOpenIpcCameraSwitchItem(camera, OpenIpcCameraSetting::FlipImage, item++);
        }
        else
        {
            // No bitrate: the camera's alink sets it from the GS reports and would soon
            // replace a value chosen here.
            for (OpenIpcCameraSetting setting :
                 {OpenIpcCameraSetting::Size, OpenIpcCameraSetting::Fps, OpenIpcCameraSetting::Codec})
            {
                if (this->drawOpenIpcCameraChoiceItem(camera, setting, item++))
                {
                    return;
                }
            }
            this->drawOpenIpcCameraSwitchItem(camera, OpenIpcCameraSetting::Flip, item++);
            this->drawOpenIpcCameraSwitchItem(camera, OpenIpcCameraSetting::Mirror, item++);
        }
    }

    if (this->drawMenuItem("Lens Correction...##openipc_lens", item))
    {
        this->m_lens_correction_original = s_lensCorrectionState;
        this->goForward(OSDMenuId::GSLensCorrection, 0);
        return;
    }

    drawLargeGapIfTallScreen();
    this->drawOpenIpcCameraMessage(camera);

    if (this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Camera Settings -> Link (WFB-ng): how the camera transmits. alink leaves STBC and LDPC as
// they are saved on the camera, which uses them after a restart. Restarting ends the video
// for about half a minute, so it is a row of its own, shown only when there is a reason.
void OSDMenuController::drawOpenIpcCameraLinkMenu(Ground2Air_Config_Packet& /*config*/)
{
    this->drawMenuTitle("Camera Settings -> Link");

    const OpenIpcCameraSettings camera =
        s_openipcControl != nullptr ? s_openipcControl->openIpcCameraSettings() : OpenIpcCameraSettings();
    const bool ready = camera.loaded && camera.state == OpenIpcCameraSettingsState::Ready;
    if (m_draw_mode == DrawMode::Interactive && ready && camera.values.radio == OpenIpcCameraRadioState::Unknown)
    {
        // The page was opened while the video settings were still being read.
        s_openipcControl->loadOpenIpcCameraRadio();
    }

    this->drawOpenIpcCameraSwitchItem(camera, OpenIpcCameraSetting::Stbc, 0);
    this->drawOpenIpcCameraSwitchItem(camera, OpenIpcCameraSetting::Ldpc, 1);
    if (camera.loaded && camera.restart_needed)
    {
        if (this->drawMenuItem("Restart Camera to Apply##openipc_cam_restart", 2) && ready)
        {
            s_openipcControl->restartOpenIpcCamera();
        }
    }

    drawLargeGapIfTallScreen();
    this->drawOpenIpcCameraMessage(camera);
    this->drawStatus("STBC needs 2 TX antennas##openipc_cam_stbc_hint");

    if (this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// OpenIPC camera settings: pages for the picture, the radio link (WFB-ng) and the OSD,
// recording on the camera, and getting in touch with the camera.
void OSDMenuController::drawOpenIpcCameraSettingsMenu(Ground2Air_Config_Packet& /*config*/)
{
    this->drawMenuTitle("OpenIPC -> Camera Settings");

    // The camera's settings, read from its web server (WFB-ng over the wfb-ng tunnel,
    // APFPV over the station's link; builds without OpenIPC report Unsupported).
    const OpenIpcCameraSettings camera =
        s_openipcControl != nullptr ? s_openipcControl->openIpcCameraSettings() : OpenIpcCameraSettings();
    const bool supported = camera.state != OpenIpcCameraSettingsState::Unsupported;
    int item = 0;

    if (this->drawMenuItem("Picture...##openipc_picture", item++))
    {
        this->goForward(OSDMenuId::OpenIpcCameraPicture, 0);
        return;
    }

    if (supported && camera.api == OpenIpcCameraApi::Majestic)
    {
        if (this->drawMenuItem("Link...##openipc_cam_link", item++))
        {
            s_openipcControl->loadOpenIpcCameraRadio();
            this->goForward(OSDMenuId::OpenIpcCameraLink, 0);
            return;
        }
    }

    if (this->drawMenuItem("OSD...##openipc_osd", item++))
    {
        this->goForward(OSDMenuId::OpenIpcOsd, 0);
        return;
    }

    if (supported)
    {
        this->drawOpenIpcCameraSwitchItem(camera, OpenIpcCameraSetting::Records, item++);
    }

    if (supported && camera.state == OpenIpcCameraSettingsState::NeedPassword && menuKeyboardAvailable())
    {
        if (this->drawMenuItem("Enter Camera Password...##openipc_cam_password", item))
        {
            this->m_keyboard.reset("");
            this->goForward(OSDMenuId::TextKeyboard, 0);
            return;
        }
    }
    else if (camera.state == OpenIpcCameraSettingsState::Unreachable ||
             camera.state == OpenIpcCameraSettingsState::Error ||
             camera.state == OpenIpcCameraSettingsState::NeedPassword)
    {
        if (this->drawMenuItem("Retry##openipc_cam_retry", item))
        {
            this->loadOpenIpcCameraSettings();
        }
    }

    drawLargeGapIfTallScreen();
    this->drawOpenIpcCameraMessage(camera);
    if (camera.state == OpenIpcCameraSettingsState::NeedPassword && !menuKeyboardAvailable())
    {
        this->drawStatus("Set camera_passwords in gs.ini##openipc_cam_hint");
    }
    // The OSD settings belong to the camera; an APFPV camera is known once joined.
    const std::string camera_key = currentOpenIpcCameraKey();
    char buf[96];
    if (camera_key.empty())
    {
        snprintf(buf, sizeof(buf), "Camera: not known yet (OSD: default layout)##openipc_camera_key");
    }
    else
    {
        snprintf(buf, sizeof(buf), "Camera: %s##openipc_camera_key", camera_key.c_str());
    }
    this->drawStatus(buf);

    if (supported && m_draw_mode == DrawMode::Interactive)
    {
        // A password that worked is kept for the camera, tried first next time.
        if (camera.state == OpenIpcCameraSettingsState::Ready && !camera.password.empty() &&
            camera.password != this->m_camera_password_saved)
        {
            if (s_settingsStorage.openIpcCameraPassword(camera_key) != camera.password)
            {
                s_settingsStorage.saveOpenIpcCameraPassword(camera_key, camera.password);
            }
            this->m_camera_password_saved = camera.password;
        }
        // No known password worked: ask before the keyboard opens, once per visit (a
        // user without a controller would otherwise be stuck in the keyboard).
        if (camera.state == OpenIpcCameraSettingsState::NeedPassword && !this->m_camera_password_prompted &&
            menuKeyboardAvailable())
        {
            this->m_camera_password_prompted = true;
            this->goForward(OSDMenuId::OpenIpcCameraPassword, 0);
            return;
        }
    }

    if (this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Starts reading the camera's video settings with its stored password first, then the
// camera_passwords list.
void OSDMenuController::loadOpenIpcCameraSettings()
{
    if (s_openipcControl == nullptr)
    {
        return;
    }
    const std::string stored = s_settingsStorage.openIpcCameraPassword(currentOpenIpcCameraKey());
    std::vector<std::string> passwords;
    if (!stored.empty())
    {
        passwords.push_back(stored);
    }
    for (const std::string& password : splitOpenIpcCameraPasswords(s_openipcConfig.camera_passwords))
    {
        passwords.push_back(password);
    }
    s_openipcControl->loadOpenIpcCameraSettings(passwords);
    this->m_camera_password_prompted = false;
    this->m_camera_password_saved = stored;
}

//===================================================================================
//===================================================================================
// The build has the on-screen keyboard.
bool OSDMenuController::menuKeyboardAvailable()
{
#if defined(GS_MENU_KEYBOARD)
    return true;
#else
    return false;
#endif
}

//===================================================================================
//===================================================================================
// Choices of one camera setting (Resolution, FPS, Codec, an APFPV camera's Video Mode); picking one writes it to the camera.
void OSDMenuController::drawOpenIpcCameraChoiceMenu(Ground2Air_Config_Packet& /*config*/)
{
    const OpenIpcCameraSetting setting = this->m_camera_choice_setting;
    const std::string title = std::string("Camera Settings -> ") + openIpcCameraSettingName(setting);
    this->drawMenuTitle(title.c_str());

    const OpenIpcCameraSettings camera =
        s_openipcControl != nullptr ? s_openipcControl->openIpcCameraSettings() : OpenIpcCameraSettings();
    if (!camera.loaded)
    {
        this->goBack();
        return;
    }
    const std::vector<OpenIpcCameraChoice> options = openIpcCameraChoices(setting, camera);
    const std::string current = openIpcCameraSettingValue(setting, camera.values);
    bool exit = false;
    for (size_t i = 0; i < options.size(); i++)
    {
        const std::string caption =
            openIpcCameraValueLabel(setting, options[i].value) + "##openipc_cam_choice" + std::to_string(i);
        if (this->drawMenuItem(caption.c_str(), static_cast<int>(i), true))
        {
            if (options[i].value != current)
            {
                s_openipcControl->applyOpenIpcCameraSetting(setting, options[i].value);
            }
            exit = true;
        }
    }

    if (exit || this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Asks whether to open the keyboard for the camera's password (No returns without it).
void OSDMenuController::drawOpenIpcCameraPasswordMenu(Ground2Air_Config_Packet& /*config*/)
{
    this->drawMenuTitle("Camera Settings -> Password");

    if (this->drawMenuItem("Yes, Enter the Password##openipc_cam_password_yes", 0))
    {
        // The keyboard takes this page's place: leaving it returns to Camera Settings.
        this->m_keyboard.reset("");
        this->menuId = OSDMenuId::TextKeyboard;
        this->selectedItem = 0;
        return;
    }
    if (this->drawMenuItem("No##openipc_cam_password_no", 1))
    {
        this->goBack();
        return;
    }

    drawLargeGapIfTallScreen();
    this->drawStatus("Camera password not known.##openipc_cam_password_line1");
    this->drawStatus("Enter it on the keyboard?##openipc_cam_password_line2");

    if (this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// On-screen keyboard for the camera's password, used with the menu keys only (on the Go
// the volume buttons): Down/Up walk the keys column by column, Right types the key, Left
// cancels, R (Vol+ held 5 s) submits, G (Vol- held 5 s) deletes the last character.
void OSDMenuController::drawTextKeyboardMenu(Ground2Air_Config_Packet& /*config*/)
{
    this->drawMenuTitle("Camera Settings -> Password");
    const std::string field = "Password: " + this->m_keyboard.text() + "_##keyboard_text";
    this->drawStatus(field.c_str());
    drawSpacing();

    const bool interactive = m_draw_mode == DrawMode::Interactive;
    bool submit = false;
    const float gap = 3.0f * m_imgui_layout.scale;
    // Ten character columns and the command column, three keys wide for "Space".
    const float key_width = (m_imgui_layout.row_width - gap * (MenuKeyboard::kColumns - 1)) /
                            static_cast<float>(MenuKeyboard::kColumns + 2);
    for (int row = 0; row < MenuKeyboard::kRows; row++)
    {
        for (int column = 0; column < MenuKeyboard::kColumns; column++)
        {
            if (column > 0)
            {
                ImGui::SameLine(0.0f, gap);
            }
            const bool selected = column == this->m_keyboard.column() && row == this->m_keyboard.row();
            const float width = column == MenuKeyboard::kCommandColumn ? key_width * 3.0f : key_width;
            // Labels carry no "##" suffix ('#' is a key): the ID comes from PushID.
            ImGui::PushID(column * MenuKeyboard::kRows + row);
            if (gs::menu::imgui::drawMenuKey(this->m_keyboard.label(column, row).c_str(), width, m_imgui_layout, selected) &&
                interactive)
            {
                this->m_keyboard.select(column, row);
                submit = this->m_keyboard.press() == MenuKeyboard::Result::Submit;
            }
            ImGui::PopID();
        }
    }
    if (interactive)
    {
        appendCapturedLine("    Key: " + this->m_keyboard.label(this->m_keyboard.column(), this->m_keyboard.row()));
    }

    drawSpacing();
    this->drawStatus("Vol+ / Vol-: next / previous key##keyboard_help1");
    this->drawStatus("(down a column, then the next)##keyboard_help2");
    this->drawStatus("Hold Vol+: type, Vol-: cancel##keyboard_help3");
    this->drawStatus("Hold 5 s: Vol+ OK, Vol- delete##keyboard_help4");

    if (!interactive)
    {
        return;
    }
    if (isMenuDownPressed())
    {
        this->m_keyboard.next();
    }
    if (isMenuUpPressed())
    {
        this->m_keyboard.previous();
    }
    if (isMenuItemActivatePressed())
    {
        submit = submit || this->m_keyboard.press() == MenuKeyboard::Result::Submit;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_R, false))
    {
        submit = true;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_G, false))
    {
        this->m_keyboard.backspace();
    }
    if (submit)
    {
        if (!this->m_keyboard.text().empty() && s_openipcControl != nullptr)
        {
            s_openipcControl->tryOpenIpcCameraPassword(this->m_keyboard.text());
        }
        this->goBack();
        return;
    }
    // Not exitKeyPressed(): R and G are the keyboard's.
    if (ImGui::IsKeyPressed(ImGuiKey_E, false))
    {
        this->m_close_menu_requested = true;
        this->goBack();
        return;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow) || ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft, false) ||
        ImGui::IsKeyPressed(ImGuiKey_Escape) || isMenuRightClickPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// OpenIPC OSD of the current camera: font, on/off and the MAVLink element positions.
void OSDMenuController::drawOpenIpcOsdMenu(Ground2Air_Config_Packet& /*config*/)
{
    auto& oc = s_openipcConfig;
    this->drawMenuTitle("Camera Settings -> OSD");

    char buf[96];
    {
        // The font shown (MSP and MAVLink OSD) and chosen for this camera (stored with
        // its OSD settings); in esp32 mode it is on the esp32 Camera Settings page.
        const std::string font = "OSD Font: " + s_flightOSD.currentFontName() + "##openipc_osd_font";
        if (this->drawMenuChoiceItem(font.c_str(), 0))
        {
            const auto& fonts = s_OSDFontStorage->osdFontsList();
            auto it = std::find(fonts.begin(), fonts.end(), s_flightOSD.currentFontName());
            this->goToChoices(OSDMenuId::OSDFont,
                            it != fonts.end() ? static_cast<int>(std::distance(fonts.begin(), it)) : -1);
            return;
        }
    }

    snprintf(buf, sizeof(buf), "Mavlink OSD: %s##openipc_osd_on", oc.osd_enabled ? "On" : "Off");
    if (this->drawMenuItem(buf, 1))
    {
        oc.osd_enabled = !oc.osd_enabled;
        commitOpenIpcCameraOsd();
    }

    if (this->drawMenuItem("Mavlink Elements...##openipc_osd_elements", 2))
    {
        this->goForward(OSDMenuId::OpenIpcOsdElements, 0);
        return;
    }

    drawLargeGapIfTallScreen();
    const std::string protocol =
        s_openipcControl != nullptr ? s_openipcControl->openIpcTelemetryProtocol() : std::string("-");
    snprintf(buf, sizeof(buf), "Telemetry: %s##openipc_osd_proto", protocol.c_str());
    this->drawStatus(buf);
    // MSP DisplayPort OSD is laid out by the flight controller; the positions are MAVLink only.
    this->drawStatus("MSP OSD: laid out by the FC##openipc_osd_note");

    if (this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Positions of the MAVLink virtual OSD elements of the current camera, and their reset.
void OSDMenuController::drawOpenIpcOsdElementsMenu(Ground2Air_Config_Packet& /*config*/)
{
    auto& oc = s_openipcConfig;
    this->drawMenuTitle("OSD -> Mavlink Elements");

    char buf[96];
    const int element_count = static_cast<int>(OpenIpcOsdElement::Count);
    for (int i = 0; i < element_count; i++)
    {
        const OpenIpcOsdElementLayout& element = oc.osd[i];
        if (element.show)
        {
            snprintf(buf,
                     sizeof(buf),
                     "%s: %d,%d...##openipc_osd_el%d",
                     openIpcOsdElementName(static_cast<OpenIpcOsdElement>(i)),
                     element.x,
                     element.y,
                     i);
        }
        else
        {
            snprintf(buf,
                     sizeof(buf),
                     "%s: Hidden...##openipc_osd_el%d",
                     openIpcOsdElementName(static_cast<OpenIpcOsdElement>(i)),
                     i);
        }
        if (this->drawMenuItem(buf, i, true))
        {
            m_openipc_osd_element = i;
            this->goForward(OSDMenuId::OpenIpcOsdElement, 0);
            return;
        }
    }

    if (this->drawMenuItem("Reset Layout##openipc_osd_reset", element_count, true))
    {
        resetOpenIpcOsdLayout(oc);
        commitOpenIpcCameraOsd();
    }

    if (this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// One MAVLink OSD element: show flag and grid position (53x20 cells).
void OSDMenuController::drawOpenIpcOsdElementMenu(Ground2Air_Config_Packet& /*config*/)
{
    const int index = std::clamp(m_openipc_osd_element, 0, static_cast<int>(OpenIpcOsdElement::Count) - 1);
    OpenIpcOsdElementLayout& element = s_openipcConfig.osd[index];
    char buf[96];
    snprintf(buf, sizeof(buf), "Mavlink Elements -> %s", openIpcOsdElementName(static_cast<OpenIpcOsdElement>(index)));
    this->drawMenuTitle(buf);

    snprintf(buf, sizeof(buf), "Show: %s##openipc_el_show", element.show ? "On" : "Off");
    if (this->drawMenuItem(buf, 0))
    {
        element.show = !element.show;
        commitOpenIpcCameraOsd();
    }

    bool adjusted = false;
    const int old_x = element.x;
    if (adjustSelectedValue(1, element.x, 0, OSD_COLS - 1))
    {
        adjusted = true;
        if (element.x != old_x)
        {
            commitOpenIpcCameraOsd();
        }
    }
    snprintf(buf, sizeof(buf), "<>X: %d##openipc_el_x", element.x);
    this->drawMenuItem(buf, 1);

    const int old_y = element.y;
    if (adjustSelectedValue(2, element.y, 0, OSD_ROWS - 1))
    {
        adjusted = true;
        if (element.y != old_y)
        {
            commitOpenIpcCameraOsd();
        }
    }
    snprintf(buf, sizeof(buf), "<>Y: %d##openipc_el_y", element.y);
    this->drawMenuItem(buf, 2);

    if (!adjusted && this->exitKeyPressed())
    {
        this->goBack();
    }
}

//===================================================================================
//===================================================================================
// Navigates forward to a new menu page, saving the current page to the back stack.
void OSDMenuController::goForward(OSDMenuId newMenuId, int newItem)
{
    this->backMenuIds.push_back(this->menuId);
    this->backMenuItems.push_back(this->selectedItem);

    this->menuId = newMenuId;
    this->selectedItem = newItem;
}

//===================================================================================
//===================================================================================
// Opens the page with the choices of a setting, on the option in use, which gets a tick
// there. current is -1 when the setting has none of the listed values.
void OSDMenuController::goToChoices(OSDMenuId newMenuId, int current)
{
    m_choices_menu_id = newMenuId;
    m_choices_current_item = current;
    goForward(newMenuId, std::max(0, current));
}

//===================================================================================
//===================================================================================
// Navigates back to the previous menu page, or closes when no parent remains.
// Pending full-close requests (E key) close immediately from any menu level.
void OSDMenuController::goBack()
{
    if (this->m_close_menu_requested)
    {
        this->m_close_menu_requested = false;
        this->close();
        return;
    }

    if ( this->backMenuIds.size() > 0 )
    {
        this->menuId = this->backMenuIds.back();
        this->backMenuIds.pop_back();
        this->selectedItem = this->backMenuItems.back();
        this->backMenuItems.pop_back();
    }
    else
    {
        this->close();
    }
}
