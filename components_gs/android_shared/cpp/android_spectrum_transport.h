#pragma once

#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "android_wifi_scan_transport.h"
#include "avatar_finder.h"
#include "gs_spectrum_model.h"
#include "gs_spectrum_still.h"
#include "gs_spectrum_sweep.h"
#include "realtek_iq_capture.h"

//===================================================================================
//===================================================================================
// Spectrum mode: shows what is on the air in a band, whatever the transmitter.
//
// Unlike the channel scan it does not count packets but measures the received power itself,
// from snapshots of the receiver's samples (RealtekIqCapture; RTL8822B and RTL8822E adapters only). The
// control thread of the adapter does everything in turn:
//   - a pass over the band in 40 MHz wide steps, for the waterfall and the list of signals;
//   - a closer look at one signal: analog video by its TV lines, Avatar by the pilots of its
//     signal, others by the length of their symbols or the addresses of the packets they send;
//   - for an analog signal under the target, a series of captures for its picture.
// The result goes to gs::spectrum::publishSpectrum(), the keys come from spectrumControl().
class AndroidSpectrumTransport final : public AndroidWifiScanTransport
{
public:
    ~AndroidSpectrumTransport() override;

    void activate() override;

protected:
    void startSweep() override {}
    bool measure(Clock::time_point now) override;

    devourer::DeviceConfig deviceConfig() const override;
    SelectedChannel initialChannel() const override;
    void onFrame(const Packet& packet) override;
    void controlLoop() override;

private:
    // State of one band while it is shown.
    struct BandState
    {
        explicit BandState(gs::spectrum::Band shown) : band(shown), model(shown), levels(shown) {}

        gs::spectrum::Band band;
        gs::spectrum::SpectrumModel model;
        gs::spectrum::SweepLevels levels;
        // Target chosen by itself, 0 = none.
        float automatic_mhz = 0.0f;
        double looked = 0.0;
        int passes = 0;
    };

    // What the radio does; Unknown after the adapter was started.
    enum class Tuning
    {
        Unknown,
        Sweep,
        Look,
    };

    void work(IRadio& radio, RealtekIqCapture& capture);
    void publishMessage(const std::string& message);
    // False when the user went on to another band or the adapter is to be stopped.
    bool stillWanted() const;

    bool sweep(IRadio& radio, RealtekIqCapture& capture);
    void hop(IRadio& radio, int channel);
    void settle() const;
    void tuneForLook(IRadio& radio, RealtekIqCapture& capture, int channel);
    void lookAt(IRadio& radio, RealtekIqCapture& capture, const gs::spectrum::Signal& signal);
    // Whether an Avatar VTX is on this channel, and how well it is received.
    std::optional<gs::avatar::Sighting> lookForAvatar(IRadio& radio, RealtekIqCapture& capture, int channel_mhz);
    // Kind of the signal by its packets and the channel they are sent on, 0 = no packets.
    std::pair<gs::spectrum::SignalKind, int> listenForPackets(IRadio& radio,
                                                              RealtekIqCapture& capture,
                                                              const gs::spectrum::Signal& signal);
    void takePicture(IRadio& radio, RealtekIqCapture& capture, const gs::spectrum::Signal& signal);

    std::optional<size_t> chooseTarget(const std::vector<gs::spectrum::Signal>& signals);
    std::optional<gs::spectrum::Signal> publish();

    // Below: control thread only.
    std::unique_ptr<BandState> m_state;
    Tuning m_tuning = Tuning::Unknown;
    gs::spectrum::Band m_tuned_band = gs::spectrum::Band::Ghz58;
    // Channel the receiver is on and the time it was tuned to it.
    int m_hop_channel = 0;
    Clock::time_point m_hop_time;
    // Passes in a row in which a recording was not finished.
    int m_failed_passes = 0;
    std::vector<gs::spectrum::IqSample> m_samples;
    RealtekIqCapture::BothAntennas m_both;
    gs::avatar::SignalFinder m_avatar_finder;

    gs::spectrum::AnalogStill m_still;
    // The capture demodulated, with the color carrier.
    std::vector<float> m_unsmoothed;
    // Signal and standard of the picture, 0 = none.
    float m_still_mhz = 0.0f;
    // Gain that suits the strength of that signal.
    int m_still_gain = 0;
    bool m_still_pal = false;
    std::vector<uint8_t> m_picture;
    float m_picture_share = 0.0f;
    // The chip's clock without its wraps.
    uint32_t m_last_time_us = 0;
    double m_time_us = 0.0;

    // Packets heard since the last look began, by sender.
    std::atomic<int> m_esp32_frames = {0};
    std::atomic<int> m_openipc_frames = {0};
    std::atomic<int> m_other_frames = {0};
    // Channel in the last beacon, 0 = none heard.
    std::atomic<int> m_beacon_channel = {0};
};
