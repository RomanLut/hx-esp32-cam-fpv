#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>

#include "gs_openipc_config.h"
#include "hx_mavlink_parser.h"
#include "msp_displayport.h"
#include "msp_stream_parser.h"
#include "openipc_osd_redraw.h"
#include "packets.h"

namespace gs::openipc
{

//===================================================================================
//===================================================================================
// Flight values decoded from MAVLink telemetry. NaN-free: a value not received yet keeps
// its *_valid flag false.
struct MavlinkTelemetry
{
    bool heartbeat_valid = false;
    uint8_t vehicle_type = 0;
    uint8_t autopilot = 0;
    uint32_t custom_mode = 0;
    bool armed = false;

    bool battery_valid = false;
    float voltage_v = 0.0f;
    // Negative when the flight controller does not measure the current (MAVLink -1).
    float current_a = -1.0f;
    int battery_percent = -1;
    int consumed_mah = -1;

    bool gps_valid = false;
    int fix_type = 0;
    int satellites = 0;
    double latitude = 0.0;
    double longitude = 0.0;

    bool position_valid = false;
    float relative_altitude_m = 0.0f;

    bool hud_valid = false;
    float ground_speed_ms = 0.0f;
    float climb_ms = 0.0f;
    int heading_deg = 0;
    int throttle_percent = 0;

    bool attitude_valid = false;
    float roll_deg = 0.0f;
    float pitch_deg = 0.0f;

    // RC link RSSI from RC_CHANNELS (the flight controller's receiver) and from
    // RADIO_STATUS (a telemetry radio); -1 until received. RC_CHANNELS is shown while it
    // is fresh (rc_rssi_tp, see kRcRssiHold), otherwise the radio's value; a stale RC value
    // is not shown.
    int rc_rssi_percent = -1;
    std::chrono::steady_clock::time_point rc_rssi_tp;
    int radio_rssi_percent = -1;

    bool home_valid = false;
    double home_latitude = 0.0;
    double home_longitude = 0.0;

    std::string status_text;
    std::chrono::steady_clock::time_point status_text_tp;
};

//===================================================================================
//===================================================================================
// OpenIPC telemetry receiver for the single telemetry stream of a camera (wfb-ng radio
// port 0x10 or APFPV UDP 14550). The camera forwards either msposd's MSP (DisplayPort
// canvas drawn by the flight controller) or raw MAVLink; which one is detected from the
// frames that validate (checksums), not from the first byte of a datagram. MSP takes
// precedence while its frames keep coming (kMspHold); MAVLink takes over once they
// stop, so a stray MSP frame (e.g. a stale FEC block the camera sends when new input
// arrives) cannot pin the detection for the whole session. MSP fills
// the OSD grid as the flight controller laid it out; MAVLink values are drawn into the
// same grid as a virtual DisplayPort with the user's element layout (s_openipcConfig).
// Thread-safe: feed() runs on the OpenIPC worker, the getters on the UI thread.
class OpenIpcTelemetry : private IMspMessageSink, private IMspDisplayPortSink
{
public:
    enum class Protocol
    {
        Unknown,
        Msp,
        Mavlink,
    };

    OpenIpcTelemetry();

    void feed(const uint8_t* data, size_t size);
    // As above with the receive time (tests drive the protocol hold with it).
    void feed(const uint8_t* data, size_t size, std::chrono::steady_clock::time_point now);
    // A part of the stream is missing here. For a link that knows it; see OsdRedraw.
    void gap();
    void reset();
    // OSD switch and MAVLink element layout. The receiver keeps its own copy so the
    // worker thread never reads s_openipcConfig while the menu changes it.
    void setConfig(const OpenIpcConfig& config);
    // Layout preview (the Mavlink Elements pages are open): every shown MAVLink element
    // is drawn, with the received values where there are any and sample values otherwise,
    // also with the OSD switched off or without MAVLink. An MSP screen is hidden meanwhile.
    void setLayoutPreview(bool preview);
    // The values the preview draws: sample values, replaced by each group of real ones
    // that is valid.
    static MavlinkTelemetry previewTelemetry(const MavlinkTelemetry& real, std::chrono::steady_clock::time_point now);

    Protocol protocol() const;
    MavlinkTelemetry mavlink() const;
    // Copies the newest OSD grid; returns false when nothing changed since the last call.
    // A MAVLink OSD is redrawn here when time alone changed it (RC RSSI or a status
    // text expired), also when no telemetry arrives any more.
    bool takeOsdUpdate(OSDBuffer& out);
    bool takeOsdUpdate(OSDBuffer& out, std::chrono::steady_clock::time_point now);
    uint64_t mspFrames() const;
    uint64_t mavlinkFrames() const;

    // Renders MAVLink values into an OSD grid with a layout, with INAV's symbol glyphs
    // (an INAV font draws them right).
    static void renderMavlinkOsd(const MavlinkTelemetry& telemetry,
                                 const OpenIpcConfig& config,
                                 std::chrono::steady_clock::time_point now,
                                 OSDBuffer& out);
    static void writeOsdString(OSDBuffer& buffer, int row, int col, bool extended, const char* text, size_t length);
    static std::string flightModeName(uint8_t vehicle_type, uint32_t custom_mode);

private:
    void onMspMessage(const MspMessage& message) override;
    void clearScreen() override;
    void writeString(uint8_t row, uint8_t col, uint8_t attribute, const uint8_t* text, size_t length) override;
    void drawScreen() override;
    void onMavlinkPacket(const uint8_t* packet, int length, std::chrono::steady_clock::time_point now);
    void renderMavlinkLocked(std::chrono::steady_clock::time_point now);
    // The MAVLink OSD is drawn: received MAVLink with the OSD on, or the layout preview.
    bool mavlinkOsdShownLocked() const;

    mutable std::mutex m_mutex;
    MspStreamParser m_msp_parser;
    HXMavlinkParser m_mavlink_parser;
    Protocol m_protocol = Protocol::Unknown;
    uint64_t m_msp_frames = 0;
    uint64_t m_mavlink_frames = 0;
    // Receive time of the newest MSP frame (only read while the protocol is MSP).
    std::chrono::steady_clock::time_point m_last_msp_tp = {};
    // Receive time of the datagram being parsed (for the message callbacks).
    std::chrono::steady_clock::time_point m_feed_tp = {};
    OSDBuffer m_msp_work = {};
    OsdRedraw m_redraw;
    OSDBuffer m_osd = {};
    bool m_osd_dirty = false;
    MavlinkTelemetry m_mavlink;
    OpenIpcConfig m_config;
    bool m_preview = false;
    std::chrono::steady_clock::time_point m_last_mavlink_render;
    // Time-dependent content of the last MAVLink render (see mavlinkTimeState()).
    int m_rendered_time_state = 0;
};

}
