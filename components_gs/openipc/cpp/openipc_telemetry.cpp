#include "openipc_telemetry.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace gs::openipc
{

namespace
{

constexpr int kMavlinkHeartbeat = 0;
constexpr int kMavlinkSysStatus = 1;
constexpr int kMavlinkGpsRawInt = 24;
constexpr int kMavlinkAttitude = 30;
constexpr int kMavlinkGlobalPositionInt = 33;
constexpr int kMavlinkRcChannels = 65;
constexpr int kMavlinkVfrHud = 74;
constexpr int kMavlinkRadioStatus = 109;
constexpr int kMavlinkBatteryStatus = 147;
constexpr int kMavlinkHomePosition = 242;
constexpr int kMavlinkStatusText = 253;
constexpr int kMavTypeFixedWing = 1;
constexpr uint8_t kMavModeFlagSafetyArmed = 0x80;
constexpr int kMspDisplayPortCode = 182;
// MSP DisplayPort write-string attribute: bits 0-1 select the font page (Betaflight
// DISPLAYPORT_MSP_ATTR_FONTPAGE, INAV likewise); bit 6 is blink, bit 7 a format flag.
constexpr uint8_t kMspAttributeFontPageMask = 0x03;
// The virtual OSD is redrawn at most this often (MAVLink streams run at 10-50 Hz).
constexpr auto kMavlinkRenderInterval = std::chrono::milliseconds(100);
constexpr auto kStatusTextDuration = std::chrono::seconds(10);
// MAVLink does not take over an MSP stream until no MSP frame arrived for this long
// (msposd sends DisplayPort at 10+ Hz; the camera link loses up to ~1.5 s in bursts).
constexpr auto kMspHold = std::chrono::seconds(3);
// INAV OSD glyphs (INAV src/main/drivers/osd_symbols.h); the user picks an INAV font.
constexpr uint8_t kInavSymRssi = 0x01;
constexpr uint8_t kInavSymLat = 0x03;
constexpr uint8_t kInavSymLon = 0x04;
constexpr uint8_t kInavSymSatL = 0x08;
constexpr uint8_t kInavSymSatR = 0x09;
constexpr uint8_t kInavSymDegrees = 0x0B;
constexpr uint8_t kInavSymHeading = 0x0C;
constexpr uint8_t kInavSymHome = 0x10;
constexpr uint8_t kInavSymVolt = 0x1F;
constexpr uint8_t kInavSymBattFull = 0x63;
constexpr uint8_t kInavSymAmp = 0x6A;
constexpr uint8_t kInavSymAltM = 0x76;
constexpr uint8_t kInavSymDistM = 0x7A;
constexpr uint8_t kInavSymDistKm = 0x7E;
constexpr uint8_t kInavSymMs = 0x8F;
constexpr uint8_t kInavSymKmh = 0x90;
constexpr uint8_t kInavSymThr = 0x95;
constexpr uint8_t kInavSymMah = 0x99;
constexpr uint8_t kInavSymRollLeft = 0xAD;
constexpr uint8_t kInavSymRollLevel = 0xAE;
constexpr uint8_t kInavSymRollRight = 0xAF;
constexpr uint8_t kInavSymPitchUp = 0xB0;
constexpr uint8_t kInavSymPitchDown = 0xBB;
constexpr uint8_t kInavSymMax = 0xCE;
constexpr uint8_t kInavSymAlert = 0xDD;
// RC_CHANNELS RSSI is shown instead of RADIO_STATUS RSSI while it is this recent.
constexpr auto kRcRssiHold = std::chrono::seconds(3);
// MAVLink "unknown" markers.
constexpr uint16_t kMavlinkUnknownVoltage = 0xFFFF;
constexpr int16_t kMavlinkUnknownCurrent = -1;
constexpr size_t kBatteryStatusCells = 10;

//===================================================================================
//===================================================================================
// What of the MAVLink OSD depends on time alone: bit 0 RC RSSI fresh, bit 1 status text
// shown. A change means the OSD must be redrawn even without new telemetry.
int mavlinkTimeState(const MavlinkTelemetry& t, std::chrono::steady_clock::time_point now)
{
    const bool rc_fresh = t.rc_rssi_percent >= 0 && now - t.rc_rssi_tp < kRcRssiHold;
    const bool status_text = !t.status_text.empty() && now - t.status_text_tp < kStatusTextDuration;
    return (rc_fresh ? 1 : 0) | (status_text ? 2 : 0);
}

//===================================================================================
//===================================================================================
// Little-endian payload reader. MAVLink 2 trims trailing zero bytes from payloads, so
// a field beyond the received length reads as zero.
class PayloadReader
{
public:
    PayloadReader(const uint8_t* payload, size_t size)
        : m_payload(payload),
          m_size(size)
    {
    }

    uint8_t u8(size_t offset) const
    {
        return offset < m_size ? m_payload[offset] : 0;
    }

    uint16_t u16(size_t offset) const
    {
        return static_cast<uint16_t>(u8(offset) | (u8(offset + 1) << 8));
    }

    uint32_t u32(size_t offset) const
    {
        return static_cast<uint32_t>(u16(offset)) | (static_cast<uint32_t>(u16(offset + 2)) << 16);
    }

    int16_t i16(size_t offset) const
    {
        return static_cast<int16_t>(u16(offset));
    }

    int32_t i32(size_t offset) const
    {
        return static_cast<int32_t>(u32(offset));
    }

    float f32(size_t offset) const
    {
        const uint32_t bits = u32(offset);
        float value = 0.0f;
        std::memcpy(&value, &bits, sizeof(value));
        return std::isfinite(value) ? value : 0.0f;
    }

private:
    const uint8_t* m_payload;
    size_t m_size;
};

//===================================================================================
//===================================================================================
// Great-circle distance in metres (equirectangular approximation, fine for OSD range).
double distanceMeters(double lat1, double lon1, double lat2, double lon2)
{
    constexpr double kEarthRadius = 6371000.0;
    constexpr double kDegToRad = 3.14159265358979323846 / 180.0;
    const double x = (lon2 - lon1) * kDegToRad * std::cos((lat1 + lat2) * 0.5 * kDegToRad);
    const double y = (lat2 - lat1) * kDegToRad;
    return std::sqrt(x * x + y * y) * kEarthRadius;
}

}

//===================================================================================
//===================================================================================
// Creates a receiver that has not detected a protocol yet.
OpenIpcTelemetry::OpenIpcTelemetry()
    : m_mavlink_parser(true)
{
}

//===================================================================================
//===================================================================================
// Parses one telemetry datagram with both parsers; valid frames decide the protocol.
void OpenIpcTelemetry::feed(const uint8_t* data, size_t size)
{
    feed(data, size, std::chrono::steady_clock::now());
}

//===================================================================================
//===================================================================================
// Parses one telemetry datagram received at now.
void OpenIpcTelemetry::feed(const uint8_t* data, size_t size, std::chrono::steady_clock::time_point now)
{
    if (data == nullptr || size == 0)
    {
        return;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    m_feed_tp = now;
    m_msp_parser.feed(data, size, *this);
    for (size_t i = 0; i < size; i++)
    {
        m_mavlink_parser.processByte(data[i]);
        // After a false start the parser re-parses buffered bytes and can complete
        // several packets behind one input byte.
        for (;;)
        {
            if (m_mavlink_parser.gotPacket())
            {
                onMavlinkPacket(m_mavlink_parser.getPacketBuffer(), m_mavlink_parser.getPacketLength(), now);
            }
            if (!m_mavlink_parser.hasUnparsedBytes())
            {
                break;
            }
            m_mavlink_parser.continueParsing();
        }
    }

    if (mavlinkOsdShownLocked())
    {
        if (now - m_last_mavlink_render >= kMavlinkRenderInterval)
        {
            renderMavlinkLocked(now);
        }
    }
}

//===================================================================================
//===================================================================================
// Where the gap may be in other data, the frame of MSP goes on.
void OpenIpcTelemetry::gap()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_msp_parser.dropHeader();
    m_redraw.gap();
}

//===================================================================================
//===================================================================================
// Takes a new OSD configuration; a MAVLink OSD is redrawn at once so layout edits in
// the menu show without waiting for the next telemetry datagram.
void OpenIpcTelemetry::setConfig(const OpenIpcConfig& config)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_config = config;
    if (mavlinkOsdShownLocked())
    {
        renderMavlinkLocked(std::chrono::steady_clock::now());
    }
    else if (!m_config.osd_enabled)
    {
        m_osd = {};
        m_osd_dirty = true;
    }
}

//===================================================================================
//===================================================================================
// Starts or ends the layout preview. At the end the grid goes back to what the stream
// shows: the MAVLink OSD, the last MSP screen, or nothing with the OSD off.
void OpenIpcTelemetry::setLayoutPreview(bool preview)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_preview == preview)
    {
        return;
    }
    m_preview = preview;
    if (mavlinkOsdShownLocked())
    {
        renderMavlinkLocked(std::chrono::steady_clock::now());
        return;
    }
    m_osd = m_config.osd_enabled && m_protocol == Protocol::Msp ? m_msp_work : OSDBuffer{};
    m_osd_dirty = true;
}

//===================================================================================
//===================================================================================
// Received MAVLink with the OSD on, or the layout preview; m_mutex held.
bool OpenIpcTelemetry::mavlinkOsdShownLocked() const
{
    return m_preview || (m_protocol == Protocol::Mavlink && m_config.osd_enabled);
}

//===================================================================================
//===================================================================================
// Sample values for the layout preview, replaced by each valid group of real values.
MavlinkTelemetry OpenIpcTelemetry::previewTelemetry(const MavlinkTelemetry& real,
                                                    std::chrono::steady_clock::time_point now)
{
    MavlinkTelemetry t;
    t.heartbeat_valid = true;
    t.vehicle_type = 2;
    t.custom_mode = 0;
    t.armed = true;
    t.battery_valid = true;
    t.voltage_v = 16.4f;
    t.current_a = 12.3f;
    t.battery_percent = 77;
    t.consumed_mah = 1250;
    t.gps_valid = true;
    t.fix_type = 3;
    t.satellites = 14;
    t.latitude = 50.45;
    t.longitude = 30.52;
    t.home_valid = true;
    t.home_latitude = 50.4478;
    t.home_longitude = 30.52;
    t.position_valid = true;
    t.relative_altitude_m = 123.0f;
    t.hud_valid = true;
    t.ground_speed_ms = 15.5f;
    t.climb_ms = 1.2f;
    t.heading_deg = 270;
    t.throttle_percent = 42;
    t.attitude_valid = true;
    t.roll_deg = -10.0f;
    t.pitch_deg = 5.0f;
    t.rc_rssi_percent = 80;
    t.rc_rssi_tp = now;
    t.status_text = "STATUS MESSAGE";
    t.status_text_tp = now;
    if (real.heartbeat_valid)
    {
        t.vehicle_type = real.vehicle_type;
        t.autopilot = real.autopilot;
        t.custom_mode = real.custom_mode;
        t.armed = real.armed;
    }
    if (real.battery_valid)
    {
        t.voltage_v = real.voltage_v;
        t.current_a = real.current_a;
        t.battery_percent = real.battery_percent;
        t.consumed_mah = real.consumed_mah;
    }
    if (real.gps_valid)
    {
        t.fix_type = real.fix_type;
        t.satellites = real.satellites;
        t.latitude = real.latitude;
        t.longitude = real.longitude;
        t.home_valid = real.home_valid;
        t.home_latitude = real.home_latitude;
        t.home_longitude = real.home_longitude;
    }
    if (real.position_valid)
    {
        t.relative_altitude_m = real.relative_altitude_m;
    }
    if (real.hud_valid)
    {
        t.ground_speed_ms = real.ground_speed_ms;
        t.climb_ms = real.climb_ms;
        t.heading_deg = real.heading_deg;
        t.throttle_percent = real.throttle_percent;
    }
    if (real.attitude_valid)
    {
        t.roll_deg = real.roll_deg;
        t.pitch_deg = real.pitch_deg;
    }
    if (real.rc_rssi_percent >= 0 || real.radio_rssi_percent >= 0)
    {
        t.rc_rssi_percent = real.rc_rssi_percent;
        t.rc_rssi_tp = real.rc_rssi_tp;
        t.radio_rssi_percent = real.radio_rssi_percent;
    }
    if (!real.status_text.empty() && now - real.status_text_tp < kStatusTextDuration)
    {
        t.status_text = real.status_text;
        t.status_text_tp = real.status_text_tp;
    }
    return t;
}

//===================================================================================
//===================================================================================
// Draws the MAVLink values into the OSD grid; m_mutex held.
void OpenIpcTelemetry::renderMavlinkLocked(std::chrono::steady_clock::time_point now)
{
    m_last_mavlink_render = now;
    m_rendered_time_state = mavlinkTimeState(m_mavlink, now);
    // The layout preview draws every shown element, also those whose values have not
    // arrived.
    renderMavlinkOsd(m_preview ? previewTelemetry(m_mavlink, now) : m_mavlink, m_config, now, m_osd);
    m_osd_dirty = true;
}

//===================================================================================
//===================================================================================
// Forgets the detected protocol, parser state and values (new camera or mode switch).
// The layout preview stays on and is drawn again with sample values only.
void OpenIpcTelemetry::reset()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_msp_parser.reset();
    m_mavlink_parser.reset();
    m_protocol = Protocol::Unknown;
    m_msp_frames = 0;
    m_mavlink_frames = 0;
    m_last_msp_tp = {};
    m_msp_work = {};
    m_redraw = {};
    m_osd = {};
    m_osd_dirty = true;
    m_mavlink = {};
    // The first MAVLink frame after a reset draws at once.
    m_last_mavlink_render = {};
    m_rendered_time_state = 0;
    if (m_preview)
    {
        renderMavlinkLocked(std::chrono::steady_clock::now());
    }
}

//===================================================================================
//===================================================================================
// Returns the detected telemetry protocol.
OpenIpcTelemetry::Protocol OpenIpcTelemetry::protocol() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_protocol;
}

//===================================================================================
//===================================================================================
// Returns a copy of the decoded MAVLink values.
MavlinkTelemetry OpenIpcTelemetry::mavlink() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_mavlink;
}

//===================================================================================
//===================================================================================
// Copies the newest OSD grid if it changed.
bool OpenIpcTelemetry::takeOsdUpdate(OSDBuffer& out)
{
    return takeOsdUpdate(out, std::chrono::steady_clock::now());
}

//===================================================================================
//===================================================================================
// Copies the newest OSD grid if it changed by telemetry or, for MAVLink, by time at now.
bool OpenIpcTelemetry::takeOsdUpdate(OSDBuffer& out, std::chrono::steady_clock::time_point now)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (mavlinkOsdShownLocked() && mavlinkTimeState(m_mavlink, now) != m_rendered_time_state)
    {
        renderMavlinkLocked(now);
    }
    if (!m_osd_dirty)
    {
        return false;
    }
    out = m_osd;
    m_osd_dirty = false;
    return true;
}

//===================================================================================
//===================================================================================
// Number of valid MSP frames seen.
uint64_t OpenIpcTelemetry::mspFrames() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_msp_frames;
}

//===================================================================================
//===================================================================================
// Number of valid MAVLink frames seen.
uint64_t OpenIpcTelemetry::mavlinkFrames() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_mavlink_frames;
}

//===================================================================================
//===================================================================================
// One valid MSP frame: the stream is MSP; DisplayPort commands draw the grid.
void OpenIpcTelemetry::onMspMessage(const MspMessage& message)
{
    m_msp_frames++;
    m_last_msp_tp = m_feed_tp;
    m_protocol = Protocol::Msp;
    if (message.code == kMspDisplayPortCode)
    {
        // The packed screen comes from a Walksnail Avatar VTX, whose mode uses this class too.
        if (!decodePackedMspScreen(message.payload, message.size, *this))
        {
            decodeMspDisplayPort(message.payload, message.size, *this);
        }
    }
}

//===================================================================================
//===================================================================================
// DisplayPort CLEAR_SCREEN: clears the work grid.
void OpenIpcTelemetry::clearScreen()
{
    m_redraw.cleared(m_msp_work);
    m_msp_work = {};
}

//===================================================================================
//===================================================================================
// DisplayPort WRITE_STRING into the work grid (cells outside 53x20 are dropped).
void OpenIpcTelemetry::writeString(uint8_t row, uint8_t col, uint8_t attribute, const uint8_t* text, size_t length)
{
    const bool extended = (attribute & kMspAttributeFontPageMask) != 0;
    writeOsdString(m_msp_work, row, col, extended, reinterpret_cast<const char*>(text), length);
    m_redraw.wrote(row, col, length);
}

//===================================================================================
//===================================================================================
// DisplayPort DRAW_SCREEN: publishes the work grid as one complete picture.
void OpenIpcTelemetry::drawScreen()
{
    m_redraw.end(m_msp_work);
    if (m_preview)
    {
        // The layout preview owns the grid; setLayoutPreview(false) publishes m_msp_work.
        return;
    }
    if (m_config.osd_enabled)
    {
        m_osd = m_msp_work;
    }
    else
    {
        m_osd = {};
    }
    m_osd_dirty = true;
}

//===================================================================================
//===================================================================================
// Decodes the MAVLink messages the virtual OSD shows.
void OpenIpcTelemetry::onMavlinkPacket(const uint8_t* packet, int length, std::chrono::steady_clock::time_point now)
{
    if (packet == nullptr || length < 8)
    {
        return;
    }
    m_mavlink_frames++;
    if (m_protocol != Protocol::Msp || now - m_last_msp_tp >= kMspHold)
    {
        m_protocol = Protocol::Mavlink;
    }
    const bool v2 = packet[0] == 0xFD;
    const size_t header = v2 ? 10 : 6;
    const size_t payload_len = packet[1];
    if (static_cast<size_t>(length) < header + payload_len)
    {
        return;
    }
    const PayloadReader p(packet + header, payload_len);
    MavlinkTelemetry& t = m_mavlink;
    switch (m_mavlink_parser.getMessageId())
    {
    case kMavlinkHeartbeat:
        // GCS heartbeats (type 6) on the same stream must not replace the vehicle's.
        if (p.u8(4) == 6)
        {
            break;
        }
        t.heartbeat_valid = true;
        t.custom_mode = p.u32(0);
        t.vehicle_type = p.u8(4);
        t.autopilot = p.u8(5);
        t.armed = (p.u8(6) & kMavModeFlagSafetyArmed) != 0;
        if (!t.armed)
        {
            t.home_valid = false;
        }
        break;

    case kMavlinkSysStatus:
    {
        // voltage_battery (mV) is UINT16_MAX and current_battery (cA) -1 when the
        // flight controller does not measure them.
        const uint16_t millivolts = p.u16(14);
        if (millivolts != kMavlinkUnknownVoltage && millivolts > 0)
        {
            t.battery_valid = true;
            t.voltage_v = millivolts / 1000.0f;
            t.current_a = p.i16(16) >= 0 ? p.i16(16) / 100.0f : -1.0f;
        }
        t.battery_percent = static_cast<int8_t>(p.u8(30));
        break;
    }

    case kMavlinkBatteryStatus:
    {
        // voltages[] (offset 10, mV) holds either the cell voltages or, without cell
        // monitoring, the pack voltage in [0]; unused entries are UINT16_MAX. Their sum is
        // the pack voltage in both cases. current_battery (offset 30) is in cA.
        uint32_t millivolts = 0;
        for (size_t cell = 0; cell < kBatteryStatusCells; cell++)
        {
            const uint16_t value = p.u16(10 + cell * 2);
            if (value != kMavlinkUnknownVoltage)
            {
                millivolts += value;
            }
        }
        if (millivolts > 0)
        {
            t.battery_valid = true;
            t.voltage_v = millivolts / 1000.0f;
            const int16_t current = p.i16(30);
            t.current_a = current != kMavlinkUnknownCurrent && current >= 0 ? current / 100.0f : -1.0f;
        }
        if (p.i32(0) >= 0)
        {
            t.consumed_mah = p.i32(0);
        }
        if (static_cast<int8_t>(p.u8(35)) >= 0)
        {
            t.battery_percent = static_cast<int8_t>(p.u8(35));
        }
        break;
    }

    case kMavlinkGpsRawInt:
        t.gps_valid = true;
        t.latitude = p.i32(8) / 1e7;
        t.longitude = p.i32(12) / 1e7;
        t.fix_type = p.u8(28);
        t.satellites = p.u8(29) == 255 ? 0 : p.u8(29);
        if (t.armed && !t.home_valid && t.fix_type >= 3)
        {
            // No HOME_POSITION stream: the first 3D fix after arming is home.
            t.home_valid = true;
            t.home_latitude = t.latitude;
            t.home_longitude = t.longitude;
        }
        break;

    case kMavlinkGlobalPositionInt:
        t.position_valid = true;
        t.relative_altitude_m = p.i32(16) / 1000.0f;
        break;

    case kMavlinkVfrHud:
        t.hud_valid = true;
        t.ground_speed_ms = p.f32(4);
        t.climb_ms = p.f32(12);
        t.heading_deg = p.i16(16);
        t.throttle_percent = p.u16(18);
        break;

    case kMavlinkAttitude:
        t.attitude_valid = true;
        t.roll_deg = p.f32(4) * 57.2957795f;
        t.pitch_deg = p.f32(8) * 57.2957795f;
        break;

    case kMavlinkRcChannels:
        if (p.u8(41) != 255)
        {
            t.rc_rssi_percent = p.u8(41) * 100 / 254;
            t.rc_rssi_tp = now;
        }
        break;

    case kMavlinkRadioStatus:
        if (p.u8(4) != 255)
        {
            t.radio_rssi_percent = p.u8(4) * 100 / 254;
        }
        break;

    case kMavlinkHomePosition:
        t.home_valid = true;
        t.home_latitude = p.i32(0) / 1e7;
        t.home_longitude = p.i32(4) / 1e7;
        break;

    case kMavlinkStatusText:
    {
        char text[51] = {};
        for (size_t i = 0; i < 50; i++)
        {
            text[i] = static_cast<char>(p.u8(1 + i));
        }
        t.status_text = text;
        t.status_text_tp = now;
        break;
    }

    default:
        break;
    }
}

//===================================================================================
//===================================================================================
// Writes characters into the OSD grid like the air unit's OSD::writeString.
void OpenIpcTelemetry::writeOsdString(OSDBuffer& buffer,
                                      int row,
                                      int col,
                                      bool extended,
                                      const char* text,
                                      size_t length)
{
    if (row < 0 || row >= OSD_ROWS || col < 0 || text == nullptr)
    {
        return;
    }
    const uint8_t flag = extended ? 0xff : 0;
    for (size_t i = 0; i < length && col < OSD_COLS; i++, col++)
    {
        buffer.screenLow[row][col] = static_cast<uint8_t>(text[i]);
        const uint8_t mask = static_cast<uint8_t>(1U << (col & 7));
        uint8_t& high = buffer.screenHigh[row][col >> 3];
        high = static_cast<uint8_t>((high & ~mask) | (mask & flag));
    }
}

//===================================================================================
//===================================================================================
// ArduPilot custom mode name (Plane for fixed wing, Copter otherwise).
std::string OpenIpcTelemetry::flightModeName(uint8_t vehicle_type, uint32_t custom_mode)
{
    static const char* const kPlane[] = {"MANU", "CIRC", "STAB", "TRAI", "ACRO", "FBWA", "FBWB", "CRUZ",
                                         "ATUN", "",     "AUTO", "RTL",  "LOIT", "TKOF", "ADSB", "GUID",
                                         "",     "QSTB", "QHOV", "QLOI", "QLND", "QRTL", "QATN", "QACR",
                                         "THRM", "LAND"};
    static const char* const kCopter[] = {"STAB", "ACRO", "ALTH", "AUTO", "GUID", "LOIT", "RTL",  "CIRC",
                                          "",     "LAND", "",     "DRFT", "",     "SPRT", "FLIP", "ATUN",
                                          "POSH", "BRAK", "THRW", "AVOI", "GNGP", "SRTL", "FLOH", "FOLL",
                                          "ZIGZ", "SYSI", "AROT", "AUTO"};
    const char* name = "";
    if (vehicle_type == kMavTypeFixedWing)
    {
        if (custom_mode < sizeof(kPlane) / sizeof(kPlane[0]))
        {
            name = kPlane[custom_mode];
        }
    }
    else if (custom_mode < sizeof(kCopter) / sizeof(kCopter[0]))
    {
        name = kCopter[custom_mode];
    }
    if (name[0] == '\0')
    {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "M%u", static_cast<unsigned>(custom_mode));
        return buf;
    }
    return name;
}

//===================================================================================
//===================================================================================
// Draws MAVLink values into the OSD grid at the configured element positions, the way
// INAV's own OSD draws them (io/osd.c): unit and icon glyphs of INAV's osd_symbols.h.
// Other font families keep other symbols at these codes, so the MAVLink OSD needs an
// INAV font.
void OpenIpcTelemetry::renderMavlinkOsd(const MavlinkTelemetry& t,
                                        const OpenIpcConfig& config,
                                        std::chrono::steady_clock::time_point now,
                                        OSDBuffer& out)
{
    out = {};
    const auto put = [&](OpenIpcOsdElement element, const std::string& value)
    {
        const OpenIpcOsdElementLayout& layout = config.osd[static_cast<int>(element)];
        if (!layout.show || value.empty())
        {
            return;
        }
        writeOsdString(out, layout.y, layout.x, false, value.c_str(), value.size());
    };
    const auto format = [](const char* fmt, auto... args)
    {
        char text[64];
        std::snprintf(text, sizeof(text), fmt, args...);
        return std::string(text);
    };
    const auto sym = [](uint8_t glyph)
    {
        return std::string(1, static_cast<char>(glyph));
    };

    if (t.heartbeat_valid)
    {
        put(OpenIpcOsdElement::FlightMode, flightModeName(t.vehicle_type, t.custom_mode));
        put(OpenIpcOsdElement::Armed, t.armed ? "ARMED" : "DISARMED");
    }
    if (t.battery_valid)
    {
        // Battery charge icon (full .. empty in 6 steps) when the charge is known.
        std::string voltage;
        if (t.battery_percent >= 0)
        {
            const int step = std::clamp(static_cast<int>((100 - t.battery_percent) / 16.6f), 0, 6);
            voltage = sym(static_cast<uint8_t>(kInavSymBattFull + step));
        }
        voltage += format("%.1f", static_cast<double>(t.voltage_v)) + sym(kInavSymVolt);
        put(OpenIpcOsdElement::Voltage, voltage);
        if (t.current_a >= 0.0f)
        {
            put(OpenIpcOsdElement::Current, format("%.1f", static_cast<double>(t.current_a)) + sym(kInavSymAmp));
        }
        if (t.battery_percent >= 0)
        {
            put(OpenIpcOsdElement::BatteryPercent, format("%d%%", t.battery_percent));
        }
        if (t.consumed_mah >= 0)
        {
            put(OpenIpcOsdElement::Consumed, format("%d", t.consumed_mah) + sym(kInavSymMah));
        }
    }
    if (t.gps_valid)
    {
        const bool fix = t.fix_type >= 3;
        // INAV blinks the count without a fix; the grid has no blink, so an alert glyph
        // follows it instead.
        put(OpenIpcOsdElement::Satellites,
            sym(kInavSymSatL) + sym(kInavSymSatR) + format("%2d", t.satellites) + (fix ? std::string() : sym(kInavSymAlert)));
        put(OpenIpcOsdElement::Position,
            sym(kInavSymLat) + format("%.5f ", t.latitude) + sym(kInavSymLon) + format("%.5f", t.longitude));
        if (t.home_valid && fix)
        {
            const double distance = distanceMeters(t.home_latitude, t.home_longitude, t.latitude, t.longitude);
            put(OpenIpcOsdElement::HomeDistance,
                distance < 1000.0 ? sym(kInavSymHome) + format("%d", static_cast<int>(distance)) + sym(kInavSymDistM)
                                  : sym(kInavSymHome) + format("%.1f", distance / 1000.0) + sym(kInavSymDistKm));
        }
    }
    if (t.position_valid)
    {
        put(OpenIpcOsdElement::Altitude, format("%d", static_cast<int>(std::lround(t.relative_altitude_m))) + sym(kInavSymAltM));
    }
    if (t.hud_valid)
    {
        put(OpenIpcOsdElement::Speed, format("%d", static_cast<int>(std::lround(t.ground_speed_ms * 3.6f))) + sym(kInavSymKmh));
        put(OpenIpcOsdElement::Climb, format("%.1f", static_cast<double>(t.climb_ms)) + sym(kInavSymMs));
        const int heading = ((t.heading_deg % 360) + 360) % 360;
        put(OpenIpcOsdElement::Heading, sym(kInavSymHeading) + format("%03d", heading) + sym(kInavSymDegrees));
        put(OpenIpcOsdElement::Throttle, sym(kInavSymThr) + format("%d", t.throttle_percent));
    }
    if (t.attitude_valid)
    {
        // Roll icon tilted to the side the craft rolls to (level under 1 deg); pitch arrow
        // up/down, "P" when level. MAVLink pitch is positive nose up.
        const int roll = static_cast<int>(std::lround(t.roll_deg));
        const int pitch = static_cast<int>(std::lround(t.pitch_deg));
        const uint8_t roll_symbol = roll == 0 ? kInavSymRollLevel : (roll < 0 ? kInavSymRollLeft : kInavSymRollRight);
        const std::string pitch_symbol = pitch == 0 ? std::string("P") : sym(pitch > 0 ? kInavSymPitchUp : kInavSymPitchDown);
        put(OpenIpcOsdElement::Attitude,
            sym(roll_symbol) + format("%d ", std::abs(roll)) + pitch_symbol + format("%d", std::abs(pitch)));
    }
    const bool rc_rssi_fresh = t.rc_rssi_percent >= 0 && now - t.rc_rssi_tp < kRcRssiHold;
    const int rssi_percent = rc_rssi_fresh ? t.rc_rssi_percent : t.radio_rssi_percent;
    if (rssi_percent >= 0)
    {
        // Two digits; INAV's MAX glyph for 100.
        put(OpenIpcOsdElement::RcRssi, sym(kInavSymRssi) + (rssi_percent < 100 ? format("%d", rssi_percent) : sym(kInavSymMax)));
    }
    if (!t.status_text.empty() && now - t.status_text_tp < kStatusTextDuration)
    {
        // Upper case: INAV fonts have symbols at the lower-case letters.
        std::string upper = t.status_text;
        std::transform(upper.begin(), upper.end(), upper.begin(), [](unsigned char c)
        {
            return static_cast<char>(std::toupper(c));
        });
        put(OpenIpcOsdElement::Message, upper);
    }
}
}
