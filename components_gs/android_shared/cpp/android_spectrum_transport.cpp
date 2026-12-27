#include "android_spectrum_transport.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <exception>
#include <stdexcept>
#include <thread>
#include <utility>

#include "Log.h"
#include "gs_analog_radio.h"
#include "gs_shared_state.h"

namespace
{

using gs::spectrum::Band;
using gs::spectrum::Signal;
using gs::spectrum::SignalKind;

// Pieces of 256 samples read in a pass, over all its steps. A row of the waterfall keeps the
// highest level of its passes, so many short passes over a narrow band would lift the noise;
// they read more per step instead.
constexpr int kSweepPieces = 96;
constexpr int kMinStepPieces = 8;
constexpr float kLookRateMhz = 20.0f;
// Recordings with the low gain of a step that was overloaded.
constexpr int kRepeats = 3;
// For some milliseconds after a hop the receiver hears almost nothing, although all its channel
// registers are correct already: with no wait, 2447 and 2472 MHz looked empty and a steady
// signal at 5275 MHz was in 10% of the recordings. It took 8 ms at 5 GHz and up to 20 ms at
// 2.4 GHz; setting the gain again or the slow, full channel change do not shorten it.
constexpr auto kSettle = std::chrono::milliseconds(20);
// So many passes in a row without a finished recording: the chip does not answer any more.
constexpr int kMostFailedPasses = 10;
// Analog video farther from the tuned frequency is a stronger neighbor of the signal looked at.
constexpr float kMaxVideoOffsetMhz = 5.0f;
constexpr double kLookPauseSeconds = 2.0;
// Passes before the first look at a signal: until then it is not known whether the receiver is
// overloaded.
constexpr int kFirstPasses = 12;
constexpr auto kListen = std::chrono::milliseconds(150);
// A picture needs about 80 captures; the passes in between keep the waterfall moving.
constexpr double kPictureSeriesSeconds = 1.5;
constexpr int kCapturesPerRender = 4;
// Root mean square of I and Q, which reach to 2047, above which the receiver distorts the signal.
// 610 was clean. At 930, from a camera in the same room, I and Q were cut off: that adds a ripple at
// four times the distance from the tuned frequency, which for dark gray is the color carrier.
constexpr float kDistortedLevel = 650.0f;
// Twice half a line of PAL or NTSC. In WSL the adapter is reached over the network (usbipd)
// and the shortest span is 72 us, so no picture appears there: "Collecting lines" stays.
constexpr uint32_t kMaxTimeSpanUs = 64;
// Narrower signals without packets may be anything.
constexpr float kMinVideoWidthMhz = 8.0f;
constexpr float kMinVideoPresence = 0.6f;
constexpr int kDigitalCaptures = 4;
// Avatar pauses between its bursts, but all of so many recordings miss them only once in 200 times.
constexpr int kAvatarCaptures = 4;
// More of them, for a VTX in the same room that first needs a lower gain.
constexpr int kMostAvatarCaptures = 7;
// Measured width of a signal that uses a single Wi-Fi channel.
constexpr float kMaxChannelWidthMhz = 25.0f;

//===================================================================================
//===================================================================================
// Seconds of a steady clock.
double seconds()
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

//===================================================================================
//===================================================================================
// Level of the samples, the mean of I and Q, as gs::analog::nextGainIndex() wants it.
float rootMeanSquare(const std::vector<gs::spectrum::IqSample>& samples)
{
    double sum = 0.0;
    for (const gs::spectrum::IqSample& sample : samples)
    {
        sum += static_cast<double>(sample.i) * sample.i + static_cast<double>(sample.q) * sample.q;
    }
    return samples.empty() ? 0.0f : static_cast<float>(std::sqrt(sum / (2.0 * static_cast<double>(samples.size()))));
}

//===================================================================================
//===================================================================================
// Both antennas in the format of the Avatar decoder.
std::vector<uint64_t> packed(const RealtekIqCapture::BothAntennas& samples)
{
    std::vector<uint64_t> result(std::min(samples[0].size(), samples[1].size()));
    std::transform(samples[0].begin(),
                   samples[0].begin() + static_cast<std::ptrdiff_t>(result.size()),
                   samples[1].begin(),
                   result.begin(),
                   [](const gs::spectrum::IqSample& a, const gs::spectrum::IqSample& b)
                   {
                       return gs::avatar::packSample(a.i, a.q, b.i, b.q);
                   });
    return result;
}

//===================================================================================
//===================================================================================
// Whether a signal is wide enough and on the air long enough to be digital video.
bool couldBeDigitalVideo(const Signal& signal)
{
    return signal.width_mhz >= kMinVideoWidthMhz && signal.presence >= kMinVideoPresence;
}

//===================================================================================
//===================================================================================
// Returns the first step of a band as a 40 MHz wide setting.
SelectedChannel sweepChannel(Band band)
{
    SelectedChannel channel = {};
    channel.Channel = static_cast<uint8_t>(gs::spectrum::sweepSteps(band).front().channel);
    channel.ChannelOffset = 1;
    channel.ChannelWidth = CHANNEL_WIDTH_40;
    return channel;
}

//===================================================================================
//===================================================================================
// Signal of the list closest to a frequency, if it is near enough to be the same one.
std::optional<size_t> closest(const std::vector<Signal>& signals, float mhz)
{
    std::optional<size_t> best;
    float distance = 0.0f;
    for (size_t n = 0; n < signals.size(); n++)
    {
        const float gap = std::abs(signals[n].mhz - mhz);
        if (gap <= std::max(8.0f, signals[n].width_mhz * 0.4f) && (!best || gap < distance))
        {
            best = n;
            distance = gap;
        }
    }
    return best;
}

//===================================================================================
//===================================================================================
// Channel an access point gives in its beacon, 0 for other packets. On 2.4 GHz beacons are
// also received when tuned a channel or two beside theirs.
int beaconChannel(const uint8_t* frame, size_t size)
{
    constexpr uint8_t kBeacon = 0x80;
    // 802.11 header, time stamp, interval and capabilities.
    constexpr size_t kElements = 24 + 12;
    constexpr uint8_t kDsParameters = 3;
    constexpr uint8_t kHtOperation = 61;
    if (size < kElements || frame[0] != kBeacon)
    {
        return 0;
    }
    for (size_t place = kElements; place + 2 < size; place += 2 + frame[place + 1])
    {
        // Both elements begin with the channel.
        if ((frame[place] == kDsParameters || frame[place] == kHtOperation) && frame[place + 1] >= 1)
        {
            return frame[place + 2];
        }
    }
    return 0;
}

} // namespace

//===================================================================================
//===================================================================================
// The control thread uses this part of the object.
AndroidSpectrumTransport::~AndroidSpectrumTransport()
{
    stopUsbAdapter();
}

//===================================================================================
//===================================================================================
// Entering the mode always starts with the default band.
void AndroidSpectrumTransport::activate()
{
    gs::spectrum::resetSpectrumControl(s_groundstation_config.wifiBand);
    publishMessage({});
    AndroidWifiScanTransport::activate();
}

//===================================================================================
//===================================================================================
// Runs on the GS thread. The control thread publishes the measurements; only without a
// working adapter somebody else has to say so.
bool AndroidSpectrumTransport::measure(Clock::time_point /* now */)
{
    if (!isListening())
    {
        publishMessage(getTransportMessage());
    }
    return true;
}

//===================================================================================
//===================================================================================
// Shows an empty band with a message in place of the signals.
void AndroidSpectrumTransport::publishMessage(const std::string& message)
{
    const gs::spectrum::SpectrumControl control = gs::spectrum::spectrumControl();
    gs::spectrum::SpectrumSnapshot snapshot;
    snapshot.band = control.band;
    snapshot.bands = gs::spectrum::availableBands(control.wifi_band);
    snapshot.message = message;
    gs::spectrum::publishSpectrum(std::move(snapshot));
}

//===================================================================================
//===================================================================================
// The driver would adapt the receiver's gain to the packets on a channel, which would shift
// the levels between the steps of a pass, so the gain stays as RealtekIqCapture sets it.
devourer::DeviceConfig AndroidSpectrumTransport::deviceConfig() const
{
    devourer::DeviceConfig config = AndroidWifiScanTransport::deviceConfig();
    config.tuning.skip_dig = true;
    // On the RTL8822E this would limit the gain of a 40 MHz wide receiver.
    config.tuning.wide_tx_igi_floor = 0;
    return config;
}

//===================================================================================
//===================================================================================
// Brings the adapter up on the band shown.
SelectedChannel AndroidSpectrumTransport::initialChannel() const
{
    return sweepChannel(gs::spectrum::spectrumControl().band);
}

//===================================================================================
//===================================================================================
// Tells the sender of a packet by the transmitter address, which both video systems fix.
void AndroidSpectrumTransport::onFrame(const Packet& packet)
{
    constexpr size_t kSender = 10;
    constexpr std::array<uint8_t, 6> kEsp32Air = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
    constexpr std::array<uint8_t, 6> kEsp32Ground = {0x66, 0x55, 0x44, 0x33, 0x22, 0x11};
    constexpr std::array<uint8_t, 2> kOpenIpc = {0x57, 0x42};
    if (packet.RxAtrib.crc_err || packet.Data.size() < kSender + 6)
    {
        return;
    }
    const uint8_t* sender = packet.Data.data() + kSender;
    if (std::memcmp(sender, kEsp32Air.data(), 6) == 0 || std::memcmp(sender, kEsp32Ground.data(), 6) == 0)
    {
        m_esp32_frames++;
    }
    else if (std::memcmp(sender, kOpenIpc.data(), 2) == 0)
    {
        m_openipc_frames++;
    }
    else
    {
        m_other_frames++;
        if (const int channel = beaconChannel(packet.Data.data(), packet.Data.size()); channel != 0)
        {
            m_beacon_channel = channel;
        }
    }
}

//===================================================================================
//===================================================================================
// Measures until the adapter is stopped or unplugged.
void AndroidSpectrumTransport::controlLoop()
{
    m_state.reset();
    m_tuning = Tuning::Unknown;
    m_failed_passes = 0;
    m_still_mhz = 0.0f;
    RealtekIqCapture capture(usbContext(), usbHandle());
    while (!controlStopRequested())
    {
        const std::shared_ptr<IRadio> radio = readyRadio();
        if (!radio)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }
        try
        {
            const auto chip = realtekIqChipNamed(radio->GetAdapterCaps().chip_name);
            if (!chip)
            {
                publishMessage("The spectrum needs an RTL8812BU, RTL8822BU or RTL8812EU adapter");
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                continue;
            }
            // It would show an empty band with all channels free.
            if (*chip == RealtekIqChip::Rtl8822E &&
                gs::spectrum::spectrumControl().band == Band::Ghz24)
            {
                publishMessage("RTL8812EU adapters do not receive 2.4 GHz");
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                continue;
            }
            capture.setChip(*chip);
            work(*radio, capture);
        }
        catch (const std::exception& ex)
        {
            abandonRadio(*radio, ex.what());
            return;
        }
    }
}

//===================================================================================
//===================================================================================
// Compares the band being measured with the one chosen.
bool AndroidSpectrumTransport::stillWanted() const
{
    return !controlStopRequested() &&
           gs::spectrum::spectrumControl().band == m_state->band;
}

//===================================================================================
//===================================================================================
// One round: a pass over the band, then the picture of the target or a look at a signal.
void AndroidSpectrumTransport::work(IRadio& radio, RealtekIqCapture& capture)
{
    const Band band = gs::spectrum::spectrumControl().band;
    if (!m_state || m_state->band != band)
    {
        m_state = std::make_unique<BandState>(band);
        m_still_mhz = 0.0f;
    }
    if (!sweep(radio, capture))
    {
        return;
    }
    m_state->passes++;
    if (m_state->passes == kFirstPasses && m_state->levels.overloaded())
    {
        // What was found so far is mostly not real.
        m_state->model = gs::spectrum::SpectrumModel(band);
    }
    const std::optional<Signal> target = publish();
    if (m_state->passes < kFirstPasses)
    {
        return;
    }

    if (seconds() - m_state->looked >= kLookPauseSeconds)
    {
        if (const std::optional<Signal> signal = m_state->model.nextToIdentify(seconds()))
        {
            lookAt(radio, capture, *signal);
            m_state->looked = seconds();
        }
    }
    if (target && target->kind == SignalKind::Analog)
    {
        takePicture(radio, capture, *target);
    }
    else
    {
        m_still_mhz = 0.0f;
    }
}

//===================================================================================
//===================================================================================
// One pass over the band. Returns false when it was cut short or a recording failed: without
// one of its steps a pass would repeat the old signals there as if they were still on the air.
bool AndroidSpectrumTransport::sweep(IRadio& radio, RealtekIqCapture& capture)
{
    if (m_tuning != Tuning::Sweep || m_tuned_band != m_state->band)
    {
        const SelectedChannel first = sweepChannel(m_state->band);
        radio.SetMonitorChannel(first);
        m_hop_channel = first.Channel;
        m_hop_time = Clock::now();
        capture.arm(RealtekIqCapture::Rate::Mhz40);
        capture.setGain(RealtekIqCapture::Gain::Normal);
        m_tuning = Tuning::Sweep;
        m_tuned_band = m_state->band;
    }
    const std::vector<gs::spectrum::SweepStep>& steps = gs::spectrum::sweepSteps(m_state->band);
    const int pieces = std::max(kMinStepPieces, kSweepPieces / static_cast<int>(steps.size()));
    for (size_t n = 0; n < steps.size(); n++)
    {
        if (!stillWanted())
        {
            // The next full channel change must not find the analyzer still set up.
            capture.release();
            return false;
        }
        hop(radio, steps[n].channel);
        settle();
        if (!capture.record())
        {
            capture.release();
            if (++m_failed_passes == kMostFailedPasses)
            {
                throw std::runtime_error("the logic analyzer does not finish");
            }
            return false;
        }
        // The receiver settles on the next step while the samples of this one are read.
        hop(radio, steps[(n + 1) % steps.size()].channel);
        capture.readPieces(pieces, m_samples);
        if (m_state->levels.addStep(n, gs::spectrum::measurePower(m_samples, RealtekIqCapture::kPiece)))
        {
            hop(radio, steps[n].channel);
            capture.setGain(RealtekIqCapture::Gain::Low);
            settle();
            for (int repeat = 0; repeat < kRepeats && capture.record(); repeat++)
            {
                capture.readPieces(pieces, m_samples);
                m_state->levels.repeatStep(n, gs::spectrum::measurePower(m_samples, RealtekIqCapture::kPiece));
            }
            capture.setGain(RealtekIqCapture::Gain::Normal);
        }
    }
    capture.release();
    m_failed_passes = 0;
    m_state->model.addSweep(m_state->levels.finish(), seconds());
    return true;
}

//===================================================================================
//===================================================================================
// Tunes to another channel of the same band and width, unless the receiver is on it already.
void AndroidSpectrumTransport::hop(IRadio& radio, int channel)
{
    if (channel == m_hop_channel)
    {
        return;
    }
    radio.FastRetune(static_cast<uint8_t>(channel), true);
    m_hop_channel = channel;
    m_hop_time = Clock::now();
}

//===================================================================================
//===================================================================================
// Waits until the receiver hears again after the last hop. Needed before every recording.
void AndroidSpectrumTransport::settle() const
{
    std::this_thread::sleep_until(m_hop_time + kSettle);
}

//===================================================================================
//===================================================================================
// Makes the receiver 20 MHz wide and tunes it to a channel. Antenna B is recorded too, for Avatar;
// the others only read antenna A.
void AndroidSpectrumTransport::tuneForLook(IRadio& radio, RealtekIqCapture& capture, int channel)
{
    if (m_tuning == Tuning::Look && m_tuned_band == m_state->band)
    {
        hop(radio, channel);
        return;
    }
    SelectedChannel selected = {};
    selected.Channel = static_cast<uint8_t>(channel);
    selected.ChannelOffset = 0;
    selected.ChannelWidth = CHANNEL_WIDTH_20;
    radio.SetMonitorChannel(selected);
    m_hop_channel = channel;
    m_hop_time = Clock::now();
    capture.armBoth(RealtekIqCapture::Rate::Mhz20);
    capture.setGain(RealtekIqCapture::Gain::Normal);
    m_tuning = Tuning::Look;
    m_tuned_band = m_state->band;
}

//===================================================================================
//===================================================================================
// Finds out what kind of signal it is.
void AndroidSpectrumTransport::lookAt(IRadio& radio, RealtekIqCapture& capture, const Signal& signal)
{
    tuneForLook(radio, capture, gs::spectrum::tuneChannel(signal.mhz));
    m_esp32_frames = 0;
    m_openipc_frames = 0;
    m_other_frames = 0;
    m_beacon_channel = 0;
    gs::spectrum::AnalogVideo video;
    gs::spectrum::AvatarRhythm avatar;
    gs::spectrum::SymbolRhythm rhythm;
    std::optional<gs::avatar::Sighting> avatar_found;
    settle();
    if (capture.record())
    {
        capture.readAll(m_both);
        m_samples = m_both[0];
        video = gs::spectrum::detectAnalogVideo(gs::spectrum::demodulateFm(m_samples, kLookRateMhz), kLookRateMhz);
        video.found = video.found && std::abs(video.center_mhz) <= kMaxVideoOffsetMhz;
        if (!video.found && couldBeDigitalVideo(signal))
        {
            avatar.add(m_samples, kLookRateMhz);
            rhythm.add(m_samples, kLookRateMhz);
            // Whether it may be Avatar shows without tuning to its channel.
            const std::optional<int> channel = gs::avatar::channelNear(signal.mhz);
            const auto has_symbols = [&]()
            {
                const int tuned = static_cast<int>(gs::spectrum::tunedMhz(gs::spectrum::tuneChannel(signal.mhz)));
                return channel && m_avatar_finder.look(packed(m_both), *channel - tuned).symbols;
            };
            bool symbols = has_symbols();
            bool looked = false;
            for (int n = 1; n < kDigitalCaptures && stillWanted(); n++)
            {
                if (symbols && !looked)
                {
                    looked = true;
                    avatar_found = lookForAvatar(radio, capture, *channel);
                    if (avatar_found || !stillWanted())
                    {
                        break;
                    }
                    tuneForLook(radio, capture, gs::spectrum::tuneChannel(signal.mhz));
                    settle();
                }
                if (!capture.record())
                {
                    break;
                }
                capture.readAll(m_both);
                m_samples = m_both[0];
                avatar.add(m_samples, kLookRateMhz);
                rhythm.add(m_samples, kLookRateMhz);
                symbols = symbols || has_symbols();
            }
        }
    }
    capture.release();

    SignalKind kind = SignalKind::Analog;
    std::optional<float> center;
    gs::spectrum::Reception reception = gs::spectrum::Reception::Unknown;
    if (video.found)
    {
        center = gs::spectrum::tunedMhz(gs::spectrum::tuneChannel(signal.mhz)) + video.center_mhz;
    }
    else if (avatar_found)
    {
        kind = SignalKind::Avatar;
        center = static_cast<float>(*gs::avatar::channelNear(signal.mhz));
        reception = avatar_found->clear() ? gs::spectrum::Reception::Good : gs::spectrum::Reception::Weak;
    }
    // Too weak for the pilots, or on another channel than those known.
    else if (avatar.found())
    {
        kind = SignalKind::Avatar;
    }
    else if (rhythm.system() == gs::spectrum::DigitalSystem::Dji)
    {
        kind = SignalKind::Dji;
    }
    else if (rhythm.system() == gs::spectrum::DigitalSystem::HdZero && gs::spectrum::isHdZeroChannel(signal.mhz))
    {
        kind = SignalKind::HdZero;
    }
    else
    {
        const auto [sender, channel] = listenForPackets(radio, capture, signal);
        kind = sender;
        // The middle of a wide signal is not that of the channel its beacons are on.
        if (channel != 0 && signal.width_mhz <= kMaxChannelWidthMhz)
        {
            center = gs::spectrum::tunedMhz(channel);
        }
    }
    m_state->model.identify(signal.mhz, kind, video.pal, center, seconds(), reception);
    LOGI("Spectrum: {:.1f} MHz, {:.0f} MHz wide, {:.0f} dB, on air {:.0f}% is {} (line similarity {:.2f} at {:.1f} MHz, "
         "Avatar {:.3f} beside {:.3f}, pilots {:.2f}, DJI {:.2f} beside {:.2f} and {:.2f} beside {:.2f}, "
         "HDZero {:.2f} beside {:.2f} and {:.2f} beside {:.2f}, packets esp32 {} openipc {} other {})",
         signal.mhz,
         signal.width_mhz,
         signal.level_db,
         signal.presence * 100.0f,
         gs::spectrum::signalKindName(kind),
         video.strength,
         video.center_mhz,
         avatar.strength(),
         avatar.other(),
         avatar_found ? avatar_found->pilots : 0.0f,
         rhythm.strength(0),
         rhythm.other(0),
         rhythm.strength(1),
         rhythm.other(1),
         rhythm.strength(2),
         rhythm.other(2),
         rhythm.strength(3),
         rhythm.other(3),
         m_esp32_frames.load(),
         m_openipc_frames.load(),
         m_other_frames.load());
}

//===================================================================================
//===================================================================================
// Tunes to an Avatar channel and compares the pilots. That tells the VTX from the power that it
// spreads to other channels, which has the same symbols.
std::optional<gs::avatar::Sighting> AndroidSpectrumTransport::lookForAvatar(IRadio& radio, RealtekIqCapture& capture, int channel_mhz)
{
    const int tuned = gs::spectrum::tuneChannel(static_cast<float>(channel_mhz));
    const int offset = channel_mhz - static_cast<int>(gs::spectrum::tunedMhz(tuned));
    tuneForLook(radio, capture, tuned);
    settle();
    int gain = capture.gainIndex(RealtekIqCapture::Gain::Normal);
    gs::avatar::Sighting best;
    int heard = 0;
    for (int n = 0; n < kMostAvatarCaptures && heard < kAvatarCaptures && !best.clear() && stillWanted(); n++)
    {
        if (!capture.record())
        {
            continue;
        }
        capture.readAll(m_both);
        // The gain only goes down: in the pauses of the VTX there is nothing to measure.
        const float level = std::max(rootMeanSquare(m_both[0]), rootMeanSquare(m_both[1]));
        const int lower = std::max(gain, gs::analog::nextGainIndex(gain, level));
        const bool distorted = level > kDistortedLevel && lower != gain;
        if (distorted)
        {
            gain = lower;
            capture.setGainIndex(gain);
        }
        const gs::avatar::Sighting sighting = m_avatar_finder.look(packed(m_both), offset);
        if (sighting.pilots > best.pilots)
        {
            best = sighting;
        }
        heard += distorted ? 0 : 1;
    }
    capture.setGain(RealtekIqCapture::Gain::Normal);
    LOGD("Spectrum: Avatar at {} MHz, pilots {:.2f} after {} recordings, gain index 0x{:02x}", channel_mhz, best.pilots, heard, gain);
    return best.found() ? std::optional(best) : std::nullopt;
}

//===================================================================================
//===================================================================================
// Receives on the channels of the signal and sees who sends there.
std::pair<SignalKind, int> AndroidSpectrumTransport::listenForPackets(IRadio& radio,
                                                                      RealtekIqCapture& capture,
                                                                      const Signal& signal)
{
    int heard = 0;
    for (const int channel : gs::spectrum::packetChannels(signal))
    {
        const int before = m_other_frames;
        tuneForLook(radio, capture, channel);
        // Only what is heard on this channel says who sends on it.
        m_esp32_frames = 0;
        m_openipc_frames = 0;
        const auto end = Clock::now() + kListen;
        while (Clock::now() < end && stillWanted())
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        // The video senders use one channel and send hundreds of packets a second.
        if (m_esp32_frames > 0 || m_openipc_frames > 0)
        {
            return {m_esp32_frames >= m_openipc_frames ? SignalKind::Esp32 : SignalKind::OpenIpc, channel};
        }
        if (heard == 0 && m_other_frames > before)
        {
            heard = channel;
        }
    }
    if (heard != 0)
    {
        // An access point some channels away can be heard here, but does not cause this signal.
        const int beacon = m_beacon_channel;
        const bool same = beacon != 0 && std::abs(gs::spectrum::tunedMhz(beacon) - signal.mhz) <= 10.0f;
        return {SignalKind::Wifi, same ? beacon : heard};
    }
    return {couldBeDigitalVideo(signal) ? SignalKind::Digital : SignalKind::Unknown, 0};
}

//===================================================================================
//===================================================================================
// Collects lines of the picture of an analog signal for a while and shows them as they come. The gain
// follows the strength of the signal, but never above the normal one.
void AndroidSpectrumTransport::takePicture(IRadio& radio, RealtekIqCapture& capture, const Signal& signal)
{
    if (m_still_mhz == 0.0f || std::abs(m_still_mhz - signal.mhz) > 6.0f || m_still_pal != signal.pal)
    {
        m_still_mhz = signal.mhz;
        m_still_pal = signal.pal;
        m_still_gain = capture.gainIndex(RealtekIqCapture::Gain::Normal);
        m_still.reset(signal.pal);
        m_picture.clear();
        m_picture_share = 0.0f;
    }
    const auto same_target = [this, &signal]()
    {
        const float chosen = gs::spectrum::spectrumControl().target_mhz;
        return stillWanted() && (chosen == 0.0f || std::abs(chosen - signal.mhz) < 8.0f);
    };
    tuneForLook(radio, capture, gs::spectrum::tuneChannel(signal.mhz));
    capture.setGainIndex(m_still_gain);
    settle();
    const double start = seconds();
    float level = 0.0f;
    int good = 0;
    int taken = 0;
    while (seconds() - start < kPictureSeriesSeconds && same_target())
    {
        // About one in five start times is less certain than half a TV line. Such a capture
        // could end up a line or more from its place.
        if (!capture.record() || capture.recordTimeSpanUs() > kMaxTimeSpanUs)
        {
            continue;
        }
        capture.readAll(m_samples);
        m_time_us = m_still.captureCount() == 0
                        ? 0.0
                        : m_time_us + static_cast<double>(capture.recordTimeUs() - m_last_time_us);
        m_last_time_us = capture.recordTimeUs();
        level = rootMeanSquare(m_samples);
        const int gain = std::max(gs::analog::nextGainIndex(m_still_gain, level),
                                  capture.gainIndex(RealtekIqCapture::Gain::Normal));
        if (gain != m_still_gain)
        {
            m_still_gain = gain;
            capture.setGainIndex(gain);
            if (level > kDistortedLevel)
            {
                continue;
            }
        }
        const std::vector<float> video = gs::spectrum::demodulateFm(m_samples, kLookRateMhz, &m_unsmoothed);
        if (taken++ == 0)
        {
            const gs::spectrum::AnalogVideo found = gs::spectrum::detectAnalogVideo(video, kLookRateMhz);
            const float tuned = gs::spectrum::tunedMhz(gs::spectrum::tuneChannel(signal.mhz));
            m_state->model.identify(signal.mhz,
                                    found.found ? SignalKind::Analog : SignalKind::Unknown,
                                    found.pal,
                                    found.found ? std::optional<float>(tuned + found.center_mhz) : std::nullopt,
                                    seconds());
        }
        good += m_still.addCapture(video, m_unsmoothed, kLookRateMhz, m_time_us) ? 1 : 0;
        if (taken % kCapturesPerRender == 0)
        {
            m_picture_share = m_still.render(m_picture);
            publish();
        }
    }
    // The next look at a signal does not set the gain again.
    capture.setGain(RealtekIqCapture::Gain::Normal);
    capture.release();
    LOGD("Spectrum: picture {} of {} captures good, {:.0f} ms each, {:.0f}% of the lines, color in {:.0f}%, "
         "burst {:.2f} MHz, gain index 0x{:02x}, level {:.0f}",
         good,
         taken,
         (seconds() - start) * 1e3 / std::max(taken, 1),
         m_picture_share * 100.0f,
         m_still.colorShare() * 100.0f,
         m_still.burstMhz(),
         m_still_gain,
         level);
}

//===================================================================================
//===================================================================================
// Index of the signal under the target: the user's choice, or else an analog signal, or the
// strongest one. Without a choice it stays where it is unless an analog signal turns up.
std::optional<size_t> AndroidSpectrumTransport::chooseTarget(const std::vector<Signal>& signals)
{
    const float chosen = gs::spectrum::spectrumControl().target_mhz;
    if (chosen != 0.0f)
    {
        if (const std::optional<size_t> index = closest(signals, chosen))
        {
            m_state->automatic_mhz = signals[*index].mhz;
            return index;
        }
        gs::spectrum::dropSpectrumTarget(m_state->band, chosen);
    }
    std::optional<size_t> best;
    if (m_state->automatic_mhz != 0.0f)
    {
        best = closest(signals, m_state->automatic_mhz);
    }
    const bool kept = best.has_value();
    for (size_t n = 0; n < signals.size(); n++)
    {
        const bool analog = signals[n].kind == SignalKind::Analog;
        const bool best_analog = best && signals[*best].kind == SignalKind::Analog;
        if (!best || (analog && !best_analog) ||
            (!kept && analog == best_analog && signals[n].level_db > signals[*best].level_db))
        {
            best = n;
        }
    }
    m_state->automatic_mhz = best ? signals[*best].mhz : 0.0f;
    return best;
}

//===================================================================================
//===================================================================================
// Hands the measurements to the screen and returns the signal under the target.
std::optional<Signal> AndroidSpectrumTransport::publish()
{
    if (!stillWanted())
    {
        return std::nullopt;
    }
    gs::spectrum::SpectrumSnapshot snapshot;
    snapshot.band = m_state->band;
    snapshot.bands = gs::spectrum::availableBands(gs::spectrum::spectrumControl().wifi_band);
    snapshot.average = m_state->model.average();
    snapshot.peak = m_state->model.peak();
    snapshot.waterfall = m_state->model.waterfall();
    snapshot.signals = m_state->model.signals();
    snapshot.listening = true;
    std::optional<Signal> target;
    if (const std::optional<size_t> index = chooseTarget(snapshot.signals))
    {
        target = snapshot.signals[*index];
        snapshot.target = static_cast<int>(*index);
        if (target->kind == SignalKind::Analog && std::abs(target->mhz - m_still_mhz) <= 6.0f)
        {
            snapshot.still = m_picture;
            snapshot.still_progress = m_picture_share;
        }
    }
    gs::spectrum::publishSpectrum(std::move(snapshot));
    return target;
}
