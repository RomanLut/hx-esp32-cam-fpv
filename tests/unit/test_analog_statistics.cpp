#include "test_framework.h"

#include <atomic>
#include <chrono>
#include <string>
#include <thread>

#include "gs_analog_statistics.h"
#include "gs_latency_trace.h"

using gs::analog::StatisticsHistory;
using gs::analog::StatisticsSecond;
using std::chrono::milliseconds;
using std::chrono::seconds;

namespace
{

const TimePoint kStart = TimePoint{} + std::chrono::hours(1);

//===================================================================================
//===================================================================================
// A PAL camera in the same room, received with both antennas of an adapter on a fast USB port.
StatisticsSecond goodSecond()
{
    StatisticsSecond second;
    second.measured = true;
    second.samples_received = 5.0f;
    second.samples_needed = 5.0f;
    second.usb_busy = 0.91f;
    second.usb_busy_longest = 0.96f;
    second.gain_db = {31, 28};
    second.level_db = {38.2f, 40.6f};
    second.locked = true;
    second.antenna_snr_db = {29.4f, 31.0f};
    second.snr_db = 33.3f;
    second.good_lines = 1.0f;
    second.sync_mhz = 2.12f;
    second.burst_mhz = 0.2f;
    second.burst_snr = 18.6f;
    second.colour = 1.0f;
    second.pal = true;
    second.fields = 50.0f;
    second.shown = 49.0f;
    second.usb_load = 0.14f;
    second.decoder_load = 0.62f;
    second.decoded_ms = 2.6f;
    second.displayed_ms = 21.2f;
    return second;
}

//===================================================================================
//===================================================================================
// The statistics after some equal seconds.
OpenIpcStats describe(const StatisticsSecond& second, int count = 1)
{
    StatisticsHistory history;
    for (int n = 0; n < count; n++)
    {
        history.add(second, kStart + seconds(n));
    }
    return gs::analog::describeStatistics(history);
}

//===================================================================================
//===================================================================================
// Value of a row, or "?" if there is none.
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
// A graph, or an empty one.
OpenIpcStatsGraph graph(const OpenIpcStats& stats, const std::string& label)
{
    for (const OpenIpcStatsGraph& graph : stats.graphs)
    {
        if (graph.label == label)
        {
            return graph;
        }
    }
    return {};
}

//===================================================================================
//===================================================================================
// Value of a graph some seconds ago.
int past(const OpenIpcStatsGraph& graph, int age)
{
    return static_cast<int>(Stats::getter(const_cast<Stats*>(&graph.values), graph.values.count() - 1 - age));
}

//===================================================================================
//===================================================================================
// What a display of 800 x 456 has room for with the font of the overlay, see the panel in stats_panel_shared.cpp.
void checkFits(const OpenIpcStats& stats)
{
    // The panel adds the temperature.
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

TEST(AnalogStatistics, NormalReception)
{
    const OpenIpcStats stats = describe(goodSecond(), 3);
    checkFits(stats);
    CHECK_EQ(value(stats, "Samples"), std::string("5.00 of 5 MS/s"));
    CHECK_EQ(value(stats, "USB busy"), std::string("91 %, max 96 %"));
    CHECK_EQ(value(stats, "Lost blocks"), std::string("USB 0, GS 0"));
    CHECK_EQ(value(stats, "Gain A/B"), std::string("31/28 of 66 dB"));
    CHECK_EQ(value(stats, "Level A/B"), std::string("38/41 dB"));
    CHECK_EQ(value(stats, "SNR A/B"), std::string("29/31, both 33 dB"));
    CHECK_EQ(value(stats, "Sync"), std::string("100 %, 0 relocks"));
    CHECK_EQ(value(stats, "Sync/burst MHz"), std::string("2.12/0.20"));
    CHECK_EQ(value(stats, "Color"), std::string("100 %, burst 13 dB"));
    CHECK_EQ(value(stats, "Pictures/s"), std::string("PAL 50, shown 49"));
    CHECK_EQ(value(stats, "CPU load %"), std::string("62, USB 14"));
    CHECK_EQ(value(stats, "Delay ms"), std::string("3, screen 21"));

    CHECK_EQ(graph(stats, "SNR A").overlay, std::string("29 dB"));
    CHECK_EQ(past(graph(stats, "SNR A"), 2), 29);
    CHECK_EQ(past(graph(stats, "SNR A"), 3), 0);
    CHECK_EQ(past(graph(stats, "SNR B"), 0), 31);
    CHECK_EQ(past(graph(stats, "Lines"), 0), 100);
    CHECK_EQ(graph(stats, "FPS").overlay, std::string("50 received"));
    CHECK_EQ(past(graph(stats, "FPS"), 0), 50);
    CHECK_EQ(graph(stats, "Shown").overlay, std::string("49 shown"));
    CHECK_EQ(past(graph(stats, "Shown"), 0), 49);
    CHECK_EQ(graph(stats, "Lost").overlay, std::string("0.0 %"));
    CHECK_EQ(past(graph(stats, "Lost"), 0), 0);
}

TEST(AnalogStatistics, NoSignal)
{
    StatisticsSecond second = goodSecond();
    second.gain_db = {66, 66};
    second.level_db = {0.0f, 0.0f};
    second.locked = false;
    second.antenna_snr_db = {};
    second.snr_db.reset();
    second.good_lines = 0.0f;
    second.burst_mhz = 0.0f;
    second.burst_snr = 0.0f;
    second.colour = 0.0f;
    second.fields = 0.0f;
    second.shown = 0.0f;
    second.decoded_ms.reset();
    second.displayed_ms.reset();
    OpenIpcStats stats = describe(second);
    checkFits(stats);
    // The adapter works, so its rows go on.
    CHECK_EQ(value(stats, "Samples"), std::string("5.00 of 5 MS/s"));
    CHECK_EQ(value(stats, "Gain A/B"), std::string("66/66 of 66 dB"));
    CHECK_EQ(value(stats, "Level A/B"), std::string("0/0 dB"));
    CHECK_EQ(value(stats, "SNR A/B"), std::string("-/-, both - dB"));
    CHECK_EQ(value(stats, "Sync"), std::string("unlocked"));
    CHECK_EQ(value(stats, "Sync/burst MHz"), std::string("-"));
    CHECK_EQ(value(stats, "Color"), std::string("-"));
    CHECK_EQ(value(stats, "Pictures/s"), std::string("0, shown 0"));
    CHECK_EQ(value(stats, "Delay ms"), std::string("-, screen -"));
    CHECK_EQ(graph(stats, "SNR A").overlay, std::string("-"));
    CHECK_EQ(past(graph(stats, "SNR A"), 0), 0);

    // Just lost: the lines go on by the clock, and snow is shown.
    second.locked = true;
    second.snow = true;
    second.shown = 50.0f;
    stats = describe(second);
    CHECK_EQ(value(stats, "Sync"), std::string("lost, snow"));
    CHECK_EQ(value(stats, "Pictures/s"), std::string("0, shown 50"));
}

TEST(AnalogStatistics, NoColour)
{
    StatisticsSecond second = goodSecond();
    second.colour = 0.0f;
    second.burst_mhz = 0.03f;
    second.burst_snr = 0.05f;
    OpenIpcStats stats = describe(second);
    checkFits(stats);
    CHECK_EQ(value(stats, "Color"), std::string("0 %, burst -13 dB"));
    CHECK_EQ(value(stats, "Sync/burst MHz"), std::string("2.12/0.03"));
    CHECK_EQ(value(stats, "Sync"), std::string("100 %, 0 relocks"));
    second.burst_snr = 0.0f;
    CHECK_EQ(value(describe(second), "Color"), std::string("0 %, burst -30 dB"));
}

TEST(AnalogStatistics, OneAntennaDead)
{
    // Antenna B hears nothing: the gain at its end, and noise in the sync pulses.
    StatisticsSecond second = goodSecond();
    second.gain_db[1] = 66;
    second.level_db[1] = 0.0f;
    second.antenna_snr_db[1] = -5.2f;
    second.snr_db = 29.4f;
    OpenIpcStats stats = describe(second);
    checkFits(stats);
    CHECK_EQ(value(stats, "Gain A/B"), std::string("31/66 of 66 dB"));
    CHECK_EQ(value(stats, "Level A/B"), std::string("38/0 dB"));
    CHECK_EQ(value(stats, "SNR A/B"), std::string("29/-5, both 29 dB"));
    CHECK_EQ(past(graph(stats, "SNR B"), 0), 0);
    CHECK_EQ(graph(stats, "SNR B").overlay, std::string("-5 dB"));

    // An RTL8812EU with antenna A only.
    second.gain_db[1].reset();
    second.level_db[1].reset();
    second.antenna_snr_db[1].reset();
    stats = describe(second);
    checkFits(stats);
    CHECK_EQ(value(stats, "Gain A/B"), std::string("31/- of 66 dB"));
    CHECK_EQ(value(stats, "Level A/B"), std::string("38/- dB"));
    CHECK_EQ(value(stats, "SNR A/B"), std::string("29/-, both 29 dB"));
    CHECK_EQ(graph(stats, "SNR B").overlay, std::string("-"));
}

// What happened stays readable for a minute.
TEST(AnalogStatistics, LostBlocks)
{
    StatisticsSecond second = goodSecond();
    second.lost_blocks = 1;
    second.lost_share = 0.0016f;
    second.relocks = 2;
    StatisticsHistory history;
    history.add(second, kStart);
    for (int n = 1; n < 60; n++)
    {
        history.add(goodSecond(), kStart + seconds(n));
    }
    OpenIpcStats stats = gs::analog::describeStatistics(history);
    checkFits(stats);
    CHECK_EQ(value(stats, "Lost blocks"), std::string("USB 1, GS 0"));
    CHECK_EQ(value(stats, "Sync"), std::string("100 %, 2 relocks"));
    CHECK_EQ(graph(stats, "Lost").overlay, std::string("0.0 %"));
    // A single block is seen in the graph.
    CHECK_EQ(past(graph(stats, "Lost"), 59), 1);
    CHECK_EQ(past(graph(stats, "Lost"), 58), 0);
    history.add(goodSecond(), kStart + seconds(60));
    stats = gs::analog::describeStatistics(history);
    CHECK_EQ(value(stats, "Lost blocks"), std::string("USB 0, GS 0"));
    CHECK_EQ(value(stats, "Sync"), std::string("100 %, 0 relocks"));
}

TEST(AnalogStatistics, PairsAreNamed)
{
    StatisticsSecond second = goodSecond();
    second.pairs = true;
    const OpenIpcStats stats = describe(second, 3);
    checkFits(stats);
    CHECK_EQ(value(stats, "Samples"), std::string("5.00/5 MS/s, pairs"));
}

TEST(AnalogStatistics, UsbTooSlow)
{
    StatisticsSecond second = goodSecond();
    second.samples_needed = 10.0f;
    second.samples_received = 6.31f;
    second.usb_busy = 1.12f;
    second.usb_busy_longest = 1.9f;
    second.lost_blocks = 450;
    second.lost_share = 0.369f;
    const OpenIpcStats stats = describe(second, 80);
    checkFits(stats);
    CHECK_EQ(value(stats, "Samples"), std::string("6.31 of 10 MS/s"));
    CHECK_EQ(value(stats, "USB busy"), std::string("112 %, max 190 %"));
    CHECK_EQ(value(stats, "Lost blocks"), std::string("USB 27000, GS 0"));
    CHECK_EQ(graph(stats, "Lost").overlay, std::string("36.9 %"));
    // In half percents.
    CHECK_EQ(past(graph(stats, "Lost"), 0), 74);
}

// The USB is fine, but the ground station is not: blocks that came are left out.
TEST(AnalogStatistics, GroundStationTooSlow)
{
    StatisticsSecond second = goodSecond();
    second.skipped_blocks = 190;
    second.lost_share = 0.31f;
    second.shown = 31.0f;
    second.decoder_load = 1.0f;
    second.drawing_loads = {0.97f, 0.4f};
    second.decoded_ms = 143.0f;
    second.displayed_ms = 171.0f;
    const OpenIpcStats stats = describe(second);
    checkFits(stats);
    CHECK_EQ(value(stats, "Lost blocks"), std::string("USB 0, GS 190"));
    CHECK_EQ(value(stats, "CPU load %"), std::string("100+97+40, USB 14"));
    CHECK_EQ(value(stats, "Pictures/s"), std::string("PAL 50, shown 31"));
    CHECK_EQ(value(stats, "Delay ms"), std::string("143, screen 171"));
}

// Without an adapter nobody measures. The graphs go on, and the last numbers must not stay as if they were new.
TEST(AnalogStatistics, TimeGoesOnWithoutSamples)
{
    StatisticsHistory history;
    CHECK_EQ(value(gs::analog::describeStatistics(history), "Samples"), std::string("-"));
    history.advance(kStart);
    StatisticsSecond second = goodSecond();
    second.lost_blocks = 7;
    history.add(second, kStart);
    // A measurement may be a little late.
    history.advance(kStart + milliseconds(1900));
    CHECK_EQ(value(gs::analog::describeStatistics(history), "Samples"), std::string("5.00 of 5 MS/s"));
    history.advance(kStart + milliseconds(5500));
    OpenIpcStats stats = gs::analog::describeStatistics(history);
    checkFits(stats);
    CHECK_EQ(value(stats, "Samples"), std::string("-"));
    CHECK_EQ(value(stats, "Lost blocks"), std::string("USB 7, GS 0"));
    CHECK_EQ(graph(stats, "FPS").overlay, std::string("no samples"));
    CHECK_EQ(past(graph(stats, "FPS"), 3), 0);
    CHECK_EQ(past(graph(stats, "FPS"), 4), 50);
    history.add(goodSecond(), kStart + milliseconds(7200));
    stats = gs::analog::describeStatistics(history);
    CHECK_EQ(past(graph(stats, "FPS"), 0), 50);
    CHECK_EQ(past(graph(stats, "FPS"), 1), 0);
    CHECK_EQ(past(graph(stats, "FPS"), 6), 0);
    CHECK_EQ(past(graph(stats, "FPS"), 7), 50);
    // After hours too.
    history.advance(kStart + std::chrono::hours(5));
    CHECK_EQ(value(gs::analog::describeStatistics(history), "Lost blocks"), std::string("USB 0, GS 0"));
}

TEST(AnalogStatistics, PublishedForTheOverlay)
{
    gs::analog::clearStatistics();
    CHECK_EQ(value(gs::analog::statistics(), "Samples"), std::string("-"));
    std::thread([] { gs::analog::addStatistics(goodSecond()); }).join();
    CHECK_EQ(value(gs::analog::statistics(), "Samples"), std::string("5.00 of 5 MS/s"));
    gs::analog::clearStatistics();
    CHECK_EQ(value(gs::analog::statistics(), "Samples"), std::string("-"));
}

TEST(AnalogStatistics, MeasuresTheLoadOfAThread)
{
    gs::analog::ThreadLoad busy;
    gs::analog::ThreadLoad idle;
    std::atomic<bool> stop = {false};
    std::atomic<int> ready = {0};
    std::thread worker([&]
    {
        busy.follow();
        ready++;
        while (!stop)
        {
        }
    });
    std::thread sleeper([&]
    {
        idle.follow();
        ready++;
        while (!stop)
        {
            std::this_thread::sleep_for(milliseconds(5));
        }
    });
    while (ready < 2)
    {
        std::this_thread::sleep_for(milliseconds(1));
    }
    CHECK(!busy.take(Clock::now()));
    CHECK(!idle.take(Clock::now()));
    std::this_thread::sleep_for(milliseconds(200));
    const std::optional<float> load = busy.take(Clock::now());
    const std::optional<float> rest = idle.take(Clock::now());
    // Other tests may run on all cores at the same time.
    CHECK(load && *load > 0.05f && *load < 1.1f);
    CHECK(rest && *rest < 0.2f);
    stop = true;
    worker.join();
    sleeper.join();
    CHECK(!busy.take(Clock::now()));
}

TEST(AnalogStatistics, MeasuresTheTimeToTheDisplay)
{
    gs::latency::takeReceivedToDisplay();
    gs::latency::markReceived(1000, kStart);
    gs::latency::markReceived(1001, kStart + milliseconds(20));
    gs::latency::markReceived(1002, kStart + milliseconds(40));
    gs::latency::markDisplayed(1000, kStart, kStart + milliseconds(30));
    // Still there at the next refresh, which is not another time.
    gs::latency::markDisplayed(1000, kStart, kStart + milliseconds(46));
    gs::latency::markDisplayed(1002, kStart, kStart + milliseconds(50));
    // Nobody noted this one.
    gs::latency::markDisplayed(1003, kStart, kStart + milliseconds(500));
    const std::optional<float> mean = gs::latency::takeReceivedToDisplay();
    REQUIRE(mean.has_value());
    CHECK(std::abs(*mean - 20.0f) < 0.1f);
    CHECK(!gs::latency::takeReceivedToDisplay());
}
