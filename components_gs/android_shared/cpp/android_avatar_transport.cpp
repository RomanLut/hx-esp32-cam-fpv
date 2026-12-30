#include "android_avatar_transport.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <exception>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>

#include <sched.h>
#include <sys/resource.h>

#include "Log.h"
#include "devourer/src/RadiotapBuilder.h"
#include "flight_osd.h"
#include "gs_latency_trace.h"
#include "gs_openipc_config.h"
#include "gs_playback_manager.h"
#include "gs_runtime_config.h"
#include "gs_runtime_core.h"
#include "realtek_iq_chip.h"
#include "realtek_iq_stream.h"

namespace
{

using gs::avatar::BeaconReader;
using gs::avatar::kFrameTicks;
using gs::avatar::kTicksPerUs;
using Clock = std::chrono::steady_clock;

// 340 ms of recordings or 230 ms of pieces, for a thread that is late.
constexpr uint32_t kBanks = 128;
// The last samples of a recording may be damaged by the end of it.
constexpr size_t kSamples = 16320;
// So long the adapter lets packets out. A beacon starts 35 us after the opening and takes 1 ms, also when the gate closes
// meanwhile.
constexpr int kGateTicks = 8000;
constexpr int kPieceGateTicks = 1000;
// The packet of the next beacon goes to the adapter so long after the last opening: when it is closed again, and early
// enough to be there for the next one. With pieces, BeaconSchedule knows it better.
constexpr int kEarliestTicks = kGateTicks + 500;
// A packet that is not prepared takes about 3 ms on a Raspberry Pi 4.
constexpr size_t kFramesAhead = 3;
// A recording takes 6 to 9 ms on one core of the Oculus Go, and there is one every 5.4 ms.
constexpr int kDecoders = 3;
// A piece takes 2 to 3 ms, and there is one every 1.8 ms.
constexpr int kPieceDecoders = 4;
constexpr int kFailedSends = 20;
constexpr auto kStatusPeriod = std::chrono::milliseconds(1000);
// How often the settings are looked at.
constexpr auto kSettingsPeriod = std::chrono::milliseconds(50);
constexpr auto kLogPeriod = std::chrono::seconds(10);
constexpr int64_t kNoVideoMs = 1000;
// The slowest modulation needs about 6 dB and the fastest about 20 dB.
constexpr float kLeastSnrDb = 6.0f;
constexpr float kBestSnrDb = 20.0f;
// From the strengths of PieceGain and GainControl to dBm at the antenna, for the RTL8822B. Measured with the noise that is
// there without a VTX, which is known: -98 dBm in 40 MHz or -101 dBm in 20 MHz, and about 6 dB that the adapter adds.
constexpr float kPieceDbm = -107.0f;
constexpr float kRecordingDbm = -109.5f;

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
// So often a beacon is found but not read before the next gain has its turn. The first of them only move the recordings.
constexpr int kStepsUntilUnreadable = 4;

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
// Puts the calling thread before others of the app. The threads that take the recordings from USB, collect them and send the
// beacons need little time, but at once, like those for sound: with -8 they waited for up to 90 ms on the Oculus Go while
// the decoders had all cores busy, and the beacons came too late.
constexpr int kUrgentAudio = -19;
constexpr int kUrgentDisplay = -8;
constexpr int kDisplay = -4;
void raiseThreadPriority(int priority = kUrgentAudio)
{
#ifndef __ANDROID__
    // On Linux they get a real-time priority, below that of the thread that sends the pictures to the display. A thread
    // hands its priority on to those it starts: the decoders would then leave nothing for the menu, so they start with the
    // usual one.
    sched_param parameters = {};
    parameters.sched_priority = 11;
    if (priority == kUrgentAudio && sched_setscheduler(0, SCHED_FIFO | SCHED_RESET_ON_FORK, &parameters) == 0)
    {
        return;
    }
#endif
    if (setpriority(PRIO_PROCESS, 0, priority) != 0)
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
// Hands the parts of the video on in a thread of its own. The codec makes that wait for up to 30 ms each time, and longer when
// it starts. A thread that decodes the signal lost up to 90 % of its time with that on the Oculus Go, and pieces were left out.
class VideoQueue
{
public:
    explicit VideoQueue(std::function<void(const std::vector<uint8_t>& nal)> handle) : m_handle(std::move(handle)), m_thread([this] { work(); }) {}
    ~VideoQueue()
    {
        {
            const std::lock_guard<std::mutex> lock(m_mutex);
            m_ended = true;
        }
        m_more.notify_one();
        m_thread.join();
    }
    VideoQueue(const VideoQueue&) = delete;
    VideoQueue& operator=(const VideoQueue&) = delete;

    void add(const uint8_t* data, size_t size)
    {
        {
            const std::lock_guard<std::mutex> lock(m_mutex);
            // Half a second: only a codec that hangs takes so long.
            constexpr size_t kMost = 600;
            if (m_waiting.size() >= kMost)
            {
                return;
            }
            m_waiting.emplace_back(data, data + size);
        }
        m_more.notify_one();
    }

private:
    void work()
    {
        raiseThreadPriority(kUrgentDisplay);
        std::unique_lock<std::mutex> lock(m_mutex);
        for (;;)
        {
            m_more.wait(lock, [this] { return m_ended || !m_waiting.empty(); });
            if (m_ended)
            {
                return;
            }
            const std::vector<uint8_t> nal = std::move(m_waiting.front());
            m_waiting.pop_front();
            lock.unlock();
            m_handle(nal);
            lock.lock();
        }
    }

    const std::function<void(const std::vector<uint8_t>&)> m_handle;
    std::mutex m_mutex;
    std::condition_variable m_more;
    std::deque<std::vector<uint8_t>> m_waiting;
    bool m_ended = false;
    std::thread m_thread;
};

//===================================================================================
//===================================================================================
// The recordings of the stream: two banks each, or one for a piece.
class Recordings
{
public:
    struct Recording
    {
        gs::avatar::Link::Recording place;
        uint32_t first_bank;
    };

    Recordings(RealtekIqStream& stream, bool pieces) : m_stream(stream), m_pieces(pieces) {}

    uint32_t banksOfEach() const { return m_pieces ? 1 : 2; }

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
            const auto steering = static_cast<uint8_t>(report.steering >> 24);
            if (m_pieces)
            {
                const uint32_t number = report.half & 0xffffff;
                return Recording{{number, report.start + static_cast<uint32_t>(gs::avatar::kPieceStarts[number % 4]), steering}, bank};
            }
            const bool second = report.half % 2 != 0;
            if (second && m_has_first && m_first_half + 1 == report.half)
            {
                m_has_first = false;
                return Recording{{report.half / 2, report.start, steering}, bank - 1};
            }
            m_has_first = !second;
            m_first_half = report.half;
        }
        return std::nullopt;
    }

    // One of its banks.
    const uint64_t* bank(const Recording& recording, uint32_t number) const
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
    const bool m_pieces;
    uint32_t m_seen = 0;
    Clock::time_point m_seen_time = Clock::now();
    bool m_has_first = false;
    uint32_t m_first_half = 0;
};

//===================================================================================
//===================================================================================
// Starts the stream, runs something while it is on, and ends it after that.
void whileStreaming(RealtekIqStream& stream, const std::function<void()>& start, const std::function<void()>& work)
{
    try
    {
        start();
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
    return {intervals, gs::avatar::kRecordingTicks, static_cast<uint32_t>(gs::avatar::roundPlan().first_beacon), kGateTicks, kFrameTicks};
}

//===================================================================================
//===================================================================================
RealtekIqStream::Pieces makePieces()
{
    constexpr uint32_t kFrame = kFrameTicks;
    return {{kFrame, kFrame, kFrame, kFrame}, gs::avatar::kPieceEvents, static_cast<uint32_t>(gs::avatar::piecePlan().first_beacon), kPieceGateTicks, kFrameTicks};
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
// Pages in the packet memory of an RTL8822B that are free, of those that all queues share. A packet takes the 64 of its
// own queue first. It is one register only: reading takes 0.3 ms on the Oculus Go while the pieces come, and the beacon has
// to wait for it.
constexpr uint32_t kPageSize = 128;
constexpr uint32_t kPagesOfQueue = 64;
uint32_t freePages(RealtekIqStream& stream)
{
    return stream.get<uint32_t>(0x0240) >> 16 & 0xfff;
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
    // Not sent, as the one before was still in the adapter.
    std::atomic<uint32_t> missed = {0};
    // Most beacons of a binding are not known in advance, and are made while the pieces are decoded.
    std::atomic<uint32_t> longest_making_us = {0};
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
    // Changing the mode does not call setTxPower().
    setTxPower(s_groundstation_config.txPower);
    m_decoder.setSpaced(true);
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
    AndroidWifiScanTransport::deactivate();
    m_decoder.detach();
    s_flightOSD.clear();
}

//===================================================================================
//===================================================================================
void AndroidAvatarTransport::process()
{
    // A playing recording owns the video surface.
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
    case State::NotPaired:
        if (const std::string error = gs::avatar::bindingError(); !error.empty())
        {
            return error;
        }
        return "No VTX paired: open Search & Connect";
    case State::Pairing:
        // Nearly all of the minute is the start of the goggles and the VTX: all channels are looked at in some seconds.
        return "Switch on goggles and VTX. Pairing can take up to 1 minute";
    case State::Binding:
        switch (m_status.binding)
        {
        case gs::avatar::Binding::Stage::Assigning:
            return "Binding VTX - keep it powered on";
        case gs::avatar::Binding::Stage::Reconnecting:
            return "Binding: waiting for the VTX to restart";
        case gs::avatar::Binding::Stage::Verifying:
            return "Binding: checking video";
        default:
            return "Press the bind button on the VTX. The LED should turn red. Pairing can take up to 1 minute";
        }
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
// The radio can keep receiving control traffic after pictures stop. Both overlays
// use the last video timestamp while holding m_status_mutex.
bool AndroidAvatarTransport::hasRecentVideoLocked() const
{
    const int64_t last_picture_ms = m_last_picture_ms;
    return m_state == State::Receiving && m_status.receiving && last_picture_ms != 0 && steadyMs() - last_picture_ms <= kNoVideoMs;
}

//===================================================================================
//===================================================================================
// Channel, estimated video SNR, picture, rate and VTX status.
std::vector<gs::imgui::ExternalLinkChip> AndroidAvatarTransport::overlayChips() const
{
    const std::lock_guard<std::mutex> lock(m_status_mutex);
    std::vector<gs::imgui::ExternalLinkChip> chips = {{gs::avatar::channelName(channelOf(gs::avatar::settings().channel_mhz).mhz), false}};
    if (m_state != State::Receiving)
    {
        return chips;
    }
    // The demodulator estimates SNR from symbol errors even on adapters without dBm calibration.
    const bool video = hasRecentVideoLocked();
    const float snr_db = video ? m_status.quality_db : 0.0f;
    chips.push_back({snr_db == 0.0f ? "SNR: -" : "SNR: " + std::to_string(std::lround(snr_db)) + " dB",
                     snr_db != 0.0f && snr_db < kLeastSnrDb});
    if (!video)
    {
        return chips;
    }
    const int height = m_decoder.stats().height;
    chips.push_back({(height > 0 ? std::to_string(height) + "p " : std::string()) + std::to_string(std::lround(m_rates.pictures.received())) + " FPS", false});
    chips.push_back({std::to_string(std::lround(m_rates.pictures.shown())), m_rates.pictures.low()});
    const long tenths = std::lround(m_rates.megabits * 10.0f);
    chips.push_back({std::to_string(tenths / 10) + "." + std::to_string(tenths % 10) + " Mbit/s", false});
    if (m_status.vtx)
    {
        chips.push_back({"VTX " + std::to_string(std::lround(m_status.vtx->celsius)) + " °C", false});
    }
    return chips;
}

//===================================================================================
//===================================================================================
// Gauge from the same SNR as the status chip, capped by block loss and empty without recent video.
float AndroidAvatarTransport::videoQuality() const
{
    const std::lock_guard<std::mutex> lock(m_status_mutex);
    if (!hasRecentVideoLocked())
    {
        return 0.0f;
    }
    const float quality = std::clamp((m_status.quality_db - kLeastSnrDb) / (kBestSnrDb - kLeastSnrDb), 0.0f, 1.0f);
    return std::min(quality, 1.0f - std::min(1.0f, m_rates.lost * 4.0f));
}

//===================================================================================
//===================================================================================
bool AndroidAvatarTransport::startExternalRecording(const std::string& path)
{
    m_recorder.start(path);
    return true;
}

//===================================================================================
//===================================================================================
void AndroidAvatarTransport::stopExternalRecording()
{
    m_recorder.stop();
}

//===================================================================================
//===================================================================================
void AndroidAvatarTransport::waitForExternalRecording()
{
    m_recorder.wait();
}

//===================================================================================
//===================================================================================
bool AndroidAvatarTransport::isExternalRecording() const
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
// Saves processor time without a delay, see there.
void AndroidAvatarTransport::afterEvents()
{
    RealtekIqStream::restBetweenBanks();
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
        // Nothing is sent before the goggles are known to be off, but the driver could do it by itself.
        radio->SetTxPower(0);
        m_chip = *chip;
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
            const uint32_t binding_id = gs::avatar::bindingId();
            if (!settings.isPaired() && binding_id == 0)
            {
                setState(State::NotPaired);
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                continue;
            }
            const gs::avatar::Channel& channel = channelOf(settings.channel_mhz);
            tune(*radio, channel);
            receiveVtx(*radio, stream, channel, settings, binding_id);
        }
    }
    catch (const std::exception& ex)
    {
        abandonRadio(*radio, ex.what());
    }
    setState(State::Starting);
    gs::avatar::setVtxReport({});
}

//===================================================================================
//===================================================================================
// Both chips can record all blocks.
gs::avatar::VideoMode AndroidAvatarTransport::videoMode() const
{
    return gs::avatar::VideoMode::AllBlocks;
}

//===================================================================================
//===================================================================================
// The RTL8822E gives the converters of one antenna at a time.
gs::avatar::PieceFormat AndroidAvatarTransport::pieceFormat() const
{
    return m_chip == RealtekIqChip::Rtl8822B ? gs::avatar::PieceFormat::BothAntennas : gs::avatar::PieceFormat::OneAntenna;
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
// Reads the IDs from the beacons of the goggles, on whichever channel they are. Two beacons must have the same ones, as
// with a strong disturbance a corrected beacon can rarely contain a wrong ID, which would then be saved.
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
        std::optional<gs::avatar::BeaconIds> before;
        listen(stream, channel, [&](const BeaconReader::Found* found)
               {
                   const std::optional<gs::avatar::BeaconIds> ids = found != nullptr && found->message ? gs::avatar::beaconIds(*found->message) : std::nullopt;
                   if (ids && ids->vtx)
                   {
                       if (before && before->goggles == ids->goggles && before->vtx == ids->vtx)
                       {
                           LOGI("Avatar: paired on {} MHz", channel.mhz);
                           gs::avatar::finishPairing(ids->goggles, *ids->vtx, channel.mhz);
                       }
                       before = ids;
                   }
                   // Goggles without a VTX yet: it may come at any time.
                   steps = ids ? 0 : steps + 1;
                   return wanted() && steps < kStepsPerChannel;
               });
    }
}

//===================================================================================
//===================================================================================
// Mean size of the samples of the stronger antenna, for the log.
static int strengthOf(const std::vector<uint64_t>& samples)
{
    constexpr size_t kEvery = 7;
    const auto part = [](uint64_t sample, int shift) { return static_cast<double>(static_cast<int64_t>(sample << (52 - shift)) >> 52); };
    std::array<double, 2> sums = {};
    size_t count = 0;
    for (size_t n = 0; n < samples.size(); n += kEvery, count++)
    {
        sums[0] += std::pow(part(samples[n], 0), 2) + std::pow(part(samples[n], 12), 2);
        sums[1] += std::pow(part(samples[n], 44), 2) + std::pow(part(samples[n], 32), 2);
    }
    return static_cast<int>(std::lround(std::sqrt(std::max(sums[0], sums[1]) / static_cast<double>(std::max<size_t>(count, 1)))));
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
    whileStreaming(stream, [&] { stream.startSchedule(makeSchedule({kFrame, kFrame, kFrame, kFrame})); }, [&]
                   {
                       BeaconReader reader(channel.beaconOffsetHz());
                       Recordings recordings(stream, false);
                       std::vector<std::vector<uint64_t>> looks;
                       uint8_t tag = RealtekIqStream::kNoSteering >> 24;
                       int steps = 0;
                       int unreadable = 0;
                       // For the log, for each gain: looks, those with a beacon, those that were read, and the strongest signal.
                       std::array<std::array<int, 4>, kListeningGains.size()> heard_at{};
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
                           std::vector<uint64_t>& samples = looks.emplace_back(recordings.bank(*recording, 0), recordings.bank(*recording, 0) + RealtekIqStream::kBankSamples);
                           samples.insert(samples.end(), recordings.bank(*recording, 1), recordings.bank(*recording, 1) + RealtekIqStream::kBankSamples);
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
                           std::array<int, 4>& at_gain = heard_at[gain];
                           at_gain[0]++;
                           at_gain[1] += found ? 1 : 0;
                           at_gain[2] += found && found->message ? 1 : 0;
                           for (const std::vector<uint64_t>& look : looks)
                           {
                               at_gain[3] = std::max(at_gain[3], strengthOf(look));
                           }
                           looks.clear();
                           if (!heard(found ? &*found : nullptr))
                           {
                               for (size_t n = 0; n < heard_at.size(); n++)
                               {
                                   LOGI("Avatar: listened on {} MHz with gain {:#x}: {} looks, {} beacons, {} read, level {}", channel.mhz, kListeningGains[n], heard_at[n][0], heard_at[n][1], heard_at[n][2], heard_at[n][3]);
                               }
                               return;
                           }
                           // Goggles right beside the adapter are too strong for the first gain: their beacons were found
                           // in all recordings, but none could be read, and so they seemed to be off.
                           unreadable = found && !found->message ? unreadable + 1 : 0;
                           if ((!found && ++steps % kStepsPerFrame == 0) || unreadable == kStepsUntilUnreadable)
                           {
                               gain = (gain + 1) % kListeningGains.size();
                               stream.setGain(0, kListeningGains[gain]);
                               stream.setGain(1, kListeningGains[gain]);
                               unreadable = 0;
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
// For the receiver.
gs::avatar::Receiver::VtxSettings AndroidAvatarTransport::vtxSettingsOf(const gs::avatar::Settings& settings, const gs::avatar::VtxRequests& requests)
{
    static_assert(gs::avatar::kVtxPowerSetting == gs::avatar::kPowerSetting);
    gs::avatar::Receiver::VtxSettings all;
    for (const gs::avatar::VtxSetting& setting : gs::avatar::vtxSettings())
    {
        all[setting.number] = gs::avatar::settingValue(settings.vtxValue(setting));
    }
    if (const auto& format = requests.format)
    {
        all[gs::avatar::kPictureSizeSetting] = gs::avatar::settingValue(gs::avatar::PictureSize{format->width, format->height, format->rate});
    }
    if (requests.recording)
    {
        all[*requests.recording ? gs::avatar::kStartRecordingSetting : gs::avatar::kStopRecordingSetting] = gs::avatar::settingValue(0);
    }
    if (requests.format_storage)
    {
        all[gs::avatar::kFormatStorageSetting] = gs::avatar::settingValue(0);
    }
    return all;
}

//===================================================================================
//===================================================================================
bool AndroidAvatarTransport::isWanted(const gs::avatar::Settings& settings, uint32_t binding_id) const
{
    gs::avatar::Settings now = gs::avatar::settings();
    // These can change at any time.
    now.vtx_values = settings.vtx_values;
    return now == settings && !controlStopRequested() && gs::avatar::bindingId() == binding_id && !gs::avatar::pairingWanted();
}

//===================================================================================
//===================================================================================
// Listen before sending. During direct binding wait for all nearby Avatar goggles on
// this channel to go quiet, since a search initially addresses any VTX in bind mode.
void AndroidAvatarTransport::receiveVtx(IRadio& radio, RealtekIqStream& stream, const gs::avatar::Channel& channel, const gs::avatar::Settings& settings, uint32_t binding_id)
{
    LOGI("Avatar: receiving on {} MHz", channel.mhz);
    gs::avatar::clearStatistics();
    setState(State::Preparing);
    gs::avatar::BeaconPackets packets(channel.beaconOffsetHz(), packetHeader());
    const gs::avatar::VideoMode mode = videoMode();
    const bool pieces = mode == gs::avatar::VideoMode::AllBlocks;
    // Longer than the receiver, which fills it. An empty one stands for the end of a picture.
    VideoQueue video([this](const std::vector<uint8_t>& nal) { nal.empty() ? onPictureEnd() : onNal(nal.data(), nal.size()); });
    const uint32_t goggles = binding_id ? binding_id : settings.goggles;
    gs::avatar::Receiver receiver({settings.channel_mhz, goggles, settings.vtx, mode, pieceFormat(), binding_id != 0, m_call_shift}, pieces ? kPieceDecoders : kDecoders,
                                  {[&video](const uint8_t* data, size_t size) { video.add(data, size); },
                                   [&video] { video.add(nullptr, 0); },
                                   [this](const uint8_t* data, size_t size) { m_telemetry.feed(data, size); },
                                   [this] { m_telemetry.gap(); },
                                   // With pieces they keep all cores of a headset busy, but a beacon must not be late.
                                   [pieces] { raiseThreadPriority(pieces ? kDisplay : kUrgentDisplay); }});
    {
        std::atomic<bool> ended = {false};
        std::atomic<bool> prepared = {false};
        const Worker preparing(ended, [&]
                               {
                                   const Clock::time_point start = Clock::now();
                                   packets.prepare(receiver.beacons(), m_call_shift, kDecoders, [&ended] { return !ended.load(); });
                                   prepared = true;
                                   LOGI("Avatar: the beacons took {} ms", std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count());
                               });
        int silent = 0;
        listen(stream, channel, [&](const BeaconReader::Found* found)
               {
                   const std::optional<gs::avatar::BeaconIds> ids = found != nullptr && found->message ? gs::avatar::beaconIds(*found->message) : std::nullopt;
                   if (ids && (binding_id || ids->goggles == goggles))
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
                   return isWanted(settings, binding_id) && (silent < kStepsUntilSilent || !prepared);
               });
    }
    if (!isWanted(settings, binding_id))
    {
        return;
    }
    // Those for the other frequencies, which the second call needs. They would take the time from the decoding of a video, so
    // they wait while there is one. They are needed after it: on the Oculus Go one of ten beacons that were not prepared was late.
    std::atomic<bool> calls_ended = {false};
    const auto pause_for_video = [&]
    {
        while (!calls_ended && receiver.status().receiving)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        return !calls_ended;
    };
    const Worker preparing_others(calls_ended, [&, first = m_call_shift]() mutable
                                  {
                                      // After a binding there are none yet. Those that a link needs all the time are made when they
                                      // are sent for the first time.
                                      size_t n = 1;
                                      while (!calls_ended && receiver.isBinding())
                                      {
                                          std::this_thread::sleep_for(std::chrono::milliseconds(200));
                                          first = receiver.beaconShift();
                                          n = 0;
                                      }
                                      for (; n < gs::avatar::kCallShiftsHz.size(); n++)
                                      {
                                          packets.prepare(receiver.beacons(), (first + n) % gs::avatar::kCallShiftsHz.size(), 1, pause_for_video);
                                      }
                                  });
    setState(binding_id ? State::Binding : State::Receiving);
    const int power = wantedPower();
    applyPower(radio, power);
    const auto start = [&]
    {
        if (pieces)
        {
            // Words of the converters, 10 million in a second.
            stream.prepareRadio(gs::avatar::PieceGain::kLeast, 3, 11);
            stream.startPieces(makePieces());
            return;
        }
        stream.prepareRadio(gs::avatar::GainControl::kFirst, 2, 4);
        stream.startSchedule(makeSchedule(gs::avatar::roundPlan().intervals()));
    };
    whileStreaming(stream, start, [&]
                   {
                       {
                           Sending sending;
                           const Worker sender(sending.ended, [&]
                                               {
                                                   try
                                                   {
                                                       send(radio, stream, receiver, packets, sending);
                                                   }
                                                   catch (const std::exception& ex)
                                                   {
                                                       // Nothing may leave a thread. The one that collects gives the adapter up.
                                                       LOGW("Avatar: the beacons ended: {}", ex.what());
                                                       sending.failed = true;
                                                   }
                                               });
                           collect(radio, stream, receiver, sending, settings, binding_id, power);
                       }
                       // The last beacon has to leave the adapter.
                       std::this_thread::sleep_for(std::chrono::microseconds(3 * kFrameTicks / kTicksPerUs));
                   });
    radio.SetTxPower(0);
}

//===================================================================================
//===================================================================================
// Called by the menu. Only the control thread may use the radio, it takes the new power within kSettingsPeriod.
void AndroidAvatarTransport::setTxPower(const gs::core::TxPowers& powers)
{
    m_tx_powers = powers;
}

//===================================================================================
//===================================================================================
// Sets the power of the beacons that the VTX needs all the time. A step is 0.5 dB with an RTL8822B and 0.25 dB with an
// RTL8822E. The VTX hears even 0 in the same room.
void AndroidAvatarTransport::applyPower(IRadio& radio, int power)
{
    LOGI("Avatar: sending power {} on adapter {}", power, adapterSlot());
    radio.SetTxPower(static_cast<uint8_t>(power));
}

//===================================================================================
//===================================================================================
// Hands the recordings to the decoders, and does what they say about the time and the gain of the next ones.
void AndroidAvatarTransport::collect(IRadio& radio, RealtekIqStream& stream, gs::avatar::Receiver& receiver, Sending& sending, gs::avatar::Settings settings, uint32_t binding_id, int power)
{
    const bool pieces = videoMode() == gs::avatar::VideoMode::AllBlocks;
    const gs::avatar::RecordingPlan& plan = pieces ? gs::avatar::piecePlan() : gs::avatar::roundPlan();
    Recordings recordings(stream, pieces);
    const bool one_antenna = pieceFormat() == gs::avatar::PieceFormat::OneAntenna;
    std::vector<uint64_t> piece;
    std::array<gs::avatar::PieceGain, 2> piece_gains;
    // With an RTL8822E instead.
    gs::avatar::AntennaChoice antenna_choice;
    const auto gainIndexOf = [&](size_t antenna) { return (one_antenna ? antenna_choice.gain(antenna) : piece_gains[antenna]).index(); };
    // Of the last tenth of a second.
    std::array<float, 2> strengths = {};
    // From the start of a piece until this thread has it.
    int64_t longest_delay = 0;
    // Pieces that USB sent too late, and those that it did not send at all.
    uint32_t damaged = 0;
    uint32_t usb_lost = 0;
    std::optional<uint32_t> last_number;
    // For the Statistics overlay, of the second that runs.
    int64_t second_delay = 0;
    uint32_t second_damaged = 0;
    uint32_t second_sent = 0;
    uint32_t second_missed = 0;
    uint64_t decoded_pictures = m_decoder.stats().decoded_frames;
    gs::avatar::Receiver::Status before;
    gs::avatar::Receiver::Status logged;
    uint32_t pictures = m_pictures;
    // Pictures of any mode that reached the display.
    uint32_t shown = gs::latency::shownFrames();
    gs::ShownPictures picture_rates;
    uint32_t sent = 0;
    uint32_t late = 0;
    uint32_t missed = 0;
    Clock::time_point published = Clock::now();
    Clock::time_point next_log = published + kLogPeriod;
    gs::avatar::VtxRequests requests;
    gs::avatar::Receiver::VtxSettings vtx_settings;
    std::optional<std::pair<gs::avatar::Binding::Stage, size_t>> logged_binding;
    Clock::time_point next_settings = Clock::now();
    while (true)
    {
        // Not for each of the 559 pieces of a second: the settings have maps, and comparing and copying them takes its time.
        if (const Clock::time_point now = Clock::now(); now >= next_settings)
        {
            next_settings = now + kSettingsPeriod;
            if (!isWanted(settings, binding_id))
            {
                break;
            }
            const gs::avatar::Settings wanted = gs::avatar::settings();
            if (const int wanted_power = wantedPower(); wanted_power != power)
            {
                power = wanted_power;
                applyPower(radio, power);
            }
            if (binding_id)
            {
                const auto status = receiver.status();
                using Stage = gs::avatar::Binding::Stage;
                if (const std::pair now(status.binding, status.shift); now != logged_binding)
                {
                    logged_binding = now;
                    // The numbers belong to the step that ended.
                    LOGI("Avatar: binding, step {}, beacons at {:+.0f} kHz; before: {} beacons, {} late, {} missed, one took up to {:.1f} ms, {} recordings of {} with a signal", static_cast<int>(status.binding),
                         gs::avatar::kCallShiftsHz[status.shift] / 1000, sending.sent - sent, sending.late - late, sending.missed - missed, sending.longest_making_us.exchange(0) / 1000.0,
                         status.with_signal - logged.with_signal, status.recordings - logged.recordings);
                    logged = status;
                    sent = sending.sent;
                    late = sending.late;
                    missed = sending.missed;
                }
                if (status.binding == Stage::Bound)
                {
                    m_call_shift = status.shift;
                    gs::avatar::finishPairing(binding_id, status.binding_vtx, settings.channel_mhz, true);
                    // The link goes on, see Link::goOnAfterBinding(). The user may have cancelled the binding meanwhile.
                    settings = gs::avatar::settings();
                    if (settings.goggles != binding_id || settings.vtx != status.binding_vtx)
                    {
                        break;
                    }
                    binding_id = 0;
                    setState(State::Receiving);
                    published = now;
                    next_log = now + kLogPeriod;
                    continue;
                }
                if (status.binding == Stage::Failed || status.binding == Stage::Multiple)
                {
                    gs::avatar::failBinding(binding_id, status.binding == Stage::Multiple ?
                        "Multiple VTXs in bind mode" : "Binding failed: no confirmed video");
                    break;
                }
                const std::lock_guard<std::mutex> lock(m_status_mutex);
                m_status.binding = status.binding;
            }
            else
            {
                requests = gs::avatar::waitingRequests();
                vtx_settings = vtxSettingsOf(wanted, requests);
                receiver.setVtx(vtx_settings);
            }
        }
        if (const std::optional<Recordings::Recording> recording = recordings.next())
        {
            // On the clock of sending.now().
            int64_t recorded = 0;
            {
                const uint32_t first_start = plan.firstStart(recording->place.number, recording->place.start);
                const std::lock_guard<std::mutex> lock(sending.mutex);
                for (uint32_t bank = recording->first_bank; bank < recording->first_bank + recordings.banksOfEach(); bank++)
                {
                    const uint32_t bank_sent = stream.scheduleReport(bank).sent;
                    recorded = sending.clock.add(first_start, bank_sent, ticksOf(stream.arrival(bank))) - static_cast<int32_t>(bank_sent - recording->place.start);
                }
            }
            if (pieces)
            {
                static_assert(RealtekIqStream::kBankSamples == gs::avatar::Unfolder::kWords);
                if (!stream.takePiece(recording->first_bank, piece))
                {
                    continue;
                }
                // Gain control needs the samples too. Read them before giving the buffer to the decoder.
                const float level_a = one_antenna ? gs::avatar::Unfolder::levelOfOne(piece.data()) : gs::avatar::Unfolder::level(piece.data(), 0);
                const float level_b = one_antenna ? 0.0f : gs::avatar::Unfolder::level(piece.data(), 1);
                receiver.exchangePiece(recording->place, piece);
                const int64_t delay = sending.now().value_or(recorded) - recorded;
                longest_delay = std::max(longest_delay, delay);
                second_delay = std::max(second_delay, delay);
                usb_lost += last_number && recording->place.number > *last_number ? recording->place.number - *last_number - 1 : 0;
                last_number = recording->place.number;
                const RealtekIqStream::ScheduleReport report = stream.scheduleReport(recording->first_bank);
                const uint32_t too_late = gs::avatar::isPieceDamaged(recording->place.number, report.start, report.sent) ? 1 : 0;
                damaged += too_late;
                second_damaged += too_late;
                if (one_antenna)
                {
                    const auto& look = stream.probe(recording->first_bank);
                    const RealtekIqStream::ScheduleReport::Used used = report.used();
                    const gs::avatar::AntennaChoice::Change change =
                        antenna_choice.add(recording->place.number, used.antenna, used.gains, level_a,
                                           look ? std::optional(gs::avatar::Unfolder::levelOfFew(look->data(), look->size())) : std::nullopt);
                    for (int antenna = 0; antenna < 2; antenna++)
                    {
                        if (const std::optional<int> gain = change.gains[static_cast<size_t>(antenna)])
                        {
                            stream.setGain(antenna, *gain);
                        }
                    }
                    if (change.antenna)
                    {
                        stream.useConverter(*change.antenna);
                    }
                }
                for (size_t antenna = 0; antenna < (one_antenna ? 0 : piece_gains.size()); antenna++)
                {
                    constexpr float kSmoothing = 0.02f;
                    strengths[antenna] += kSmoothing * (piece_gains[antenna].strength() - strengths[antenna]);
                    if (const std::optional<int> gain = piece_gains[antenna].add(recording->place.number, recorded, antenna == 0 ? level_a : level_b))
                    {
                        const int64_t from = sending.now().value_or(recorded);
                        stream.setGain(static_cast<int>(antenna), *gain);
                        piece_gains[antenna].changed(from, sending.now().value_or(recorded));
                    }
                }
            }
            else
            {
                receiver.add(recording->place, recordings.bank(*recording, 0), recordings.bank(*recording, 1), RealtekIqStream::kBankSamples, kSamples);
            }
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

        const Clock::time_point now = Clock::now();
        if (binding_id || now - published < kStatusPeriod)
        {
            continue;
        }
        const float seconds = std::chrono::duration<float>(now - published).count();
        published = now;
        const gs::avatar::Receiver::Status status = receiver.status();
        if (status.receiving)
        {
            m_call_shift = status.shift;
        }
        const uint32_t pictures_now = m_pictures;
        const uint32_t shown_now = gs::latency::shownFrames();
        if (m_screen_lent)
        {
            // The display shows a recording.
            picture_rates = {};
        }
        else
        {
            picture_rates.update(pictures_now - pictures, shown_now - shown, seconds);
        }
        Rates rates;
        rates.pictures = picture_rates;
        rates.megabits = static_cast<float>(status.video_bytes - before.video_bytes) * 8e-6f / seconds;
        const auto lost = static_cast<float>(status.blocks_lost - before.blocks_lost);
        rates.lost = lost / std::max(1.0f, lost + static_cast<float>(status.blocks - before.blocks));
        std::string confirmed;
        for (const uint8_t setting : status.settings_taken)
        {
            confirmed += before.settings_taken.count(setting) == 0 ? ' ' + std::to_string(setting) : "";
        }
        if (!confirmed.empty())
        {
            LOGI("Avatar: the VTX confirmed its settings{}", confirmed);
        }
        for (const uint8_t setting : status.settings_ignored)
        {
            if (before.settings_ignored.count(setting) == 0)
            {
                LOGW("Avatar: the VTX did not confirm its setting {}", setting);
            }
        }
        // Also those that were ignored: otherwise the VTX would do it at some later time, when nobody expects it.
        const auto isDone = [&status](uint8_t setting) { return status.settings_taken.count(setting) != 0 || status.settings_ignored.count(setting) != 0; };
        gs::avatar::VtxRequests done;
        if (requests.format && isDone(gs::avatar::kPictureSizeSetting))
        {
            done.format = requests.format;
        }
        if (requests.recording && isDone(*requests.recording ? gs::avatar::kStartRecordingSetting : gs::avatar::kStopRecordingSetting))
        {
            done.recording = requests.recording;
        }
        done.format_storage = requests.format_storage && isDone(gs::avatar::kFormatStorageSetting);
        if (requests.format_storage && status.settings_taken.count(gs::avatar::kFormatStorageSetting) != 0)
        {
            LOGI("Avatar: the VTX formats its storage");
        }
        using Progress = gs::avatar::VtxReport::Progress;
        gs::avatar::VtxReport report;
        const size_t told = status.settings_taken.size() + status.settings_ignored.size();
        // Not every VTX has all of them, which matters only for those that the user changed.
        const gs::avatar::Settings changed = gs::avatar::settings();
        const bool ignored = std::any_of(status.settings_ignored.begin(), status.settings_ignored.end(),
                                         [&changed](uint8_t setting) { return changed.vtx_values.count(setting) != 0 || setting == gs::avatar::kPictureSizeSetting; });
        report.progress = told < vtx_settings.size() ? Progress::Waiting : ignored ? Progress::Ignored : Progress::Done;
        if (status.picture_size)
        {
            report.format = {status.picture_size->width, status.picture_size->height, status.picture_size->rate};
        }
        report.connected = status.receiving;
        report.recording = status.receiving && status.recording.value_or(false);
        if (status.receiving && status.storage)
        {
            report.storage = gs::avatar::storageName(status.storage->free_tenths, status.storage->missing) + (status.storage->free_tenths > 0 ? " free" : "");
            report.has_storage = !status.storage->missing;
            gs::avatar::learnVtxStorage(settings.vtx, status.storage->free_tenths);
            report.storage_low = gs::avatar::isVtxStorageLow(settings.vtx, status.storage->free_tenths, status.storage->missing);
        }
        if (status.storage && (!before.storage || status.storage->missing != before.storage->missing ||
                               status.storage->free_tenths != before.storage->free_tenths))
        {
            LOGI("Avatar: free storage of the VTX: {}", gs::avatar::storageName(status.storage->free_tenths, status.storage->missing));
        }
        if (status.recording.value_or(false) != before.recording.value_or(false))
        {
            LOGI("Avatar: the VTX {}", status.recording.value_or(false) ? "records" : "does not record any more");
        }
        gs::avatar::setVtxReport(report);
        // After the report, so that another press in between does not begin the same again.
        gs::avatar::finishRequests(done);
        if (status.step.modulation != before.step.modulation || status.step.frames != before.step.frames)
        {
            LOGI("Avatar: asking the VTX for modulation {} now, each block {} times, quality {:.1f} dB", status.step.modulation, status.step.frames, status.quality_db);
        }
        if (m_chip == RealtekIqChip::Rtl8822B)
        {
            // The RTL8812EU was not measured.
            rates.dbm = pieces ? std::array{strengths[0] + kPieceDbm, strengths[1] + kPieceDbm}
                               : std::array{status.strength_db[0] + kRecordingDbm, status.strength_db[1] + kRecordingDbm};
        }
        {
            gs::avatar::StatisticsSecond second;
            second.measured = true;
            second.receiving = status.receiving;
            second.signal = status.with_signal - before.with_signal > (status.recordings - before.recordings) / 4;
            second.calls = status.calls;
            second.dbm = rates.dbm;
            if (pieces)
            {
                // One step of the index is 1 dB less.
                second.gain_db = {gs::avatar::GainControl::kMost - gainIndexOf(0), gs::avatar::GainControl::kMost - gainIndexOf(1)};
            }
            second.quality_db = status.quality_db;
            second.worst_quality_db = receiver.takeWorstQuality();
            second.bits = status.bits_per_carrier > 0 ? status.bits_per_carrier : 2 * (status.step.modulation - 1);
            second.copies = pieces ? status.step.frames : plan.frames_per_round;
            // The fastest modulation has 6 bits.
            constexpr float kMostMegabits = 23.5f;
            second.room = kMostMegabits * static_cast<float>(second.bits) / 6.0f / static_cast<float>(second.copies);
            second.video = rates.megabits;
            second.steps_up = static_cast<int>(status.steps_up - before.steps_up);
            second.steps_down = static_cast<int>(status.steps_down - before.steps_down);
            second.blocks = static_cast<uint32_t>(status.blocks - before.blocks);
            second.blocks_lost = static_cast<uint32_t>(status.blocks_lost - before.blocks_lost);
            const auto failed = static_cast<uint32_t>(status.failed - before.failed);
            const uint32_t damaged_now = std::exchange(second_damaged, 0);
            second.failed_air = failed - std::min(failed, damaged_now);
            second.failed_usb = damaged_now + std::exchange(usb_lost, 0);
            second.failed_gs = static_cast<uint32_t>(status.left_out - before.left_out);
            const uint32_t sent_now = sending.sent;
            const uint32_t missed_now = sending.missed + sending.late;
            second.beacons = sent_now - std::exchange(second_sent, sent_now);
            second.beacons_missed = missed_now - std::exchange(second_missed, missed_now);
            if (status.receiving && status.vtx)
            {
                second.vtx = {status.vtx->snr_db, status.vtx->volts, status.vtx->celsius};
            }
            second.pictures = static_cast<float>(pictures_now - pictures) / seconds;
            second.shown = static_cast<float>(shown_now - shown) / seconds;
            const uint64_t decoded_now = m_decoder.stats().decoded_frames;
            // It counts from 0 when it starts anew.
            second.decoded = decoded_now >= decoded_pictures ? static_cast<float>(decoded_now - decoded_pictures) / seconds : 0.0f;
            decoded_pictures = decoded_now;
            second.load = static_cast<float>(status.decoding_ms - before.decoding_ms) / (1000.0f * seconds * static_cast<float>(pieces ? kPieceDecoders : kDecoders));
            second.delay_ms = static_cast<float>(std::exchange(second_delay, 0)) / kTicksPerUs / 1000.0f;
            gs::avatar::addStatistics(second);
        }
        before = status;
        pictures = pictures_now;
        shown = shown_now;
        {
            const std::lock_guard<std::mutex> lock(m_status_mutex);
            m_status = status;
            m_rates = rates;
        }
        if (now >= next_log)
        {
            next_log = now + kLogPeriod;
            const uint64_t decoded = (status.recordings - status.left_out) - (logged.recordings - logged.left_out);
            LOGI("Avatar: {} recordings, {} left out, {} with a signal, {:.1f} ms each; {} blocks, {} lost, {} bits, {:.1f} dB; {} FPS, {} shown, {:.1f} Mbit/s; {} beacons, {} late, {} missed; call {}, {}, offset {:.0f}",
                 status.recordings - logged.recordings, status.left_out - logged.left_out, status.with_signal - logged.with_signal,
                 (status.decoding_ms - logged.decoding_ms) / static_cast<double>(std::max<uint64_t>(decoded, 1)), status.blocks - logged.blocks,
                 status.blocks_lost - logged.blocks_lost, status.bits_per_carrier, status.quality_db, std::lround(rates.pictures.received()), std::lround(rates.pictures.shown()), rates.megabits,
                 sending.sent - sent, sending.late - late, sending.missed - missed, status.calls, status.in_step ? "in step" : "not in step", status.offset.value_or(0.0));
            if (status.receiving && status.vtx)
            {
                LOGI("Avatar: the VTX has {:.1f} V and {:.0f} C, and hears the beacons at {:.1f} dB", status.vtx->volts, status.vtx->celsius, status.vtx->snr_db);
            }
            if (rates.dbm)
            {
                LOGI("Avatar: {:.1f} dBm at antenna A, {:.1f} dBm at B", (*rates.dbm)[0], (*rates.dbm)[1]);
            }
            if (pieces)
            {
                LOGI("Avatar: up to {} pieces waited for a thread, {} needed only one antenna; less video {} times, {} of them for that", receiver.takeMostWaiting(), status.one_antenna - logged.one_antenna,
                     status.steps_down - logged.steps_down, status.steps_for_backlog - logged.steps_for_backlog);
            }
            logged = status;
            sent = sending.sent;
            late = sending.late;
            missed = sending.missed;
            if (pieces)
            {
                LOGI("Avatar: gain {:#x} and {:#x}, antenna {}, pieces up to {:.1f} ms old, {} damaged, {} stray packets", gainIndexOf(0), gainIndexOf(1),
                     !one_antenna ? "A and B" : antenna_choice.antenna() == 0 ? "A" : "B",
                     static_cast<double>(std::exchange(longest_delay, 0)) / kTicksPerUs / 1000, std::exchange(damaged, 0), stream.strayPackets());
            }
        }
    }
}

//===================================================================================
//===================================================================================
// The adapter lets a packet out at the exact time by itself; it only has to be there before, and not so early that it
// leaves with the opening for the frame before.
void AndroidAvatarTransport::send(IRadio& radio, RealtekIqStream& stream, gs::avatar::Receiver& receiver, gs::avatar::BeaconPackets& packets, Sending& sending)
{
    raiseThreadPriority();
    const bool pieces = receiver.plan().frames_per_round == 1;
    // Decoding all pieces takes nearly everything a headset has. With one beacon in stock a thread that is late does no harm:
    // on the Oculus Go one of ten came too late without, and the VTX repeats its blocks then.
    gs::avatar::BeaconSchedule schedule(receiver.plan().first_beacon, kEarliestTicks, pieces);
    // Pages of the packet memory that are free while no packet waits there.
    std::optional<uint32_t> all_pages;
    // There is room for the next beacon.
    bool checked = false;
    std::deque<gs::avatar::BeaconPackets::Packet> next;
    const auto packetFor = [&](int64_t frame) -> gs::avatar::BeaconPackets::Packet
    {
        const std::optional<gs::avatar::BeaconMessage> message = receiver.beaconFor(frame);
        const Clock::time_point start = Clock::now();
        gs::avatar::BeaconPackets::Packet packet = message ? packets.packet(*message, receiver.beaconShift(), !receiver.isBinding()) : nullptr;
        const auto making = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count());
        sending.longest_making_us = std::max<uint32_t>(sending.longest_making_us, making);
        return packet;
    };
    // Instead of `next` when it begins with a binding, as no packet is prepared then.
    std::optional<gs::avatar::BeaconQueue> queue;
    bool binding = receiver.isBinding();
    if (binding)
    {
        queue.emplace(gs::avatar::Binding::kFramesAhead, packetFor, [] { raiseThreadPriority(); });
    }
    const auto dropFirst = [&]
    {
        if (!queue)
        {
            next.pop_front();
        }
    };
    int failed = 0;
    while (!sending.ended)
    {
        while (!queue && next.size() < kFramesAhead)
        {
            next.push_back(packetFor(schedule.frame() + static_cast<int64_t>(next.size())));
        }
        const std::optional<int64_t> now = sending.now();
        if (!now)
        {
            std::this_thread::sleep_for(std::chrono::microseconds(200));
            continue;
        }
        // Not before the first recording: only the start of the stream divides the packet memory.
        if (pieces && !all_pages)
        {
            all_pages = freePages(stream);
        }
        const gs::avatar::BeaconSchedule::Next step = schedule.next(*now);
        const int64_t wait = pieces && !checked ? std::min(step.wait, step.wait_to_check) : step.wait;
        // One that is too late goes at once, or the next one would be late too.
        if (wait > 0 && !step.late)
        {
            std::this_thread::sleep_for(std::chrono::microseconds(std::min<int64_t>(wait / kTicksPerUs + 1, 20000)));
            continue;
        }
        const std::optional<gs::avatar::BeaconPackets::Packet> ready = queue ? queue->at(schedule.frame()) : next.front();
        if (!ready && !step.late)
        {
            std::this_thread::sleep_for(std::chrono::microseconds(500));
            continue;
        }
        const gs::avatar::BeaconPackets::Packet packet = ready.value_or(nullptr);
        if (packet == nullptr || step.late)
        {
            sending.late += packet != nullptr || !ready ? 1 : 0;
            dropFirst();
            schedule.done(false);
            checked = false;
            continue;
        }
        if (pieces && !checked)
        {
            // More are still there when something else had the radio at an opening, such as the Bluetooth part of an RTL8822BU.
            // They leave at the next ones. Another one behind them would be a frame late, and so would all that follow. After six
            // such misses the packet memory was full, an upload broke off in the middle, and the adapter sent nothing more. A
            // packet that has left gave its pages back.
            const uint32_t pages_with_one_more = static_cast<uint32_t>((step.waiting + 1) * (packet->size() / kPageSize)) - kPagesOfQueue;
            checked = *all_pages < freePages(stream) + pages_with_one_more;
            if (!checked)
            {
                sending.missed++;
                dropFirst();
                schedule.done(false);
            }
            // Reading took its time.
            continue;
        }
        dropFirst();
        checked = false;
        if (binding && !receiver.isBinding())
        {
            binding = false;
            queue->setFrames(kFramesAhead);
        }
        sending.sent++;
        failed = radio.send_packet(packet->data(), packet->size()) ? 0 : failed + 1;
        schedule.done(failed == 0);
        if (failed == kFailedSends)
        {
            sending.failed = true;
            return;
        }
    }
}

//===================================================================================
//===================================================================================
// Completes the pictures for the decoder and the recording.
void AndroidAvatarTransport::onNal(const uint8_t* data, size_t size)
{
    // It comes after onPictureEnd(), so the assembler would put it in front of the next picture. No player needs it.
    constexpr int kSuffixSei = 40;
    if (size > 0 && ((data[0] >> 1) & 63) == kSuffixSei)
    {
        return;
    }
    m_repair.push(data, size, [this](const uint8_t* nal, size_t nal_size) { assemble(nal, nal_size); });
}

//===================================================================================
//===================================================================================
// The decoder gets the picture now and not with the first slice of the next one.
void AndroidAvatarTransport::onPictureEnd()
{
    m_repair.endPicture([this](const uint8_t* nal, size_t nal_size) { assemble(nal, nal_size); });
    m_assembler.endAccessUnit();
}

//===================================================================================
//===================================================================================
// The assembler wants a start code.
void AndroidAvatarTransport::assemble(const uint8_t* nal, size_t size)
{
    m_nal.assign({0, 0, 0, 1});
    m_nal.insert(m_nal.end(), nal, nal + size);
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
    m_recorder.add(std::move(unit), m_assembler, stats.width, stats.height);
}
