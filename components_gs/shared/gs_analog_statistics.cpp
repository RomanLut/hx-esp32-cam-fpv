#include "gs_analog_statistics.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <string>
#include <utility>

#include <pthread.h>

#include "gs_analog_radio.h"

namespace gs::analog
{
namespace
{

// The largest value that a graph can hold.
constexpr float kGraphLimit = 255.0f;
// Steps of the graph of the lost samples in a percent.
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
// A whole number, or "-" when it was not measured.
template <typename Value>
std::string number(const std::optional<Value>& value)
{
    return value ? std::to_string(std::lround(*value)) : "-";
}

//===================================================================================
//===================================================================================
// A share in percent, without its sign.
std::string percent(const std::optional<float>& share)
{
    return number(share ? std::optional<float>(100.0f * *share) : std::nullopt);
}

//===================================================================================
//===================================================================================
// The numbers of both antennas.
template <typename Value>
std::string both(const std::array<std::optional<Value>, 2>& values)
{
    return number(values[0]) + "/" + number(values[1]);
}

//===================================================================================
//===================================================================================
// Describe sync lock, snow and relocks for the statistics page.
std::string describeSync(const StatisticsSecond& now, uint32_t relocks)
{
    if (!now.locked)
    {
        return "unlocked";
    }
    if (now.snow)
    {
        return "lost, snow";
    }
    return print("%.0f %%, %u relocks", static_cast<double>(100.0f * now.good_lines), relocks);
}

//===================================================================================
//===================================================================================
// How much of the colour is shown, and the reason for it.
std::string describeColour(const StatisticsSecond& now)
{
    if (!now.snr_db)
    {
        return "-";
    }
    // A camera without colour has almost no burst.
    const double burst_db = 10.0 * std::log10(std::max(static_cast<double>(now.burst_snr), 1e-3));
    return print("%.0f %%, burst %.0f dB", static_cast<double>(100.0f * now.colour), burst_db);
}

//===================================================================================
//===================================================================================
// Load of the threads: up to three of the decoder, which leaves no room for its name.
std::string describeLoad(const StatisticsSecond& now)
{
    std::string drawing;
    for (const std::optional<float>& load : now.drawing_loads)
    {
        drawing += load ? "+" + percent(load) : std::string();
    }
    return percent(now.decoder_load) + drawing + ", USB " + percent(now.usb_load);
}

//===================================================================================
//===================================================================================
// How old a picture is. Not every way to the display tells when it is shown.
std::string describeDelay(const StatisticsSecond& now)
{
    return number(now.decoded_ms) + ", screen " + number(now.displayed_ms);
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
    push(second);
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
        push({});
        m_last += std::chrono::seconds(1);
    }
}

//===================================================================================
//===================================================================================
// Takes the place of the oldest second.
void StatisticsHistory::push(const StatisticsSecond& second)
{
    m_seconds[m_next] = second;
    m_next = (m_next + 1) % kSeconds;
}

//===================================================================================
//===================================================================================
// The rows go along the way of the signal, so the first bad one shows where the problem is: adapter and USB, receiver,
// video, colour, ground station. doc/analog.md explains them.
OpenIpcStats describeStatistics(const StatisticsHistory& history)
{
    const StatisticsSecond& now = history.second(0);
    uint32_t lost = 0;
    uint32_t skipped = 0;
    uint32_t relocks = 0;
    for (size_t age = 0; age < StatisticsHistory::kSeconds; age++)
    {
        lost += history.second(age).lost_blocks;
        skipped += history.second(age).skipped_blocks;
        relocks += history.second(age).relocks;
    }

    OpenIpcStats stats;
    const auto row = [&](const char* name, const std::string& value) { stats.rows.push_back({name, now.measured ? value : "-"}); };
    row("Samples", print(now.pairs ? "%.2f/%.0f MS/s, pairs" : "%.2f of %.0f MS/s", static_cast<double>(now.samples_received), static_cast<double>(now.samples_needed)));
    row("USB busy", print("%.0f %%, max %.0f %%", static_cast<double>(100.0f * now.usb_busy), static_cast<double>(100.0f * now.usb_busy_longest)));
    // These are of the last minute: one is seldom seen in its own second.
    stats.rows.push_back({"Lost blocks", print("USB %u, GS %u", lost, skipped)});
    row("Gain A/B", both(now.gain_db) + " of " + std::to_string(kMaxGainIndex - kMinGainIndex) + " dB");
    row("Level A/B", both(now.level_db) + " dB");
    row("SNR A/B", both(now.antenna_snr_db) + ", both " + number(now.snr_db) + " dB");
    row("Sync", describeSync(now, relocks));
    row("Sync/burst MHz", now.snr_db ? print("%.2f/%.2f", static_cast<double>(now.sync_mhz), static_cast<double>(now.burst_mhz)) : "-");
    row("Color", describeColour(now));
    row("Pictures/s", now.snr_db || now.fields > 0.0f ? print("%s %.0f, shown %.0f", now.pal ? "PAL" : "NTSC", static_cast<double>(now.fields), static_cast<double>(now.shown))
                                                    : print("0, shown %.0f", static_cast<double>(now.shown)));
    row("CPU load %", describeLoad(now));
    row("Delay ms", describeDelay(now));

    const auto dash = [&](const std::string& text) { return now.measured ? text : "no samples"; };
    for (const size_t antenna : {0u, 1u})
    {
        const std::optional<float> snr = now.antenna_snr_db[antenna];
        stats.graphs.push_back(graph(history, antenna == 0 ? "SNR A" : "SNR B", dash(snr ? number(snr) + " dB" : "-"), 30.0f,
                                     [antenna](const StatisticsSecond& second) { return second.antenna_snr_db[antenna].value_or(0.0f) + 0.5f; }));
    }
    stats.graphs.push_back(graph(history, "Lines", dash(print("%.0f %% good", static_cast<double>(100.0f * now.good_lines))), 100.0f,
                                 [](const StatisticsSecond& second) { return 100.0f * second.good_lines + 0.5f; }));
    stats.graphs.push_back(graph(history, "FPS", dash(print("%.0f received", static_cast<double>(now.fields))), 60.0f,
                                 [](const StatisticsSecond& second) { return second.fields + 0.5f; }));
    stats.graphs.push_back(graph(history, "Shown", dash(print("%.0f shown", static_cast<double>(now.shown))), 60.0f,
                                 [](const StatisticsSecond& second) { return second.shown + 0.5f; }));
    // Rounded up: a single lost block is 0.2 %, and has to be seen.
    stats.graphs.push_back(graph(history, "Lost", dash(print("%.1f %%", static_cast<double>(100.0f * now.lost_share))), 5.0f * kLostSteps,
                                 [](const StatisticsSecond& second) { return std::ceil(100.0f * kLostSteps * second.lost_share); }));
    return stats;
}

//===================================================================================
//===================================================================================
// Appends what the decoding thread has measured. It never waits longer than another thread needs for a copy.
void addStatistics(const StatisticsSecond& second)
{
    const TimePoint now = Clock::now();
    const std::lock_guard<std::mutex> lock(s_mutex);
    s_history.add(second, now);
}

//===================================================================================
//===================================================================================
// Forgets the last minute: another channel, or the mode is entered.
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

//===================================================================================
//===================================================================================
// The clock belongs to the thread, and other threads of the process can read it.
void ThreadLoad::follow(pthread_t thread)
{
    clockid_t clock = kNone;
    if (pthread_getcpuclockid(thread, &clock) == 0)
    {
        m_clock = clock;
    }
}

//===================================================================================
//===================================================================================
// The clock of a thread that has ended cannot be read, which is no error here.
std::optional<float> ThreadLoad::take(TimePoint now)
{
    const clockid_t clock = m_clock;
    timespec time = {};
    if (clock == kNone || clock_gettime(clock, &time) != 0)
    {
        m_taken_clock = kNone;
        return std::nullopt;
    }
    const double seconds = static_cast<double>(time.tv_sec) + 1e-9 * static_cast<double>(time.tv_nsec);
    const double passed = std::chrono::duration<double>(now - m_taken_at).count();
    const bool same = m_taken_clock == clock && passed > 0.0;
    const std::optional<float> load = same ? std::optional<float>(static_cast<float>((seconds - m_taken_seconds) / passed)) : std::nullopt;
    m_taken_clock = clock;
    m_taken_at = now;
    m_taken_seconds = seconds;
    return load;
}

} // namespace gs::analog
