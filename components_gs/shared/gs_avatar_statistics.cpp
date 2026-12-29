#include "gs_avatar_statistics.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <string>
#include <utility>

namespace gs::avatar
{
namespace
{

// The largest value that a graph can hold.
constexpr float kGraphLimit = 255.0f;
// The graph of the signal begins at this strength, below which nothing is received.
constexpr float kGraphDbm = -100.0f;
// Steps of the graph of the lost blocks in a percent.
constexpr float kLostSteps = 2.0f;

std::mutex s_mutex;
StatisticsHistory s_history;

//===================================================================================
//===================================================================================
// A text with numbers in it.
template <typename... Values>
std::string print(const char* format, Values... values)
{
    char text[64];
    std::snprintf(text, sizeof(text), format, values...);
    return text;
}

//===================================================================================
//===================================================================================
// Sum of one value over the last minute.
template <typename Function>
uint32_t minute(const StatisticsHistory& history, Function value)
{
    uint32_t sum = 0;
    for (size_t age = 0; age < StatisticsHistory::kSeconds; age++)
    {
        sum += static_cast<uint32_t>(value(history.second(age)));
    }
    return sum;
}

//===================================================================================
//===================================================================================
// Distinguish a detected carrier from decoded video on the statistics page.
std::string describeLink(const StatisticsSecond& now)
{
    const char* state = now.receiving ? "video" : now.signal ? "signal only" : "no VTX";
    return print("%s, call %d", state, now.calls);
}

//===================================================================================
//===================================================================================
// The gain of both antennas.
std::string describeGain(const StatisticsSecond& now)
{
    std::string text;
    for (const std::optional<int>& gain : now.gain_db)
    {
        text += (text.empty() ? "" : "/") + (gain ? std::to_string(*gain) : std::string("-"));
    }
    return text + " dB";
}

//===================================================================================
//===================================================================================
std::string describeModulation(const StatisticsSecond& now)
{
    const char* name = now.bits == 2 ? "QPSK" : now.bits == 4 ? "16-QAM" : "64-QAM";
    return now.copies == 1 ? print("%s, sent once", name) : print("%s, sent %d x", name, now.copies);
}

//===================================================================================
//===================================================================================
// Part of the blocks that is missing in the picture.
float lostShare(const StatisticsSecond& second)
{
    return static_cast<float>(second.blocks_lost) / static_cast<float>(std::max(1u, second.blocks + second.blocks_lost));
}

//===================================================================================
//===================================================================================
// A graph of one value of each second. "value" gives it in the steps of the graph.
template <typename Function>
OpenIpcStatsGraph graph(const StatisticsHistory& history, const char* label, std::string overlay, float minimum_scale, Function value)
{
    OpenIpcStatsGraph result;
    result.label = label;
    result.overlay = std::move(overlay);
    result.minimum_scale = minimum_scale;
    for (size_t age = StatisticsHistory::kSeconds; age-- > 0;)
    {
        const StatisticsSecond& second = history.second(age);
        result.values.add(static_cast<uint8_t>(second.measured ? std::clamp(value(second), 0.0f, kGraphLimit) : 0.0f));
    }
    return result;
}

} // namespace

//===================================================================================
//===================================================================================
// Appends a second, and before that those since the last one.
void StatisticsHistory::add(const StatisticsSecond& second, TimePoint now)
{
    advance(now);
    m_seconds.pop_front();
    m_seconds.push_back(second);
    m_last = now;
}

//===================================================================================
//===================================================================================
// A measurement comes about every second, but not exactly.
void StatisticsHistory::advance(TimePoint now)
{
    if (m_last == TimePoint{})
    {
        return;
    }
    for (size_t n = 0; n < kSeconds && now - m_last >= std::chrono::seconds(2); n++)
    {
        m_seconds.pop_front();
        m_seconds.emplace_back();
        m_last += std::chrono::seconds(1);
    }
}

//===================================================================================
//===================================================================================
// The rows go along the way of the video, so the first bad one shows where the problem is: signal, what the VTX is asked for,
// lost blocks and their reason, the way back to the VTX, ground station. doc/avatar.md explains them.
OpenIpcStats describeStatistics(const StatisticsHistory& history)
{
    using Second = StatisticsSecond;
    const Second& now = history.second(0);
    const uint32_t blocks = minute(history, [](const Second& one) { return one.blocks + one.blocks_lost; });

    OpenIpcStats stats;
    const auto row = [&](const char* name, const std::string& value) { stats.rows.push_back({name, now.measured ? value : "-"}); };
    const auto minuteRow = [&](const char* name, const std::string& value) { stats.rows.push_back({name, value}); };
    row("Link", describeLink(now));
    row("Signal A/B", now.dbm ? print("%ld/%ld dBm", std::lround((*now.dbm)[0]), std::lround((*now.dbm)[1])) : "-");
    row("Gain A/B", describeGain(now));
    row("Quality", now.receiving ? print("%.0f dB, worst %.0f", static_cast<double>(now.quality_db), static_cast<double>(now.worst_quality_db)) : "-");
    row("Modulation", describeModulation(now));
    row("Video Mbit/s", print("%.1f of %.1f", static_cast<double>(now.video), static_cast<double>(now.room)));
    // These are of the last minute: one is seldom seen in its own second.
    minuteRow("Rate changes", print("%u down, %u up", minute(history, [](const Second& one) { return one.steps_down; }),
                                    minute(history, [](const Second& one) { return one.steps_up; })));
    minuteRow("Lost blocks", print("%u of %u", minute(history, [](const Second& one) { return one.blocks_lost; }), blocks));
    minuteRow("Air/USB/GS", print("%u/%u/%u", minute(history, [](const Second& one) { return one.failed_air; }),
                                  minute(history, [](const Second& one) { return one.failed_usb; }), minute(history, [](const Second& one) { return one.failed_gs; })));
    row("Beacons", print("%u/s, %u missed", now.beacons, minute(history, [](const Second& one) { return one.beacons_missed; })));
    row("VTX", now.vtx ? print("hears %.0f dB, %.0f C", static_cast<double>(now.vtx->snr_db), static_cast<double>(now.vtx->celsius)) : "-");
    row("Rx/Dec/Shown", print("%.0f/%.0f/%.0f FPS", static_cast<double>(now.pictures), static_cast<double>(now.decoded), static_cast<double>(now.shown)));
    row("GS load", print("%.0f %%, %.0f ms", static_cast<double>(100.0f * now.load), static_cast<double>(now.delay_ms)));

    const auto dash = [&](const std::string& text) { return now.measured ? text : "no signal"; };
    const auto strongest = [](const Second& one) { return one.dbm ? std::max((*one.dbm)[0], (*one.dbm)[1]) : kGraphDbm; };
    stats.graphs.push_back(graph(history, "Signal", dash(now.dbm ? print("%.0f dBm", static_cast<double>(strongest(now))) : "-"), 60.0f,
                                 [&](const Second& one) { return strongest(one) - kGraphDbm + 0.5f; }));
    stats.graphs.push_back(graph(history, "SNR", dash(print("%.0f dB", static_cast<double>(now.quality_db))), 25.0f,
                                 [](const Second& one) { return one.receiving ? one.worst_quality_db + 0.5f : 0.0f; }));
    stats.graphs.push_back(graph(history, "Mbit/s", dash(print("%.1f", static_cast<double>(now.video))), 25.0f, [](const Second& one) { return one.video + 0.5f; }));
    // Rounded up: a single lost block is 0.2 %, and has to be seen.
    stats.graphs.push_back(graph(history, "Lost", dash(print("%.1f %%", static_cast<double>(100.0f * lostShare(now)))), 5.0f * kLostSteps,
                                 [](const Second& one) { return std::ceil(100.0f * kLostSteps * lostShare(one)); }));
    stats.graphs.push_back(graph(history, "FPS", dash(print("%.0f received", static_cast<double>(now.pictures))), 60.0f, [](const Second& one) { return one.pictures + 0.5f; }));
    stats.graphs.push_back(graph(history, "Load", dash(print("%.0f %%", static_cast<double>(100.0f * now.load))), 100.0f, [](const Second& one) { return 100.0f * one.load + 0.5f; }));
    return stats;
}

//===================================================================================
//===================================================================================
// Appends what the receiver has measured.
void addStatistics(const StatisticsSecond& second)
{
    const TimePoint now = Clock::now();
    const std::lock_guard<std::mutex> lock(s_mutex);
    s_history.add(second, now);
}

//===================================================================================
//===================================================================================
// Forgets the last minute: another channel or VTX, or the mode is entered.
void clearStatistics()
{
    const std::lock_guard<std::mutex> lock(s_mutex);
    s_history = {};
}

//===================================================================================
//===================================================================================
// Text and graphs as of now. The texts are made outside the lock.
OpenIpcStats statistics()
{
    StatisticsHistory history;
    {
        const std::lock_guard<std::mutex> lock(s_mutex);
        history = s_history;
    }
    history.advance(Clock::now());
    return describeStatistics(history);
}

} // namespace gs::avatar
