#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>

#include "../../components/common/Clock.h"
#include "gs_openipc_config.h"

// What the Statistics overlay (Debugging menu) shows in the Walksnail Avatar mode. The receiver measures once a second, the
// overlay makes its text and graphs of that whenever it is drawn.
namespace gs::avatar
{

//===================================================================================
//===================================================================================
// What was measured in about one second, along the way of the video. What could not be measured is left empty.
struct StatisticsSecond
{
    // False for a second without recordings: no adapter, or the mode listens for goggles.
    bool measured = false;

    // Blocks of the VTX arrive, or only its signal does.
    bool receiving = false;
    bool signal = false;
    // How often the VTX was called since the start of the reception. More than one: the connection broke.
    int calls = 0;

    // At each antenna.
    std::optional<std::array<float, 2>> dbm;
    std::array<std::optional<int>, 2> gain_db;
    // Distance of the signal from its noise at the end of the second, and the worst in it.
    float quality_db = 0.0f;
    float worst_quality_db = 0.0f;

    // What the VTX is asked for: bits of each carrier, and how often it sends each block.
    int bits = 0;
    int copies = 1;
    int steps_up = 0;
    int steps_down = 0;
    // Mbit/s that have room in that, and those that came.
    float room = 0.0f;
    float video = 0.0f;

    // Blocks received, and those missing in the picture.
    uint32_t blocks = 0;
    uint32_t blocks_lost = 0;
    // Recordings without a block that could be read, by the reason: the signal, the USB that was too slow, and no time to
    // decode them. With copies a block is not lost with one of them.
    uint32_t failed_air = 0;
    uint32_t failed_usb = 0;
    uint32_t failed_gs = 0;

    // Beacons sent, and those that did not leave the adapter in time.
    uint32_t beacons = 0;
    uint32_t beacons_missed = 0;
    // What the VTX tells: how well it hears the beacons, and how it is.
    struct Vtx
    {
        float snr_db = 0.0f;
        float volts = 0.0f;
        float celsius = 0.0f;
    };
    std::optional<Vtx> vtx;

    // Pictures received, those that the video decoder gave out, and those that reached the display.
    float pictures = 0.0f;
    float decoded = 0.0f;
    float shown = 0.0f;
    // Part of their time that the threads needed for the radio signal, and the oldest recording when it came to them.
    float load = 0.0f;
    float delay_ms = 0.0f;
};

//===================================================================================
//===================================================================================
// The last minute.
class StatisticsHistory
{
public:
    static constexpr size_t kSeconds = STATS_SIZE;

    void add(const StatisticsSecond& second, TimePoint now);
    // Counts the time since the last measurement as seconds without recordings.
    void advance(TimePoint now);
    // The newest one has the age 0.
    const StatisticsSecond& second(size_t age) const { return m_seconds[kSeconds - 1 - age]; }

private:
    std::deque<StatisticsSecond> m_seconds{kSeconds};
    TimePoint m_last = {};
};

// Text and graphs for the overlay. They have to fit on a display of 800 x 456: names have at most 14 characters, values
// 19, and there are at most 13 rows.
OpenIpcStats describeStatistics(const StatisticsHistory& history);

// The history of the running reception. Every thread may call these.
void addStatistics(const StatisticsSecond& second);
void clearStatistics();
OpenIpcStats statistics();

} // namespace gs::avatar
