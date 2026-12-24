#pragma once

#include <atomic>
#include <vector>

#include "gs_test_transport.h"
#include "gs_wifi_scan_model.h"

//===================================================================================
//===================================================================================
// Shared WiFi channel scan transport.
//
// Measures the airtime of 802.11 packets on each channel of the band configured in
// s_groundstation_config.wifiBand: it dwells on a channel for 300ms, advances to the
// next, and cycles continuously.  The dwell counts from channelTuned(), and the airtime
// is divided by the time really spent on the channel.  The results go to gs::scan::publishWifiScan(), from
// where drawWifiScanScreen() takes them.  The blue JPEG it streams as video at 3 FPS
// only keeps the session running; drawNoVideoBackground() covers it.
//
// Platform subclasses implement the hooks:
//   setMonitorChannel(int)       – switch the real WiFi adapter to the given channel and
//                                  call channelTuned() when it is there, on any thread
//   isListening()                – whether the adapter is receiving on that channel
//   consumeReceivedPacketCount() – return (and reset) raw packets seen since last call
//
// All loopback streaming, FEC encoding and OSD packet delivery is inherited from
// GSTestTransport unchanged.
class GSWifiScanTransport : public GSTestTransport
{
public:
    bool init(const gs::core::RXDescriptor& rx_descriptor,
              const gs::core::TXDescriptor& tx_descriptor) override;

protected:
    // Override: fill m_static_jpeg with the embedded blue gradient.
    bool loadStaticJpeg() override;

    // Override: measure() and, unless it wants to be called again sooner, queue a blank OSD.
    void queueStatsOsdPacket(Clock::time_point now) override;

    // Start of the measurements; again after a change of the band setting.
    virtual void startSweep();
    // Stores the airtime, advances the channel, publishes the state. Returns false after
    // moving m_next_stats_tp closer because the dwell is not over.
    virtual bool measure(Clock::time_point now);
    // Hands the measurements to the scan screen.
    virtual void publishState();

    // Platform hook: switch the real WiFi adapter to the given channel, then channelTuned().
    virtual void setMonitorChannel(int channel) = 0;

    // The adapter now receives on this channel: its measurement starts.
    void channelTuned(int channel);
    // The adapter was stopped: a new one has to reach the channel first.
    void channelLost() { m_tunedChannel = 0; }

    // Platform hook: false while there is no working adapter.
    virtual bool isListening() const { return true; }

    // Accumulates airtime_us = frame_bytes * 16 / rate_500kbps (clamped to 5 ms)
    // into m_airtimeUs.  rate_500kbps == 0 falls back to 6 Mbps.
    void accumulateAirtime(uint32_t frame_bytes, uint32_t rate_500kbps);

    // Default implementation exchanges m_airtimeUs and returns it.
    // Platforms may override if they need additional work.
    virtual int consumeReceivedPacketCount();

    std::atomic<uint32_t> m_airtimeUs = {0};

private:
    // Return the ordered list of channels to scan for the currently configured band.
    std::vector<int> buildChannelList() const;
    void requestCurrentChannel();

    gs::scan::WifiScanModel m_model;
    uint8_t m_lastBand = 0xff; // band used to build current channel list
    // Channel the adapter reported last and since when; 0 while it is changing.
    std::atomic<int> m_tunedChannel = {0};
    std::atomic<Clock::time_point> m_tunedTime = {Clock::time_point::min()};
};
