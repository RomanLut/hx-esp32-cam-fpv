#include "android_avatar_transport.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <deque>
#include <exception>
#include <stdexcept>
#include <thread>
#include <utility>

#include <sys/resource.h>

#include "Log.h"
#include "devourer/src/RadiotapBuilder.h"
#include "flight_osd.h"
#include "gs_openipc_config.h"
#include "gs_playback_manager.h"
#include "gs_runtime_core.h"
#include "realtek_iq_chip.h"
#include "realtek_iq_stream.h"

namespace
{

using gs::avatar::BeaconReader;
using gs::avatar::kFrameTicks;
using gs::avatar::kTicksPerUs;
using Clock = std::chrono::steady_clock;

// 170 ms of recordings, for a thread that is late.
constexpr uint32_t kBanks = 64;
// The last samples of a recording may be damaged by the end of it.
constexpr size_t kSamples = 16320;
constexpr int kFirstGateTicks = gs::avatar::Link::kFirstBeaconTicks;
// So long the adapter lets packets out. A beacon takes 1 ms.
constexpr int kGateTicks = 8000;
// The packet of the next beacon goes to the adapter so long after the last opening: when it is closed again, and early
// enough to be there for the next one.
constexpr int kEarliestTicks = kGateTicks + 500;
constexpr int kLatestTicks = 28000;
// A packet that is not prepared takes about 10 ms.
constexpr size_t kFramesAhead = 3;
// A recording takes 6 to 9 ms on one core of the Oculus Go, and there is one every 5.4 ms.
constexpr int kDecoders = 3;
constexpr int kFailedSends = 20;
constexpr auto kStatusPeriod = std::chrono::milliseconds(1000);
constexpr auto kLogPeriod = std::chrono::seconds(10);
constexpr int64_t kNoVideoMs = 1000;

// Listening: a beacon of 937 us is found when a few of its symbols are in the 819 us of a recording. In so many steps all
// places in a frame had their turn, and each is looked at in so many frames, as goggles that are connected send a beacon
// in every third one only.
constexpr int kStepUs = 450;
constexpr int kStepsPerFrame = 16;
constexpr size_t kLooks = 3;
// The goggles may lie beside the adapter or in the next room.
constexpr std::array<int, 3> kListeningGains = {0x44, 0x38, 0x50};
// So the goggles of the user are noticed. Each place is looked at with two of the gains.
constexpr int kStepsUntilSilent = 2 * kStepsPerFrame;
constexpr int kStepsPerChannel = 3 * kStepsPerFrame;

//===================================================================================
//===================================================================================
int64_t steadyMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
}

//===================================================================================
//===================================================================================
// A time in the unit of the adapter's clock.
int64_t ticksOf(Clock::time_point time)
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch()).count() * kTicksPerUs / 1000;
}

//===================================================================================
//===================================================================================
// Puts the calling thread before the others of the app, like the threads that draw the screen.
void raiseThreadPriority()
{
    constexpr int kUrgentDisplay = -8;
    if (setpriority(PRIO_PROCESS, 0, kUrgentDisplay) != 0)
    {
        LOGW("Avatar: the thread priority cannot be raised");
    }
}

//===================================================================================
//===================================================================================
// Ends its thread also when another one throws.
class Worker
{
public:
    Worker(std::atomic<bool>& ended, std::function<void()> work) : m_ended(ended), m_thread(std::move(work)) {}
    ~Worker()
    {
        m_ended = true;
        m_thread.join();
    }
    Worker(const Worker&) = delete;
    Worker& operator=(const Worker&) = delete;

private:
    std::atomic<bool>& m_ended;
    std::thread m_thread;
};

//===================================================================================
//===================================================================================
// Puts the banks of the stream together to recordings.
class Recordings
{
public:
    struct Recording
    {
        gs::avatar::Link::Recording place;
        uint32_t first_bank;
    };

    explicit Recordings(RealtekIqStream& stream) : m_stream(stream) {}

    // The next one, nothing if none came for a short time.
    std::optional<Recording> next()
    {
        m_stream.waitForMore(m_seen);
        m_stream.check();
        const uint32_t banks = m_stream.banks();
        if (banks == m_seen)
        {
            if (Clock::now() - m_seen_time > std::chrono::seconds(1))
            {
                throw std::runtime_error("the recordings stopped");
            }
            return std::nullopt;
        }
        m_seen_time = Clock::now();
        // The oldest ones may be overwritten meanwhile.
        constexpr uint32_t kSafe = kBanks - 8;
        m_seen = std::max(m_seen, banks > kSafe ? banks - kSafe : 0);
        while (m_seen < banks)
        {
            const uint32_t bank = m_seen++;
            const RealtekIqStream::ScheduleReport report = m_stream.scheduleReport(bank);
            const bool second = report.half % 2 != 0;
            if (second && m_has_first && m_first_half + 1 == report.half)
            {
                m_has_first = false;
                return Recording{{report.half / 2, report.start, static_cast<uint8_t>(report.steering >> 24)}, bank - 1};
            }
            m_has_first = !second;
            m_first_half = report.half;
        }
        return std::nullopt;
    }

    const uint64_t* half(const Recording& recording, uint32_t number) const
    {
        return reinterpret_cast<const uint64_t*>(m_stream.bank(recording.first_bank + number));
    }

    // Those that came meanwhile are not wanted.
    void skip()
    {
        m_seen = m_stream.banks();
        m_has_first = false;
    }

private:
    RealtekIqStream& m_stream;
    uint32_t m_seen = 0;
    Clock::time_point m_seen_time = Clock::now();
    bool m_has_first = false;
    uint32_t m_first_half = 0;
};

//===================================================================================
//===================================================================================
// Runs something while the stream is on, and ends the stream after it.
void whileStreaming(RealtekIqStream& stream, const RealtekIqStream::Schedule& schedule, const std::function<void()>& work)
{
    try
    {
        stream.startSchedule(schedule);
        work();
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
            LOGW("Avatar: the program in the adapter could not be ended: {}", ex.what());
        }
        throw;
    }
    stream.stop();
}

//===================================================================================
//===================================================================================
RealtekIqStream::Schedule makeSchedule(const std::array<uint32_t, 4>& intervals)
{
    return {intervals, gs::avatar::kRecordingTicks, kFirstGateTicks, kGateTicks, kFrameTicks};
}

//===================================================================================
//===================================================================================
// What the driver wants to have in front of a packet: how to send it.
std::vector<uint8_t> packetHeader()
{
    return devourer::build_stream_radiotap(devourer::parse_tx_mode_str("MCS7/40/SGI"), true);
}

//===================================================================================
//===================================================================================
// The settings hold a channel from the list; an unknown one of a damaged file is taken for the first.
const gs::avatar::Channel& channelOf(int mhz)
{
    const gs::avatar::Channel* channel = gs::avatar::findChannel(mhz);
    return channel != nullptr ? *channel : gs::avatar::channels().front();
}

} // namespace

//===================================================================================
//===================================================================================
struct AndroidAvatarTransport::Sending
{
    // The adapter's time now, in fifths of a microsecond after the start of the first recording.
    std::optional<int64_t> now() const
    {
        const std::lock_guard<std::mutex> lock(mutex);
        return clock.at(ticksOf(Clock::now()));
    }

    mutable std::mutex mutex;
    gs::avatar::AdapterClock clock;

    std::atomic<bool> ended = {false};
    std::atomic<bool> failed = {false};
    std::atomic<uint32_t> sent = {0};
    std::atomic<uint32_t> late = {0};
};

//===================================================================================
//===================================================================================
// The control thread uses this part of the object.
AndroidAvatarTransport::~AndroidAvatarTransport()
{
    if (s_recordingsStorage != nullptr)
    {
        s_recordingsStorage->setExternalRecorder(nullptr);
    }
    stopUsbAdapter();
    m_recording_files.stop();
    m_decoder.detach();
}

//===================================================================================
//===================================================================================
void AndroidAvatarTransport::activate()
{
    m_assembler.reset();
    m_assembler.on_access_unit = [this](gs::openipc::AccessUnit&& unit)
    {
        onAccessUnit(std::move(unit));
    };
    m_last_picture_ms = 0;
    m_telemetry.reset();
    // Its layout is for MAVLink, which no Avatar VTX sends.
    m_telemetry.setConfig({});
    s_flightOSD.clear();
    // The font of the mode before may be another one.
    pendingOsdFontReload();
    m_screen_lent = false;
    m_decoder.attach();
    if (s_recordingsStorage != nullptr)
    {
        s_recordingsStorage->setExternalRecorder(this);
    }
    AndroidWifiScanTransport::activate();
}

//===================================================================================
//===================================================================================
// Ends the recording before the adapter, and the decoder after it.
void AndroidAvatarTransport::deactivate()
{
    gs::avatar::cancelPairing();
    if (s_recordingsStorage != nullptr)
    {
        s_recordingsStorage->setExternalRecorder(nullptr);
    }
    // Also a file that the recorder already closed by itself.
    m_recording_files.stop();
    AndroidWifiScanTransport::deactivate();
    m_decoder.detach();
    s_flightOSD.clear();
}

//===================================================================================
//===================================================================================
void AndroidAvatarTransport::process()
{
    m_recording_files.follow();

    // A playing recording owns the video surface; the live video is still received and recorded.
    const bool playing = s_playbackManager != nullptr && s_playbackManager->status().active;
    if (m_screen_lent.exchange(playing) != playing)
    {
        if (playing)
        {
            m_decoder.detach();
        }
        else
        {
            m_decoder.attach();
        }
    }

    OSDBuffer osd;
    if (m_telemetry.takeOsdUpdate(osd))
    {
        s_flightOSD.setBuffer(osd);
    }
}

//===================================================================================
//===================================================================================
// There are no packets.
bool AndroidAvatarTransport::receive(void* /* data */, size_t& /* size */, bool& /* restored_by_fec */)
{
    return false;
}

//===================================================================================
//===================================================================================
// What the user has to do or wait for; empty while receiving.
std::string AndroidAvatarTransport::getTransportMessage() const
{
    if (m_unsuitable_adapter)
    {
        return "Walksnail Avatar needs an RTL8812BU, RTL8822BU or RTL8812EU adapter";
    }
    if (const std::string message = AndroidWifiScanTransport::getTransportMessage(); !message.empty())
    {
        return message;
    }
    const std::lock_guard<std::mutex> lock(m_status_mutex);
    switch (m_state)
    {
    case State::Pairing:
        return "Pairing: switch on the goggles and the VTX";
    case State::GogglesOn:
        return "Switch off your Avatar goggles";
    case State::Preparing:
        return "Preparing...";
    case State::Starting:
    case State::Receiving:
        break;
    }
    return {};
}

//===================================================================================
//===================================================================================
// Channel, picture, rate, and how the VTX is doing.
std::vector<gs::imgui::ExternalLinkChip> AndroidAvatarTransport::overlayChips() const
{
    const std::lock_guard<std::mutex> lock(m_status_mutex);
    std::vector<gs::imgui::ExternalLinkChip> chips = {{std::to_string(channelOf(gs::avatar::settings().channel_mhz).mhz) + " MHz", false}};
    if (m_state != State::Receiving)
    {
        return chips;
    }
    if (!m_status.receiving || steadyMs() - m_last_picture_ms > kNoVideoMs)
    {
        chips.push_back({"No video", true});
        return chips;
    }
    const int height = m_decoder.stats().height;
    chips.push_back({(height > 0 ? std::to_string(height) + "p " : std::string()) + std::to_string(std::lround(m_rates.pictures)) + " FPS", false});
    const long tenths = std::lround(m_rates.megabits * 10.0f);
    chips.push_back({std::to_string(tenths / 10) + "." + std::to_string(tenths % 10) + " Mbit/s", false});
    if (m_status.vtx)
    {
        chips.push_back({"VTX " + std::to_string(std::lround(m_status.vtx->celsius)) + " C", false});
    }
    return chips;
}

//===================================================================================
//===================================================================================
// From the distance of the signal to its noise: with 5 dB the slowest video just gets through, with 25 dB the fastest.
// Lost blocks show in the picture whatever the reason.
float AndroidAvatarTransport::videoQuality() const
{
    const std::lock_guard<std::mutex> lock(m_status_mutex);
    if (m_state != State::Receiving || !m_status.receiving)
    {
        return 0.0f;
    }
    constexpr float kLeastDb = 5.0f;
    constexpr float kBestDb = 25.0f;
    const float quality = std::clamp((m_status.quality_db - kLeastDb) / (kBestDb - kLeastDb), 0.0f, 1.0f);
    return std::min(quality, 1.0f - std::min(1.0f, m_rates.lost * 5.0f));
}

//===================================================================================
//===================================================================================
bool AndroidAvatarTransport::startExternalRecording(const std::string& path)
{
    return m_recording_files.start(path);
}

//===================================================================================
//===================================================================================
void AndroidAvatarTransport::stopExternalRecording()
{
    m_recording_files.stop();
}

//===================================================================================
//===================================================================================
bool AndroidAvatarTransport::isExternalRecording() const
{
    return m_recorder.isRecording();
}

//===================================================================================
//===================================================================================
bool AndroidAvatarTransport::startRecording(int fd, const std::string& path)
{
    return m_recorder.start(fd, path);
}

//===================================================================================
//===================================================================================
bool AndroidAvatarTransport::recordingNeedsNextFile() const
{
    return m_recorder.needsNextFile();
}

//===================================================================================
//===================================================================================
bool AndroidAvatarTransport::continueRecording(int fd, const std::string& path)
{
    return m_recorder.continueInto(fd, path);
}

//===================================================================================
//===================================================================================
bool AndroidAvatarTransport::stopRecording()
{
    return m_recorder.stop();
}

//===================================================================================
//===================================================================================
bool AndroidAvatarTransport::isRecording() const
{
    return m_recorder.isRecording();
}

//===================================================================================
//===================================================================================
// The driver leaves the gain alone, does not read the chip's packets beside the stream, and lets the whole signal through.
devourer::DeviceConfig AndroidAvatarTransport::deviceConfig() const
{
    devourer::DeviceConfig config = AndroidWifiScanTransport::deviceConfig();
    config.tuning.skip_dig = true;
    config.tuning.thermal_track = false;
    config.tuning.j3_runtime_thread = false;
    config.tuning.skip_spur_elimination = true;
    // Or the first beacon would set the gain.
    config.tuning.wide_tx_igi_floor = 0;
    return config;
}

//===================================================================================
//===================================================================================
void AndroidAvatarTransport::prepareEventThread()
{
    raiseThreadPriority();
}

//===================================================================================
//===================================================================================
void AndroidAvatarTransport::setState(State state)
{
    const std::lock_guard<std::mutex> lock(m_status_mutex);
    m_state = state;
    m_status = {};
    m_rates = {};
}

//===================================================================================
//===================================================================================
// Works until the adapter is stopped or unplugged.
void AndroidAvatarTransport::controlLoop()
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
    raiseThreadPriority();
    try
    {
        m_tuned_mhz = 0;
        tune(*radio, channelOf(gs::avatar::settings().channel_mhz));
        m_full_power = std::max<int>(0, radio->GetTxPowerState().ofdm_index);
        // Nothing is sent before the goggles are known to be off, but the driver could do it by itself.
        radio->SetTxPower(0);
        RealtekIqStream stream(usbContext(), usbHandle(), *chip, kBanks);
        while (!controlStopRequested())
        {
            if (gs::avatar::pairingWanted())
            {
                setState(State::Pairing);
                pair(*radio, stream);
                continue;
            }
            const gs::avatar::Settings settings = gs::avatar::settings();
            const gs::avatar::Channel& channel = channelOf(settings.channel_mhz);
            tune(*radio, channel);
            receiveVtx(*radio, stream, channel, settings);
        }
    }
    catch (const std::exception& ex)
    {
        abandonRadio(*radio, ex.what());
    }
    setState(State::Starting);
}

//===================================================================================
//===================================================================================
// The signal of the VTX is 8 to 10 MHz above the centre of a channel of 40 MHz, and the adapter's own beacons another
// 2.5 MHz: both must not be near its centre.
void AndroidAvatarTransport::tune(IRadio& radio, const gs::avatar::Channel& channel)
{
    if (channel.mhz == m_tuned_mhz)
    {
        return;
    }
    SelectedChannel selected = {};
    selected.Channel = static_cast<uint8_t>(channel.wifiChannel());
    // The second channel of 20 MHz is above the first.
    selected.ChannelOffset = 1;
    selected.ChannelWidth = CHANNEL_WIDTH_40;
    if (m_tuned_mhz == 0)
    {
        radio.InitWrite(selected);
    }
    else
    {
        radio.SetMonitorChannel(selected);
    }
    m_tuned_mhz = channel.mhz;
}

//===================================================================================
//===================================================================================
// Reads the IDs from the beacons of the goggles, on whichever channel they are.
void AndroidAvatarTransport::pair(IRadio& radio, RealtekIqStream& stream)
{
    const std::vector<gs::avatar::Channel>& channels = gs::avatar::channels();
    const int chosen = channelOf(gs::avatar::settings().channel_mhz).mhz;
    size_t at = static_cast<size_t>(std::find_if(channels.begin(), channels.end(), [chosen](const gs::avatar::Channel& channel) { return channel.mhz == chosen; }) - channels.begin());
    const auto wanted = [this]
    {
        return !controlStopRequested() && gs::avatar::pairingWanted();
    };
    for (; wanted(); at++)
    {
        const gs::avatar::Channel& channel = channels[at % channels.size()];
        tune(radio, channel);
        int steps = 0;
        listen(stream, channel, [&](const BeaconReader::Found* found)
               {
                   const std::optional<gs::avatar::BeaconIds> ids = found != nullptr && found->message ? gs::avatar::beaconIds(*found->message) : std::nullopt;
                   if (ids && ids->vtx)
                   {
                       LOGI("Avatar: paired on {} MHz", channel.mhz);
                       gs::avatar::Settings settings = gs::avatar::settings();
                       settings.channel_mhz = channel.mhz;
                       gs::avatar::setSettings(settings);
                       gs::avatar::finishPairing(ids->goggles, *ids->vtx);
                   }
                   // Goggles without a VTX yet: it may come at any time.
                   steps = ids ? 0 : steps + 1;
                   return wanted() && steps < kStepsPerChannel;
               });
    }
}

//===================================================================================
//===================================================================================
// Nothing is known about when the goggles send, so one recording in each frame moves through it until it meets a beacon,
// and stays there.
void AndroidAvatarTransport::listen(RealtekIqStream& stream, const gs::avatar::Channel& channel, const Heard& heard)
{
    size_t gain = 0;
    stream.prepareRadio(kListeningGains[gain], 2, 4);
    constexpr uint32_t kFrame = kFrameTicks;
    whileStreaming(stream, makeSchedule({kFrame, kFrame, kFrame, kFrame}), [&]
                   {
                       BeaconReader reader(channel.beaconOffsetHz());
                       Recordings recordings(stream);
                       std::vector<std::vector<uint64_t>> looks;
                       uint8_t tag = RealtekIqStream::kNoSteering >> 24;
                       int steps = 0;
                       for (;;)
                       {
                           const std::optional<Recordings::Recording> recording = recordings.next();
                           if (controlStopRequested())
                           {
                               return;
                           }
                           if (!recording || recording->place.steering != tag)
                           {
                               continue;
                           }
                           std::vector<uint64_t>& samples = looks.emplace_back(recordings.half(*recording, 0), recordings.half(*recording, 0) + RealtekIqStream::kBankSamples);
                           samples.insert(samples.end(), recordings.half(*recording, 1), recordings.half(*recording, 1) + RealtekIqStream::kBankSamples);
                           if (looks.size() < kLooks)
                           {
                               continue;
                           }
                           std::optional<BeaconReader::Found> found;
                           for (const std::vector<uint64_t>& look : looks)
                           {
                               std::optional<BeaconReader::Found> one = reader.read(look.data(), kSamples);
                               found = one && (!found || !found->message) ? std::move(one) : std::move(found);
                           }
                           looks.clear();
                           if (!heard(found ? &*found : nullptr))
                           {
                               return;
                           }
                           if (!found && ++steps % kStepsPerFrame == 0)
                           {
                               gain = (gain + 1) % kListeningGains.size();
                               stream.setGain(0, kListeningGains[gain]);
                               stream.setGain(1, kListeningGains[gain]);
                           }
                           int32_t move = kStepUs * kTicksPerUs;
                           if (found)
                           {
                               move = static_cast<int32_t>(std::lround((found->start_us - BeaconReader::kBestStartUs) * kTicksPerUs));
                               // The next recording cannot be much earlier than planned: USB needs the time.
                               constexpr int32_t kEarliest = -3000;
                               move += move < kEarliest ? kFrameTicks : 0;
                           }
                           constexpr int32_t kGoodEnough = 200;
                           if (std::abs(move) > kGoodEnough)
                           {
                               tag = tag == 255 ? 1 : static_cast<uint8_t>(tag + 1);
                               stream.steer(tag, move);
                           }
                           recordings.skip();
                       }
                   });
}

//===================================================================================
//===================================================================================
bool AndroidAvatarTransport::isWanted(const gs::avatar::Settings& settings) const
{
    gs::avatar::Settings now = gs::avatar::settings();
    // These can change at any time.
    now.power = settings.power;
    now.rotation = settings.rotation;
    return now == settings && !controlStopRequested() && !gs::avatar::pairingWanted();
}

//===================================================================================
//===================================================================================
// Takes the place of the goggles until the settings ask for something else. Two of them would disturb each other, so it
// listens for the real ones first. The beacons are made at the same time.
void AndroidAvatarTransport::receiveVtx(IRadio& radio, RealtekIqStream& stream, const gs::avatar::Channel& channel, const gs::avatar::Settings& settings)
{
    LOGI("Avatar: receiving on {} MHz", channel.mhz);
    setState(State::Preparing);
    gs::avatar::BeaconPackets packets(channel.beaconOffsetHz(), packetHeader());
    gs::avatar::Receiver receiver({settings.channel_mhz, settings.goggles, settings.vtx, settings.more_video}, kDecoders,
                                  {[this](const uint8_t* data, size_t size) { onNal(data, size); },
                                   [this](const uint8_t* data, size_t size) { m_telemetry.feed(data, size); },
                                   [this] { m_telemetry.gap(); },
                                   raiseThreadPriority});
    {
        std::atomic<bool> ended = {false};
        std::atomic<bool> prepared = {false};
        const Worker preparing(ended, [&]
                               {
                                   const Clock::time_point start = Clock::now();
                                   packets.prepare(receiver.beacons(), kDecoders, [&ended] { return !ended.load(); });
                                   prepared = true;
                                   LOGI("Avatar: the beacons took {} ms", std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count());
                               });
        int silent = 0;
        listen(stream, channel, [&](const BeaconReader::Found* found)
               {
                   const std::optional<gs::avatar::BeaconIds> ids = found != nullptr && found->message ? gs::avatar::beaconIds(*found->message) : std::nullopt;
                   if (ids && ids->goggles == settings.goggles)
                   {
                       if (silent >= 0)
                       {
                           LOGI("Avatar: the goggles are on");
                           setState(State::GogglesOn);
                       }
                       // For twice as long as otherwise, as they may only have missed a few beacons.
                       silent = -kStepsUntilSilent;
                   }
                   else
                   {
                       silent++;
                   }
                   return isWanted(settings) && (silent < kStepsUntilSilent || !prepared);
               });
    }
    if (!isWanted(settings))
    {
        return;
    }
    setState(State::Receiving);
    setPower(radio, settings.power);
    stream.prepareRadio(gs::avatar::GainControl::kFirst, 2, 4);
    whileStreaming(stream, makeSchedule(gs::avatar::recordingIntervals()), [&]
                   {
                       {
                           Sending sending;
                           const Worker sender(sending.ended, [&] { send(radio, receiver, packets, sending); });
                           collect(radio, stream, receiver, sending, settings);
                       }
                       // The last beacon has to leave the adapter.
                       std::this_thread::sleep_for(std::chrono::microseconds(3 * kFrameTicks / kTicksPerUs));
                   });
    radio.SetTxPower(0);
}

//===================================================================================
//===================================================================================
// A step is 0.25 dB. The VTX hears the lowest power in the same room, and the driver's own one is the most that the
// adapter is made for.
void AndroidAvatarTransport::setPower(IRadio& radio, gs::avatar::Settings::Power power)
{
    int index = 0;
    switch (power)
    {
    case gs::avatar::Settings::Power::Low:
        break;
    case gs::avatar::Settings::Power::Medium:
        index = m_full_power / 2;
        break;
    case gs::avatar::Settings::Power::High:
        index = m_full_power;
        break;
    }
    LOGI("Avatar: sending power {} of {}", index, m_full_power);
    radio.SetTxPower(static_cast<uint8_t>(index));
}

//===================================================================================
//===================================================================================
// Hands the recordings to the decoders, and does what they say about the time and the gain of the next ones.
void AndroidAvatarTransport::collect(IRadio& radio, RealtekIqStream& stream, gs::avatar::Receiver& receiver, Sending& sending, const gs::avatar::Settings& settings)
{
    Recordings recordings(stream);
    gs::avatar::Settings::Power power = settings.power;
    gs::avatar::Receiver::Status before;
    gs::avatar::Receiver::Status logged;
    uint32_t pictures = m_pictures;
    uint32_t sent = 0;
    uint32_t late = 0;
    Clock::time_point published = Clock::now();
    Clock::time_point next_log = published + kLogPeriod;
    while (isWanted(settings))
    {
        if (const std::optional<Recordings::Recording> recording = recordings.next())
        {
            {
                const uint32_t first_start = gs::avatar::firstRecordingStart(recording->place.number, recording->place.start);
                const std::lock_guard<std::mutex> lock(sending.mutex);
                for (const uint32_t bank : {recording->first_bank, recording->first_bank + 1})
                {
                    sending.clock.add(first_start, stream.scheduleReport(bank).sent, ticksOf(stream.arrival(bank)));
                }
            }
            receiver.add(recording->place, recordings.half(*recording, 0), recordings.half(*recording, 1), RealtekIqStream::kBankSamples, kSamples);
        }
        if (sending.failed)
        {
            throw std::runtime_error("the adapter does not take the beacons");
        }
        if (const std::optional<gs::avatar::Link::Steering> steering = receiver.steering())
        {
            stream.steer(steering->number, steering->ticks);
        }
        if (const std::optional<int> gain = receiver.newGain())
        {
            stream.setGain(0, *gain);
            stream.setGain(1, *gain);
        }
        if (const gs::avatar::Settings::Power now = gs::avatar::settings().power; now != power)
        {
            power = now;
            setPower(radio, power);
        }
        const std::optional<int> rotation = gs::avatar::settings().rotation;
        receiver.setRotation(rotation ? std::optional(static_cast<uint32_t>(*rotation)) : std::nullopt);

        const Clock::time_point now = Clock::now();
        if (now - published < kStatusPeriod)
        {
            continue;
        }
        const float seconds = std::chrono::duration<float>(now - published).count();
        published = now;
        const gs::avatar::Receiver::Status status = receiver.status();
        const uint32_t pictures_now = m_pictures;
        Rates rates;
        rates.pictures = static_cast<float>(pictures_now - pictures) / seconds;
        rates.megabits = static_cast<float>(status.video_bytes - before.video_bytes) * 8e-6f / seconds;
        const auto lost = static_cast<float>(status.blocks_lost - before.blocks_lost);
        rates.lost = lost / std::max(1.0f, lost + static_cast<float>(status.blocks - before.blocks));
        if (status.rotation && status.rotation != before.rotation)
        {
            LOGI("Avatar: the VTX turns its picture by {} degrees now", *status.rotation);
        }
        if (status.rotation_failed && !before.rotation_failed)
        {
            LOGW("Avatar: the VTX did not take the rotation of its picture");
        }
        before = status;
        pictures = pictures_now;
        {
            const std::lock_guard<std::mutex> lock(m_status_mutex);
            m_status = status;
            m_rates = rates;
        }
        if (now >= next_log)
        {
            next_log = now + kLogPeriod;
            const uint64_t decoded = (status.recordings - status.left_out) - (logged.recordings - logged.left_out);
            LOGI("Avatar: {} recordings, {} left out, {} with a signal, {:.1f} ms each; {} blocks, {} lost, {} bits, {:.1f} dB; {} FPS, {:.1f} Mbit/s; {} beacons, {} late; call {}, {}, offset {:.0f}",
                 status.recordings - logged.recordings, status.left_out - logged.left_out, status.with_signal - logged.with_signal,
                 (status.decoding_ms - logged.decoding_ms) / static_cast<double>(std::max<uint64_t>(decoded, 1)), status.blocks - logged.blocks,
                 status.blocks_lost - logged.blocks_lost, status.bits_per_carrier, status.quality_db, std::lround(rates.pictures), rates.megabits,
                 sending.sent - sent, sending.late - late, status.calls, status.in_step ? "in step" : "not in step", status.offset.value_or(0.0));
            if (status.receiving && status.vtx)
            {
                LOGI("Avatar: the VTX has {:.1f} V and {:.0f} C, and hears the beacons at {:.1f} dB", status.vtx->volts, status.vtx->celsius, status.vtx->snr_db);
            }
            logged = status;
            sent = sending.sent;
            late = sending.late;
        }
    }
}

//===================================================================================
//===================================================================================
// The adapter lets a packet out at the exact time by itself; it only has to be there before, and not so early that it
// leaves with the opening for the frame before.
void AndroidAvatarTransport::send(IRadio& radio, gs::avatar::Receiver& receiver, gs::avatar::BeaconPackets& packets, Sending& sending)
{
    raiseThreadPriority();
    std::deque<gs::avatar::BeaconPackets::Packet> next;
    int failed = 0;
    for (int64_t frame = 0; !sending.ended;)
    {
        while (next.size() < kFramesAhead)
        {
            const std::optional<gs::avatar::BeaconMessage> message = receiver.beaconFor(frame + static_cast<int64_t>(next.size()));
            next.push_back(message ? packets.packet(*message) : nullptr);
        }
        const std::optional<int64_t> now = sending.now();
        if (!now)
        {
            std::this_thread::sleep_for(std::chrono::microseconds(200));
            continue;
        }
        const int64_t opening_before = kFirstGateTicks + (frame - 1) * kFrameTicks;
        const int64_t wait = opening_before + kEarliestTicks - *now;
        if (wait > 0)
        {
            std::this_thread::sleep_for(std::chrono::microseconds(std::min<int64_t>(wait / kTicksPerUs + 1, 20000)));
            continue;
        }
        const gs::avatar::BeaconPackets::Packet packet = std::move(next.front());
        next.pop_front();
        frame++;
        if (packet == nullptr)
        {
            continue;
        }
        if (*now > opening_before + kLatestTicks)
        {
            sending.late++;
            continue;
        }
        sending.sent++;
        failed = radio.send_packet(packet->data(), packet->size()) ? 0 : failed + 1;
        if (failed == kFailedSends)
        {
            sending.failed = true;
            return;
        }
    }
}

//===================================================================================
//===================================================================================
// The assembler wants a start code.
void AndroidAvatarTransport::onNal(const uint8_t* data, size_t size)
{
    if (!m_slice_filter.keep(data, size))
    {
        return;
    }
    m_nal.assign({0, 0, 0, 1});
    m_nal.insert(m_nal.end(), data, data + size);
    m_assembler.pushNalu(m_nal.data(), m_nal.size(), true);
}

//===================================================================================
//===================================================================================
// One picture: decode, record.
void AndroidAvatarTransport::onAccessUnit(gs::openipc::AccessUnit&& unit)
{
    if (unit.has_vcl)
    {
        m_pictures++;
        m_last_picture_ms = steadyMs();
        unit.rtp_timestamp = m_picture_clock.next(std::chrono::duration<double>(Clock::now().time_since_epoch()).count());
        unit.has_rtp_timestamp = true;
    }
    const gs::openipc::OpenIpcVideoDecoder::Stats stats = m_decoder.stats();
    if (!m_screen_lent)
    {
        m_decoder.submitAccessUnit(unit, m_assembler);
    }
    m_recorder.writeAccessUnit(unit, m_assembler, stats.width, stats.height);
}
