#pragma once

#include <atomic>
#include <string>

#include "../../components/common/Clock.h"
#include "core/gs_session_core.h"
#include "core/transport_kind.h"
#include "core/tx_powers.h"
#include "packets.h"

// Default Screen menu "Refresh rate" (TGroundstationConfig::screenVrRefreshHz); headset
// apps override it in their CMake definitions.
#ifndef GS_HEADSET_DEFAULT_REFRESH_HZ
#define GS_HEADSET_DEFAULT_REFRESH_HZ 60
#endif

enum class ScreenAspectRatio : int
{
    STRETCH = 0,
    LETTERBOX = 1,
    ASPECT5X4 = 2,
    ASPECT4X3 = 3,
    ASPECT16X9 = 4,
    ASPECT16X10 = 5
};

// GS setting "BLE Telemetry Share" (TGroundstationConfig::bleTelemetryShare), stored as
// "ble_telemetry_share". On keeps value 1 of the former on/off setting.
enum class BleTelemetryShareMode : int
{
    Off = 0,
    On = 1,
    ReadOnly = 2
};

//===================================================================================
//===================================================================================
// Holds the air-synchronized lens correction state used for GS preview and rendering.
struct LensCorrectionState
{
    bool enabled = false;
    int image_width = 0;
    int image_height = 0;
    double fx = 0.0;
    double fy = 0.0;
    double cx = 0.0;
    double cy = 0.0;
    double k1 = 0.0;
    double k2 = 0.0;
    double k3 = 0.0;
    double p1 = 0.0;
    double p2 = 0.0;
};

//===================================================================================
//===================================================================================
// Holds GS image stabilization enable state, RC control channel, and OpenCV tracking parameters.
struct ImageStabilizationState
{
    bool enabled = false;
    bool debug = false;
    uint8_t rc_channel = 0;
    float roi_divisor = 6.0f;
    float zoom = 1.15f;
    float stabilization_decay = 0.05f;
    float limit_release_boost = 0.5f;
};

//===================================================================================
//===================================================================================
// Holds lightweight shader postprocessing controls for decoded MJPEG video.
struct PostprocessingState
{
    enum class PipelineMode : uint8_t
    {
        RGB565 = 0,
        RGB888 = 1,
    };

    bool jpeg_deblocking_enabled = true;
    // Where deblocking / dithering run on platforms where
    // IRuntimePlatformServices::supportsCpuPostprocessing(): 0 GPU artifact pass, 1 CPU
    // threads following the decoder. Settings loading defaults it to 0 where
    // IRuntimePlatformServices::prefersGpuPostprocessingByDefault() (Raspberry Pi).
    uint8_t postprocessing_location = 1;
    uint8_t adaptive_dithering_level = 2; // 0 off, 1 low, 2 medium, 3 high
    PipelineMode pipeline_mode = PipelineMode::RGB888;
};

//===================================================================================
//===================================================================================
// Holds ground station runtime settings shared by platform-specific front ends.
struct TGroundstationConfig
{
    int socket_fd;
    int wifi_channel;  // 1...13
    uint8_t wifiBand = DEFAULT_GS_WIFI_BAND; // GS_WIFI_BAND_*
    ScreenAspectRatio screenAspectRatio;
    gs::core::TxPowers txPower; // kMinTxPower...kMaxTxPower
    bool stats;
    bool osdTopStatusLine = true;
    bool osdRcLqGauge = true;
    bool osdVideoLqGauge = true;
    uint8_t osdMargin = 0;
    bool vrMode = false;
    bool vsync = true;
    // Display mode requested at the next start (Linux GS only; -w / -h override it).
    int videoModeWidth = 1280;
    int videoModeHeight = 720;
    // Refresh rate chosen in the Screen menu (Linux GS only); the nearest one is used where the display does
    // not offer it. Or one of the Autos (kRefreshAuto...): suits the camera; the highest without video or where the display
    // cannot switch.
    int videoModeRefreshHz = 0;
    // 180 degree rotation of the video, and of everything drawn over it (OSD, menu).
    bool imageFlip = false;
    bool osdFlip = false;
    float screenZoom = 1.0f;
    float screenVrSeparation = 0.0f; // -30%...+30%, default 0
    float screenVrDistance = 1.5f; // meters, 1.0...3.0, used by the headset VR quad layer
    bool screenVrCurved = false; // false=flat quad, true=cylinder layer (Oculus)
    float screenVrCurvatureAngleDeg = 55.0f; // 30...85 degrees, central angle of cylinder
    uint8_t screenVrPassthroughLevel = 0; // 0=Off, 1..7 = 2%,5%,10%,20%,50%,75%,100% opacity (Oculus passthrough)
    float screenVrTiltDeg = 0.0f; // -45...+45 degrees, pitch of virtual screen (Oculus)
    // Headset display refresh rate, one of the Autos (kRefreshAuto...) or of HeadsetDisplayInfo::refreshRatesHz (Oculus Go:
    // 60/72, Quest 2: 60/72/80/90/120). The default comes from the app's CMake
    // (GS_HEADSET_DEFAULT_REFRESH_HZ: 120 on the Quest), else 60 (Go).
    int screenVrRefreshHz = GS_HEADSET_DEFAULT_REFRESH_HZ;
    std::string txInterface = "";
    std::string apfpvInterface = "";
    // Telemetry UART selection for the GS-side serial bridge.
    //   "none" = do not initialize any UART
    //   "auto" = let the platform pick (current default behavior)
    //   else   = platform-specific identifier (Linux: /dev/tty* path; Android: "productName (VID:PID)")
    std::string telemetryUart = "auto";
    // Key of the hx_espnow_rc transmitter in BLEMAVLINK mode ("ble_key" in its profile),
    // used when telemetryUart is kHxrcBleTelemetryUart. 0...gs::menu::kMaxHxrcBleKey.
    uint8_t hxrcBleKey = 0;
    // Android: share air telemetry with a phone app over BLE (the GS advertises as "HXGS").
    // In On mode the MAVLink packets the phone writes are merged into the uplink to the
    // air unit; ReadOnly refuses them, so a phone that connects cannot send commands.
    BleTelemetryShareMode bleTelemetryShare = BleTelemetryShareMode::Off;
    gs::core::TransportKind transportKind = gs::core::TransportKind::RawBroadcast;
    uint16_t deviceId;
    uint16_t apfpvPreferredCameraId = 0;
    uint8_t GPIOKeysLayout = 0;
};

// Physical size of the headset virtual screen (flat quad; the curved cylinder keeps the
// same aspect ratio). Shared by the Quest/Go runtimes and the VR Settings resolution
// estimate so the menu always describes the geometry that is actually rendered.
constexpr float kHeadsetScreenWidthM = 1.5f;
constexpr float kHeadsetScreenHeightM = 0.84375f;

//===================================================================================
//===================================================================================
// Per-eye display density of the headset the GS runs in. Published by the headset
// runtime thread (Quest OpenXR, Go VrApi), read by the renderer thread for the
// VR Settings "Resolution" estimate. All zero until the runtime knows the display.
// One density serves both axes: panel pixels are square and the lens magnifies both
// axes alike, while panels have rows outside the lens field (the Go reports a 1280x1440
// eye area for a 90x90 deg field), so it is derived from the horizontal span only.
// The runtime also publishes the display refresh rates it can switch between for the
// Screen menu "Refresh rate" item; with fewer than two rates the item is hidden.
struct HeadsetDisplayInfo
{
    static constexpr int kMaxRefreshRates = 8;

    std::atomic<float> pixelsPerTan{0.0f}; // display pixels per unit of view tangent
    std::atomic<float> fovTanX{0.0f};      // full tangent span of one eye's view
    std::atomic<float> fovTanY{0.0f};
    // Supported refresh rates in Hz, ascending. The rates are stored before the count
    // (release), so a reader that loads the count (acquire) sees complete rates.
    std::atomic<float> refreshRatesHz[kMaxRefreshRates] = {};
    std::atomic<int> refreshRateCount{0};
};

extern TGroundstationConfig s_groundstation_config;
extern HeadsetDisplayInfo s_headsetDisplayInfo;
extern LensCorrectionState s_lensCorrectionState;
extern ImageStabilizationState s_imageStabilizationState;
extern PostprocessingState s_postprocessingState;
extern Clock::time_point& s_last_packet_tp;
