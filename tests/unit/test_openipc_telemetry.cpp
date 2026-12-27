#include "test_framework.h"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "openipc_telemetry.h"

using namespace gs::openipc;

namespace
{

//===================================================================================
//===================================================================================
// Encodes an MSP v1 frame.
std::vector<uint8_t> mspFrame(uint8_t code, const std::vector<uint8_t>& payload)
{
    std::vector<uint8_t> frame = {'$', 'M', '>', static_cast<uint8_t>(payload.size()), code};
    uint8_t checksum = static_cast<uint8_t>(payload.size()) ^ code;
    for (uint8_t b : payload)
    {
        frame.push_back(b);
        checksum ^= b;
    }
    frame.push_back(checksum);
    return frame;
}

//===================================================================================
//===================================================================================
// Encodes a MAVLink v1 frame (X.25 CRC seeded with the message's CRC_EXTRA).
std::vector<uint8_t> mavlinkFrame(uint8_t msgid, uint8_t crc_extra, const std::vector<uint8_t>& payload)
{
    static uint8_t sequence = 0;
    std::vector<uint8_t> frame = {0xFE, static_cast<uint8_t>(payload.size()), sequence++, 1, 1, msgid};
    frame.insert(frame.end(), payload.begin(), payload.end());
    uint16_t crc = 0xFFFF;
    const auto accumulate = [&crc](uint8_t b)
    {
        uint8_t tmp = static_cast<uint8_t>(b ^ (crc & 0xFF));
        tmp = static_cast<uint8_t>(tmp ^ (tmp << 4));
        crc = static_cast<uint16_t>((crc >> 8) ^ (tmp << 8) ^ (tmp << 3) ^ (tmp >> 4));
    };
    for (size_t i = 1; i < frame.size(); i++)
    {
        accumulate(frame[i]);
    }
    accumulate(crc_extra);
    frame.push_back(static_cast<uint8_t>(crc & 0xFF));
    frame.push_back(static_cast<uint8_t>(crc >> 8));
    return frame;
}

//===================================================================================
//===================================================================================
// Writes a little-endian 16-bit field into a MAVLink payload.
void putU16(std::vector<uint8_t>& p, size_t offset, uint16_t v)
{
    p[offset] = static_cast<uint8_t>(v);
    p[offset + 1] = static_cast<uint8_t>(v >> 8);
}

//===================================================================================
//===================================================================================
// Writes a little-endian 32-bit field into a MAVLink payload.
void putU32(std::vector<uint8_t>& p, size_t offset, uint32_t v)
{
    putU16(p, offset, static_cast<uint16_t>(v));
    putU16(p, offset + 2, static_cast<uint16_t>(v >> 16));
}

//===================================================================================
//===================================================================================
// Writes a little-endian float field into a MAVLink payload.
void putF32(std::vector<uint8_t>& p, size_t offset, float v)
{
    uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    putU32(p, offset, bits);
}

//===================================================================================
//===================================================================================
// HEARTBEAT (0) of an ArduCopter in the given custom mode.
std::vector<uint8_t> heartbeat(uint8_t type, uint32_t custom_mode, bool armed)
{
    std::vector<uint8_t> p(9, 0);
    putU32(p, 0, custom_mode);
    p[4] = type;
    p[5] = 3;
    p[6] = armed ? 0x80 : 0;
    p[8] = 3;
    return mavlinkFrame(0, 50, p);
}

//===================================================================================
//===================================================================================
// SYS_STATUS (1) with battery voltage, current and remaining percent.
std::vector<uint8_t> sysStatus(uint16_t millivolts, int16_t centiamps, int8_t percent)
{
    std::vector<uint8_t> p(31, 0);
    putU16(p, 14, millivolts);
    putU16(p, 16, static_cast<uint16_t>(centiamps));
    p[30] = static_cast<uint8_t>(percent);
    return mavlinkFrame(1, 124, p);
}

//===================================================================================
//===================================================================================
// BATTERY_STATUS (147): cell voltages (mV, the rest unknown), current (cA), percent.
std::vector<uint8_t> batteryStatus(std::initializer_list<uint16_t> cells_mv, int16_t centiamps, int8_t percent)
{
    std::vector<uint8_t> p(36, 0);
    putU32(p, 0, 0xFFFFFFFFu);
    for (size_t cell = 0; cell < 10; cell++)
    {
        putU16(p, 10 + cell * 2, 0xFFFF);
    }
    size_t cell = 0;
    for (const uint16_t mv : cells_mv)
    {
        putU16(p, 10 + cell * 2, mv);
        cell++;
    }
    putU16(p, 30, static_cast<uint16_t>(centiamps));
    p[35] = static_cast<uint8_t>(percent);
    return mavlinkFrame(147, 154, p);
}

//===================================================================================
//===================================================================================
// VFR_HUD (74): ground speed, climb, heading and throttle.
std::vector<uint8_t> vfrHud(float speed_ms, float climb_ms, int16_t heading, uint16_t throttle)
{
    std::vector<uint8_t> p(20, 0);
    putF32(p, 4, speed_ms);
    putF32(p, 12, climb_ms);
    putU16(p, 16, static_cast<uint16_t>(heading));
    putU16(p, 18, throttle);
    return mavlinkFrame(74, 20, p);
}

//===================================================================================
//===================================================================================
// STATUSTEXT (253): severity and a 50-character text.
std::vector<uint8_t> statusText(const char* text)
{
    std::vector<uint8_t> p(51, 0);
    p[0] = 6;
    std::memcpy(p.data() + 1, text, std::strlen(text));
    return mavlinkFrame(253, 83, p);
}

//===================================================================================
//===================================================================================
// Feeds bytes to the telemetry parser at the current time.
void feed(OpenIpcTelemetry& telemetry, const std::vector<uint8_t>& data)
{
    telemetry.feed(data.data(), data.size());
}

//===================================================================================
//===================================================================================
// Joins several frames into one telemetry chunk.
std::vector<uint8_t> concat(std::initializer_list<std::vector<uint8_t>> parts)
{
    std::vector<uint8_t> out;
    for (const std::vector<uint8_t>& part : parts)
    {
        out.insert(out.end(), part.begin(), part.end());
    }
    return out;
}

//===================================================================================
//===================================================================================
// Reads length characters of one OSD row.
std::string cells(const OSDBuffer& buffer, int row, int col, size_t length)
{
    return std::string(reinterpret_cast<const char*>(&buffer.screenLow[row][col]), length);
}

//===================================================================================
//===================================================================================
// Reports whether an OSD cell uses the extended (high) character page.
bool extendedCell(const OSDBuffer& buffer, int row, int col)
{
    return (buffer.screenHigh[row][col >> 3] & (1U << (col & 7))) != 0;
}

//===================================================================================
//===================================================================================
// Layout of one MAVLink OSD element in a configuration.
const OpenIpcOsdElementLayout& layoutOf(const OpenIpcConfig& config, OpenIpcOsdElement element)
{
    return config.osd[static_cast<int>(element)];
}

}

TEST(OpenIpcTelemetry, MspDisplayPortDrawsTheGrid)
{
    OpenIpcTelemetry telemetry;
    OSDBuffer osd = {};
    feed(telemetry, concat({mspFrame(182, {2}),
                            mspFrame(182, {3, 5, 10, 0, 'H', 'I'}),
                            mspFrame(182, {3, 6, 0, 1, 'X'}),
                            mspFrame(182, {4})}));
    CHECK(telemetry.protocol() == OpenIpcTelemetry::Protocol::Msp);
    CHECK_EQ(telemetry.mspFrames(), 4u);
    REQUIRE(telemetry.takeOsdUpdate(osd));
    CHECK_EQ(cells(osd, 5, 10, 2), std::string("HI"));
    CHECK(!extendedCell(osd, 5, 10));
    // Font page attribute selects the extended glyph half.
    CHECK_EQ(osd.screenLow[6][0], 'X');
    CHECK(extendedCell(osd, 6, 0));
    // Nothing new until the next DRAW_SCREEN.
    CHECK(!telemetry.takeOsdUpdate(osd));
}

TEST(OpenIpcTelemetry, MspGridIsPublishedOnlyOnDraw)
{
    OpenIpcTelemetry telemetry;
    OSDBuffer osd = {};
    feed(telemetry, concat({mspFrame(182, {2}), mspFrame(182, {3, 1, 1, 0, 'A'})}));
    CHECK(!telemetry.takeOsdUpdate(osd));
    feed(telemetry, mspFrame(182, {4}));
    REQUIRE(telemetry.takeOsdUpdate(osd));
    CHECK_EQ(osd.screenLow[1][1], 'A');
}

TEST(OpenIpcTelemetry, MavlinkValuesAreDecoded)
{
    OpenIpcTelemetry telemetry;
    feed(telemetry, concat({heartbeat(2, 0, true), sysStatus(16400, 1234, 77), vfrHud(15.5f, 1.2f, 270, 42)}));
    CHECK(telemetry.protocol() == OpenIpcTelemetry::Protocol::Mavlink);
    CHECK_EQ(telemetry.mavlinkFrames(), 3u);
    const MavlinkTelemetry t = telemetry.mavlink();
    CHECK(t.heartbeat_valid);
    CHECK(t.armed);
    CHECK_NEAR(t.voltage_v, 16.4f, 0.001f);
    CHECK_NEAR(t.current_a, 12.34f, 0.001f);
    CHECK_EQ(t.battery_percent, 77);
    CHECK_EQ(t.heading_deg, 270);
    CHECK_EQ(t.throttle_percent, 42);
}

TEST(OpenIpcTelemetry, MavlinkOsdUsesTheLayout)
{
    OpenIpcTelemetry telemetry;
    const OpenIpcConfig config;
    feed(telemetry, concat({heartbeat(2, 0, true), sysStatus(16400, 1234, 77), vfrHud(15.5f, 1.2f, 270, 42)}));
    OSDBuffer osd = {};
    REQUIRE(telemetry.takeOsdUpdate(osd));
    const OpenIpcOsdElementLayout& mode = layoutOf(config, OpenIpcOsdElement::FlightMode);
    const OpenIpcOsdElementLayout& armed = layoutOf(config, OpenIpcOsdElement::Armed);
    const OpenIpcOsdElementLayout& voltage = layoutOf(config, OpenIpcOsdElement::Voltage);
    const OpenIpcOsdElementLayout& heading = layoutOf(config, OpenIpcOsdElement::Heading);
    const OpenIpcOsdElementLayout& speed = layoutOf(config, OpenIpcOsdElement::Speed);
    CHECK_EQ(cells(osd, mode.y, mode.x, 4), std::string("STAB"));
    CHECK_EQ(cells(osd, armed.y, armed.x, 5), std::string("ARMED"));
    CHECK_EQ(cells(osd, voltage.y, voltage.x, 6), std::string("\x64" "16.4" "\x1F"));
    CHECK_EQ(cells(osd, heading.y, heading.x, 5), std::string("\x0C" "270" "\x0B"));
    CHECK_EQ(cells(osd, speed.y, speed.x, 3), std::string("56" "\x90"));
}

TEST(OpenIpcTelemetry, SetConfigMovesHidesAndDisables)
{
    OpenIpcTelemetry telemetry;
    feed(telemetry, concat({heartbeat(2, 0, false), sysStatus(12000, 0, 50)}));
    OSDBuffer osd = {};
    REQUIRE(telemetry.takeOsdUpdate(osd));

    OpenIpcConfig config;
    OpenIpcOsdElementLayout& voltage = config.osd[static_cast<int>(OpenIpcOsdElement::Voltage)];
    voltage.x = 30;
    voltage.y = 5;
    config.osd[static_cast<int>(OpenIpcOsdElement::Armed)].show = false;
    telemetry.setConfig(config);
    // A layout change redraws at once, without new telemetry.
    REQUIRE(telemetry.takeOsdUpdate(osd));
    CHECK_EQ(cells(osd, 5, 30, 6), std::string("\x66" "12.0" "\x1F"));
    const OpenIpcOsdElementLayout& armed = layoutOf(config, OpenIpcOsdElement::Armed);
    CHECK_EQ(osd.screenLow[armed.y][armed.x], 0);

    config.osd_enabled = false;
    telemetry.setConfig(config);
    REQUIRE(telemetry.takeOsdUpdate(osd));
    CHECK_EQ(osd.screenLow[5][30], 0);
}

TEST(OpenIpcTelemetry, MspStreamIsNotTakenOverByMavlink)
{
    OpenIpcTelemetry telemetry;
    feed(telemetry, mspFrame(182, {4}));
    feed(telemetry, heartbeat(2, 0, true));
    CHECK(telemetry.protocol() == OpenIpcTelemetry::Protocol::Msp);
    CHECK_EQ(telemetry.mavlinkFrames(), 1u);
    telemetry.reset();
    CHECK(telemetry.protocol() == OpenIpcTelemetry::Protocol::Unknown);
    CHECK_EQ(telemetry.mspFrames(), 0u);
}

TEST(OpenIpcTelemetry, MavlinkTakesOverWhenMspStops)
{
    // A stale MSP frame ahead of a MAVLink stream (the camera flushing an old FEC block)
    // must not pin the detection: MAVLink wins once no MSP arrived for the hold time.
    OpenIpcTelemetry telemetry;
    const auto t0 = std::chrono::steady_clock::now();
    const std::vector<uint8_t> msp = mspFrame(182, {4});
    telemetry.feed(msp.data(), msp.size(), t0);
    const std::vector<uint8_t> hb = heartbeat(2, 0, true);
    telemetry.feed(hb.data(), hb.size(), t0 + std::chrono::milliseconds(1000));
    CHECK(telemetry.protocol() == OpenIpcTelemetry::Protocol::Msp);
    telemetry.feed(hb.data(), hb.size(), t0 + std::chrono::milliseconds(3500));
    CHECK(telemetry.protocol() == OpenIpcTelemetry::Protocol::Mavlink);
    // MSP coming back takes the stream again at once.
    telemetry.feed(msp.data(), msp.size(), t0 + std::chrono::milliseconds(3600));
    CHECK(telemetry.protocol() == OpenIpcTelemetry::Protocol::Msp);
}

TEST(OpenIpcTelemetry, GcsHeartbeatIsIgnored)
{
    OpenIpcTelemetry telemetry;
    feed(telemetry, heartbeat(6, 0, true));
    CHECK(!telemetry.mavlink().heartbeat_valid);
}

TEST(OpenIpcTelemetry, CorruptMavlinkFrameIsRejected)
{
    OpenIpcTelemetry telemetry;
    std::vector<uint8_t> frame = heartbeat(2, 0, true);
    frame[frame.size() - 1] ^= 0xFF;
    feed(telemetry, frame);
    CHECK_EQ(telemetry.mavlinkFrames(), 0u);
    CHECK(telemetry.protocol() == OpenIpcTelemetry::Protocol::Unknown);
}

TEST(OpenIpcTelemetry, StatusTextIsShownUppercase)
{
    const OpenIpcConfig config;
    MavlinkTelemetry t;
    t.status_text = "Arming checks";
    const auto now = std::chrono::steady_clock::now();
    t.status_text_tp = now;
    OSDBuffer osd = {};
    OpenIpcTelemetry::renderMavlinkOsd(t, config, now, osd);
    const OpenIpcOsdElementLayout& message = layoutOf(config, OpenIpcOsdElement::Message);
    CHECK_EQ(cells(osd, message.y, message.x, 13), std::string("ARMING CHECKS"));
    // Messages expire.
    OpenIpcTelemetry::renderMavlinkOsd(t, config, now + std::chrono::seconds(11), osd);
    CHECK_EQ(osd.screenLow[message.y][message.x], 0);
}

TEST(OpenIpcTelemetry, StatusTextFrameIsDecoded)
{
    OpenIpcTelemetry telemetry;
    feed(telemetry, statusText("PreArm: GPS"));
    CHECK_EQ(telemetry.mavlink().status_text, std::string("PreArm: GPS"));
}

TEST(OpenIpcTelemetry, WriteOsdStringClipsToTheGrid)
{
    OSDBuffer osd = {};
    OpenIpcTelemetry::writeOsdString(osd, 0, OSD_COLS - 2, false, "ABCD", 4);
    CHECK_EQ(osd.screenLow[0][OSD_COLS - 2], 'A');
    CHECK_EQ(osd.screenLow[0][OSD_COLS - 1], 'B');
    CHECK_EQ(osd.screenLow[1][0], 0);
    OpenIpcTelemetry::writeOsdString(osd, OSD_ROWS, 0, false, "A", 1);
    OpenIpcTelemetry::writeOsdString(osd, -1, 0, false, "A", 1);
    // Clearing the extended flag again on overwrite.
    OpenIpcTelemetry::writeOsdString(osd, 2, 9, true, "E", 1);
    CHECK(extendedCell(osd, 2, 9));
    OpenIpcTelemetry::writeOsdString(osd, 2, 9, false, "N", 1);
    CHECK(!extendedCell(osd, 2, 9));
}

TEST(OpenIpcTelemetry, FlightModeNames)
{
    CHECK_EQ(OpenIpcTelemetry::flightModeName(2, 0), std::string("STAB"));
    CHECK_EQ(OpenIpcTelemetry::flightModeName(1, 5), std::string("FBWA"));
    CHECK_EQ(OpenIpcTelemetry::flightModeName(2, 99), std::string("M99"));
}

namespace
{

//===================================================================================
//===================================================================================
// RADIO_STATUS (109) with the local RSSI (0..254).
std::vector<uint8_t> radioStatus(uint8_t rssi)
{
    std::vector<uint8_t> p(9, 0);
    p[4] = rssi;
    return mavlinkFrame(109, 185, p);
}

}

TEST(OpenIpcTelemetry, BatteryStatusDecodesVoltageAndCurrent)
{
    OpenIpcTelemetry telemetry;
    // Without any voltage the battery stays invalid (no "0.0V" on the OSD).
    feed(telemetry, concat({heartbeat(2, 0, false), batteryStatus({}, -1, 50)}));
    CHECK(!telemetry.mavlink().battery_valid);
    CHECK_EQ(telemetry.mavlink().battery_percent, 50);
    feed(telemetry, batteryStatus({4100, 4100, 4100, 4100}, 1234, 48));
    const MavlinkTelemetry t = telemetry.mavlink();
    CHECK(t.battery_valid);
    CHECK(std::fabs(t.voltage_v - 16.4f) < 0.001f);
    CHECK(std::fabs(t.current_a - 12.34f) < 0.001f);
    CHECK_EQ(t.battery_percent, 48);
}

TEST(OpenIpcTelemetry, StaleRcRssiYieldsToTheRadio)
{
    const OpenIpcConfig config;
    const OpenIpcOsdElementLayout& rssi = layoutOf(config, OpenIpcOsdElement::RcRssi);
    const auto now = std::chrono::steady_clock::now();
    MavlinkTelemetry t;
    t.heartbeat_valid = true;
    t.rc_rssi_percent = 80;
    t.rc_rssi_tp = now;
    t.radio_rssi_percent = 40;
    OSDBuffer osd = {};
    OpenIpcTelemetry::renderMavlinkOsd(t, config, now, osd);
    CHECK_EQ(cells(osd, rssi.y, rssi.x, 3), std::string("\x01" "80"));
    osd = {};
    OpenIpcTelemetry::renderMavlinkOsd(t, config, now + std::chrono::seconds(5), osd);
    CHECK_EQ(cells(osd, rssi.y, rssi.x, 3), std::string("\x01" "40"));
    // Without a radio a stale RC value is not shown as if it were current.
    t.radio_rssi_percent = -1;
    osd = {};
    OpenIpcTelemetry::renderMavlinkOsd(t, config, now + std::chrono::seconds(5), osd);
    CHECK_EQ(cells(osd, rssi.y, rssi.x, 7), std::string(7, '\0'));
}

TEST(OpenIpcTelemetry, UnknownCurrentIsNotShownAsZero)
{
    OpenIpcTelemetry telemetry;
    feed(telemetry, concat({heartbeat(2, 0, false), batteryStatus({12600}, -1, 70)}));
    const MavlinkTelemetry t = telemetry.mavlink();
    REQUIRE(t.battery_valid);
    CHECK(t.current_a < 0.0f);
    const OpenIpcConfig config;
    const OpenIpcOsdElementLayout& voltage = layoutOf(config, OpenIpcOsdElement::Voltage);
    const OpenIpcOsdElementLayout& current = layoutOf(config, OpenIpcOsdElement::Current);
    OSDBuffer osd = {};
    OpenIpcTelemetry::renderMavlinkOsd(t, config, std::chrono::steady_clock::now(), osd);
    // Battery icon one step below full (70 %), value, volt glyph.
    CHECK_EQ(cells(osd, voltage.y, voltage.x, 6), std::string("\x64" "12.6" "\x1F"));
    CHECK_EQ(cells(osd, current.y, current.x, 4), std::string(4, '\0'));
}

TEST(OpenIpcTelemetry, FirstMavlinkFrameAfterResetDrawsAtOnce)
{
    OpenIpcTelemetry telemetry;
    const OpenIpcConfig config;
    const OpenIpcOsdElementLayout& rssi = layoutOf(config, OpenIpcOsdElement::RcRssi);
    const auto t0 = std::chrono::steady_clock::now();
    const std::vector<uint8_t> frames = concat({heartbeat(2, 0, false), radioStatus(254)});
    OSDBuffer osd = {};
    telemetry.feed(frames.data(), frames.size(), t0);
    REQUIRE(telemetry.takeOsdUpdate(osd));
    telemetry.reset();
    REQUIRE(telemetry.takeOsdUpdate(osd));
    // Within the 100 ms redraw interval of the frame before the reset.
    telemetry.feed(frames.data(), frames.size(), t0 + std::chrono::milliseconds(10));
    REQUIRE(telemetry.takeOsdUpdate(osd));
    CHECK_EQ(cells(osd, rssi.y, rssi.x, 2), std::string("\x01\xCE"));
}

TEST(OpenIpcTelemetry, RadioStatusRssiFollowsTheRadio)
{
    OpenIpcTelemetry telemetry;
    const OpenIpcConfig config;
    const OpenIpcOsdElementLayout& rssi = layoutOf(config, OpenIpcOsdElement::RcRssi);
    OSDBuffer osd = {};
    feed(telemetry, concat({heartbeat(2, 0, false), radioStatus(254)}));
    REQUIRE(telemetry.takeOsdUpdate(osd));
    CHECK_EQ(cells(osd, rssi.y, rssi.x, 2), std::string("\x01\xCE"));
    // A weaker signal later must show, not the first value (setConfig redraws at once;
    // telemetry alone redraws at the OSD rate).
    feed(telemetry, concat({heartbeat(2, 0, false), radioStatus(127)}));
    CHECK_EQ(telemetry.mavlink().radio_rssi_percent, 50);
    telemetry.setConfig(config);
    REQUIRE(telemetry.takeOsdUpdate(osd));
    CHECK_EQ(cells(osd, rssi.y, rssi.x, 3), std::string("\x01" "50"));
}

namespace
{

//===================================================================================
//===================================================================================
// RC_CHANNELS (65) with only the receiver RSSI (0..254) set.
std::vector<uint8_t> rcChannels(uint8_t rssi)
{
    std::vector<uint8_t> p(42, 0);
    p[41] = rssi;
    return mavlinkFrame(65, 118, p);
}

}

TEST(OpenIpcTelemetry, SysStatusUnknownVoltageIsNotShown)
{
    OpenIpcTelemetry telemetry;
    // voltage_battery UINT16_MAX: no battery monitor (not 65.5V).
    feed(telemetry, concat({heartbeat(2, 0, false), sysStatus(0xFFFF, -1, -1)}));
    CHECK(!telemetry.mavlink().battery_valid);
    feed(telemetry, sysStatus(12600, -1, 80));
    const MavlinkTelemetry t = telemetry.mavlink();
    CHECK(t.battery_valid);
    CHECK(std::fabs(t.voltage_v - 12.6f) < 0.001f);
    CHECK(t.current_a < 0.0f);
}

TEST(OpenIpcTelemetry, ExpiredRcRssiIsClearedWithoutNewTelemetry)
{
    OpenIpcTelemetry telemetry;
    const OpenIpcConfig config;
    const OpenIpcOsdElementLayout& rssi = layoutOf(config, OpenIpcOsdElement::RcRssi);
    const auto t0 = std::chrono::steady_clock::now();
    const std::vector<uint8_t> frames = concat({heartbeat(2, 0, false), rcChannels(254)});
    telemetry.feed(frames.data(), frames.size(), t0);
    OSDBuffer osd = {};
    REQUIRE(telemetry.takeOsdUpdate(osd, t0));
    CHECK_EQ(cells(osd, rssi.y, rssi.x, 2), std::string("\x01\xCE"));
    // Still fresh: nothing to redraw.
    CHECK(!telemetry.takeOsdUpdate(osd, t0 + std::chrono::seconds(1)));
    // The link went quiet: the RC value expires and is taken off the OSD.
    REQUIRE(telemetry.takeOsdUpdate(osd, t0 + std::chrono::seconds(4)));
    CHECK_EQ(cells(osd, rssi.y, rssi.x, 8), std::string(8, '\0'));
    CHECK(!telemetry.takeOsdUpdate(osd, t0 + std::chrono::seconds(5)));
}

TEST(OpenIpcTelemetry, ValuesUseInavSymbols)
{
    OpenIpcConfig config;
    // Attitude is hidden in the default layout.
    config.osd[static_cast<int>(OpenIpcOsdElement::Attitude)].show = true;
    MavlinkTelemetry t;
    t.battery_valid = true;
    t.voltage_v = 16.4f;
    t.battery_percent = 77;
    t.current_a = 12.3f;
    t.consumed_mah = 1500;
    t.gps_valid = true;
    t.fix_type = 3;
    t.satellites = 14;
    t.hud_valid = true;
    t.ground_speed_ms = 15.5f;
    t.heading_deg = 90;
    t.throttle_percent = 42;
    t.attitude_valid = true;
    t.roll_deg = -10.0f;
    t.pitch_deg = 5.0f;
    const auto now = std::chrono::steady_clock::now();
    t.rc_rssi_percent = 80;
    t.rc_rssi_tp = now;
    OSDBuffer osd = {};
    OpenIpcTelemetry::renderMavlinkOsd(t, config, now, osd);
    const auto at = [&](OpenIpcOsdElement element, size_t length)
    {
        const OpenIpcOsdElementLayout& layout = layoutOf(config, element);
        return cells(osd, layout.y, layout.x, length);
    };
    // Battery icon one step below full (77 %), value, volt glyph.
    CHECK_EQ(at(OpenIpcOsdElement::Voltage, 6), std::string("\x64" "16.4" "\x1F"));
    CHECK_EQ(at(OpenIpcOsdElement::Current, 5), std::string("12.3" "\x6A"));
    CHECK_EQ(at(OpenIpcOsdElement::Consumed, 5), std::string("1500" "\x99"));
    CHECK_EQ(at(OpenIpcOsdElement::Satellites, 4), std::string("\x08\x09" "14"));
    CHECK_EQ(at(OpenIpcOsdElement::Speed, 3), std::string("56" "\x90"));
    CHECK_EQ(at(OpenIpcOsdElement::Heading, 5), std::string("\x0C" "090" "\x0B"));
    CHECK_EQ(at(OpenIpcOsdElement::Throttle, 3), std::string("\x95" "42"));
    // Rolled left, nose up (MAVLink pitch is positive nose up).
    CHECK_EQ(at(OpenIpcOsdElement::Attitude, 6), std::string("\xAD" "10 " "\xB0" "5"));
    CHECK_EQ(at(OpenIpcOsdElement::RcRssi, 3), std::string("\x01" "80"));

    // No 3D fix: an alert glyph after the count; RSSI 100 is INAV's MAX glyph.
    t.fix_type = 2;
    t.rc_rssi_percent = 100;
    OpenIpcTelemetry::renderMavlinkOsd(t, config, now, osd);
    CHECK_EQ(at(OpenIpcOsdElement::Satellites, 5), std::string("\x08\x09" "14" "\xDD"));
    CHECK_EQ(at(OpenIpcOsdElement::RcRssi, 2), std::string("\x01\xCE"));
}

TEST(OpenIpcTelemetry, LayoutPreviewDrawsWithoutTelemetryAndWithTheOsdOff)
{
    OpenIpcTelemetry telemetry;
    OpenIpcConfig config;
    config.osd_enabled = false;
    telemetry.setConfig(config);
    OSDBuffer osd = {};
    telemetry.takeOsdUpdate(osd);

    telemetry.setLayoutPreview(true);
    REQUIRE(telemetry.takeOsdUpdate(osd));
    const auto at = [&](OpenIpcOsdElement element, size_t length)
    {
        const OpenIpcOsdElementLayout& layout = layoutOf(config, element);
        return cells(osd, layout.y, layout.x, length);
    };
    // Sample values for every shown element.
    CHECK_EQ(at(OpenIpcOsdElement::Armed, 5), std::string("ARMED"));
    CHECK_EQ(at(OpenIpcOsdElement::Voltage, 6), std::string("\x64" "16.4" "\x1F"));
    CHECK_EQ(at(OpenIpcOsdElement::Satellites, 4), std::string("\x08\x09" "14"));
    CHECK_EQ(at(OpenIpcOsdElement::Heading, 5), std::string("\x0C" "270" "\x0B"));
    CHECK_EQ(at(OpenIpcOsdElement::HomeDistance, 1), std::string("\x10"));
    CHECK_EQ(at(OpenIpcOsdElement::Message, 14), std::string("STATUS MESSAGE"));
    const OpenIpcOsdElementLayout& attitude = layoutOf(config, OpenIpcOsdElement::Attitude);
    // A hidden element stays hidden in the preview.
    CHECK(!attitude.show);
    CHECK_EQ(osd.screenLow[attitude.y][attitude.x], 0);

    // The end of the preview clears the grid again (the OSD is off).
    telemetry.setLayoutPreview(false);
    REQUIRE(telemetry.takeOsdUpdate(osd));
    const OpenIpcOsdElementLayout& voltage = layoutOf(config, OpenIpcOsdElement::Voltage);
    CHECK_EQ(osd.screenLow[voltage.y][voltage.x], 0);
}

TEST(OpenIpcTelemetry, LayoutPreviewShowsReceivedValues)
{
    OpenIpcTelemetry telemetry;
    const OpenIpcConfig config;
    feed(telemetry, concat({heartbeat(2, 0, false), sysStatus(12000, 0, 50)}));
    telemetry.setLayoutPreview(true);
    OSDBuffer osd = {};
    REQUIRE(telemetry.takeOsdUpdate(osd));
    const OpenIpcOsdElementLayout& voltage = layoutOf(config, OpenIpcOsdElement::Voltage);
    const OpenIpcOsdElementLayout& armed = layoutOf(config, OpenIpcOsdElement::Armed);
    const OpenIpcOsdElementLayout& heading = layoutOf(config, OpenIpcOsdElement::Heading);
    // Received groups show their values, the others sample values.
    CHECK_EQ(cells(osd, voltage.y, voltage.x, 6), std::string("\x66" "12.0" "\x1F"));
    CHECK_EQ(cells(osd, armed.y, armed.x, 5), std::string("DISAR"));
    CHECK_EQ(cells(osd, heading.y, heading.x, 5), std::string("\x0C" "270" "\x0B"));
}

TEST(OpenIpcTelemetry, LayoutPreviewEndRestoresTheMspScreen)
{
    OpenIpcTelemetry telemetry;
    feed(telemetry, concat({mspFrame(182, {2}), mspFrame(182, {3, 12, 20, 0, 'A'}), mspFrame(182, {4})}));
    OSDBuffer osd = {};
    REQUIRE(telemetry.takeOsdUpdate(osd));
    CHECK_EQ(osd.screenLow[12][20], 'A');

    telemetry.setLayoutPreview(true);
    REQUIRE(telemetry.takeOsdUpdate(osd));
    const OpenIpcConfig config;
    const OpenIpcOsdElementLayout& voltage = layoutOf(config, OpenIpcOsdElement::Voltage);
    CHECK_EQ(cells(osd, voltage.y, voltage.x, 6), std::string("\x64" "16.4" "\x1F"));
    // The MSP screen is hidden during the preview.
    CHECK_EQ(osd.screenLow[12][20], 0);
    // MSP screens drawn during the preview do not replace it ...
    feed(telemetry, concat({mspFrame(182, {2}), mspFrame(182, {3, 12, 20, 0, 'B'}), mspFrame(182, {4})}));
    CHECK(!telemetry.takeOsdUpdate(osd));
    // ... and the last one is shown when it ends.
    telemetry.setLayoutPreview(false);
    REQUIRE(telemetry.takeOsdUpdate(osd));
    CHECK_EQ(osd.screenLow[12][20], 'B');
    CHECK_EQ(osd.screenLow[voltage.y][voltage.x], 0);
}

namespace
{

//===================================================================================
//===================================================================================
// WRITE_STRING of the MSP OSD.
std::vector<uint8_t> osdText(uint8_t row, uint8_t column, const std::string& text)
{
    std::vector<uint8_t> payload = {3, row, column, 0};
    payload.insert(payload.end(), text.begin(), text.end());
    return mspFrame(182, payload);
}

}

TEST(OpenIpcTelemetry, KeepsTheTextsThatARedrawLost)
{
    const std::vector<uint8_t> clear = mspFrame(182, {2});
    const std::vector<uint8_t> draw = mspFrame(182, {4});
    const std::vector<std::vector<uint8_t>> texts = {osdText(1, 2, "ONE"), osdText(5, 2, "TWO"), osdText(5, 20, "THREE"), osdText(9, 2, "FOUR")};
    OpenIpcTelemetry telemetry;
    OSDBuffer osd = {};
    const auto screen = [&]
    {
        CHECK(telemetry.takeOsdUpdate(osd));
        return std::string(osd.screenLow[1][2] != 0 ? "1" : "") + (osd.screenLow[5][2] != 0 ? "2" : "") +
               (osd.screenLow[5][20] != 0 ? "3" : "") + (osd.screenLow[9][2] != 0 ? "4" : "");
    };
    feed(telemetry, concat({clear, texts[0], texts[1], texts[2], texts[3], draw}));
    CHECK_EQ(screen(), std::string("1234"));

    // The gap is behind the first text, and cuts the next frame. Of the last text it is known that it is gone.
    feed(telemetry, concat({clear, texts[0], {'$', 'M', '>'}}));
    telemetry.gap();
    feed(telemetry, concat({texts[1], texts[2], draw}));
    CHECK_EQ(screen(), std::string("123"));
    CHECK_EQ(cells(osd, 5, 2, 3), std::string("TWO"));

    // At the end of the redraw, and nothing at all of it.
    feed(telemetry, concat({clear, texts[0]}));
    telemetry.gap();
    feed(telemetry, draw);
    CHECK_EQ(screen(), std::string("123"));
    feed(telemetry, clear);
    telemetry.gap();
    feed(telemetry, draw);
    CHECK_EQ(screen(), std::string("123"));

    // Without a gap a text that does not come is gone.
    feed(telemetry, concat({clear, texts[1], draw}));
    CHECK_EQ(screen(), std::string("2"));

    // Texts in another order do not tell where the gap was. But nothing is kept for ever.
    feed(telemetry, concat({clear, texts[3], texts[2], texts[1], texts[0], draw}));
    CHECK_EQ(screen(), std::string("1234"));
    constexpr int kMostKept = 30;
    for (int n = 0; n <= kMostKept; n++)
    {
        feed(telemetry, concat({clear, texts[3], texts[0]}));
        telemetry.gap();
        feed(telemetry, draw);
        CHECK_EQ(screen(), std::string(n < kMostKept ? "1234" : "14"));
    }
}

// The end of a redraw is lost together with the command that shows it, so the next change seems to be a part of it.
TEST(OpenIpcTelemetry, KeepsTheScreenWhenTheEndOfARedrawIsLost)
{
    const std::vector<uint8_t> clear = mspFrame(182, {2});
    const std::vector<uint8_t> draw = mspFrame(182, {4});
    const std::vector<uint8_t> change = osdText(7, 21, "=====");
    const std::vector<uint8_t> above = osdText(1, 2, "ABOVE");
    const std::vector<uint8_t> below = concat({osdText(12, 2, "BELOW"), osdText(15, 16, "UNABLE"), osdText(15, 23, "TO"), osdText(15, 26, "ARM")});
    OpenIpcTelemetry telemetry;
    OSDBuffer osd = {};
    const auto isWhole = [&]
    {
        CHECK(telemetry.takeOsdUpdate(osd));
        return cells(osd, 1, 2, 5) == "ABOVE" && cells(osd, 7, 21, 5) == "=====" && cells(osd, 12, 2, 5) == "BELOW" && cells(osd, 15, 26, 3) == "ARM";
    };
    feed(telemetry, concat({clear, above, change, below, draw}));
    CHECK(isWhole());
    // With the beginning of the redraw, and without anything of it.
    for (const std::vector<uint8_t>& start : {concat({clear, above}), clear})
    {
        feed(telemetry, start);
        telemetry.gap();
        feed(telemetry, concat({change, draw}));
        CHECK(isWhole());
        feed(telemetry, concat({change, draw}));
        CHECK(isWhole());
    }
    // What a whole redraw does not have is gone.
    feed(telemetry, concat({clear, above, change, draw}));
    CHECK(!isWhole());
}

// INAV writes messages of different lengths at the same place, and leaves the spaces out when it writes everything.
TEST(OpenIpcTelemetry, DoesNotMixTheMessagesOfLostRedraws)
{
    const std::vector<uint8_t> clear = mspFrame(182, {2});
    const std::vector<uint8_t> draw = mspFrame(182, {4});
    // Texts that stay the same, around the message.
    const std::vector<uint8_t> above = concat({osdText(1, 2, "ONE"), osdText(3, 2, "TWO"), osdText(5, 2, "THREE"), osdText(7, 2, "FOUR")});
    const std::vector<uint8_t> below = osdText(18, 2, "FIVE");
    const std::vector<uint8_t> gps = concat({osdText(15, 16, "WAITING"), osdText(15, 24, "FOR"), osdText(15, 28, "GPS"), osdText(15, 32, "FIX")});
    OpenIpcTelemetry telemetry;
    OSDBuffer osd = {};
    const auto message = [&]
    {
        CHECK(telemetry.takeOsdUpdate(osd));
        CHECK_EQ(cells(osd, 1, 2, 3), std::string("ONE"));
        CHECK_EQ(cells(osd, 18, 2, 4), std::string("FIVE"));
        std::string text;
        for (int column = 14; column < 40; column++)
        {
            const char c = static_cast<char>(osd.screenLow[15][column]);
            text += c == 0 ? ' ' : c;
        }
        return text.substr(0, text.find_last_not_of(' ') + 1);
    };
    const std::string kGps = "  WAITING FOR GPS FIX";
    feed(telemetry, concat({clear, above, gps, below, draw}));
    CHECK_EQ(message(), kGps);

    // Of a message that is still the same, the missing words are kept.
    feed(telemetry, concat({clear, above, osdText(15, 16, "WAITING")}));
    telemetry.gap();
    feed(telemetry, concat({osdText(15, 32, "FIX"), below, draw}));
    CHECK_EQ(message(), kGps);

    // Of another one only a part comes: nothing of the old one stays.
    feed(telemetry, concat({clear, above}));
    telemetry.gap();
    feed(telemetry, concat({osdText(15, 24, "RC"), osdText(15, 27, "LINK"), below, draw}));
    CHECK_EQ(message(), std::string("          RC LINK"));

    // The screen is cleared in the gap.
    feed(telemetry, concat({clear, above, gps, below, draw}));
    CHECK_EQ(message(), kGps);
    telemetry.gap();
    feed(telemetry, concat({above, osdText(15, 21, "NO"), osdText(15, 24, "RC"), osdText(15, 27, "LINK"), below, draw}));
    CHECK_EQ(message(), std::string("       NO RC LINK"));

    // Without everything being written again: a change of which the end is lost.
    feed(telemetry, concat({clear, above, gps, below, draw}));
    CHECK_EQ(message(), kGps);
    feed(telemetry, osdText(15, 16, "     NO "));
    telemetry.gap();
    feed(telemetry, draw);
    CHECK_EQ(message(), std::string("       NO"));

    // A change without a gap is taken as it is: the letters that both messages have in common are not sent.
    feed(telemetry, concat({clear, above, gps, below, draw}));
    CHECK_EQ(message(), kGps);
    feed(telemetry, concat({osdText(15, 24, "THE"), draw}));
    CHECK_EQ(message(), std::string("  WAITING THE GPS FIX"));
}
