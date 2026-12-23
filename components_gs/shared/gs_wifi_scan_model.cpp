#include "gs_wifi_scan_model.h"

#include <algorithm>
#include <cstdlib>
#include <mutex>
#include <numeric>
#include <utility>

#include "wifi_channels.h"

namespace gs::scan
{
namespace
{

// Weight of a new sample in the shown load.
constexpr float kSampleWeight = 0.5f;
// Part of the peak left after each sweep.
constexpr float kPeakDecay = 0.93f;
// Sweeps the choice of the quietest channels looks back on, so that a neighbour who sends
// only now and then still counts. With an RTL8812AU on the Oculus Go that is a little over
// one minute of 2.4 GHz or four minutes of both bands.
constexpr size_t kHistorySweeps = 10;
constexpr size_t kQuietestPerBand = 3;

std::mutex s_snapshot_mutex;
WifiScanSnapshot s_snapshot;

//===================================================================================
//===================================================================================
// True for the 2.4 GHz channels.
bool is24(int channel)
{
    return channel <= MAX_WIFI_2D4GHZ_CHANNEL;
}

//===================================================================================
//===================================================================================
// Part of a channel's traffic that disturbs a 20 MHz signal on another channel of the same
// band. 2.4 GHz channels are 5 MHz apart and overlap; 5.8 GHz ones only leak into the next.
float neighbourWeight(int distance, bool band_24)
{
    if (band_24)
    {
        return distance == 1 ? 0.25f : distance == 2 ? 0.1f : 0.0f;
    }
    return distance == 4 ? 0.1f : 0.0f;
}

} // namespace

//===================================================================================
//===================================================================================
// Starts over with the given channels.
void WifiScanModel::reset(const std::vector<int>& channels)
{
    *this = WifiScanModel();
    m_entries.resize(channels.size());
    for (size_t i = 0; i < channels.size(); ++i)
    {
        m_entries[i].shown.channel = channels[i];
    }
}

//===================================================================================
//===================================================================================
// Stores one dwell on the current channel and advances to the next one.
void WifiScanModel::addSample(float airtime_us, float dwell_us)
{
    if (m_entries.empty() || dwell_us <= 0.0f)
    {
        return;
    }
    const float sample = std::clamp(airtime_us / dwell_us, 0.0f, 1.0f);
    Entry& entry = m_entries[m_current_index];
    entry.shown.load += (sample - entry.shown.load) * kSampleWeight;
    entry.shown.peak = std::max(entry.shown.peak * kPeakDecay, entry.shown.load);
    if (entry.history.size() < kHistorySweeps)
    {
        entry.history.push_back(sample);
    }
    else
    {
        entry.history[entry.next] = sample;
        entry.next = (entry.next + 1) % kHistorySweeps;
    }

    const int count = static_cast<int>(m_entries.size());
    m_measured_channels = std::min(m_measured_channels + 1, count);
    m_current_index = (m_current_index + 1) % count;
    if (m_current_index == 0)
    {
        // Chosen once per sweep: after every dwell the list would jump between channels
        // that are equally quiet.
        for (Entry& item : m_entries)
        {
            item.shown.quiet = false;
        }
        m_quietest_24 = pickQuietest(true);
        m_quietest_58 = pickQuietest(false);
    }
}

//===================================================================================
//===================================================================================
// True when the configured band has no channels to scan.
bool WifiScanModel::empty() const
{
    return m_entries.empty();
}

//===================================================================================
//===================================================================================
// Number of the channel being listened to, 0 without channels.
int WifiScanModel::currentChannel() const
{
    return m_entries.empty() ? 0 : m_entries[m_current_index].shown.channel;
}

//===================================================================================
//===================================================================================
// Copies the measurements for the screen. The transport adds listening and message.
WifiScanSnapshot WifiScanModel::snapshot() const
{
    WifiScanSnapshot result;
    result.channels.reserve(m_entries.size());
    for (const Entry& entry : m_entries)
    {
        result.channels.push_back(entry.shown);
    }
    result.current_index = m_current_index;
    result.measured_channels = m_measured_channels;
    result.quietest_24 = m_quietest_24;
    result.quietest_58 = m_quietest_58;
    return result;
}

//===================================================================================
//===================================================================================
// Average load of a channel over the remembered sweeps.
float WifiScanModel::averageLoad(const Entry& entry) const
{
    if (entry.history.empty())
    {
        return 0.0f;
    }
    return std::accumulate(entry.history.begin(), entry.history.end(), 0.0f) / static_cast<float>(entry.history.size());
}

//===================================================================================
//===================================================================================
// How busy a channel is for our signal: its own traffic and a part of its neighbours'.
float WifiScanModel::score(const Entry& entry) const
{
    const int channel = entry.shown.channel;
    float result = averageLoad(entry);
    for (const Entry& other : m_entries)
    {
        const int distance = std::abs(other.shown.channel - channel);
        if (distance != 0 && is24(other.shown.channel) == is24(channel))
        {
            result += averageLoad(other) * neighbourWeight(distance, is24(channel));
        }
    }
    return result;
}

//===================================================================================
//===================================================================================
// Marks and returns the quietest channels of a band, best first. Adjacent 2.4 GHz channels
// are nearly the same choice, so only one of them is listed.
std::vector<int> WifiScanModel::pickQuietest(bool band_24)
{
    std::vector<std::pair<float, Entry*>> candidates;
    for (Entry& entry : m_entries)
    {
        const int channel = entry.shown.channel;
        if (is24(channel) == band_24)
        {
            candidates.emplace_back(score(entry), &entry);
        }
    }
    std::stable_sort(candidates.begin(), candidates.end(),
                     [](const auto& a, const auto& b) { return a.first < b.first; });

    std::vector<int> result;
    for (const auto& [unused_score, entry] : candidates)
    {
        const int channel = entry->shown.channel;
        const bool adjacent = std::any_of(result.begin(), result.end(),
                                          [channel](int chosen) { return std::abs(chosen - channel) < 2; });
        if (result.size() < kQuietestPerBand && !adjacent)
        {
            entry->shown.quiet = true;
            result.push_back(channel);
        }
    }
    return result;
}

//===================================================================================
//===================================================================================
// Replaces the state the renderer draws.
void publishWifiScan(WifiScanSnapshot snapshot)
{
    std::lock_guard<std::mutex> lock(s_snapshot_mutex);
    s_snapshot = std::move(snapshot);
}

//===================================================================================
//===================================================================================
// Returns the last published state.
WifiScanSnapshot copyWifiScan()
{
    std::lock_guard<std::mutex> lock(s_snapshot_mutex);
    return s_snapshot;
}

} // namespace gs::scan
