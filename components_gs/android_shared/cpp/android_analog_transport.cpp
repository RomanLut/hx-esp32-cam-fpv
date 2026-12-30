#include "android_analog_transport.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <exception>
#include <functional>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>

#include "Log.h"
#include "flight_osd.h"
#include "gs_analog_radio.h"
#include "gs_analog_sample_recorder.h"
#include "gs_analog_search.h"
#include "gs_camera_rate.h"
#include "gs_interrupt_core.h"
#include "gs_latency_trace.h"
#include "gs_picture_rate.h"
#include "gs_playback_manager.h"
#include "gs_recordings_storage.h"
#include "gs_spectrum_dsp.h"
#include "realtek_iq_capture.h"
#include "realtek_iq_stream.h"
#include "realtek_usb_speed.h"

namespace
{

using gs::analog::AnalogDecoder;

// 420 ms of samples, or 210 ms with 10 MS/s, for a thread that is late.
constexpr uint32_t kBanks = 256;
// Banks that the decoder may be behind, about 160 ms.
constexpr uint32_t kMostBehind = 96;
constexpr uint32_t kMostBehindFine = 192;
// Of prepareRadio(): 5 and 10 MS/s.
constexpr int kNormalRate = 4;
constexpr int kFineRate = 3;
// Gain that suits a camera in the same room; the levels correct it within half a second.
constexpr int kFirstGainIndex = 0x38;
// Level without a signal at the highest gain, measured at 5.6 and 5.8 GHz.
constexpr float kNoiseLevel8822b = 48.0f;
constexpr float kNoiseLevel8822e = 88.0f;
constexpr auto kGainPeriod = std::chrono::milliseconds(100);
// A weak signal makes dots with pairs of the converters, so it has to be noticed within a field.
constexpr auto kPairsPeriod = std::chrono::milliseconds(20);
// With one antenna the pairs have a ratio 9 dB below that of the normal samples. Measured by adding the noise of an empty channel
// to recordings of a strong camera: normal samples of 24.2 dB are pairs of 15.5 dB, 26.1 are 17.1 and 29.7 are 22.1. At 15 dB the
// picture of the pairs still had hardly any dots and more detail than the other one. With the limits for two antennas a signal
// between would change back and forth.
constexpr gs::analog::PairsChoice::Limits kPairsOfOneAntenna = {26.0f, 15.0f};
// Banks that may still be on their way when a setting is changed: one is being recorded, one sent, and the
// USB thread may be a little late. With 10 MS/s that is twice as many.
constexpr uint32_t kBanksUnderWay = 4;
constexpr uint32_t kBanksUnderWayFine = 6;
// Without a field for so long, the last good picture is shown.
constexpr auto kPictureTimeout = std::chrono::milliseconds(500);
// A good picture has at most so much less good lines than the best ones lately. What counts as that falls by the
// second value with every field, so that a signal that stays weak has good pictures too. Real recordings had 0.94
// to 1.00 good lines down to 7 dB, and the last field after the camera was gone 0.10 to 0.92.
constexpr float kGoodLines = 0.03f;
constexpr float kUsualLinesFall = 0.002f;
constexpr auto kStatusPeriod = std::chrono::milliseconds(500);
constexpr auto kLogPeriod = std::chrono::seconds(10);
constexpr auto kStatisticsPeriod = std::chrono::seconds(1);
// The Cortex-A55 of the Radxa ZERO 3 needs 103 % of a core for a picture in colour with one thread. The
// Oculus Go needs 69 %, and its other cores are busy. High detail takes as many threads as the decoder can use.
#ifdef __ANDROID__
constexpr int kThreads = 1;
#else
constexpr int kThreads = 2;
#endif
// Real-time priorities on Linux, below that of the thread that sends the pictures to the display.
constexpr int kEventPriority = 11;
constexpr int kDecodePriority = 10;

//===================================================================================
//===================================================================================
// Whether the platform has the time for pairs of the converters of this chip. They take the third thread of the decoder and nearly
// twice its work. Those of an RTL8822E are of one antenna and take less.
//
// On Android only that is measured, on an Oculus Go.
bool canPair([[maybe_unused]] RealtekIqChip chip)
{
#ifdef __ANDROID__
    return chip == RealtekIqChip::Rtl8822E;
#else
    return true;
#endif
}

//===================================================================================
//===================================================================================
// The IQ receiver measures power relative to its noise floor, without an absolute dBm calibration.
float levelDb(float power)
{
    return 10.0f * std::log10(std::max(power, 1.0f));
}

//===================================================================================
//===================================================================================
// The driver setting for a 20 MHz channel.
SelectedChannel receiverChannel(int channel)
{
    SelectedChannel selected = {};
    selected.Channel = static_cast<uint8_t>(gs::analog::tuneChannel(gs::analog::channels()[static_cast<size_t>(channel)].mhz));
    selected.ChannelWidth = CHANNEL_WIDTH_20;
    return selected;
}

//===================================================================================
//===================================================================================
// Puts the calling thread before the others of the app, like the threads that draw the screen.
// The samples come without a pause: on the Oculus Go with all cores busy, blocks waited up to
// 56 ms for a thread of normal priority.
//
// On Linux the thread gets a real-time priority. On the Radxa ZERO 3 the lines were decoded up to 11 ms late
// without it, now up to 2 ms, and the display has to wait for the latest ones. None of these threads needs a
// whole core.
void raiseThreadPriority([[maybe_unused]] int realtime)
{
#ifndef __ANDROID__
    sched_param parameters = {};
    parameters.sched_priority = realtime;
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &parameters) == 0)
    {
        return;
    }
#endif
    constexpr int kUrgentDisplay = -8;
    if (setpriority(PRIO_PROCESS, 0, kUrgentDisplay) != 0)
    {
        LOGW("Analog: the thread priority cannot be raised");
    }
}

//===================================================================================
//===================================================================================
// Whether more than half of a bank are pairs of the converters.
bool holdsPairs(const uint8_t* bank)
{
    constexpr uint32_t kStep = 128;
    const uint64_t* samples = reinterpret_cast<const uint64_t*>(bank);
    uint32_t pairs = 0;
    for (uint32_t n = 0; n < RealtekIqStream::kBankSamples; n += kStep)
    {
        pairs += gs::analog::PairPhases::isPair(samples[n]) ? 1 : 0;
    }
    return pairs > RealtekIqStream::kBankSamples / kStep / 2;
}

//===================================================================================
//===================================================================================
// Root mean square of the samples of both antennas, from every 128th. Pairs of the converters give what normal samples would have
// at this gain.
std::array<float, 2> measureLevels(const uint8_t* bank)
{
    constexpr uint32_t kStep = 128;
    const uint64_t* samples = reinterpret_cast<const uint64_t*>(bank);
    std::array<int64_t, 2> sums = {};
    if (holdsPairs(bank))
    {
        for (uint32_t n = 0; n < RealtekIqStream::kBankSamples; n += kStep)
        {
            for (int antenna = 0; antenna < 2; antenna++)
            {
                const uint32_t word = static_cast<uint32_t>(samples[n] >> (32 * antenna));
                const int32_t i = static_cast<int8_t>(word);
                const int32_t q = static_cast<int8_t>(word >> 8);
                sums[static_cast<size_t>(antenna)] += i * i + q * q;
            }
        }
        const auto level = [](int64_t sum)
        { return gs::analog::kPairLevel * std::sqrt(static_cast<float>(sum) / static_cast<float>(RealtekIqStream::kBankSamples / kStep)); };
        return {level(sums[0]), level(sums[1])};
    }
    for (uint32_t n = 0; n < RealtekIqStream::kBankSamples; n += kStep)
    {
        for (int antenna = 0; antenna < 2; antenna++)
        {
            const uint32_t word = static_cast<uint32_t>(samples[n] >> (24 * antenna));
            const int64_t i = static_cast<int32_t>(word << 20) >> 20;
            const int64_t q = static_cast<int32_t>(word << 8) >> 20;
            sums[static_cast<size_t>(antenna)] += i * i + q * q;
        }
    }
    constexpr float kCount = static_cast<float>(RealtekIqStream::kBankSamples / kStep);
    return {std::sqrt(static_cast<float>(sums[0]) / kCount), std::sqrt(static_cast<float>(sums[1]) / kCount)};
}

//===================================================================================
//===================================================================================
// Receiver of the search. The sample stream takes 170 ms to change the channel and gives samples of
// only 5 MHz; the recordings of the logic analyzer take 25 ms and show 20 MHz at once.
class RecordingReceiver final : public gs::analog::SearchReceiver
{
public:
    // stopped tells whether the adapter is to be stopped. The stream only sets the radio up.
    RecordingReceiver(IRadio& radio, RealtekIqChip chip, RealtekIqStream& stream, RealtekIqCapture& capture, std::function<bool()> stopped)
        : m_radio(radio), m_stream(stream), m_capture(capture), m_stopped(std::move(stopped))
    {
        m_capture.setChip(chip);
        m_first_gain = m_capture.gainIndex(RealtekIqCapture::Gain::Normal);
        SelectedChannel first = {};
        first.Channel = kFirstChannel;
        first.ChannelWidth = CHANNEL_WIDTH_20;
        m_radio.SetMonitorChannel(first);
        // For one antenna, as that leaves the narrow filter of a 20 MHz channel on at both: the wide one
        // of the stream lets reflections of cameras 15 to 20 MHz away through.
        m_stream.prepareRadio(m_first_gain, 2, 0);
        m_capture.armBoth(RealtekIqCapture::Rate::Mhz20);
    }

    gs::analog::SearchLook look(int mhz, bool whole) override
    {
        // It takes 1 to 5 ms, and the receiver hears normally again within 8 ms.
        constexpr auto kSettle = std::chrono::milliseconds(10);
        m_radio.FastRetune(static_cast<uint8_t>((mhz - 5000) / 5), true);
        std::this_thread::sleep_for(kSettle);
        record(whole);
        // A camera in the same room overloads the receiver at the gain that finds the weak ones: the
        // harmonics fill the whole range, and it seems weak.
        int gain = m_first_gain;
        while (level() > kOverloaded && gain < gs::analog::kMaxGainIndex)
        {
            gain = gs::analog::nextGainIndex(gain, level());
            setGain(gain);
            record(whole);
        }
        if (gain != m_first_gain)
        {
            setGain(m_first_gain);
        }

        // The antenna that shows video, else the one that hears more: that may be something else than
        // the camera.
        gs::analog::SearchLook result;
        float highest = -1.0f;
        for (size_t antenna = 0; antenna < m_samples.size(); antenna++)
        {
            gs::analog::SearchLook heard = gs::analog::searchLevels(m_samples[antenna], whole ? 0 : RealtekIqCapture::kPiece);
            const float top = *std::max_element(heard.levels.begin(), heard.levels.end());
            if (whole)
            {
                constexpr float kRateMhz = 20.0f;
                heard.video = gs::spectrum::detectAnalogVideo(gs::spectrum::demodulateFm(m_samples[antenna], kRateMhz), kRateMhz);
            }
            if (heard.video.found != result.video.found ? heard.video.found : top > highest)
            {
                highest = top;
                result = heard;
            }
        }
        // 1 dB less gain per step.
        result.noise_db += static_cast<float>(gain - m_first_gain);
        return result;
    }

    bool wanted() const override { return !m_stopped(); }

private:
    static constexpr uint8_t kFirstChannel = 165;
    // Half of what the samples reach to.
    static constexpr float kOverloaded = 1000.0f;
    static constexpr int kPieces = 6;

    void setGain(int index)
    {
        m_stream.setGain(0, index);
        m_stream.setGain(1, index);
    }

    void record(bool whole)
    {
        if (!m_capture.record())
        {
            throw std::runtime_error("the logic analyzer does not finish");
        }
        if (whole)
        {
            m_capture.readAll(m_samples);
        }
        else
        {
            m_capture.readPieces(kPieces, m_samples);
        }
    }

    // Root mean square of the samples of the louder antenna.
    float level() const
    {
        float highest = 0.0f;
        for (const std::vector<gs::spectrum::IqSample>& samples : m_samples)
        {
            float sum = 0.0f;
            for (const gs::spectrum::IqSample& sample : samples)
            {
                sum += static_cast<float>(sample.i * sample.i + sample.q * sample.q);
            }
            highest = std::max(highest, std::sqrt(sum / static_cast<float>(std::max<size_t>(samples.size(), 1))));
        }
        return highest;
    }

    IRadio& m_radio;
    RealtekIqStream& m_stream;
    RealtekIqCapture& m_capture;
    std::function<bool()> m_stopped;
    // Finds the weak cameras.
    int m_first_gain = 0;
    RealtekIqCapture::BothAntennas m_samples;
};

} // namespace

//===================================================================================
//===================================================================================
// The control thread uses this part of the object.
AndroidAnalogTransport::~AndroidAnalogTransport()
{
    // Its state outlives this object: Android may destroy the screen of the app and make a new one.
    gs::analog::stopSearch();
    stopUsbAdapter();
    // Before the video, which it may have started.
    gs::analog::sampleRecorder().leaveMode();
    m_recorder->stop();
}

//===================================================================================
//===================================================================================
// Starts the mode with an empty flight OSD.
void AndroidAnalogTransport::activate()
{
    // An analog camera draws its own OSD into the picture; that of the mode before stays away.
    s_flightOSD.clear();
    gs::analog::clearStatistics();
    m_recorder->start();
    gs::analog::sampleRecorder().enterMode();
    AndroidWifiScanTransport::activate();
}

//===================================================================================
//===================================================================================
// Called by the main loop. A playback has the screen for itself, and on the Raspberry Pi 4 it also needs the processor:
// beside the decoder of the high detail it ran at half its speed. No recording needs the pictures: it ends when a playback starts.
void AndroidAnalogTransport::process()
{
    m_video_suspended = s_playbackManager != nullptr && s_playbackManager->status().active;
}

//===================================================================================
//===================================================================================
// Ends the search, the reception and a running recording.
void AndroidAnalogTransport::deactivate()
{
    gs::analog::stopSearch();
    AndroidWifiScanTransport::deactivate();
    gs::analog::sampleRecorder().leaveMode();
    m_recorder->stop();
    // The thread that uses them has ended. The renderer keeps the last one.
    m_picture.reset();
    m_pictures.clear();
    setReception({});
    hidePicture();
}

//===================================================================================
//===================================================================================
// There are no packets.
bool AndroidAnalogTransport::receive(void* /* data */, size_t& /* size */, bool& /* restored_by_fec */)
{
    return false;
}

//===================================================================================
//===================================================================================
// What the user has to do or wait for; empty while receiving.
std::string AndroidAnalogTransport::getTransportMessage() const
{
    if (m_unsuitable_adapter)
    {
        return "Analog needs an RTL8812BU, RTL8822BU or RTL8812EU adapter";
    }
    const std::string message = AndroidWifiScanTransport::getTransportMessage();
    if (message.empty() && gs::analog::highDetail() && gs::analog::highDetailState() == gs::analog::HighDetailState::NoUsb3)
    {
        return "Can not set USB3.0 mode, change Detail to Normal";
    }
    return message;
}

//===================================================================================
//===================================================================================
// Channel, combined video SNR and frame rates. A search has no video sync to measure.
std::vector<gs::imgui::ExternalLinkChip> AndroidAnalogTransport::overlayChips() const
{
    const gs::analog::SearchView search = gs::analog::searchView();
    const int shown = search.running ? search.channel : gs::analog::selectedChannel();
    const gs::analog::Channel& channel = gs::analog::channels()[static_cast<size_t>(shown)];
    const Reception now = reception();
    std::vector<gs::imgui::ExternalLinkChip> chips = {{channel.name + " " + std::to_string(channel.mhz) + " MHz", false}};
    chips.push_back({!search.running && now.snr_db ? "SNR: " + std::to_string(*now.snr_db) + " dB" : "SNR: -", false});
    if (search.running)
    {
        chips.push_back({"Searching", false});
    }
    else if (now.video)
    {
        chips.push_back({std::string(now.pal ? "PAL " : "NTSC ") + std::to_string(std::lround(now.fields_per_second)) + " FPS", false});
        chips.push_back({std::to_string(std::lround(now.shown_per_second)), now.shown_low});
    }
    return chips;
}

//===================================================================================
//===================================================================================
// The shared gauge squares its input. Keep the visible fill linear in the displayed SNR.
float AndroidAnalogTransport::videoQuality() const
{
    constexpr float kFullSnrDb = 40.0f;
    return std::sqrt(std::clamp(reception().snr_db.value_or(0) / kFullSnrDb, 0.0f, 1.0f));
}

//===================================================================================
//===================================================================================
// Publishes the state of the reception to the other threads.
void AndroidAnalogTransport::setReception(const Reception& reception)
{
    const std::lock_guard<std::mutex> lock(m_reception_mutex);
    m_reception = reception;
}

//===================================================================================
//===================================================================================
// The last published state of the reception.
AndroidAnalogTransport::Reception AndroidAnalogTransport::reception() const
{
    const std::lock_guard<std::mutex> lock(m_reception_mutex);
    return m_reception;
}

//===================================================================================
//===================================================================================
// The driver leaves the gain alone, and does not read the chip's temperature or its packets beside the
// stream.
devourer::DeviceConfig AndroidAnalogTransport::deviceConfig() const
{
    devourer::DeviceConfig config = AndroidWifiScanTransport::deviceConfig();
    config.tuning.skip_dig = true;
    config.tuning.thermal_track = false;
    config.tuning.j3_runtime_thread = false;
    return config;
}

//===================================================================================
//===================================================================================
// The thread of the USB events hands the received blocks on: late, and blocks get lost.
void AndroidAnalogTransport::prepareEventThread()
{
#ifndef __ANDROID__
    // The thread is a new one for each adapter.
    m_event_core = {};
#endif
    m_usb_load.follow();
    raiseThreadPriority(kEventPriority);
}

//===================================================================================
//===================================================================================
// Saves processor time without a delay, see there.
void AndroidAnalogTransport::afterEvents()
{
#ifndef __ANDROID__
    m_event_core.set(m_decoder_fills_cores);
#endif
    RealtekIqStream::restBetweenBanks();
}

//===================================================================================
//===================================================================================
// Receives until the adapter is stopped or unplugged.
void AndroidAnalogTransport::controlLoop()
{
    const std::shared_ptr<IRadio> radio = openRadio();
    if (!radio)
    {
        return;
    }
    const std::optional<RealtekIqChip> chip = realtekIqChipNamed(radio->GetAdapterCaps().chip_name);
    m_unsuitable_adapter = !chip;
    if (m_unsuitable_adapter)
    {
        // Stays open: the controller takes a suitable one when it is plugged in.
        while (!controlStopRequested())
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        m_unsuitable_adapter = false;
        return;
    }
    m_noise_level = chip == RealtekIqChip::Rtl8822E ? kNoiseLevel8822e : kNoiseLevel8822b;
    m_can_choose_antennas = chip == RealtekIqChip::Rtl8822E;
    m_gain_index[0] = kFirstGainIndex;
    m_gain_index[1] = kFirstGainIndex;
    m_high_detail_failed = std::exchange(m_returned_to_usb2, false);
    try
    {
        int tuned = gs::analog::selectedChannel();
        radio->InitWrite(receiverChannel(tuned));
        RealtekIqStream stream(usbContext(), usbHandle(), *chip, kBanks);
        // Nothing streams here, so this thread has the chip for itself.
        while (!controlStopRequested())
        {
            if (!gs::analog::highDetail())
            {
                m_high_detail_failed = false;
            }
            if (changeToUsb3(*radio, *chip))
            {
                break;
            }
            if (gs::analog::searchWanted())
            {
                search(*radio, *chip, stream);
                // Its tuning is another one, also for the same channel.
                tuned = -1;
                continue;
            }
            const int channel = gs::analog::selectedChannel();
            if (channel != tuned)
            {
                radio->SetMonitorChannel(receiverChannel(channel));
                tuned = channel;
            }
            m_fine = chooseRate(*chip);
            m_can_pair = canPair(*chip);
            gs::analog::setFinerDetailsPossible(m_can_pair);
            m_pairs_possible = wantsPairs();
            try
            {
                receiveChannel(stream, channel);
            }
            catch (const std::exception& ex)
            {
                if (!m_fine || !realtekAnswers(usbHandle()))
                {
                    throw;
                }
                // Better the normal picture than none.
                LOGW("Analog: the high detail does not work, going on with the normal one: {}", ex.what());
                m_high_detail_failed = true;
            }
        }
    }
    catch (const std::exception& ex)
    {
        m_returned_to_usb2 = returnToUsb2(*chip);
        abandonRadio(*radio, ex.what());
    }
    setReception({});
    gs::analog::setHighDetailState(gs::analog::HighDetailState::Unknown);
}

//===================================================================================
//===================================================================================
// The adapter connects as USB 2 whenever it gets power, also in a USB 3 port. It leaves the bus here and comes back like one
// that was just plugged in, which the controllers of both platforms open again.
bool AndroidAnalogTransport::changeToUsb3(IRadio& radio, RealtekIqChip chip)
{
    if (!gs::analog::highDetail() || m_high_detail_failed || chip != RealtekIqChip::Rtl8822B || realtekUsbSpeed(usbHandle()) != RealtekUsbSpeed::CanSwitch)
    {
        return false;
    }
    LOGI("Analog: the adapter changes to USB 3");
    switchRealtekUsb(usbHandle());
    abandonRadio(radio, "it comes back with another USB speed");
    return true;
}

//===================================================================================
//===================================================================================
// Only for the high detail: without it nobody has asked for USB 3 now, and the adapter may be in use with it since long.
bool AndroidAnalogTransport::returnToUsb2(RealtekIqChip chip)
{
    if (!gs::analog::highDetail() || chip != RealtekIqChip::Rtl8822B)
    {
        return false;
    }
    try
    {
        if (!realtekAnswers(usbHandle()) || realtekUsbSpeed(usbHandle()) != RealtekUsbSpeed::Super)
        {
            return false;
        }
        LOGW("Analog: the adapter does not work with USB 3 and goes back to USB 2");
        switchRealtekUsb(usbHandle(), false);
        return true;
    }
    catch (const std::exception& ex)
    {
        LOGW("Analog: the adapter does not go back to USB 2: {}", ex.what());
        return false;
    }
}

//===================================================================================
//===================================================================================
// 10 MS/s are 80 MB/s, twice of what USB 2 can carry.
bool AndroidAnalogTransport::chooseRate(RealtekIqChip chip)
{
    const bool wanted = gs::analog::highDetail();
    const bool possible = wanted && !m_high_detail_failed && chip == RealtekIqChip::Rtl8822B && realtekUsbSpeed(usbHandle()) == RealtekUsbSpeed::Super;
    gs::analog::setHighDetailState(!wanted ? gs::analog::HighDetailState::Unknown : possible ? gs::analog::HighDetailState::On : gs::analog::HighDetailState::NoUsb3);
    return possible;
}

//===================================================================================
//===================================================================================
// Whether the setting, the adapter and the rate allow pairs of the converters.
bool AndroidAnalogTransport::wantsPairs() const
{
    return m_can_pair && !m_fine && gs::analog::finerDetails();
}

//===================================================================================
//===================================================================================
// Looks for the next camera. The channel found is received after that like one the user has chosen.
void AndroidAnalogTransport::search(IRadio& radio, RealtekIqChip chip, RealtekIqStream& stream)
{
    setReception({});
    const Clock::time_point start = Clock::now();
    RealtekIqCapture capture(usbContext(), usbHandle());
    RecordingReceiver receiver(radio, chip, stream, capture, [this] { return controlStopRequested(); });
    gs::analog::runSearch(receiver);
    // The next full tuning must not find the analyzer still set up.
    capture.release();
    // The next camera may be near after a far one.
    m_gain_index[0] = kFirstGainIndex;
    m_gain_index[1] = kFirstGainIndex;
    LOGI("Analog: the search took {} ms", std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count());
}

//===================================================================================
//===================================================================================
// Receives one channel until another one or another detail is chosen, a search is started or the adapter is to be
// stopped.
void AndroidAnalogTransport::receiveChannel(RealtekIqStream& stream, int channel)
{
    const gs::analog::Channel& info = gs::analog::channels()[static_cast<size_t>(channel)];
    const bool high_detail = gs::analog::highDetail();
    LOGI("Analog: receiving {} {} MHz with {} MS/s", info.name, info.mhz, m_fine ? 10 : 5);
    setReception({});
    for (size_t n = 0; n < m_levels.size(); n++)
    {
        m_levels[n] = Level{0.0f, kNoBank};
        m_measure_from[n] = 0;
    }
    m_first_snr_db = 0.0f;
    m_lines = Lines{};
    // They go on when only the detail has changed or the adapter was unplugged for a moment: that is what they are to show.
    if (channel != m_statistics_channel)
    {
        m_statistics_channel = channel;
        gs::analog::clearStatistics();
    }

    const int rate = m_fine ? kFineRate : kNormalRate;
    // Its threads leave out the core of the interrupts.
    m_decoder_fills_cores = (m_fine || m_pairs_possible) && std::thread::hardware_concurrency() <= AnalogDecoder::kMostThreads + 1;
    stream.prepareRadio(kFirstGainIndex, rate);
    m_antenna_choice = {};
    if (m_pairs.exchange(false))
    {
        for (std::atomic<int>& index : m_gain_index)
        {
            index = std::min(index + gs::analog::kPairsGain, gs::analog::kMaxGainIndex);
        }
    }
    m_pairs_choice = gs::analog::PairsChoice(m_can_choose_antennas ? kPairsOfOneAntenna : gs::analog::PairsChoice::Limits{});
    m_both_antennas = !m_can_choose_antennas;
    if (m_can_choose_antennas)
    {
        stream.useAntennaB(false);
        m_gain_index[1] = m_gain_index[0].load();
    }
    stream.setGain(0, m_gain_index[0]);
    stream.setGain(1, m_gain_index[1]);

    std::atomic<bool> ended = {false};
    // Ends the thread also when the stream throws.
    struct Joined
    {
        ~Joined()
        {
            ended = true;
            thread.join();
        }

        std::atomic<bool>& ended;
        std::thread thread;
    };
    try
    {
        stream.start(RealtekIqStream::Settings::forRate(rate));
        const Joined decoding = {ended, std::thread([&]
                                                    {
                                                        raiseThreadPriority(kDecodePriority);
#ifndef __ANDROID__
                                                        if (!gs::avoidInterruptCore())
                                                        {
                                                            LOGW("Analog: the decoder stays on the core of the interrupts");
                                                        }
#endif
                                                        decode(stream, channel, ended);
                                                    })};
        Clock::time_point next_gain = Clock::now() + kGainPeriod;
        Clock::time_point last_pairs = Clock::now();
        uint32_t seen = 0;
        Clock::time_point seen_time = Clock::now();
        while (!controlStopRequested() && !gs::analog::searchWanted() && gs::analog::selectedChannel() == channel && gs::analog::highDetail() == high_detail &&
               wantsPairs() == m_pairs_possible)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            stream.check();
            const Clock::time_point now = Clock::now();
            if (const uint32_t banks = stream.banks(); banks != seen)
            {
                seen = banks;
                seen_time = now;
            }
            else if (now - seen_time > std::chrono::seconds(1))
            {
                throw std::runtime_error("the samples stopped");
            }
            if (now >= next_gain)
            {
                followLevels(stream);
                next_gain = now + kGainPeriod;
            }
            if (m_pairs_possible && now - last_pairs >= kPairsPeriod)
            {
                followPairs(stream, std::chrono::duration<float>(now - last_pairs).count());
                last_pairs = now;
            }
        }
    }
    catch (const std::exception&)
    {
        // One failed transfer does not mean that the adapter is gone.
        try
        {
            stream.stop();
        }
        catch (const std::exception& ex)
        {
            LOGW("Analog: the program in the adapter could not be ended: {}", ex.what());
        }
        throw;
    }
    stream.stop();
}

//===================================================================================
//===================================================================================
// Sets the gain of each antenna by what it received since the last time.
void AndroidAnalogTransport::followLevels(RealtekIqStream& stream)
{
    if (const std::optional<float> level = measuredLevel(0); m_can_choose_antennas && level)
    {
        followAntennaChoice(stream, *level);
    }
    for (size_t antenna = 0; antenna < 2; antenna++)
    {
        const int before = m_gain_index[antenna];
        int index = before;
        if (antenna == 1 && !m_both_antennas)
        {
            // Both levels are of antenna A and its gain. Antenna B gets the same one, so that it starts near
            // its own when it is needed.
            index = m_gain_index[0];
        }
        else if (const std::optional<float> level = measuredLevel(antenna); level && *level > 0.0f)
        {
            index = gs::analog::nextGainIndex(before, *level, m_pairs ? gs::analog::kPairsLevel : gs::analog::kNormalLevel);
        }
        if (index != before)
        {
            setGain(stream, antenna, index);
        }
    }
}

//===================================================================================
//===================================================================================
// Changes between antenna A twice and both antennas. A level of zero is one too: a dead antenna.
void AndroidAnalogTransport::followAntennaChoice(RealtekIqStream& stream, float level)
{
    const float snr_db = m_first_snr_db;
    const bool both = m_antenna_choice.update(gs::analog::signalPower(m_gain_index[0], level, m_noise_level), reception().video, snr_db);
    if (both == m_both_antennas)
    {
        return;
    }
    LOGI("Analog: {}, antenna A has level {:.0f} at gain {:#x} and {:.0f} dB", both ? "both antennas" : "antenna A only", level, m_gain_index[0].load(), snr_db);
    // The gain of antenna B stays until its own level is known, the one so far was of antenna A.
    m_measure_from[1] = kNoBank;
    if (both && m_pairs)
    {
        // They would go on with antenna A only.
        changePairs(stream, false);
    }
    stream.useAntennaB(both);
    m_both_antennas = both;
    measureAgain(stream, 1);
}

//===================================================================================
//===================================================================================
// Pairs of the converters show finer detail, normal samples stand a weaker signal. The adapter changes from one sample to the next
// and the decoder sees it by itself, so nothing has to stop for it.
//
// A recording of the raw samples has room for the 48 bits of normal ones only. The RTL8822E has pairs of antenna A only: none
// while that is too weak and both are in use.
void AndroidAnalogTransport::followPairs(RealtekIqStream& stream, float seconds)
{
    const Lines lines = m_lines;
    const bool pairs = m_pairs_choice.update(seconds, lines.video, lines.snr_db, lines.of_pairs) && !gs::analog::sampleRecorder().isRecording() &&
                       !(m_can_choose_antennas && m_both_antennas);
    if (pairs != m_pairs)
    {
        changePairs(stream, pairs);
    }
}

//===================================================================================
//===================================================================================
// Changes the kind of the samples and the gain that suits it.
void AndroidAnalogTransport::changePairs(RealtekIqStream& stream, bool pairs)
{
    LOGI("Analog: {}, {:.1f} dB, gain {:#x}/{:#x}", pairs ? "pairs of the converters" : "normal samples", m_lines.load().snr_db, m_gain_index[0].load(), m_gain_index[1].load());
    // A change of the gain takes 0.6 ms. The normal samples have room for that of the pairs, but pairs with that of the normal
    // samples would have few bits. So the higher gain comes first and goes last.
    if (!pairs)
    {
        stream.usePairs(false);
    }
    m_pairs = pairs;
    for (size_t antenna = 0; antenna < m_gain_index.size(); antenna++)
    {
        const int change = pairs ? -gs::analog::kPairsGain : gs::analog::kPairsGain;
        setGain(stream, antenna, std::clamp(m_gain_index[antenna] + change, gs::analog::kMinGainIndex, gs::analog::kMaxGainIndex));
    }
    if (pairs)
    {
        stream.usePairs(true);
    }
    for (size_t antenna = 0; antenna < m_gain_index.size(); antenna++)
    {
        measureAgain(stream, antenna);
    }
}

//===================================================================================
//===================================================================================
// Changes the gain of an antenna.
void AndroidAnalogTransport::setGain(RealtekIqStream& stream, size_t antenna, int index)
{
    m_measure_from[antenna] = kNoBank;
    stream.setGain(static_cast<int>(antenna), index);
    m_gain_index[antenna] = index;
    measureAgain(stream, antenna);
}

//===================================================================================
//===================================================================================
// Lets the level of an antenna be measured from the first bank on that has its new settings.
void AndroidAnalogTransport::measureAgain(const RealtekIqStream& stream, size_t antenna)
{
    m_measure_from[antenna] = stream.banks() + (m_fine ? kBanksUnderWayFine : kBanksUnderWay);
}

//===================================================================================
//===================================================================================
// The level that belongs to the present settings.
std::optional<float> AndroidAnalogTransport::measuredLevel(size_t antenna) const
{
    const Level level = m_levels[antenna];
    return level.from != kNoBank && level.from == m_measure_from[antenna] ? std::optional<float>(level.level) : std::nullopt;
}

//===================================================================================
//===================================================================================
// All but the first part are the values of the counters when the second began.
struct AndroidAnalogTransport::SecondCounts
{
    uint32_t lost = 0;
    uint32_t skipped = 0;
    // Time that the adapter needed to send the banks, in microseconds.
    int64_t sending_us = 0;
    int32_t longest_sending_us = 0;
    uint32_t decoded_banks = 0;
    std::array<float, 2> powers = {};
    std::array<uint32_t, 2> power_banks = {};

    Clock::time_point start;
    uint32_t banks = 0;
    uint32_t repaired = 0;
    uint32_t fields = 0;
    uint32_t shown = 0;
    AnalogDecoder::Stats decoder;
};

//===================================================================================
//===================================================================================
// Ends a second for the Statistics overlay and begins the next one. On the decoding thread.
void AndroidAnalogTransport::addStatistics(SecondCounts& counts, const RealtekIqStream& stream, const AnalogDecoder& decoder, uint32_t fields, Clock::time_point now)
{
    const auto seconds = static_cast<float>(std::chrono::duration<double>(now - counts.start).count());
    const AnalogDecoder::Stats stats = decoder.stats();
    SecondCounts next;
    next.start = now;
    next.banks = stream.banks();
    next.repaired = stream.repairedSamples();
    next.fields = fields;
    next.shown = gs::latency::shownFrames();
    next.decoder = stats;

    gs::analog::StatisticsSecond second;
    second.measured = true;
    second.samples_needed = m_fine ? 10.0f : 5.0f;
    second.samples_received = static_cast<float>(next.banks - counts.banks) * RealtekIqStream::kBankSamples / seconds * 1e-6f;
    const float bank_us = RealtekIqStream::kBankSamples / second.samples_needed;
    second.usb_busy = static_cast<float>(counts.sending_us) / (bank_us * static_cast<float>(std::max(counts.decoded_banks, 1u)));
    second.usb_busy_longest = static_cast<float>(counts.longest_sending_us) / bank_us;
    second.lost_blocks = counts.lost;
    second.skipped_blocks = counts.skipped;
    const float lost_samples = static_cast<float>(counts.lost + counts.skipped) * RealtekIqStream::kBankSamples + static_cast<float>(next.repaired - counts.repaired);
    second.lost_share = std::min(lost_samples / (second.samples_needed * 1e6f * seconds), 1.0f);

    // Both are exactly zero without a signal.
    const bool video = stats.snr_db != 0.0f;
    // With antenna A only, the values of the other one are of antenna A too.
    for (size_t antenna = 0; antenna < (m_both_antennas ? 2u : 1u); antenna++)
    {
        second.gain_db[antenna] = gs::analog::kMaxGainIndex - m_gain_index[antenna];
        if (counts.power_banks[antenna] > 0)
        {
            const float power = counts.powers[antenna] / static_cast<float>(counts.power_banks[antenna]);
            second.level_db[antenna] = levelDb(power);
        }
        if (video)
        {
            second.antenna_snr_db[antenna] = stats.antenna_snr_db[antenna];
        }
    }
    second.pairs = m_pairs;
    second.locked = stats.locked;
    second.snow = stats.snow;
    if (video)
    {
        second.snr_db = stats.snr_db;
    }
    second.good_lines = static_cast<float>(stats.good_lines - counts.decoder.good_lines) / static_cast<float>(std::max(stats.lines - counts.decoder.lines, 1u));
    // The first time is no loss.
    second.relocks = stats.acquisitions - std::max(counts.decoder.acquisitions, std::min(stats.acquisitions, 1u));
    second.sync_mhz = stats.sync_depth_mhz;
    second.burst_mhz = stats.burst_mhz;
    second.burst_snr = stats.burst_snr;
    second.colour = stats.colour;

    second.pal = stats.pal;
    second.fields = static_cast<float>(next.fields - counts.fields) / seconds;
    second.shown = static_cast<float>(next.shown - counts.shown) / seconds;
    second.usb_load = m_usb_load.take(now);
    second.decoder_load = m_decoder_load.take(now);
    for (size_t n = 0; n < m_drawing_loads.size(); n++)
    {
        second.drawing_loads[n] = m_drawing_loads[n].take(now);
    }
    second.decoded_ms = m_decoding_time.take();
    second.displayed_ms = gs::latency::takeReceivedToDisplay();
    gs::analog::addStatistics(second);
    counts = next;
}

//===================================================================================
//===================================================================================
// Decodes the samples as they come, on its own thread. The decoder may have more of them, the last of which then shows the
// fields.
void AndroidAnalogTransport::decode(RealtekIqStream& stream, int channel, const std::atomic<bool>& ended)
{
    m_stream_run++;
    std::atomic<uint32_t> fields = {0};
    std::atomic<Clock::time_point> last_field = {Clock::now()};
    std::atomic<bool> snow = {false};
    m_last_field_time = -1.0;
    m_usual_lines = 0.0f;
    uint32_t expected_sequence = 0;
    // When the banks came, by their sequence number. The thread that shows the fields reads those of the last few milliseconds only.
    std::array<Clock::time_point, kBanks> arrivals = {};
    const uint32_t bank_time = RealtekIqStream::kBankSamples / (m_fine ? 2 : 1);
    AnalogDecoder decoder([&](const AnalogDecoder::Field& field)
    {
        // Snow is shown, but it is nothing received.
        fields += field.snow ? 0 : 1;
        snow = field.snow;
        last_field = Clock::now();
        showField(field, static_cast<double>(field.sample) / 5e6, arrivals[field.sample / bank_time % kBanks]);
    }, m_fine || m_pairs_possible ? AnalogDecoder::kMostThreads : kThreads, [this](const AnalogDecoder::Field& field, int from, int to) { showRows(field, from, to); },
    m_fine ? AnalogDecoder::Rate::Fine : m_pairs_possible ? AnalogDecoder::Rate::Paired : AnalogDecoder::Rate::Normal);
    decoder.setColour(true);
    const std::vector<std::thread::native_handle_type> helpers = decoder.threads();

    uint32_t next = 0;
    uint32_t lost = 0;
    double longest_delay_ms = 0.0;
    gs::PictureRate field_rate;
    gs::PictureRate shown_rate;
    gs::LowRateAlarm shown_alarm;
    Clock::time_point status_time = Clock::now();
    uint32_t status_fields = 0;
    uint32_t status_shown = gs::latency::shownFrames();
    Clock::time_point log_time = status_time;
    uint32_t log_shown = status_shown;
    // The shown number of the status line since the last log line: its lowest value, and the seconds it was red.
    std::optional<float> log_lowest_shown;
    double log_red_seconds = 0.0;
    AnalogDecoder::Stats log_start;
    uint32_t log_fields = 0;
    uint32_t log_lost = 0;
    uint32_t log_repaired = 0;
    // Samples that were not decoded, during a playback.
    uint64_t left_out = 0;
    SecondCounts second;
    second.start = status_time;
    second.shown = status_shown;
    m_decoder_load.follow();
    for (size_t n = 0; n < m_drawing_loads.size(); n++)
    {
        // Those of the last decoder have ended.
        m_drawing_loads[n].forget();
        if (n < helpers.size())
        {
            m_drawing_loads[n].follow(helpers[n]);
        }
        m_drawing_loads[n].take(second.start);
    }
    for (gs::analog::ThreadLoad* load : {&m_usb_load, &m_decoder_load})
    {
        load->take(second.start);
    }
    m_decoding_time.take();
    gs::latency::takeReceivedToDisplay();
    while (!ended)
    {
        // Also while no samples come: a stream that stands still must not leave the last numbers on the screen.
        const Clock::time_point loop_time = Clock::now();
        if (loop_time - status_time >= kStatusPeriod)
        {
            const double seconds = std::chrono::duration<double>(loop_time - status_time).count();
            const uint32_t fields_now = fields;
            const uint32_t shown_now = gs::latency::shownFrames();
            const AnalogDecoder::Stats stats = decoder.stats();
            Reception result;
            result.video = fields_now != status_fields;
            result.pal = stats.pal;
            result.fields_per_second = field_rate.update(fields_now - status_fields, seconds);
            result.shown_per_second = shown_rate.update(shown_now - status_shown, seconds);
            if (!result.video)
            {
                shown_alarm = {};
            }
            else
            {
                result.shown_low = shown_alarm.update(result.shown_per_second, result.pal ? 50.0f : 60.0f, seconds);
                log_lowest_shown = std::min(log_lowest_shown.value_or(result.shown_per_second), result.shown_per_second);
                log_red_seconds += result.shown_low ? seconds : 0.0;
                // The decoder reports zero while sync is lost or held. Round once so small
                // fluctuations don't redraw the gauge while the label stays unchanged.
                if (stats.snr_db != 0.0f)
                {
                    result.snr_db = std::lround(stats.snr_db);
                }
            }
            m_first_snr_db = result.video ? stats.antenna_snr_db[0] : 0.0f;
            setReception(result);
            gs::analog::setPictureNoise(stats.picture_noise);
            status_fields = fields_now;
            status_shown = shown_now;
            status_time = loop_time;
        }
        if (loop_time - second.start >= kStatisticsPeriod)
        {
            addStatistics(second, stream, decoder, fields, loop_time);
        }
        if (loop_time - log_time >= kLogPeriod)
        {
            const double seconds = std::chrono::duration<double>(loop_time - log_time).count();
            const uint32_t fields_now = fields;
            const uint32_t shown_now = gs::latency::shownFrames();
            const AnalogDecoder::Stats stats = decoder.stats();
            const uint32_t lines = stats.lines - log_start.lines;
            LOGI("Analog: {:.2f} fields/s, {:.2f} shown (lowest {:.0f}, red for {:.1f} s), {} of {} lines bad, SNR {:.0f} dB ({:.0f}/{:.0f}), colour {:.0f}% ({:.1f}), found {} times, {} blocks lost, {} samples replaced, delay up to {:.0f} ms, level {:.0f}/{:.0f}, gain {:#x}/{:#x}, {}{}",
                 (fields_now - log_fields) / seconds, (shown_now - log_shown) / seconds, log_lowest_shown.value_or(0.0f), log_red_seconds, lines - (stats.good_lines - log_start.good_lines), lines, stats.snr_db, stats.antenna_snr_db[0],
                 stats.antenna_snr_db[1], 100 * stats.colour, stats.burst_snr,
                 stats.acquisitions - log_start.acquisitions, lost - log_lost, stream.repairedSamples() - log_repaired, longest_delay_ms, m_levels[0].load().level, m_levels[1].load().level, m_gain_index[0].load(),
                 m_gain_index[1].load(), m_both_antennas ? "both antennas" : "antenna A only", m_pairs ? ", pairs" : "");
            log_start = stats;
            log_fields = fields_now;
            log_shown = shown_now;
            log_lowest_shown.reset();
            log_red_seconds = 0.0;
            log_time = loop_time;
            log_lost = lost;
            log_repaired = stream.repairedSamples();
            longest_delay_ms = 0.0;
        }

        const uint32_t have = stream.banks();
        if (next >= have)
        {
            stream.waitForMore(next);
            continue;
        }
        uint32_t skipped = 0;
        if (have - next >= (m_fine ? kMostBehindFine : kMostBehind))
        {
            // Too far behind: the oldest banks are being overwritten soon. The packets go straight into them, so there has to
            // be time left to finish the one that is read: 50 ms.
            skipped = have - 1 - next;
            next = have - 1;
        }
        const RealtekIqStream::Report& report = stream.report(next);
        const uint32_t sequence = report.sequence;
        arrivals[sequence % kBanks] = stream.arrival(next);
        const auto sending_us = std::max(static_cast<int32_t>(report.last_packet_us - report.due_us), 0);
        second.sending_us += sending_us;
        second.longest_sending_us = std::max(second.longest_sending_us, sending_us);
        second.decoded_banks++;
        if (sequence != expected_sequence)
        {
            lost += sequence - expected_sequence;
            second.lost += sequence - expected_sequence - skipped;
            second.skipped += skipped;
            decoder.skip(static_cast<uint64_t>(sequence - expected_sequence) * RealtekIqStream::kBankSamples);
        }
        expected_sequence = sequence + 1;

        const uint8_t* bank = stream.bank(next);
        // The first blocks after its start may still be of pairs, which do not fit into it.
        if (!m_pairs_possible || !holdsPairs(bank))
        {
            gs::analog::sampleRecorder().add({bank, stream.arrival(next), m_stream_run, sequence, gs::analog::channels()[static_cast<size_t>(channel)].mhz,
                                          {m_gain_index[0], m_gain_index[1]}, m_both_antennas, m_can_choose_antennas, m_fine ? 10000000u : 5000000u});
        }
        const std::array<float, 2> levels = measureLevels(bank);
        for (size_t n = 0; n < levels.size(); n++)
        {
            const uint32_t from = m_measure_from[n];
            if (next < from)
            {
                // Recorded with other settings.
                continue;
            }
            const Level before = m_levels[n];
            m_levels[n] = Level{before.from == from ? before.level + (levels[n] - before.level) * 0.1f : levels[n], from};
            const float power = gs::analog::signalPower(m_gain_index[n], levels[n], m_noise_level);
            second.powers[n] += power;
            second.power_banks[n]++;
        }
        if (m_video_suspended)
        {
            left_out += RealtekIqStream::kBankSamples;
            // Nothing is missing.
            last_field = Clock::now();
        }
        else
        {
            if (left_out > 0)
            {
                decoder.skip(std::exchange(left_out, 0));
            }
            // The pictures of pairs are larger, and a recording needs one size.
            decoder.keepLarge(s_recordingsStorage != nullptr && s_recordingsStorage->runningRecording() != 0);
            decoder.push(reinterpret_cast<const uint64_t*>(bank), RealtekIqStream::kBankSamples);
        }
        if (m_pairs_possible)
        {
            const AnalogDecoder::Stats stats = decoder.stats();
            m_lines = Lines{stats.snr_db, !m_video_suspended && stats.locked && stats.snr_db != 0.0f, stats.pairs};
        }
        const Clock::time_point now = Clock::now();
        longest_delay_ms = std::max(longest_delay_ms, std::chrono::duration<double, std::milli>(now - stream.arrival(next)).count());
        next++;

        // The snow ends when the decoder gives the signal up, after three seconds.
        if (now - last_field.load() > kPictureTimeout || (snow && !decoder.stats().locked))
        {
            snow = false;
            // A field may still be on its way to the screen.
            decoder.finish();
            showGoodPicture();
        }
    }
    decoder.finish();
    showGoodPicture();
}

//===================================================================================
//===================================================================================
// Finds memory for the next picture. The renderer and the recorder keep some for a while, the others are used again. After
// a recorder was busy, many are left over; they are freed one by one.
void AndroidAnalogTransport::beginPicture(const AnalogDecoder::Field& field)
{
    constexpr int kMostUnused = 8;
    m_picture.reset();
    int unused = 0;
    for (size_t i = 0; i < m_pictures.size(); i++)
    {
        if (m_pictures[i].use_count() != 1)
        {
            continue;
        }
        if (!m_picture)
        {
            std::atomic_thread_fence(std::memory_order_acquire);
            m_picture = m_pictures[i];
        }
        else if (++unused > kMostUnused)
        {
            m_pictures.erase(m_pictures.begin() + static_cast<std::ptrdiff_t>(i));
            break;
        }
    }
    if (!m_picture)
    {
        m_picture = std::make_shared<std::vector<uint8_t>>();
        m_pictures.push_back(m_picture);
    }
    const bool wide = gs::analog::widePicture();
    m_picture_squeezed = wide && m_stretched_by_display && m_stretched_by_display();
    m_picture_width = wide && !m_picture_squeezed ? gs::analog::wideWidth(field.height) : field.width;
    m_picture_planes = gs::analog::hasPlanes(field) && m_picture_width == field.width && m_plane_sinks.wanted && m_plane_sinks.wanted();
    if (m_picture_planes)
    {
        m_picture->resize(gs::planesSize(field.width, field.height));
        return;
    }
    m_picture->resize(static_cast<size_t>(4 * m_picture_width * field.height));
    m_narrow_picture.resize(static_cast<size_t>(4 * field.width * field.height));
}

//===================================================================================
//===================================================================================
// Draws the rows of a field that are ready.
void AndroidAnalogTransport::showRows(const AnalogDecoder::Field& field, int from, int to)
{
    if (!m_frame_sink)
    {
        return;
    }
    if (from == 0)
    {
        beginPicture(field);
    }
    if (m_picture_planes)
    {
        gs::analog::drawPlanes(field, m_picture->data(), from, to);
        m_plane_sinks.rows(m_picture, m_picture_width, field.height, to);
        return;
    }
    if (m_picture_width != field.width)
    {
        gs::analog::drawField(field, m_narrow_picture.data(), from, to);
        gs::analog::widenPicture(m_narrow_picture.data(), field.width, field.height, m_picture->data(), from, to);
    }
    else
    {
        gs::analog::drawField(field, m_picture->data(), from, to);
    }
    if (m_row_sink)
    {
        m_row_sink(m_picture, m_picture_width, field.height, to);
    }
}

//===================================================================================
//===================================================================================
// Passes a complete picture on. All its rows are drawn.
void AndroidAnalogTransport::showField(const AnalogDecoder::Field& field, double time, Clock::time_point received)
{
    if (!m_frame_sink)
    {
        return;
    }
    {
        const std::lock_guard<std::mutex> lock(m_last_good_mutex);
        m_on_screen = m_picture.get();
        // Seconds of snow would make it count as usual.
        if (!field.snow)
        {
            m_usual_lines = std::max(field.good_lines, m_usual_lines - kUsualLinesFall);
        }
        if (!field.snow && field.good_lines >= m_usual_lines - kGoodLines)
        {
            m_last_good = Shown{m_picture, m_picture_width, field.height, m_picture_planes};
            // Only a good picture is sure about the TV standard.
            gs::display::setCameraRate(field.pal ? 50.0 : 60.0 / 1.001);
        }
    }
    m_picture_shown = true;
    gs::analog::setPictureStalled(false);
    const uint32_t number = ++m_picture_number;
    m_decoding_time.add(Clock::now() - received);
    gs::latency::markReceived(number, received);
    (m_picture_planes ? m_plane_sinks.frame : m_frame_sink)(m_picture, m_picture_width, field.height, number);

    const gs::FrameRate fps = field.pal ? gs::kPalFields : gs::kNtscFields;
    const long steps = m_last_field_time >= 0.0 ? std::lround((time - m_last_field_time) * fps.perSecond()) : 1;
    m_recorded_number += static_cast<uint32_t>(std::max(steps, 1L));
    m_last_field_time = time;
    if (m_pairs_possible && !gs::analog::hasPlanes(field))
    {
        // From before the decoder has noticed that a recording runs.
        return;
    }
    m_recorder->add({m_picture, m_picture_width, field.height, m_picture_squeezed, m_picture_planes}, fps, m_recorded_number);
}

//===================================================================================
//===================================================================================
// Nothing is received any more: shows the last good picture if another one is on the screen.
void AndroidAnalogTransport::showGoodPicture()
{
    gs::analog::setPictureStalled(m_picture_shown);
    {
        const std::lock_guard<std::mutex> lock(m_last_good_mutex);
        if (m_on_screen == m_last_good.pixels.get())
        {
            return;
        }
    }
    showLastPicture();
}

//===================================================================================
//===================================================================================
// Also called on the thread of the user interface, after a playback.
bool AndroidAnalogTransport::showLastPicture()
{
    Shown last;
    {
        const std::lock_guard<std::mutex> lock(m_last_good_mutex);
        last = m_last_good;
        m_on_screen = last.pixels.get();
    }
    if (!last.pixels || !m_frame_sink)
    {
        return false;
    }
    m_picture_shown = true;
    (last.planes ? m_plane_sinks.frame : m_frame_sink)(last.pixels, last.width, last.height, ++m_picture_number);
    return true;
}

//===================================================================================
//===================================================================================
// Takes the last picture from the screen: the mode is left.
void AndroidAnalogTransport::hidePicture()
{
    {
        const std::lock_guard<std::mutex> lock(m_last_good_mutex);
        m_last_good = {};
        m_on_screen = nullptr;
    }
    if (m_picture_shown && m_frame_sink)
    {
        m_frame_sink(nullptr, 0, 0, ++m_picture_number);
    }
    m_picture_shown = false;
    gs::analog::setPictureStalled(false);
}
