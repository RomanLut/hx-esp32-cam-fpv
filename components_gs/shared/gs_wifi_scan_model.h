#pragma once

#include <string>
#include <vector>

namespace gs::scan
{

//===================================================================================
//===================================================================================
// Measurements of one Wi-Fi channel. Loads are shares of the listening time, 0..1.
struct WifiScanChannel
{
    int channel = 0;
    // Share of time the channel is busy, smoothed over the last sweeps.
    float load = 0.0f;
    // Highest recent load; sinks slowly.
    float peak = 0.0f;
    // One of the quietest channels of its band.
    bool quiet = false;
};

//===================================================================================
//===================================================================================
// Everything the scan screen shows. A copy, so the renderer needs no transport lock.
struct WifiScanSnapshot
{
    std::vector<WifiScanChannel> channels;
    // Index of the channel being listened to.
    int current_index = 0;
    // The radio receives; otherwise message may say why not.
    bool listening = false;
    // Channels measured in the first sweep. The quietest ones are known after it.
    int measured_channels = 0;
    // Quietest channels per band, best first.
    std::vector<int> quietest_24;
    std::vector<int> quietest_58;
    std::string message;
};

//===================================================================================
//===================================================================================
// Collects the airtime heard on each channel and finds the quietest ones. Has no radio and
// no clock: the scan transport adds one sample per dwell, in the order of the channels.
class WifiScanModel
{
public:
    void reset(const std::vector<int>& channels);

    // Stores the airtime heard on the current channel during one dwell and goes on to the
    // next channel.
    void addSample(float airtime_us, float dwell_us);

    bool empty() const;
    int currentChannel() const;
    WifiScanSnapshot snapshot() const;

private:
    // One channel with the loads of the last sweeps, a ring once it is full.
    struct Entry
    {
        WifiScanChannel shown;
        std::vector<float> history;
        size_t next = 0;
    };

    float averageLoad(const Entry& entry) const;
    float score(const Entry& entry) const;
    std::vector<int> pickQuietest(bool band_24);

    std::vector<Entry> m_entries;
    int m_current_index = 0;
    int m_measured_channels = 0;
    std::vector<int> m_quietest_24;
    std::vector<int> m_quietest_58;
};

// Hands the state of the scan from the transport's thread to the renderer.
void publishWifiScan(WifiScanSnapshot snapshot);
WifiScanSnapshot copyWifiScan();

} // namespace gs::scan
