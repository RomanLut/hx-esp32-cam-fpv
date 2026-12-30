#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>

#include <pthread.h>
#include <time.h>

#include "../../components/common/Clock.h"
#include "gs_openipc_config.h"

// What the Statistics overlay (Debugging menu) shows in the Analog mode. The decoding thread measures once a second,
// the overlay makes its text and graphs of that whenever it is drawn.
namespace gs::analog
{

//===================================================================================
//===================================================================================
// What was measured in about one second of the reception, along the way of the signal. What could not be measured is
// left empty.
struct StatisticsSecond
{
    // False for a second without samples: no adapter, or a search was running.
    bool measured = false;

    // The adapter and the USB. Samples in MS/s of each antenna.
    float samples_received = 0;
    float samples_needed = 0;
    // Pairs of the converters instead of normal samples.
    bool pairs = false;
    // Time that the adapter needed to send a block of samples, as a share of the time it has: mean and longest. Beyond
    // 1 samples are lost.
    float usb_busy = 0;
    float usb_busy_longest = 0;
    // Blocks that never arrived, and those that arrived but were left out because the decoder was too far behind.
    uint32_t lost_blocks = 0;
    uint32_t skipped_blocks = 0;
    // Share of the samples that is missing in the picture, 0 to 1: these blocks and single samples lost in the adapter.
    float lost_share = 0;

    // The receiver. For an antenna that is not used the second values are empty.
    std::array<std::optional<int>, 2> gain_db;
    // Strength of all that is received on the channel, in dB above the noise of the receiver.
    std::array<std::optional<float>, 2> level_db;

    // The video signal.
    bool locked = false;
    bool snow = false;
    // Signal to noise ratio in the sync pulses, empty without video.
    std::array<std::optional<float>, 2> antenna_snr_db;
    std::optional<float> snr_db;
    // Share of the lines with a sync pulse where it belongs. Some are by chance also without video.
    float good_lines = 0;
    // How often the video was found anew after it was lost.
    uint32_t relocks = 0;
    float sync_mhz = 0;

    // The colour, see AnalogDecoder::Stats. The burst is given as a multiple of the noise power.
    float burst_mhz = 0;
    float burst_snr = 0;
    float colour = 0;

    // The ground station. Pictures per second.
    bool pal = false;
    float fields = 0;
    float shown = 0;
    // Shares of a core that the threads needed. The decoder may have up to two threads more.
    std::optional<float> usb_load;
    std::optional<float> decoder_load;
    std::array<std::optional<float>, 2> drawing_loads;
    // From the last sample of a picture until it is decoded and until it is on the display.
    std::optional<float> decoded_ms;
    std::optional<float> displayed_ms;
};

//===================================================================================
//===================================================================================
// The last minute.
class StatisticsHistory
{
public:
    static constexpr size_t kSeconds = STATS_SIZE;

    void add(const StatisticsSecond& second, TimePoint now);
    // Counts the time since the last measurement as seconds without samples.
    void advance(TimePoint now);
    // The newest one has the age 0.
    const StatisticsSecond& second(size_t age) const { return m_seconds[(m_next + kSeconds - 1 - age) % kSeconds]; }

private:
    void push(const StatisticsSecond& second);

    std::array<StatisticsSecond, kSeconds> m_seconds;
    size_t m_next = 0;
    TimePoint m_last = {};
};

// Text and graphs for the overlay. They have to fit on a display of 800 x 456: names have at most 14 characters, values
// 19, and there are at most 13 rows.
OpenIpcStats describeStatistics(const StatisticsHistory& history);

// The history of the running reception. Every thread may call these.
void addStatistics(const StatisticsSecond& second);
void clearStatistics();
OpenIpcStats statistics();

//===================================================================================
//===================================================================================
// Processor time of a thread, for another one to read.
class ThreadLoad
{
public:
    // From now on it is that of the calling thread. Cheap, no system call.
    void follow() { follow(pthread_self()); }
    // The same for another thread, which must not have ended.
    void follow(pthread_t thread);
    // No thread, until the next one.
    void forget() { m_clock = kNone; }
    // Processor time as a share of the time since the last call. Empty at the first call, for another thread than
    // at the last one, and when the thread has ended. The calls must not overlap.
    std::optional<float> take(TimePoint now);

private:
    static constexpr clockid_t kNone = CLOCK_REALTIME;

    std::atomic<clockid_t> m_clock = {kNone};
    clockid_t m_taken_clock = kNone;
    TimePoint m_taken_at = {};
    double m_taken_seconds = 0.0;
};

} // namespace gs::analog
