// The Statistics overlay of the Walksnail Avatar mode (gs_avatar_statistics.cpp).

#include "test_framework.h"

#include <chrono>
#include <string>

#include "gs_avatar_statistics.h"

using gs::avatar::StatisticsHistory;
using gs::avatar::StatisticsSecond;
using std::chrono::seconds;

namespace
{

const TimePoint kStart = TimePoint{} + std::chrono::hours(1);

//===================================================================================
//===================================================================================
// A VTX in the same room, received with an RTL8812BU.
StatisticsSecond goodSecond()
{
    StatisticsSecond second;
    second.measured = true;
    second.receiving = true;
    second.signal = true;
    second.calls = 1;
    second.dbm = {-52.3f, -55.1f};
    second.gain_db = {21, 24};
    second.quality_db = 22.1f;
    second.worst_quality_db = 20.6f;
    second.bits = 6;
    second.room = 23.5f;
    second.video = 21.4f;
    second.blocks = 557;
    second.blocks_lost = 1;
    second.failed_air = 1;
    second.beacons = 140;
    second.vtx = {23.2f, 7.9f, 62.0f};
    second.pictures = 60.0f;
    second.decoded = 59.0f;
    second.shown = 58.0f;
    second.load = 0.62f;
    second.delay_ms = 6.5f;
    return second;
}

//===================================================================================
//===================================================================================
std::string value(const OpenIpcStats& stats, const std::string& name)
{
    for (const OpenIpcStatsRow& row : stats.rows)
    {
        if (row.name == name)
        {
            return row.value;
        }
    }
    return "?";
}

//===================================================================================
//===================================================================================
// What a display of 800 x 456 has room for with the font of the overlay, see the panel in stats_panel_shared.cpp.
void checkFits(const OpenIpcStats& stats)
{
    CHECK(stats.rows.size() <= 13);
    CHECK(stats.graphs.size() <= 6);
    for (const OpenIpcStatsRow& row : stats.rows)
    {
        CHECK(row.name.size() <= 14);
        CHECK(row.value.size() <= 19);
    }
    for (const OpenIpcStatsGraph& graph : stats.graphs)
    {
        CHECK(graph.label.size() <= 6);
        CHECK(graph.overlay.size() <= 14);
    }
}

} // namespace

//===================================================================================
//===================================================================================
TEST(AvatarStatistics, GoodReception)
{
    StatisticsHistory history;
    for (int n = 0; n < 60; n++)
    {
        history.add(goodSecond(), kStart + seconds(n));
    }
    const OpenIpcStats stats = gs::avatar::describeStatistics(history);
    checkFits(stats);
    CHECK(value(stats, "Link") == "video, call 1");
    CHECK(value(stats, "Signal A/B") == "-52/-55 dBm");
    CHECK(value(stats, "Gain A/B") == "21/24 dB");
    CHECK(value(stats, "Quality") == "22 dB, worst 21");
    CHECK(value(stats, "Modulation") == "64-QAM, sent once");
    CHECK(value(stats, "Video Mbit/s") == "21.4 of 23.5");
    CHECK(value(stats, "Rate changes") == "0 down, 0 up");
    CHECK(value(stats, "Lost blocks") == "60 of 33480");
    CHECK(value(stats, "Air/USB/GS") == "60/0/0");
    CHECK(value(stats, "Beacons") == "140/s, 0 missed");
    CHECK(value(stats, "VTX") == "hears 23 dB, 62 C");
    CHECK(value(stats, "Rx/Dec/Shown") == "60/59/58 FPS");
    CHECK(value(stats, "GS load") == "62 %, 6 ms" || value(stats, "GS load") == "62 %, 7 ms");
}

//===================================================================================
//===================================================================================
// A weak signal with copies of each block, and everything as long as it gets.
TEST(AvatarStatistics, WeakReception)
{
    StatisticsSecond second = goodSecond();
    second.calls = 12;
    second.dbm = {-101.0f, -100.0f};
    second.bits = 2;
    second.copies = 3;
    second.failed_air = 380;
    second.failed_usb = 100;
    second.failed_gs = 78;
    second.steps_down = 2;
    second.steps_up = 2;
    second.beacons_missed = 10;
    second.vtx = {-10.0f, 10.0f, 101.0f};
    second.pictures = 100.0f;
    second.decoded = 100.0f;
    second.shown = 100.0f;
    second.load = 1.0f;
    second.delay_ms = 100.0f;
    StatisticsHistory history;
    for (int n = 0; n < 60; n++)
    {
        history.add(second, kStart + seconds(n));
    }
    const OpenIpcStats stats = gs::avatar::describeStatistics(history);
    checkFits(stats);
    CHECK(value(stats, "Modulation") == "QPSK, sent 3 x");
    CHECK(value(stats, "Rate changes") == "120 down, 120 up");
    CHECK(value(stats, "Air/USB/GS") == "22800/6000/4680");
}

//===================================================================================
//===================================================================================
// The adapter is unplugged: the values of now are gone, those of the last minute stay until it is over.
TEST(AvatarStatistics, TimeGoesOnWithoutAdapter)
{
    StatisticsHistory history;
    history.add(goodSecond(), kStart);
    history.advance(kStart + seconds(10));
    OpenIpcStats stats = gs::avatar::describeStatistics(history);
    checkFits(stats);
    CHECK(value(stats, "Link") == "-");
    CHECK(value(stats, "Lost blocks") == "1 of 558");
    history.advance(kStart + seconds(100));
    stats = gs::avatar::describeStatistics(history);
    CHECK(value(stats, "Lost blocks") == "0 of 0");
    checkFits(gs::avatar::describeStatistics({}));
}
