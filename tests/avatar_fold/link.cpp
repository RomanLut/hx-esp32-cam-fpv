// Takes the place of the goggles with one RTL8812BU, RTL8822BU or RTL8812EU, with the parts of the ground station that send
// beacons and receive all four blocks of each frame, see README.md. Transmits, with the lowest power of the adapter.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <timeapi.h>
#endif

#include "RadiotapBuilder.h"
#include "TxMode.h"
#include "avatar_receiver.h"
#include "avatar_unfolder.h"
#include "recorder.h"

namespace
{

using namespace gs::avatar;

//===================================================================================
//===================================================================================
// A time in the unit of the adapter's clock.
int64_t ticksOf(Clock::time_point time)
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch()).count() * kTicksPerUs / 1000;
}

//===================================================================================
//===================================================================================
struct Options
{
    Channel channel = {};
    uint32_t goggles = 0;
    uint32_t vtx = 0;
    // From when the video comes.
    double seconds = 20.0;
    // How long to wait for that.
    double patience = 600.0;
    // For the stream (.h265) and some of the pieces (_pieces.bin); nothing is saved without it.
    std::string file;
    // Steps to ask the VTX for one after the other, for `seconds` each, see stepOf().
    std::string steps;
    // Without it only the pieces and the beacons are counted, for `patience` seconds.
    bool decode = true;
    // Of a file.
    PieceFormat format = PieceFormat::BothAntennas;
};

//===================================================================================
//===================================================================================
// Sends the beacons. The chip's program lets each one out at the exact time.
class Sender
{
public:
    Sender(Adapter& adapter, Receiver& receiver, BeaconPackets& packets) : m_adapter(adapter), m_receiver(receiver), m_packets(packets), m_thread([this] { work(); })
    {
        putFirst(m_thread);
    }

    ~Sender() { end(); }

    void end()
    {
        m_ended = true;
        if (m_thread.joinable())
        {
            m_thread.join();
        }
    }

    // For each piece: when the chip sent it, on its clock, and when it arrived.
    int64_t add(uint32_t first_start, uint32_t sent, Clock::time_point arrival)
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        return m_clock.add(first_start, sent, ticksOf(arrival));
    }

    std::atomic<uint32_t> sent = {0};
    std::atomic<uint32_t> late = {0};
    std::atomic<uint32_t> failed = {0};
    // Those that did not leave at their opening.
    std::atomic<uint32_t> missed = {0};

    // The adapter's time.
    std::optional<int64_t> now() const
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        return m_clock.at(ticksOf(Clock::now()));
    }

private:
    // Pages of 128 bytes in the packet memory that are free, of those that all queues share.
    uint32_t freePages() { return m_adapter.stream().get<uint32_t>(0x240) >> 16 & 0xfff; }

    // As AndroidAvatarTransport::send(), but it may keep a core busy with waiting.
    void work()
    {
        std::deque<BeaconPackets::Packet> next;
        std::optional<uint32_t> all_pages;
        BeaconSchedule schedule(piecePlan().first_beacon, 0, true);
        bool checked = false;
        while (!m_ended)
        {
            while (next.size() < 3)
            {
                const std::optional<BeaconMessage> message = m_receiver.beaconFor(schedule.frame() + static_cast<int64_t>(next.size()));
                next.push_back(message ? m_packets.packet(*message, m_receiver.beaconShift()) : nullptr);
            }
            const std::optional<int64_t> time = now();
            if (!time)
            {
                std::this_thread::sleep_for(std::chrono::microseconds(200));
                continue;
            }
            // Not before the first piece: only the start of the recorder shares out the packet memory. On the Oculus Go this
            // thread was faster, and all beacons were taken for missed.
            if (!all_pages)
            {
                all_pages = freePages();
            }
            const BeaconSchedule::Next step = schedule.next(*time);
            const int64_t wait = checked ? step.wait : std::min(step.wait, step.wait_to_check);
            if (wait > 0 && !step.late)
            {
#ifdef _WIN32
                // It sleeps for a millisecond at least.
                constexpr int64_t kShortest = 10000;
#else
                constexpr int64_t kShortest = 1000;
#endif
                if (wait > kShortest)
                {
                    std::this_thread::sleep_for(std::chrono::microseconds(kShortest / 10));
                }
                else
                {
                    std::this_thread::yield();
                }
                continue;
            }
            const BeaconPackets::Packet packet = next.front();
            if (packet == nullptr || step.late)
            {
                late += packet != nullptr ? 1 : 0;
                next.pop_front();
                schedule.done(false);
                checked = false;
                continue;
            }
            if (!checked)
            {
                // More than there should be are still in the adapter: see AndroidAvatarTransport::send().
                checked = *all_pages < freePages() + static_cast<uint32_t>(step.waiting + 1) * (packet->size() / 128) - 64;
                if (!checked)
                {
                    missed++;
                    next.pop_front();
                    schedule.done(false);
                }
                continue;
            }
            next.pop_front();
            checked = false;
            sent++;
            const bool taken = m_adapter.radio().send_packet(packet->data(), packet->size());
            failed += taken ? 0 : 1;
            schedule.done(taken);
        }
    }

    Adapter& m_adapter;
    Receiver& m_receiver;
    BeaconPackets& m_packets;
    mutable std::mutex m_mutex;
    AdapterClock m_clock;
    std::atomic<bool> m_ended = {false};
    std::thread m_thread;
};

//===================================================================================
//===================================================================================
// The video that comes out: counted, and saved if there is a name for the file.
class Video
{
public:
    explicit Video(const std::string& file) : m_file(file.empty() ? nullptr : fopen((file + ".h265").c_str(), "wb")) {}
    ~Video()
    {
        if (m_file != nullptr)
        {
            fclose(m_file);
        }
    }
    Video(const Video&) = delete;
    Video& operator=(const Video&) = delete;

    void add(const uint8_t* data, size_t size)
    {
        // The first slice of a picture.
        m_pictures += size > 2 && (data[0] >> 1 & 0x3f) < 32 && (data[2] & 0x80) != 0 ? 1 : 0;
        if (m_file != nullptr)
        {
            constexpr uint8_t kStart[4] = {0, 0, 0, 1};
            fwrite(kStart, 1, sizeof(kStart), m_file);
            fwrite(data, 1, size, m_file);
        }
    }

    uint32_t pictures() const { return m_pictures; }

private:
    FILE* m_file;
    std::atomic<uint32_t> m_pictures = {0};
};

//===================================================================================
//===================================================================================
Receiver::Output outputTo(Video& video)
{
    return {[&video](const uint8_t* data, size_t size) { video.add(data, size); }, {}, [](const uint8_t*, size_t) {}, [] {}, [] {}};
}

//===================================================================================
//===================================================================================
// Some cores for USB and the rest, where there are enough. A headset needs all of them.
int decoders()
{
    const int cores = std::max(1, static_cast<int>(std::thread::hardware_concurrency()));
    return cores > 8 ? cores - 6 : cores;
}

//===================================================================================
//===================================================================================
// What came between two times.
void printStatus(const char* when, double seconds, const Receiver::Status& now, const Receiver::Status& before, uint32_t pictures)
{
    const uint64_t left_out = now.left_out - before.left_out;
    const uint64_t decoded = now.recordings - before.recordings - left_out;
    printf("%s: %llu pieces, %llu left out, signal in %llu; %llu blocks, %llu lost; %d bits, %.1f dB; %.1f pictures/s, %.2f Mbit/s; %.1f ms each; call %d, %s\n", when,
           static_cast<unsigned long long>(now.recordings - before.recordings), static_cast<unsigned long long>(left_out),
           static_cast<unsigned long long>(now.with_signal - before.with_signal), static_cast<unsigned long long>(now.blocks - before.blocks),
           static_cast<unsigned long long>(now.blocks_lost - before.blocks_lost), now.bits_per_carrier, now.quality_db, pictures / seconds,
           static_cast<double>(now.video_bytes - before.video_bytes) * 8e-6 / seconds, (now.decoding_ms - before.decoding_ms) / static_cast<double>(std::max<uint64_t>(decoded, 1)),
           now.calls, now.in_step ? "in step" : "not in step");
}

//===================================================================================
//===================================================================================
Link::Recording placeOf(uint32_t number, uint32_t frame_start, uint32_t steering)
{
    return {number, frame_start + static_cast<uint32_t>(kPieceStarts[number % 4]), static_cast<uint8_t>(steering >> 24)};
}

//===================================================================================
//===================================================================================
// 0 to 3 are those of the ground station, and a and b are the lowest one with the faster modulations.
VideoStep stepOf(char name)
{
    if (name == 'a' || name == 'b')
    {
        return {name == 'a' ? 3 : 4, 3, 0.0f};
    }
    return kVideoSteps[static_cast<size_t>(std::clamp(name - '0', 0, VideoRate::kMost))];
}

//===================================================================================
//===================================================================================
// Sends and receives.
void receive(const Options& options)
{
    Video video(options.file);
    BeaconPackets packets(options.channel.beaconOffsetHz(), devourer::build_stream_radiotap(devourer::parse_tx_mode_str("MCS7/40/SGI"), true));
    Adapter adapter(selected(options.channel));
    const bool one = adapter.format() == PieceFormat::OneAntenna;
    Receiver receiver({options.channel.mhz, options.goggles, options.vtx, VideoMode::AllBlocks, adapter.format()}, decoders(), outputTo(video));
    for (size_t shift = 0; shift < kCallShiftsHz.size(); shift++)
    {
        packets.prepare(receiver.beacons(), shift, static_cast<int>(std::max(4u, std::thread::hardware_concurrency())), [] { return true; });
    }

    RealtekIqStream& stream = adapter.stream();
    stream.prepareRadio(PieceGain::kLeast, 3, 11);

    std::vector<Piece> kept;
    Losses losses;
    const auto begin = Clock::now();
    {
        Sender sender(adapter, receiver, packets);
        std::optional<uint32_t> first_start;
        std::optional<Clock::time_point> ending;
        std::optional<Clock::time_point> video_start;
        std::array<PieceGain, 2> gains;
        // With an RTL8812EU instead.
        AntennaChoice choice;
        uint32_t antenna_changes = 0;
        std::array<uint32_t, 2> pieces_of = {};
        uint32_t arrived = 0;
        uint32_t gain_changes = 0;
        int64_t longest_delay = 0;
        Receiver::Status before;
        uint32_t pictures_before = 0;
        uint32_t beacons_before = 0;
        auto printed = begin;
        int quiet = 0;
        size_t steps = 0;
        const auto indexOf = [&](size_t antenna) { return static_cast<unsigned>(one ? choice.gain(antenna).index() : gains[antenna].index()); };
        run(stream, makeSendingPieces(), [&](const RealtekIqStream::ScheduleReport& report, const uint64_t* words)
        {
            const uint32_t number = report.half & 0xffffff;
            const Link::Recording place = placeOf(number, report.start, report.steering);
            first_start = first_start.value_or(piecePlan().firstStart(number, place.start));
            const int64_t recorded = sender.add(*first_start, report.sent, Clock::now()) - static_cast<int32_t>(report.sent - place.start);
            longest_delay = std::max(longest_delay, sender.now().value_or(recorded) - recorded);
            losses.add(report, words);
            if (options.decode)
            {
                receiver.addPiece(place, words);
            }
            if (one)
            {
                const auto& look = stream.probe(arrived);
                const RealtekIqStream::ScheduleReport::Used used = report.used();
                const AntennaChoice::Change change = choice.add(number, used.antenna, used.gains, Unfolder::levelOfOne(words),
                                                                look ? std::optional(Unfolder::levelOfFew(look->data(), look->size())) : std::nullopt);
                for (int antenna = 0; antenna < 2; antenna++)
                {
                    if (const std::optional<int> index = change.gains[static_cast<size_t>(antenna)])
                    {
                        stream.setGain(antenna, *index);
                        gain_changes++;
                    }
                }
                if (change.antenna)
                {
                    stream.useConverter(*change.antenna);
                    antenna_changes++;
                }
                pieces_of[static_cast<size_t>(used.antenna)]++;
            }
            arrived++;
            for (size_t antenna = 0; antenna < (one ? 0 : 2); antenna++)
            {
                if (const std::optional<int> index = gains[antenna].add(number, recorded, Unfolder::level(words, antenna)))
                {
                    const int64_t from = sender.now().value_or(recorded);
                    stream.setGain(static_cast<int>(antenna), *index);
                    gains[antenna].changed(from, sender.now().value_or(recorded));
                    gain_changes++;
                }
            }
            if (const std::optional<Link::Steering> steering = receiver.steering())
            {
                stream.steer(steering->number, steering->ticks);
            }
            // Seven seconds, from when the video comes; with several steps, of the last one.
            if (!options.file.empty() && kept.size() < 4000 && video_start && steps == options.steps.size())
            {
                Piece& piece = kept.emplace_back();
                piece.number = number;
                piece.start = report.start;
                piece.steering = report.steering;
                piece.sent = report.sent;
                std::copy(words, words + kPieceWords, piece.words);
            }

            if (secondsSince(printed) >= 1.0)
            {
                char when[32];
                snprintf(when, sizeof(when), "%4.0f s", secondsSince(begin));
                const double passed = secondsSince(printed);
                printed = Clock::now();
                const Receiver::Status now = receiver.status();
                const uint32_t pictures = video.pictures();
                if (pictures > 0 && !video_start)
                {
                    video_start = Clock::now();
                    printf("the video comes\n");
                }
                if (const size_t step = video_start ? static_cast<size_t>(secondsSince(*video_start) / options.seconds) : 0; video_start && step < options.steps.size() && step + 1 != steps)
                {
                    steps = step + 1;
                    const VideoStep asked = stepOf(options.steps[step]);
                    receiver.askFor(asked);
                    printf("step %c: modulation %d, new blocks every %d frames, %s\n", options.steps[step], asked.modulation, asked.frames,
                           asked.frames == 1 ? "no repeats" : "repeats asked for");
                }
                // Nothing new while the VTX is off.
                if (now.with_signal != before.with_signal || quiet++ % 30 == 0)
                {
                    printStatus(when, passed, now, before, pictures - pictures_before);
                    printf("        gain %02x %02x, %u changes; pieces up to %.1f ms old; %u beacons, %u late, %u missed, %u failed", indexOf(0), indexOf(1),
                           std::exchange(gain_changes, 0), static_cast<double>(std::exchange(longest_delay, 0)) / kTicksPerUs / 1000, sender.sent - beacons_before, sender.late.load(), sender.missed.load(), sender.failed.load());
                    if (one)
                    {
                        printf("; pieces of antenna A %u, B %u, %u changes, A %.1f dB stronger", std::exchange(pieces_of[0], 0), std::exchange(pieces_of[1], 0), std::exchange(antenna_changes, 0),
                               choice.gain(0).strength() - choice.gain(1).strength());
                    }
                    if (now.vtx)
                    {
                        printf("; VTX %.1f V, %.0f C, hears us at %.1f dB", now.vtx->volts, now.vtx->celsius, now.vtx->snr_db);
                    }
                    printf("\n");
                }
                before = now;
                pictures_before = pictures;
                beacons_before = sender.sent;
            }
            if (!ending && (video_start ? secondsSince(*video_start) >= options.seconds * static_cast<double>(std::max<size_t>(1, options.steps.size())) : secondsSince(begin) >= options.patience))
            {
                sender.end();
                ending = Clock::now();
            }
            // The last beacon has to leave the adapter.
            return !ending || secondsSince(*ending) < 0.03;
        });
        printf("%u beacons sent, %u late, %u missed, %u failed; %u stray packets\n", sender.sent.load(), sender.late.load(), sender.missed.load(), sender.failed.load(), stream.strayPackets());
    }
    losses.print();
    printStatus("all", secondsSince(begin), receiver.status(), {}, video.pictures());
    if (!kept.empty())
    {
        savePieces(options.file + "_pieces.bin", kept);
    }
}

//===================================================================================
//===================================================================================
// The same with pieces from a file, as fast as they come at the adapter.
void replay(const Options& options, const std::string& file)
{
    FILE* in = fopen(file.c_str(), "rb");
    if (in == nullptr)
    {
        throw std::runtime_error("cannot read " + file);
    }
    Video video(options.file);
    Receiver receiver({options.channel.mhz, options.goggles, options.vtx, VideoMode::AllBlocks, options.format}, decoders(), outputTo(video));
    const auto piece = std::make_unique<Piece>();
    std::optional<uint32_t> first_start;
    uint32_t first_number = 0;
    uint64_t pieces = 0;
    const auto begin = Clock::now();
    while (fread(piece.get(), sizeof(Piece), 1, in) == 1)
    {
        if (!first_start)
        {
            first_start = piece->start;
            // The numbers of the frames begin with 0.
            first_number = piece->number / 4 * 4;
        }
        const double due = static_cast<double>(piece->start - *first_start) / kTicksPerUs * 1e-6 + piece->number % 4 * 0.0016;
        while (secondsSince(begin) < due)
        {
#ifdef _WIN32
            std::this_thread::yield();
#else
            std::this_thread::sleep_for(std::chrono::microseconds(100));
#endif
        }
        const uint32_t number = piece->number - first_number;
        if (number % 4 == 0)
        {
            receiver.beaconFor(number / 4);
        }
        // Nothing moves the recordings of a file.
        receiver.addPiece(placeOf(number, piece->start, RealtekIqStream::kNoSteering), piece->words);
        pieces++;
    }
    fclose(in);
    // What waits is not finished by itself.
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const double seconds = secondsSince(begin) - 0.3;
    printf("%llu pieces in the file\n", static_cast<unsigned long long>(pieces));
    printStatus("all", seconds, receiver.status(), {}, video.pictures());
}

} // namespace

//===================================================================================
//===================================================================================
// The ending e of the channel with replay, such as 5735e: the file is from an RTL8812EU.
// Usage: link <channel in MHz> <ID of the goggles> <ID of the VTX> [seconds] [file, - for none] [seconds to wait for the VTX] [steps to ask for, such as 43, see stepOf()]
//        link usb <channel in MHz> <ID of the goggles> <ID of the VTX> [seconds]
//        link replay <file with pieces> <channel in MHz> [file]
int main(int argc, char** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
#ifdef _WIN32
    timeBeginPeriod(1);
#endif
    try
    {
        Options options;
        const std::string mode = argc > 3 ? argv[1] : "";
        // Only what USB and the beacons do, for a computer that is too slow for the decoder.
        if (mode == "usb" && argc > 4)
        {
            options.decode = false;
            options.patience = argc > 5 ? atof(argv[5]) : 20.0;
            argv++;
            argc = 4;
        }
        const Channel* channel = argc > 3 ? findChannel(atoi(argv[mode == "replay" ? 3 : 1])) : nullptr;
        if (channel == nullptr)
        {
            printf("link <5735, 5770, 5805, 5839> <ID of the goggles, hex> <ID of the VTX, hex> [seconds: 20] [file without ending, - for none] [seconds to wait for the VTX: 600] [steps to ask for, such as 43, see stepOf()]\n"
                   "link usb <channel> <ID of the goggles, hex> <ID of the VTX, hex> [seconds: 20]\n"
                   "link replay <file with pieces> <channel> [file without ending]\n");
            return 2;
        }
        options.channel = *channel;
        options.format = std::string(argv[mode == "replay" ? 3 : 1]).back() == 'e' ? PieceFormat::OneAntenna : PieceFormat::BothAntennas;
        if (mode == "replay")
        {
            options.file = argc > 4 ? argv[4] : "";
            replay(options, argv[2]);
            return 0;
        }
        options.goggles = static_cast<uint32_t>(strtoul(argv[2], nullptr, 16));
        options.vtx = static_cast<uint32_t>(strtoul(argv[3], nullptr, 16));
        options.seconds = argc > 4 ? atof(argv[4]) : options.seconds;
        options.file = argc > 5 && std::string(argv[5]) != "-" ? argv[5] : "";
        options.patience = argc > 6 ? atof(argv[6]) : options.patience;
        options.steps = argc > 7 ? argv[7] : "";
        receive(options);
        return 0;
    }
    catch (const std::exception& error)
    {
        printf("error: %s\n", error.what());
        return 1;
    }
}
