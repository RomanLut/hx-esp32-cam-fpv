#include "android_analog_transport.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <exception>
#include <functional>
#include <stdexcept>
#include <thread>
#include <utility>

#include <sys/resource.h>

#include "Log.h"
#include "flight_osd.h"
#include "gs_analog_radio.h"
#include "gs_analog_search.h"
#include "gs_spectrum_dsp.h"
#include "realtek_iq_capture.h"
#include "realtek_iq_stream.h"

namespace
{

using gs::analog::AnalogDecoder;

// 210 ms of samples, for a thread that is late.
constexpr uint32_t kBanks = 128;
constexpr double kBankSeconds = RealtekIqStream::kBankSamples / 5e6;
// Gain that suits a camera in the same room; the levels correct it within half a second.
constexpr int kFirstGainIndex = 0x38;
constexpr auto kGainPeriod = std::chrono::milliseconds(100);
// The picture of a camera that was switched off goes away after this.
constexpr auto kPictureTimeout = std::chrono::milliseconds(500);
constexpr uint32_t kStatusBanks = 305;                // half a second
constexpr uint32_t kLogBanks = 20 * kStatusBanks;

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
void raiseThreadPriority()
{
    constexpr int kUrgentDisplay = -8;
    if (setpriority(PRIO_PROCESS, 0, kUrgentDisplay) != 0)
    {
        LOGW("Analog: the thread priority cannot be raised");
    }
}

//===================================================================================
//===================================================================================
// Root mean square of the samples of both antennas, from every 128th.
std::array<float, 2> measureLevels(const uint8_t* bank)
{
    constexpr uint32_t kStep = 128;
    const uint64_t* samples = reinterpret_cast<const uint64_t*>(bank);
    std::array<int64_t, 2> sums = {};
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
    RecordingReceiver(IRadio& radio, RealtekIqStream& stream, RealtekIqCapture& capture, std::function<bool()> stopped)
        : m_radio(radio), m_stream(stream), m_capture(capture), m_stopped(std::move(stopped))
    {
        SelectedChannel first = {};
        first.Channel = kFirstChannel;
        first.ChannelWidth = CHANNEL_WIDTH_20;
        m_radio.SetMonitorChannel(first);
        // For one antenna, as that leaves the narrow filter of a 20 MHz channel on at both: the wide one
        // of the stream lets reflections of cameras 15 to 20 MHz away through.
        m_stream.prepareRadio(kGainIndex, 2, 0);
        m_capture.setChip(RealtekIqCapture::Chip::Rtl8822B);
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
        int gain = kGainIndex;
        while (level() > kOverloaded && gain < gs::analog::kMaxGainIndex)
        {
            gain = gs::analog::nextGainIndex(gain, level());
            setGain(gain);
            record(whole);
        }
        if (gain != kGainIndex)
        {
            setGain(kGainIndex);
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
        result.noise_db += static_cast<float>(gain - kGainIndex);
        return result;
    }

    bool wanted() const override { return !m_stopped(); }

private:
    static constexpr uint8_t kFirstChannel = 165;
    // As RealtekIqCapture::Gain::Normal.
    static constexpr int kGainIndex = 0x20;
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
    m_recorder.stop();
}

//===================================================================================
//===================================================================================
// Starts the mode with an empty flight OSD.
void AndroidAnalogTransport::activate()
{
    // An analog camera draws its own OSD into the picture; that of the mode before stays away.
    s_flightOSD.clear();
    m_recorder.start();
    AndroidWifiScanTransport::activate();
}

//===================================================================================
//===================================================================================
// Ends the search, the reception and a running recording.
void AndroidAnalogTransport::deactivate()
{
    gs::analog::stopSearch();
    AndroidWifiScanTransport::deactivate();
    m_recorder.stop();
    setReception({});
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
        return "Analog needs an RTL8812BU or RTL8822BU adapter";
    }
    return AndroidWifiScanTransport::getTransportMessage();
}

//===================================================================================
//===================================================================================
// Channel, and what is received there. During a search, the channel it is at.
std::vector<gs::imgui::ExternalLinkChip> AndroidAnalogTransport::overlayChips() const
{
    const gs::analog::SearchView search = gs::analog::searchView();
    const int shown = search.running ? search.channel : gs::analog::selectedChannel();
    const gs::analog::Channel& channel = gs::analog::channels()[static_cast<size_t>(shown)];
    const Reception now = reception();
    std::vector<gs::imgui::ExternalLinkChip> chips = {{channel.name + " " + std::to_string(channel.mhz) + " MHz", false}};
    if (search.running)
    {
        chips.push_back({"Searching", false});
    }
    else if (now.video)
    {
        chips.push_back({std::string(now.pal ? "PAL " : "NTSC ") + std::to_string(std::lround(now.fields_per_second)) + " FPS", false});
    }
    else
    {
        chips.push_back({"No video", true});
    }
    return chips;
}

//===================================================================================
//===================================================================================
// Strength of the signal, for the bar in the corner. It falls long before the picture gets worse, which
// the share of good lines does not. The bar shows the square of its value.
float AndroidAnalogTransport::videoQuality() const
{
    return std::sqrt(reception().strength);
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
// The driver leaves the gain alone and does not read the chip's temperature beside the stream.
devourer::DeviceConfig AndroidAnalogTransport::deviceConfig() const
{
    devourer::DeviceConfig config = AndroidWifiScanTransport::deviceConfig();
    config.tuning.skip_dig = true;
    config.tuning.thermal_track = false;
    return config;
}

//===================================================================================
//===================================================================================
// The thread of the USB events hands the received blocks on: late, and blocks get lost.
void AndroidAnalogTransport::prepareEventThread()
{
    raiseThreadPriority();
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
    m_unsuitable_adapter = RealtekIqCapture::chipNamed(radio->GetAdapterCaps().chip_name) != RealtekIqCapture::Chip::Rtl8822B;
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
    m_gain_index[0] = kFirstGainIndex;
    m_gain_index[1] = kFirstGainIndex;
    try
    {
        int tuned = gs::analog::selectedChannel();
        radio->InitWrite(receiverChannel(tuned));
        RealtekIqStream stream(usbContext(), usbHandle(), kBanks);
        while (!controlStopRequested())
        {
            if (gs::analog::searchWanted())
            {
                search(*radio, stream);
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
            receiveChannel(stream, channel);
        }
    }
    catch (const std::exception& ex)
    {
        abandonRadio(*radio, ex.what());
    }
    hidePicture();
    setReception({});
}

//===================================================================================
//===================================================================================
// Looks for the next camera. The channel found is received after that like one the user has chosen.
void AndroidAnalogTransport::search(IRadio& radio, RealtekIqStream& stream)
{
    hidePicture();
    setReception({});
    const Clock::time_point start = Clock::now();
    RealtekIqCapture capture(usbContext(), usbHandle());
    RecordingReceiver receiver(radio, stream, capture, [this] { return controlStopRequested(); });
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
// Receives one channel until another one is chosen, a search is started or the adapter is to be
// stopped.
void AndroidAnalogTransport::receiveChannel(RealtekIqStream& stream, int channel)
{
    const gs::analog::Channel& info = gs::analog::channels()[static_cast<size_t>(channel)];
    LOGI("Analog: receiving {} {} MHz", info.name, info.mhz);
    // What is on the screen is from another channel.
    hidePicture();
    setReception({});
    m_levels[0] = 0.0f;
    m_levels[1] = 0.0f;

    stream.prepareRadio(kFirstGainIndex);
    stream.setGain(0, m_gain_index[0]);
    stream.setGain(1, m_gain_index[1]);
    stream.start({});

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
    {
        const Joined decoding = {ended, std::thread([&]
                                                    {
                                                        raiseThreadPriority();
                                                        decode(stream, ended);
                                                    })};
        Clock::time_point next_gain = Clock::now() + kGainPeriod;
        uint32_t seen = 0;
        Clock::time_point seen_time = Clock::now();
        while (!controlStopRequested() && !gs::analog::searchWanted() && gs::analog::selectedChannel() == channel)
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
        }
    }
    stream.stop();
}

//===================================================================================
//===================================================================================
// Sets the gain of each antenna by what it received since the last time.
void AndroidAnalogTransport::followLevels(RealtekIqStream& stream)
{
    for (int antenna = 0; antenna < 2; antenna++)
    {
        const size_t n = static_cast<size_t>(antenna);
        const float level = m_levels[n];
        const int before = m_gain_index[n];
        const int index = level > 0.0f ? gs::analog::nextGainIndex(before, level) : before;
        if (index != before)
        {
            stream.setGain(antenna, index);
            m_gain_index[n] = index;
        }
    }
}

//===================================================================================
//===================================================================================
// Decodes the samples as they come, on its own thread.
void AndroidAnalogTransport::decode(RealtekIqStream& stream, const std::atomic<bool>& ended)
{
    uint32_t fields = 0;
    Clock::time_point last_field = Clock::now();
    m_last_field_time = -1.0;
    uint32_t expected_sequence = 0;
    AnalogDecoder decoder([&](const AnalogDecoder::Field& field)
    {
        fields++;
        last_field = Clock::now();
        showField(field, expected_sequence * kBankSeconds);
    });

    uint32_t next = 0;
    uint32_t lost = 0;
    double longest_delay_ms = 0.0;
    uint32_t status_fields = 0;
    AnalogDecoder::Stats log_start;
    uint32_t log_fields = 0;
    uint32_t log_lost = 0;
    std::array<float, 2> powers = {};
    uint32_t power_banks = 0;
    while (!ended)
    {
        const uint32_t have = stream.banks();
        if (next >= have)
        {
            stream.waitForMore(next);
            continue;
        }
        if (have - next >= kBanks - 2)
        {
            // Too far behind: the oldest banks are being overwritten.
            next = have - 1;
        }
        const uint32_t sequence = stream.report(next).sequence;
        if (sequence != expected_sequence)
        {
            lost += sequence - expected_sequence;
            decoder.skip(static_cast<uint64_t>(sequence - expected_sequence) * RealtekIqStream::kBankSamples);
        }
        expected_sequence = sequence + 1;

        const uint8_t* bank = stream.bank(next);
        const std::array<float, 2> levels = measureLevels(bank);
        for (size_t n = 0; n < levels.size(); n++)
        {
            const float before = m_levels[n];
            m_levels[n] = before > 0.0f ? before + (levels[n] - before) * 0.1f : levels[n];
            powers[n] += gs::analog::signalPower(m_gain_index[n], levels[n]);
        }
        power_banks++;
        decoder.setColour(gs::analog::colourWanted());
        decoder.push(reinterpret_cast<const uint64_t*>(bank), RealtekIqStream::kBankSamples);
        const Clock::time_point now = Clock::now();
        longest_delay_ms = std::max(longest_delay_ms, std::chrono::duration<double, std::milli>(now - stream.arrival(next)).count());
        next++;

        if (now - last_field > kPictureTimeout)
        {
            hidePicture();
        }
        if (next % kStatusBanks == 0)
        {
            const AnalogDecoder::Stats stats = decoder.stats();
            Reception result;
            result.video = fields != status_fields;
            result.pal = stats.pal;
            result.fields_per_second = static_cast<float>((fields - status_fields) / (kStatusBanks * kBankSeconds));
            if (result.video)
            {
                result.strength = gs::analog::signalStrength(std::max(powers[0], powers[1]) / static_cast<float>(power_banks));
            }
            setReception(result);
            powers = {};
            power_banks = 0;
            status_fields = fields;
        }
        if (next % kLogBanks == 0)
        {
            const AnalogDecoder::Stats stats = decoder.stats();
            const uint32_t lines = stats.lines - log_start.lines;
            LOGI("Analog: {:.2f} fields/s, {} of {} lines bad, {:.0f} dB, strength {:.0f}%, colour {:.0f}% ({:.1f}), found {} times, {} blocks lost, delay up to {:.0f} ms, level {:.0f}/{:.0f}, gain {:#x}/{:#x}",
                 (fields - log_fields) / (kLogBanks * kBankSeconds), lines - (stats.good_lines - log_start.good_lines), lines, stats.snr_db, 100 * reception().strength,
                 100 * stats.colour, stats.burst_snr,
                 stats.acquisitions - log_start.acquisitions, lost - log_lost, longest_delay_ms, m_levels[0].load(), m_levels[1].load(), m_gain_index[0].load(),
                 m_gain_index[1].load());
            log_start = stats;
            log_fields = fields;
            log_lost = lost;
            longest_delay_ms = 0.0;
        }
    }
}

//===================================================================================
//===================================================================================
// Passes a picture on. The renderer and the recorder keep some for a while, the others are used
// again.
void AndroidAnalogTransport::showField(const AnalogDecoder::Field& field, double time)
{
    if (!m_frame_sink)
    {
        return;
    }
    const size_t size = static_cast<size_t>(4 * field.width * field.height);
    Pixels free;
    for (const Pixels& picture : m_pictures)
    {
        if (picture.use_count() == 1)
        {
            std::atomic_thread_fence(std::memory_order_acquire);
            free = picture;
            break;
        }
    }
    if (!free)
    {
        free = std::make_shared<std::vector<uint8_t>>();
        m_pictures.push_back(free);
    }
    free->resize(size);
    gs::analog::drawField(field, free->data());
    m_picture_shown = true;
    m_frame_sink(free, field.width, field.height, ++m_picture_number);

    const uint8_t fps = field.pal ? 50 : 60;
    const long steps = m_last_field_time >= 0.0 ? std::lround((time - m_last_field_time) * fps) : 1;
    m_recorded_number += static_cast<uint32_t>(std::max(steps, 1L));
    m_last_field_time = time;
    m_recorder.add(free, field.width, field.height, fps, m_recorded_number);
}

//===================================================================================
//===================================================================================
// Takes the last picture from the screen.
void AndroidAnalogTransport::hidePicture()
{
    if (m_picture_shown && m_frame_sink)
    {
        m_frame_sink(nullptr, 0, 0, ++m_picture_number);
    }
    m_picture_shown = false;
}
