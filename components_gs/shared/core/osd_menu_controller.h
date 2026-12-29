#pragma once

#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "../../../components/common/Clock.h"
#include "imgui.h"
#include "packets.h"
#include "core/menu_keyboard.h"
#include "core/osd_menu_common.h"
#include "core/osd_menu_imgui_shared.h"
#include "core/transport_kind.h"
#include "gs_avatar_settings.h"
#include "gs_recordings_storage.h"
#include "gs_display_mode.h"
#include "gs_openipc_config.h"
#include "gs_shared_state.h"

namespace gs::menu
{

//===================================================================================
//===================================================================================
// Stores the last menu content rendered by the controller for debug and MCP reads.
struct CapturedMenuBuffer
{
    bool visible = false;
    OSDMenuId menu_id = OSDMenuId::Main;
    int selected_item = 0;
    std::string title;
    std::vector<std::string> lines;
};

//===================================================================================
//===================================================================================
// Draws and tracks the GS on-screen menu state and navigation.
class OSDMenuController
{
public:
    OSDMenuController();

    static int getTransportModeMenuIndex(gs::core::TransportKind kind);
    static int getVisibleScreenAspectSelection(ScreenAspectRatio ratio);
    static const char* getVisibleScreenAspectLabel(ScreenAspectRatio ratio);

    bool visible;

    void init();
    void draw( Ground2Air_Config_Packet& config );
    void open();
    void openPlaybackMenu();
    void openPlaybackDeleteMenuForActivePlayback();
    void close();
    bool isVisible() const;
    OSDMenuId currentMenuId() const { return menuId; }
    // Whether one of the pages about recordings is on the screen.
    bool isPlaybackPageOpen() const
    {
        return isVisible() && (menuId == OSDMenuId::Playback || menuId == OSDMenuId::PlaybackRun || menuId == OSDMenuId::PlaybackDelete);
    }
    CapturedMenuBuffer copyCapturedMenuBuffer() const;
    bool tryGetImageStabilizationRoiOverlaySettings(float& out_roi_divisor) const;

private:
    enum class DrawMode
    {
        Interactive,
        Passive,
    };

    DrawMode m_draw_mode = DrawMode::Interactive;
    bool m_close_menu_requested = false;

    OSDMenuId menuId = OSDMenuId::Main;
    int selectedItem = 0;
    int itemsCount = 0;
    int keyHandled = false;

    std::vector<OSDMenuId> backMenuIds;
    std::vector<int> backMenuItems;

    Clock::time_point search_tp = Clock::now();
    bool searchDone = false;
    std::vector<int> m_search_packet_channels;
    std::vector<float> m_search_packet_rates;
    uint64_t m_search_last_capture_packet_count = 0;
    uint64_t m_search_channel_capture_packet_count = 0;
    Clock::time_point m_search_channel_sample_tp = Clock::now();
    int m_search_packet_channel = 0;
    bool m_search_packet_graph_active = false;
    LensCorrectionState m_lens_correction_original = {};
    LensCorrectionState m_lens_correction_draft = {};
    bool m_lens_correction_draft_active = false;
    Clock::time_point m_lens_correction_last_adjust_tp = {};
    Clock::time_point m_lens_correction_repeat_start_tp = {};
    int m_lens_correction_repeat_item = -1;
    int m_lens_correction_repeat_direction = 0;
    // The OpenIPC OSD layout preview is on (Mavlink Elements or an element page is open).
    bool m_openipc_osd_preview = false;
    ImageStabilizationState m_image_stabilization_original = {};
    ImageStabilizationState m_image_stabilization_draft = {};
    bool m_image_stabilization_draft_active = false;
    // Configured video mode this GS run started with, captured when the Screen menu (its
    // only writer) is first drawn; a different one is applied on the next start.
    int m_start_video_mode_width = 0;
    int m_start_video_mode_height = 0;
    // A mode the display was switched to that the user has not confirmed yet. It is only saved
    // when they do; otherwise the previous one returns at the deadline.
    bool m_video_mode_test = false;
    DisplayVideoMode m_video_mode_wanted = {};
    DisplayVideoMode m_video_mode_previous = {};
    int m_video_mode_refresh_setting_hz = 0;
    Clock::time_point m_video_mode_deadline = {};
    Clock::time_point m_image_stabilization_last_adjust_tp = {};
    Clock::time_point m_image_stabilization_repeat_start_tp = {};
    int m_image_stabilization_repeat_item = -1;
    int m_image_stabilization_repeat_direction = 0;

    gs::menu::imgui::MenuFrameLayout m_imgui_layout;

    bool m_clip_y_started = false;
    float m_clip_y_start = 0.0f;
    int m_clip_total_items = 0;
    int m_clip_first_item = 0;
    // Number of rows of every scrolled list, from the last time it was drawn.
    std::map<OSDMenuId, int> m_list_sizes;
    // The page of choices opened last and its option in use (-1: none of them).
    OSDMenuId m_choices_menu_id = OSDMenuId::Main;
    int m_choices_current_item = -1;
    mutable std::mutex m_capture_mutex;
    CapturedMenuBuffer m_captured_menu_buffer = {};
    void resetCapturedMenuBuffer();
    void appendCapturedLine(const std::string& line);
    static std::string sanitizeCapturedCaption(const char* caption);
    void drawMenuTitle( const char* caption );
    bool drawMenuItem( const char* caption, int itemIndex, bool clip = false);
    bool drawMenuChoiceItem( const char* caption, int itemIndex );
    bool drawMarkedMenuItem(const char* caption, int itemIndex, bool clip, gs::menu::imgui::MenuItemMark mark);
    int firstVisibleItem() const;
    void drawStatus( const char* caption );
    void drawStatusError( const char* caption );
    void drawSpacing();
    void drawLargeGapIfTallScreen();
    std::string formatAirStorageStatusLine(bool detected,
                                           bool error,
                                           bool slow,
                                           uint16_t free_space_gb16,
                                           uint16_t total_space_gb16,
                                           const char* detected_label = "Ok",
                                           const char* missing_label = "?",
                                           const char* trailing_suffix = "") const;
    std::string formatGroundStorageStatusLine(const GroundStorageStatus& status) const;
    void drawStorageStatus(const std::string& line, bool low);
    void drawGroundStorageStatus(const char* id);

    static bool isMenuItemActivatePressed();
    static bool isMenuAdjustIncreasePressed();
    static bool isMenuAdjustDecreasePressed();
    static bool isMenuUpPressed();
    static bool isMenuDownPressed();
    static bool isMenuOpenPressed();
    static bool isMenuRightClickPressed();
    bool exitKeyPressed();
    int getLensCorrectionStepMultiplier(int item_index, int direction);
    void resetLensCorrectionStepMultiplier();
    int getImageStabilizationStepMultiplier(int item_index, int direction);
    void resetImageStabilizationStepMultiplier();
    static gs::core::TransportKind getTransportKindForMenuIndex(int menu_index);

    void goForward(OSDMenuId newMenuId, int newItem);
    void goToChoices(OSDMenuId newMenuId, int current);
    void goBack();

    void drawMainMenu(Ground2Air_Config_Packet& config);
    void drawMainMenuCameraItems(Ground2Air_Config_Packet& config);
    void drawCameraSettingsMenu(Ground2Air_Config_Packet& config);
    void drawCameraModeMenu(Ground2Air_Config_Packet& config);
    void drawResolutionMenu(Ground2Air_Config_Packet& config);
    void drawBrightnessMenu(Ground2Air_Config_Packet& config);
    void drawContrastMenu(Ground2Air_Config_Packet& config);
    void drawExposureMenu(Ground2Air_Config_Packet& config);
    void drawSaturationMenu(Ground2Air_Config_Packet& config);
    void drawSharpnessMenu(Ground2Air_Config_Packet& config);
    void drawExitToShellMenu(Ground2Air_Config_Packet& config);
    void drawLetterboxMenu(Ground2Air_Config_Packet& config);
    void drawWifiRateMenu(Ground2Air_Config_Packet& config);
    void drawWifiChannelMenu(Ground2Air_Config_Packet& config);
    void drawRestartMenu(Ground2Air_Config_Packet& config);
    void drawFECMenu(Ground2Air_Config_Packet& config);
    void drawGSSettingsMenu(Ground2Air_Config_Packet& config);
    void drawGSOSDMenu(Ground2Air_Config_Packet& config);
    void drawGSWifiSettingsMenu(Ground2Air_Config_Packet& config);
    void drawGSScreenMenu(Ground2Air_Config_Packet& config);
    void drawGSDisplayScreenMenu(Ground2Air_Config_Packet& config);
    void drawGSRefreshRateMenu();
    void drawGSVideoModeConfirmMenu();
    void startVideoModeTest(const DisplayVideoMode& mode, int refresh_setting_hz);
    void updateVideoModeTest();
    void revertVideoMode();
    void drawGSPostprocessingMenu(Ground2Air_Config_Packet& config);
    void drawGSVRModeMenu(Ground2Air_Config_Packet& config);
    void drawGSVRSettingsMenu(Ground2Air_Config_Packet& config);
    void drawGSImageStabilizationMenu(Ground2Air_Config_Packet& config);
    void drawGSImageStabilizationParametersMenu(Ground2Air_Config_Packet& config);
    void drawGSLensCorrectionMenu(Ground2Air_Config_Packet& config);
    void drawGSLensCorrectionCoefficientsMenu(Ground2Air_Config_Packet& config);
    void drawOSDFontMenu(Ground2Air_Config_Packet& config);
    void drawConnectMenu(Ground2Air_Config_Packet& config);
    void drawGSTxPowerMenu(Ground2Air_Config_Packet& config, int adapter);
    bool drawTxPowerItem(int item_index, int adapter);
    void drawTxAdapterNote();
    int drawTxAdapterChoice(const std::vector<std::string>& names);
    void drawGSTxInterfaceMenu(Ground2Air_Config_Packet& config);
    void drawGSApfpvInterfaceMenu(Ground2Air_Config_Packet& config);
    void drawGSTelemetryMenu(Ground2Air_Config_Packet& config);
    int drawTelemetryLinkItems(int item_index);
    void drawGSTelemetryUartMenu(Ground2Air_Config_Packet& config);
    void drawGSHxrcBleKeyMenu(Ground2Air_Config_Packet& config);
    void drawImageSettingsMenu(Ground2Air_Config_Packet& config);
    void drawCameraRCMenu(Ground2Air_Config_Packet& config);
    void drawCameraStopCHMenu(Ground2Air_Config_Packet& config);
    void drawImageStabilizationCHMenu(Ground2Air_Config_Packet& config);
    void drawMavlinkBaudrateMenu(Ground2Air_Config_Packet& config);
    void drawDebugMenu(Ground2Air_Config_Packet& config);
    void drawPlaybackMenu(Ground2Air_Config_Packet& config);
    void updateRecordingList();
    void drawPlaybackRunMenu(Ground2Air_Config_Packet& config);
    void drawPlaybackDeleteMenu(Ground2Air_Config_Packet& config);
    // Row of the search for analog cameras in the Search & Connect page.
    static constexpr int kAnalogSearchItem = 2;
    // A search was started since the menu was last opened.
    bool m_analog_searched = false;
    void drawAnalogMainMenu();
    void drawAnalogChannelMenu();
    void drawAnalogPictureMenu();
    void drawAnalogChannelItem(int item_index);
    void drawAvatarMainMenu();
    void drawAvatarConnectItems();
    void drawAvatarUnpairMenu();
    void drawAvatarFormatStorageMenu();
    void drawAvatarChannelMenu();
    void drawAvatarPictureMenu();
    void drawAvatarPictureFormatMenu();
    void drawAvatarVtxMenu();
    void drawAvatarVtxPowerMenu();
    bool drawAvatarVtxSettings(gs::avatar::VtxSetting::Page page, int item);
    void drawAvatarVtxReport();
    void drawOpenIpcMainMenu(Ground2Air_Config_Packet& config);
    void drawOpenIpcChannelMenu(Ground2Air_Config_Packet& config);
    void drawOpenIpcLinkMenu(Ground2Air_Config_Packet& config);
    void drawOpenIpcKeyMenu(bool confirm_restore);
    void drawOpenIpcApfpvLinkRows();
    void drawOpenIpcApfpvAdapterMenu();
    void drawOpenIpcCameraSettingsMenu(Ground2Air_Config_Packet& config);
    void drawOpenIpcCameraPictureMenu(Ground2Air_Config_Packet& config);
    void drawOpenIpcCameraLinkMenu(Ground2Air_Config_Packet& config);
    void drawOpenIpcOsdMenu(Ground2Air_Config_Packet& config);
    void drawOpenIpcOsdElementsMenu(Ground2Air_Config_Packet& config);
    void drawOpenIpcOsdElementMenu(Ground2Air_Config_Packet& config);
    void drawOpenIpcCameraChoiceMenu(Ground2Air_Config_Packet& config);
    void drawOpenIpcCameraPasswordMenu(Ground2Air_Config_Packet& config);
    void drawTextKeyboardMenu(Ground2Air_Config_Packet& config);
    // A row of the camera settings pages that opens the choices of a setting. True when it
    // did (the page must not be drawn further).
    bool drawOpenIpcCameraChoiceItem(const OpenIpcCameraSettings& camera, OpenIpcCameraSetting setting, int item);
    // A row of the camera settings pages that switches a setting on and off.
    void drawOpenIpcCameraSwitchItem(const OpenIpcCameraSettings& camera, OpenIpcCameraSetting setting, int item);
    // The progress or error line of the camera settings pages.
    void drawOpenIpcCameraMessage(const OpenIpcCameraSettings& camera);
    // Starts reading the OpenIPC camera's video settings (its stored password first, then
    // camera_passwords) and re-arms the password prompt.
    void loadOpenIpcCameraSettings();
    // The build has the on-screen keyboard (GS_MENU_KEYBOARD: Oculus Go).
    static bool menuKeyboardAvailable();
    // Applies and saves s_openipcConfig after an OpenIPC menu change.
    void commitOpenIpcConfig();
    // Saves the OSD settings of s_openipcConfig as the current camera's and applies them.
    void commitOpenIpcCameraOsd();
    void commitLensCorrection(Ground2Air_Config_Packet& config);
    // Adjusts an integer with Left/Right while its row is selected; true when the key
    // was consumed (the value may have hit its limit and stayed the same).
    bool adjustSelectedValue(int item_index, int& value, int minimum, int maximum);
    int m_openipc_osd_element = 0;
    // Setting the Camera Settings choice page changes.
    OpenIpcCameraSetting m_camera_choice_setting = OpenIpcCameraSetting::Size;
    // The password prompt was shown since Camera Settings opened (shown once per visit).
    bool m_camera_password_prompted = false;
    // Camera password last stored (saved again only when another one works).
    std::string m_camera_password_saved;
    MenuKeyboard m_keyboard;
    Clock::time_point m_openipc_search_done_tp = Clock::time_point::min();

    // The files of the playback page, and the frame and the state of the recorder they were last used with.
    std::vector<RecordingEntry> m_recordings;
    int m_recordings_frame = -1;
    bool m_recordings_while_recording = false;
    int m_playback_delete_index = 0;
    std::string m_playback_delete_path;
    void drawSearchModeMenu(Ground2Air_Config_Packet& config);
    void resetSearchPacketGraph();
    void updateSearchPacketGraph();
    void drawSearchPacketGraph();
    void drawSearchRunMenu(Ground2Air_Config_Packet& config);
    void drawCurrentMenu(Ground2Air_Config_Packet& config);
    void drawMenuWindow(const char* window_name,
                        const gs::menu::imgui::MenuFrameLayout& layout,
                        Ground2Air_Config_Packet& config,
                        DrawMode mode,
                        ImGuiWindowFlags extra_flags = 0);
};

extern OSDMenuController g_osdMenuController;

} // namespace gs::menu
