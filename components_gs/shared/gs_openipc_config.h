#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "packets.h"
#include "stats.h"

// OpenIPC (wfb-ng) ground station settings. Kept in shared code, independent of the
// optional OpenIPC implementation (components_gs/openipc), so the menu and the settings
// file work in builds with GS_ENABLE_OPENIPC off as well.

//===================================================================================
//===================================================================================
// Elements of the MAVLink virtual OSD (drawn with the OSD font into the FlightOSD grid).
enum class OpenIpcOsdElement : int
{
    FlightMode = 0,
    Armed,
    Voltage,
    Current,
    BatteryPercent,
    Consumed,
    Satellites,
    Altitude,
    Speed,
    Climb,
    Heading,
    Throttle,
    HomeDistance,
    Position,
    RcRssi,
    Attitude,
    Message,
    Count
};

//===================================================================================
//===================================================================================
// Show flag and grid position (column, row of the 53x20 OSD grid) of one element.
struct OpenIpcOsdElementLayout
{
    bool show = true;
    int x = 0;
    int y = 0;
};

//===================================================================================
//===================================================================================
// Persisted OpenIPC settings (settings file section "openipc").
struct OpenIpcConfig
{
    // OpenIPC WFB-ng mode.
    int wifi_channel = 161;
    int bandwidth_mhz = 20;
    uint32_t link_id = 7669206;
    bool fec_adaptation = true;
    int tx_mcs = 1;
    bool tx_stbc = false;
    bool tx_ldpc = false;
    bool osd_enabled = true;
    OpenIpcOsdElementLayout osd[static_cast<int>(OpenIpcOsdElement::Count)];
    // Lens profile of the OpenIPC camera. esp32 cameras carry theirs in the air config;
    // OpenIPC cameras have no such config, so the GS keeps it.
    LensCorrectionConfig lens_correction;

    // OpenIPC APFPV mode: the camera's open access point. Defaults match the OpenIPC
    // apfpv firmware (camera 192.168.0.1, streams to 192.168.0.10:5600).
    // Android reserves USB slots before radio initialization. Auto uses slot one.
    static constexpr int kApfpvAdapterCount = 2;
    int apfpv_adapter = 0;
    static std::string apfpvAdapterLabel(int slot)
    {
        return slot == 0 ? "auto" : "Wifi Adapter " + std::to_string(slot);
    }
    int apfpvStationSlot() const
    {
        return apfpv_adapter == 0 ? 1 : apfpv_adapter;
    }
    std::string apfpv_ssid = "OpenIPC";
    // Channel the camera's access point was last found on; the station starts there.
    int apfpv_channel = 165;
    // Widest channel the station follows the camera to (20, 40 or 80 MHz).
    int apfpv_max_width_mhz = 80;
    // After the remembered and the camera's boot channels, also sweep all channels.
    bool apfpv_full_scan = false;
    // The adapter's station MAC (locally administered, generated once, empty before).
    std::string apfpv_own_mac;
    std::string apfpv_own_ip = "192.168.0.10";
    std::string apfpv_camera_ip = "192.168.0.1";
    // Camera web login ("user:password") for key frame requests to majestic, until a
    // password from camera_passwords worked for the camera settings.
    std::string apfpv_web_login = "root:12345";
    // Passwords of the camera's web user (root) tried in order when the camera settings
    // are opened (comma separated); a camera's own working password is tried
    // first, and asked for when none works.
    std::string camera_passwords = "12345,12345678";

    OpenIpcConfig();
};

extern OpenIpcConfig s_openipcConfig;

// The camera_passwords list split at the commas, empty entries left out.
std::vector<std::string> splitOpenIpcCameraPasswords(const std::string& list);

// Menu label of an element.
const char* openIpcOsdElementName(OpenIpcOsdElement element);
// Restores the default MAVLink OSD layout.
void resetOpenIpcOsdLayout(OpenIpcConfig& config);
// Clamps loaded values to their valid ranges.
void sanitizeOpenIpcConfig(OpenIpcConfig& config);

//===================================================================================
//===================================================================================
// Telemetry passed between the camera and the GS UART / BLE share since the session
// started.
struct OpenIpcTelemetryCounters
{
    // Camera to GS, forwarded to the UART and the BLE telemetry share.
    uint64_t down_bytes = 0;
    // GS (UART, HXRC, BLE share) to camera.
    uint64_t up_bytes = 0;
    // GS to camera that could not be sent.
    uint64_t up_dropped_bytes = 0;
    // The mode sends telemetry to the camera (WFB-ng; OpenIPC APFPV not yet).
    bool uplink_supported = false;
};

//===================================================================================
//===================================================================================
// One name/value row of the OpenIPC statistics overlay.
struct OpenIpcStatsRow
{
    std::string name;
    std::string value;
};

//===================================================================================
//===================================================================================
// One graph of the OpenIPC Statistics overlay: the last minute of per-second values in
// the graph's own unit (each capped at 255) and the text drawn over it.
struct OpenIpcStatsGraph
{
    std::string label;
    Stats values;
    std::string overlay;
    // The scale follows the largest value of the minute, but is at least this.
    float minimum_scale = 1.0f;
};

//===================================================================================
//===================================================================================
// OpenIPC statistics for the Statistics overlay (Debugging menu) and the MCP snapshot:
// link, video and counter rows (counters since the session started) and the graphs.
// Each mode chooses its own rows and graphs (APFPV has no FEC, WFB-ng no station). The
// Analog mode uses the same overlay (gs_analog_statistics.h).
struct OpenIpcStats
{
    std::vector<OpenIpcStatsRow> rows;
    // Drawn from top to bottom.
    std::vector<OpenIpcStatsGraph> graphs;
};

//===================================================================================
//===================================================================================
// Video settings that Camera Settings change. Size to Mirror are majestic's (wfb-ng
// firmware); VideoMode and FlipImage are the APFPV firmware's own controls; Records
// works on both.
enum class OpenIpcCameraSetting
{
    // video0.size, "1920x1080".
    Size,
    // video0.fps.
    Fps,
    // video0.bitrate in kbit/s (majestic's 1024-based Mbit/s; 0: automatic).
    Bitrate,
    // video0.codec, "h264" or "h265".
    Codec,
    // image.flip.
    Flip,
    // image.mirror.
    Mirror,
    // APFPV: one of the camera's video modes ("16:9 1080p 60"): size, fps, exposure and
    // crop together, kept across reboots by the firmware.
    VideoMode,
    // APFPV: image.flip and image.mirror together (the picture turned 180 degrees),
    // "true" or "false".
    FlipImage,
    // records.enabled: majestic records the video to the camera's SD card (MP4 files
    // under records.path), "true" or "false".
    Records,
    // broadcast.stbc and broadcast.ldpc of the camera's /etc/wfb.yaml (wfb-ng firmware),
    // "true" or "false": how it transmits the video. In effect after a camera restart.
    Stbc,
    Ldpc,
};

//===================================================================================
//===================================================================================
// What is known of the camera's radio settings (Stbc, Ldpc). They are on another web page
// than the video settings and are read when the Link page opens.
enum class OpenIpcCameraRadioState
{
    // Not read yet.
    Unknown,
    Available,
    // The camera's web UI has no such settings.
    Missing,
    // No usable reply.
    Failed,
};

//===================================================================================
//===================================================================================
// How the camera's settings are changed.
enum class OpenIpcCameraApi
{
    // majestic's POST /api/v1/config, saved to majestic.yaml (OpenIPC wfb-ng firmware).
    Majestic,
    // The APFPV firmware: its majestic changes settings only until the next restart, so
    // the firmware's own controls are used: video modes through air_man_ap, the flip
    // page of its web UI. aalink owns the bitrate.
    Apfpv,
};

//===================================================================================
//===================================================================================
// What the camera settings page can show.
enum class OpenIpcCameraSettingsState
{
    // The mode cannot reach the camera's web API (builds without OpenIPC).
    Unsupported,
    // Nothing loaded yet.
    Idle,
    // Reading the settings (trying the known passwords).
    Loading,
    // No known password worked: ask for one.
    NeedPassword,
    // Values loaded.
    Ready,
    // Writing a changed value.
    Saving,
    // No reply from the camera over the tunnel.
    Unreachable,
    // The camera replied with something unexpected.
    Error,
};

//===================================================================================
//===================================================================================
// Video settings read from the camera.
struct OpenIpcCameraValues
{
    std::string size;
    int fps = 0;
    int bitrate_kbps = 0;
    std::string codec;
    bool flip = false;
    bool mirror = false;
    // records.enabled (false when the camera does not report it).
    bool records = false;
    // APFPV: the video mode last set from the camera's list, empty when none was.
    std::string video_mode;
    // stbc and ldpc are valid while radio is Available.
    OpenIpcCameraRadioState radio = OpenIpcCameraRadioState::Unknown;
    bool stbc = false;
    bool ldpc = false;
};

// Menu name of a setting ("Resolution", "Video Mode").
const char* openIpcCameraSettingName(OpenIpcCameraSetting setting);
// A setting's current value as it is written to the camera ("1920x1080", "60", "true").
std::string openIpcCameraSettingValue(OpenIpcCameraSetting setting, const OpenIpcCameraValues& values);

//===================================================================================
//===================================================================================
// State of the camera's video settings for the menu and the MCP snapshot.
struct OpenIpcCameraSettings
{
    OpenIpcCameraSettingsState state = OpenIpcCameraSettingsState::Unsupported;
    // Which settings the camera takes (the menu shows those).
    OpenIpcCameraApi api = OpenIpcCameraApi::Majestic;
    // values hold what the camera reported (kept while saving and after errors).
    bool loaded = false;
    OpenIpcCameraValues values;
    // Status line ("Connecting to the camera...", "Saved", the error).
    std::string message;
    // The password that worked, empty before one did.
    std::string password;
    // APFPV: the video modes the camera offers, empty if it did not list them.
    std::vector<std::string> video_modes;
    // The saved radio settings differ from those the camera transmits with.
    bool restart_needed = false;
};

// Name of a state for the MCP snapshot and tests ("ready", "need_password", ...).
const char* openIpcCameraSettingsStateName(OpenIpcCameraSettingsState state);

//===================================================================================
//===================================================================================
// Control surface of the OpenIPC module for shared code (menu). Implemented by the
// OpenIPC transports when the GS is built with GS_ENABLE_OPENIPC: the active one (the
// last constructed before any activation); s_openipcControl stays nullptr otherwise,
// which hides the OpenIPC modes. Called with the GS runtime
// mutex held (menu draw and runtime sync), like the transport itself.
class IOpenIpcControl
{
public:
    virtual ~IOpenIpcControl() = default;
    // Applies s_openipcConfig after a menu change (channel, width, link, TX settings).
    virtual void applyOpenIpcConfig() = 0;
    // Applies only the OSD settings of s_openipcConfig (on/off, MAVLink element layout):
    // after an OSD menu change and when another camera's settings were loaded.
    virtual void applyOpenIpcOsdConfig() = 0;
    // The Mavlink Elements pages are open: draw every shown MAVLink element in place of
    // the flight OSD (layout preview).
    virtual void setOpenIpcOsdPreview(bool preview) = 0;
    virtual bool isOpenIpcSearching() const = 0;
    virtual int openIpcSearchChannel() const = 0;
    // Search progress line for the Search screen ("Searching: Channel 36...").
    virtual std::string openIpcSearchProgress() const = 0;
    // Result of the last channel search, empty before one finished.
    virtual std::string openIpcSearchResult() const = 0;
    // WFB-ng only. APFPV uses the camera's Wi-Fi network instead.
    virtual bool usesCustomWfbKey() const
    {
        return false;
    }
    virtual std::string wfbKeyMessage() const
    {
        return {};
    }
    virtual void importWfbKey()
    {
    }
    virtual void restoreWfbKey()
    {
    }
    // Short link status lines for the main menu and the Link page (key error, WFB-ng
    // adapter count, APFPV search progress); the counters are in openIpcStats().
    virtual std::vector<std::string> openIpcStatusLines() const = 0;
    // Rows and graphs of the Statistics overlay.
    virtual OpenIpcStats openIpcStats() const = 0;
    // Telemetry protocol detected on the camera's telemetry stream ("MSP", "MAVLink", "-").
    virtual std::string openIpcTelemetryProtocol() const = 0;
    virtual OpenIpcTelemetryCounters openIpcTelemetryCounters() const = 0;
    // Pictures the live decoder has output since the session started (for tests).
    virtual uint64_t openIpcDecodedFrames() const = 0;
    // Identity of the current camera for per-camera settings (its OSD settings and font):
    // "link_<id>" in WFB-ng mode (wfb-ng frames carry no MAC), "ap_<bssid>" in APFPV
    // mode; empty while the camera is not known yet.
    virtual std::string openIpcCameraKey() const = 0;
    // Asks the camera to change its channel (APFPV: air_man_ap's set_ap_channel; the
    // station follows its channel switch announcement). WFB-ng retunes the adapters
    // instead and returns false.
    virtual bool requestOpenIpcCameraChannel(int channel) = 0;
    // Camera video settings through majestic's web API (WFB-ng: over the wfb-ng tunnel;
    // APFPV: over the station's TCP client). These only queue the work: the camera is
    // asked on a worker thread and openIpcCameraSettings() shows the result.
    // Reads the settings, trying the passwords in order.
    virtual void loadOpenIpcCameraSettings(const std::vector<std::string>& passwords) = 0;
    // Reads the settings with a password the user entered.
    virtual void tryOpenIpcCameraPassword(const std::string& password) = 0;
    // Changes one setting (value as majestic's JSON wants it: "1920x1080", "60",
    // "h265", "true") and reads the settings back.
    virtual void applyOpenIpcCameraSetting(OpenIpcCameraSetting setting, const std::string& value) = 0;
    // WFB-ng: reads the camera's radio settings (Stbc, Ldpc), after the video settings.
    virtual void loadOpenIpcCameraRadio() = 0;
    // WFB-ng: restarts the camera, which puts its saved radio settings into effect, and
    // waits until it answers again (about half a minute without video).
    virtual void restartOpenIpcCamera() = 0;
    virtual OpenIpcCameraSettings openIpcCameraSettings() const = 0;
};

extern IOpenIpcControl* s_openipcControl;
