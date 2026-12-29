#pragma once

#include <string>

#include "packets.h"

//===================================================================================
//===================================================================================
// Identifies each OSD menu screen by a unique enumerator.
enum class OSDMenuId
{
    Main,
    CameraSettings,
    CameraMode,
    Resolution,
    Brightness,
    Contrast,
    Exposure,
    Saturation,
    Sharpness,
    ExitToShell,
    Letterbox,
    WifiRate,
    WifiChannel,
    Restart,
    FEC,
    GSSettings,
    GSOSD,
    GSWifiSettings,
    GSScreen,
    GSDisplayScreen,
    GSRefreshRate,
    GSVideoModeConfirm,
    GSPostprocessing,
    GSVRMode,
    GSVRSettings,
    GSImageStabilization,
    GSImageStabilizationParameters,
    GSLensCorrection,
    GSLensCorrectionCoefficients,
    OSDFont,
    Search,
    SearchMode,
    SearchRun,
    GSTxPower,
    GSTxPower2,
    GSTxInterface,
    GSApfpvInterface,
    OpenIpcApfpvAdapter,
    GSTelemetry,
    GSTelemetryUart,
    GSHxrcBleKey,
    Image,
    CameraRC,
    CameraStopCH,
    ImageStabilizationCH,
    MavlinkBaudrate,
    Debug,
    Playback,
    PlaybackRun,
    PlaybackDelete,
    OpenIpcChannel,
    OpenIpcLink,
    OpenIpcKey,
    OpenIpcRestoreKey,
    OpenIpcCameraSettings,
    OpenIpcOsd,
    OpenIpcOsdElements,
    OpenIpcOsdElement,
    OpenIpcCameraChoice,
    OpenIpcCameraPassword,
    OpenIpcCameraPicture,
    OpenIpcCameraLink,
    TextKeyboard,
    AnalogChannel,
    AnalogPicture,
    AvatarChannel,
    AvatarPicture,
    AvatarPictureFormat,
    AvatarVtx,
    AvatarVtxPower,
    AvatarUnpair,
    AvatarFormatStorage
};

namespace gs::menu
{

constexpr int kMinTxPower = 5;
constexpr int kDefaultTxPower = 45;
constexpr int kMaxTxPower = 63;

// Telemetry UART identifier of the BLE link to an hx_espnow_rc transmitter
// (BleTelemetryLink.UART_IDENTIFIER on Android).
constexpr const char* kHxrcBleTelemetryUart = "Bluetooth HXRC";
// Must match HXRC_BLE_KEY_MAX in hx_espnow_rc modeBLEMavlink.h.
constexpr int kMaxHxrcBleKey = 99;

std::string getResolutionSummary(const Ground2Air_Config_Packet& config, bool is_ov5640, bool is_ov3660, bool is_esp32);
const char* getResolutionOptionLabel(const Ground2Air_Config_Packet& config, bool is_ov5640, bool is_ov3660, bool is_esp32, int menu_index, bool aspect_variant);
const char* getCameraName(bool is_ov5640, bool is_ov3660);
int getResolutionMenuIndex(Resolution resolution);
Resolution getResolutionForMenuIndex(int menu_index);

std::string getWifiRateSummary(const Ground2Air_Config_Packet& config);
const char* getWifiRateLabel(WIFI_Rate rate);
const char* getWifiRateOptionLabel(int menu_index);
int getWifiRateMenuIndex(WIFI_Rate rate);
WIFI_Rate getWifiRateForMenuIndex(int menu_index);

std::string getFecSummary(const Ground2Air_Config_Packet& config);
const char* getFecOptionLabel(int menu_index);
int getFecMenuIndex(const Ground2Air_Config_Packet& config);
uint8_t getFecNForMenuIndex(int menu_index);

int getResolutionCycleSize();
Resolution getResolutionCycleValue(int index);
Resolution getDefaultCyclingResolution();

}
