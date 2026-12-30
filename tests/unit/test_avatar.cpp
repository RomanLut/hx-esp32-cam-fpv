#include "test_framework.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <complex>
#include <functional>
#include <map>
#include <numbers>
#include <numeric>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "avatar_beacon.h"
#include "avatar_beacon_reader.h"
#include "avatar_decoder.h"
#include "avatar_ldpc.h"
#include "avatar_link.h"
#include "avatar_receiver.h"
#include "avatar_stream.h"
#include "avatar_test_signal.h"
#include "gs_avatar_settings.h"

using namespace gs::avatar;

namespace
{

using Complex = std::complex<double>;

constexpr size_t kUsedSamples = 16320;

//===================================================================================
//===================================================================================
avatar_test::Content makeContent(uint8_t number, size_t video_size, std::mt19937& random)
{
    avatar_test::Content content;
    content.number = number;
    content.video.resize(video_size);
    std::generate(content.video.begin(), content.video.end(), [&random] { return static_cast<uint8_t>(random()); });
    content.messages = {1, 2, 3, 4, 5};
    return content;
}

//===================================================================================
//===================================================================================
// The signal of a WiFi packet for HT40, MCS 7 and a short guard interval at 40 MS/s, without its header.
std::vector<Complex> modulateWifi(const std::vector<uint8_t>& packet)
{
    constexpr size_t kSymbols = 264;
    constexpr size_t kBits = 540;
    constexpr size_t kCoded = 648;
    std::vector<int> bits(kSymbols * kBits);
    for (size_t n = 0; n < packet.size() * 8; n++)
    {
        bits[16 + n] = packet[n / 8] >> (n % 8) & 1;
    }
    int state = BeaconPacketMaker::kScramblerStart;
    for (int& bit : bits)
    {
        const int next = (state >> 6 ^ state >> 3) & 1;
        state = (state << 1 | next) & 127;
        bit ^= next;
    }
    std::vector<int> coded;
    unsigned history = 0;
    for (size_t n = 0; n < bits.size(); n++)
    {
        history = (history << 1 | static_cast<unsigned>(bits[n])) & 127;
        const auto sum = [history](unsigned taps) { return __builtin_popcount(history & taps) & 1; };
        // The newest bit is the lowest one here, so the polynomials 133 and 171 are turned around.
        const int a = sum(0155);
        const int b = sum(0117);
        switch (n % 5)
        {
        case 0:
            coded.push_back(a);
            coded.push_back(b);
            break;
        case 1:
        case 3:
            coded.push_back(a);
            break;
        default:
            coded.push_back(b);
        }
    }
    std::vector<int> carriers;
    for (int k = -58; k <= 58; k++)
    {
        const int distance = std::abs(k);
        if (distance > 1 && distance != 11 && distance != 25 && distance != 53)
        {
            carriers.push_back(k);
        }
    }
    constexpr std::array<double, 8> kLevels = {-7, 7, -1, 1, -5, 5, -3, 3};
    std::array<Complex, 128> turns;
    for (size_t n = 0; n < turns.size(); n++)
    {
        turns[n] = std::polar(1.0, 2.0 * std::numbers::pi * static_cast<double>(n) / 128.0);
    }
    std::vector<Complex> signal;
    for (size_t symbol = 0; symbol < kSymbols; symbol++)
    {
        std::array<int, kCoded> placed;
        for (size_t k = 0; k < kCoded; k++)
        {
            const size_t i = 36 * (k % 18) + k / 18;
            placed[3 * (i / 3) + (i + kCoded - 18 * i / kCoded) % 3] = coded[symbol * kCoded + k];
        }
        for (int t = -16; t < 128; t++)
        {
            Complex sample;
            for (size_t c = 0; c < carriers.size(); c++)
            {
                const int* b = &placed[c * 6];
                const Complex point(kLevels[static_cast<size_t>(b[0] | b[1] << 1 | b[2] << 2)], kLevels[static_cast<size_t>(b[3] | b[4] << 1 | b[5] << 2)]);
                sample += point * turns[static_cast<size_t>(carriers[c] * t + (carriers[c] > 0 ? 32 : 0)) % turns.size()];
            }
            signal.push_back(sample);
        }
    }
    return signal;
}

//===================================================================================
//===================================================================================
// A message as the VTX packs it.
std::vector<uint8_t> frameOf(const std::vector<uint8_t>& content)
{
    std::vector<uint8_t> frame = {0xff, 0x5a, 0x0f, static_cast<uint8_t>(content.size()), static_cast<uint8_t>(content.size() >> 8)};
    frame.push_back(static_cast<uint8_t>(std::accumulate(frame.begin(), frame.end(), 0)));
    frame.insert(frame.end(), content.begin(), content.end());
    const int sum = std::accumulate(content.begin(), content.end(), 0);
    frame.push_back(static_cast<uint8_t>(sum));
    frame.push_back(static_cast<uint8_t>(sum >> 8));
    return frame;
}

//===================================================================================
//===================================================================================
Block blockWith(uint8_t number, const std::vector<uint8_t>& video, const std::vector<uint8_t>& messages = {})
{
    Block block;
    block.complete = true;
    block.number = number;
    block.video = video;
    block.messages = messages;
    return block;
}

//===================================================================================
//===================================================================================
// An adapter with its schedule and a VTX that follows the beacons, without any signal.
class FakeLink
{
public:
    FakeLink(const LinkSettings& settings, double phase) : link(settings), phase(phase), m_pieces(settings.video == VideoMode::AllBlocks), m_intervals(link.plan().intervals())
    {
    }

    // Goes on for so many frames.
    void run(int64_t frames, bool vtx_on)
    {
        const int64_t end = m_time + frames * kFrameTicks;
        while (m_time < end)
        {
            const int64_t frame = (m_time - link.plan().first_beacon) / kFrameTicks;
            for (; m_time >= link.plan().first_beacon && m_asked <= frame; m_asked++)
            {
                if (const std::optional<BeaconMessage> beacon = link.beaconFor(m_asked))
                {
                    beacons[m_asked] = *beacon;
                }
            }
            record(vtx_on);
        }
    }

    Link link;
    std::map<int64_t, BeaconMessage> beacons;
    // For each recording that held a whole block: the frame and the block.
    std::vector<std::pair<int64_t, int>> blocks;
    int recordings = 0;
    // Start of the bursts after the opening.
    double phase;
    // How far the schedule was moved away from where it began, at most.
    int64_t farthest = 0;

private:
    void record(bool vtx_on)
    {
        // Bursts in frames that the VTX was called for lately.
        const int64_t start = m_time;
        const double after_burst = static_cast<double>(start - link.plan().first_beacon) - phase;
        const int64_t burst = static_cast<int64_t>(std::floor(after_burst / kFrameTicks));
        const double from = after_burst - static_cast<double>(burst) * kFrameTicks;
        const auto last_beacon = beacons.upper_bound(burst);
        const bool called = last_beacon != beacons.begin() && burst - std::prev(last_beacon)->first < 280;
        Reception reception;
        if (vtx_on && called && from < 49 * kSymbolTicks)
        {
            reception.synced = true;
            reception.pilots = 0.9f;
            reception.offset = 1.3;
            reception.shape = 1.35f;
            reception.burst_start = -from / kTicksPerUs * 20.0;
            const double in_block = from / kSymbolTicks - kHeaderSymbols;
            const int block = m_pieces ? static_cast<int>(m_number % 4) : static_cast<int>(std::floor(in_block / kBlockSymbols + 0.35));
            // A piece may begin late in its block, but with a whole symbol.
            const double missing = in_block - block * kBlockSymbols - (m_pieces && block >= 2 ? 4 : 0);
            if (block >= 0 && block < kBlocks && missing < 0.11 && missing > (m_pieces ? 0.0 : -0.5))
            {
                reception.blocks.push_back(blockWith(0, {}));
                blocks.emplace_back(burst, block);
            }
        }
        link.received({m_number, static_cast<uint32_t>(m_offset + start), m_tag}, reception);
        // The host learns of a recording when the next one is planned already, so what it says counts from the one after.
        // Only whole frames of pieces can be moved.
        m_time += m_intervals[m_number++ % 4];
        if (!m_pieces || m_number % 4 == 0)
        {
            m_time += m_change.ticks;
            m_moved += m_change.ticks;
            farthest = std::max(farthest, std::abs(m_moved));
            m_tag = m_change.number;
            m_change.ticks = 0;
        }
        m_change = link.steering().value_or(m_change);
        recordings++;
    }

    const bool m_pieces;
    const std::array<uint32_t, 4> m_intervals;
    // The clock overflows after 10 seconds.
    const int64_t m_offset = 0xffffffff - 50000000LL;
    int64_t m_time = 0;
    int64_t m_moved = 0;
    int64_t m_asked = 0;
    uint32_t m_number = 0;
    uint8_t m_tag = 1;
    Link::Steering m_change = {1, 0};
};

constexpr LinkSettings kSettings = {5735, 0x11223344, 0x55667788, VideoMode::Rounds};
// As a real VTX sends that follows the beacons.
constexpr double kRealPhase = 7756.0;

} // namespace

//===================================================================================
//===================================================================================
// Both adapter formats must recover the same ID from single and repeated BPSK symbols.
TEST(Avatar, BindingReplies)
{
    std::mt19937 random(15);
    avatar_test::Content content;
    std::vector<uint8_t> identity(29);
    identity[0] = 1;
    const std::array<uint8_t, 8> ids = {255, 255, 255, 255, 0x19, 0x23, 0x45, 0x67};
    std::copy(ids.begin(), ids.end(), identity.begin() + 3);
    content.messages = frameOf(identity);
    for (const PieceFormat format : {PieceFormat::BothAntennas, PieceFormat::OneAntenna})
    {
        for (const auto& [repeated, second_antenna] : {std::pair(true, 0.0), std::pair(false, 0.0), std::pair(true, 0.8), std::pair(false, 0.8)})
        {
            avatar_test::Conditions conditions;
            conditions.answer = true;
            conditions.repeated = repeated;
            conditions.second_antenna = second_antenna;
            conditions.noise_db = 23;
            conditions.carrier_error = 31200;
            if (repeated)
            {
                // Capture only the last seven symbols while the adapter is still aligning.
                conditions.late_us += 5 * kSymbolUs;
            }
            RecordingDecoder decoder(10);
            decoder.readReplies(true);
            const auto samples = avatar_test::makePiece(content, 1, 2, conditions, random, format);
            const auto reception = decoder.decodePiece(samples.data(), {}, {}, format);
            REQUIRE(reception.answer);
            REQUIRE(reception.blocks.size() == 1);
            CHECK(reception.blocks.front().messages == content.messages);
            CHECK(!reception.blocks.front().complete);
        }
    }
}

//===================================================================================
//===================================================================================
// What a VTX answers that names these IDs.
Reception identityReply(uint32_t goggles, uint32_t vtx)
{
    std::vector<uint8_t> identity(29);
    identity[0] = 1;
    for (int n = 0; n < 4; ++n)
    {
        identity[3 + n] = static_cast<uint8_t>(goggles >> (24 - 8 * n));
        identity[7 + n] = static_cast<uint8_t>(vtx >> (24 - 8 * n));
    }
    Reception result;
    result.answer = true;
    result.synced = true;
    result.blocks.resize(1);
    result.blocks.front().messages = frameOf(identity);
    return result;
}

//===================================================================================
//===================================================================================
// The adapter leaves the USB port just after the VTX took the new ID. The binding begins again with the same ID, and the VTX
// names it already.
TEST(Avatar, BindingGoesOnAfterAnInterruption)
{
    constexpr uint32_t me = 0x19123456;
    constexpr uint32_t vtx = 0x19000021;
    Binding binding(me);
    binding.beacon(100, 5735);
    binding.received(identityReply(0x19000000, vtx + 1));
    binding.received(identityReply(me, vtx));
    CHECK(binding.stage() == Binding::Stage::Searching);
    binding.received(identityReply(me, vtx));
    CHECK(binding.stage() == Binding::Stage::Verifying);
    CHECK_EQ(binding.vtx(), vtx);
    const auto beacon = binding.beacon(101, 5735);
    REQUIRE(beacon);
    // Those of goggles that are connected with this VTX, and no longer in the bind mode.
    CHECK_EQ((*beacon)[3], 0xc8);
    CHECK_EQ((*beacon)[4] & 1, 0);
}

//===================================================================================
//===================================================================================
// Check the over-the-air sequence, target selection and video confirmation.
TEST(Avatar, BindingHandshake)
{
    constexpr uint32_t me = 0x19123456;
    constexpr uint32_t vtx = 0x19000021;
    const auto reply = identityReply;
    const Reception any = reply(0xffffffffu, vtx);
    const Reception ours = reply(me, vtx);
    Binding binding(me);
    auto beacon = binding.beacon(0, 5735);
    REQUIRE(beacon);
    CHECK((*beacon)[3] == 0x48 && (*beacon)[4] == 1 && (*beacon)[15] == 3 && (*beacon)[21] == 255);
    Reception corrupt = any;
    corrupt.blocks.front().messages.back() ^= 1;
    for (int n = 0; n < 3; ++n)
    {
        binding.received(corrupt);
        binding.received(reply(0x19000000, vtx + 1));
    }
    binding.beacon(180, 5735);
    CHECK(binding.stage() == Binding::Stage::Searching);
    for (int n = 0; n < 3; ++n)
    {
        binding.received(any);
    }
    // They have ended, so the VTX may not hear us any more.
    binding.beacon(325, 5735);
    CHECK(binding.stage() == Binding::Stage::Searching);
    binding.received(any);
    beacon = binding.beacon(330, 5735);
    REQUIRE(beacon);
    CHECK((*beacon)[3] == 0xc8 && ((*beacon)[4] & 1) && (*beacon)[24] == 0x21);
    beacon = binding.beacon(440, 5735);
    REQUIRE(beacon);
    // It is silent. That may be its restart, or it lost us before it took the ID: then it needs the pair bit again.
    CHECK((*beacon)[3] == 0x48 && ((*beacon)[4] & 1) && (*beacon)[24] == 0x21 && (*beacon)[15] == 3);
    binding.received(any);
    CHECK(binding.stage() == Binding::Stage::Reconnecting);
    binding.received(any);
    CHECK(binding.stage() == Binding::Stage::Assigning);
    beacon = binding.beacon(441, 5735);
    REQUIRE(beacon);
    CHECK((*beacon)[3] == 0xc8 && ((*beacon)[4] & 1) && (*beacon)[24] == 0x21);
    REQUIRE(binding.beacon(445 + 100, 5735));
    CHECK(binding.stage() == Binding::Stage::Reconnecting);
    binding.received(reply(me, vtx + 1));
    binding.received(ours);
    CHECK(binding.stage() == Binding::Stage::Reconnecting);
    binding.received(ours);
    beacon = binding.beacon(550, 5735);
    REQUIRE(beacon);
    CHECK((*beacon)[3] == 0xc8 && !((*beacon)[4] & 1));
    Reception video;
    video.blocks.push_back(blockWith(1, {1, 2, 3}));
    for (int frame = 550; frame <= 1250; frame += 50)
    {
        CHECK(binding.stage() == Binding::Stage::Verifying);
        binding.beacon(frame, 5735);
        binding.received(video);
    }
    CHECK(binding.stage() == Binding::Stage::Bound);
    CHECK_EQ(binding.vtx(), vtx);
    CHECK(!binding.beacon(1251, 5735));

    Binding multiple(me);
    for (int n = 0; n < 3; ++n)
    {
        multiple.received(any);
        multiple.received(reply(0xffffffffu, vtx + 1));
    }
    CHECK(!multiple.beacon(150, 5735));
    CHECK(multiple.stage() == Binding::Stage::Multiple);
    Binding absent(me);
    CHECK(!absent.beacon(9000, 5735));
    CHECK(absent.stage() == Binding::Stage::Failed);
}

//===================================================================================
//===================================================================================
// A VTX in bind mode may only hear one of the frequencies. The search stays where it is answered.
TEST(Avatar, BindingSearchesOtherFrequencies)
{
    // Frames until something answers, and the frequency that it heard.
    for (const auto& [answered, heard] : {std::pair<int, size_t>{100, 0}, {281, 0}, {300, 0}, {334, 0}, {340, 1}, {660, 2}, {940, 2}, {1000, 0}})
    {
        Binding binding(0x19123456);
        std::set<size_t> tried;
        for (int frame = 0; frame <= answered; frame++)
        {
            // No VTX is called in the pause before another frequency, as an answer then belongs to the one before.
            const bool called = binding.beacon(frame, 5735).has_value();
            CHECK_EQ(called, frame < 280 || (frame - 280) % 322 >= 42);
            if (called)
            {
                tried.insert(binding.shift());
            }
        }
        CHECK_EQ(tried.size(), static_cast<size_t>(std::min((answered - 1) / 322 + 1, 3)));
        // Signals of its answer before its ID can be read, then a pause that is short enough.
        Reception answer;
        answer.synced = true;
        answer.answer = true;
        for (int frame = answered + 1; frame < answered + 500; frame++)
        {
            if (frame % 90 == (answered + 1) % 90)
            {
                binding.received(answer);
            }
            binding.beacon(frame, 5735);
            CHECK_EQ(binding.shift(), heard);
        }
        // It went away without a reply.
        for (int frame = answered + 500; frame < answered + 800; frame++)
        {
            binding.beacon(frame, 5735);
        }
        CHECK(binding.shift() != heard);
        CHECK(binding.stage() == Binding::Stage::Searching);
    }
    LinkSettings settings = kSettings;
    settings.bind = true;
    settings.shift = 2;
    CHECK_EQ(Link(settings).shift(), 2u);
}

//===================================================================================
//===================================================================================
// One reply is no VTX yet: it may have heard the frequency before, or be gone. The search goes on without more of them.
TEST(Avatar, BindingForgetsSingleReplies)
{
    constexpr uint32_t me = 0x19123456;
    constexpr uint32_t vtx = 0x19000021;
    for (const bool foreign : {false, true})
    {
        Binding binding(me);
        std::set<size_t> tried;
        for (int frame = 0; frame < 2500; frame++)
        {
            binding.beacon(frame, 5735);
            // Those of a VTX that belongs to other goggles keep coming.
            if (foreign ? frame % 80 == 0 : frame == 100)
            {
                binding.received(identityReply(foreign ? 0x19000000 : 0xffffffffu, vtx));
            }
            tried.insert(binding.shift());
        }
        CHECK_EQ(tried.size(), 3u);
        CHECK(binding.stage() == Binding::Stage::Searching);
        for (int frame = 2500; frame < 2700 && binding.stage() == Binding::Stage::Searching; frame++)
        {
            binding.beacon(frame, 5735);
            if (frame % 10 == 0)
            {
                binding.received(identityReply(0xffffffffu, vtx));
            }
        }
        CHECK(binding.stage() == Binding::Stage::Assigning);
        CHECK_EQ(binding.vtx(), vtx);
    }
}

//===================================================================================
//===================================================================================
// A VTX in its bind mode, as its own program does it. Once it heard a beacon it follows that frequency only, until it heard
// nothing for 2 s. It takes an ID only from a connected beacon with the pair bit, restarts, and saves the ID when a connected
// one without the bit comes.
class BindingVtx
{
public:
    BindingVtx(uint32_t receiver, uint32_t id, std::set<size_t> hears) : hears(std::move(hears)), m_receiver(receiver), m_id(id)
    {
    }

    // What it answers to this beacon, if anything.
    std::optional<Reception> answer(int frame, const BeaconMessage& beacon, size_t shift)
    {
        if (m_follows && frame - m_heard > 279)
        {
            m_follows.reset();
        }
        if (frame < deaf_until || (m_follows ? *m_follows != shift : hears.count(shift) == 0))
        {
            return {};
        }
        const bool connected = (beacon[3] & 0x80) != 0;
        const bool pairing = (beacon[4] & 1) != 0;
        if (!taken && !pairing)
        {
            return {};
        }
        m_follows = shift;
        m_heard = frame;
        if (!taken && connected)
        {
            if (loses_us > 0)
            {
                deaf_until = frame + std::exchange(loses_us, 0);
                return {};
            }
            taken = true;
            m_follows.reset();
            deaf_until = frame + restart;
            hears = hears_later;
            return {};
        }
        saved = saved || (taken && connected && !pairing);
        if (saved && connected)
        {
            Reception video;
            video.synced = true;
            video.blocks.push_back(blockWith(1, {1, 2, 3}));
            return video;
        }
        return identityReply(taken ? m_receiver : 0xffffffffu, m_id);
    }

    std::set<size_t> hears;
    // After its restart, which takes so many frames.
    std::set<size_t> hears_later;
    int restart = 700;
    // Frames without reception from the first beacon on that brings the ID.
    int loses_us = 0;
    int deaf_until = 0;
    bool taken = false;
    bool saved = false;

private:
    const uint32_t m_receiver;
    const uint32_t m_id;
    std::optional<size_t> m_follows;
    int m_heard = 0;
};

//===================================================================================
//===================================================================================
// A VTX that hears some of the frequencies, perhaps others after our oscillator moved, with answers that come late. It may
// also lose us just before it takes the ID. It has to be found and bound at a frequency that it hears, whenever it gets ready.
TEST(Avatar, BindingWithSelectiveVtx)
{
    constexpr uint32_t me = 0x19123456;
    constexpr uint32_t vtx = 0x19000021;
    const std::vector<std::set<size_t>> frequencies = {{0}, {1}, {2}, {0, 1}, {0, 2}, {0, 1, 2}};
    for (const std::set<size_t>& hears : frequencies)
    {
        for (const std::set<size_t>& hears_later : {frequencies[0], frequencies[2], frequencies[3]})
        {
            for (const int delay : {2, 10, 25, 60})
            {
                for (const int loses_us : {0, 90, 400})
                {
                    for (int ready = 13 * delay % 151; ready < 1100; ready += 151)
                    {
                        Binding binding(me);
                        BindingVtx fake(me, vtx, hears);
                        fake.hears_later = hears_later;
                        fake.loses_us = loses_us;
                        fake.deaf_until = ready;
                        std::map<int, Reception> replies;
                        for (int frame = 0; frame < 16000 && binding.stage() != Binding::Stage::Bound && binding.stage() != Binding::Stage::Failed; frame++)
                        {
                            if (const std::optional<BeaconMessage> beacon = binding.beacon(frame, 5735))
                            {
                                if (const std::optional<Reception> reply = fake.answer(frame, *beacon, binding.shift()))
                                {
                                    replies.emplace(frame + Binding::kFramesAhead + delay, *reply);
                                }
                            }
                            if (const auto now = replies.find(frame); now != replies.end())
                            {
                                binding.received(now->second);
                            }
                        }
                        CHECK(binding.stage() == Binding::Stage::Bound);
                        CHECK(fake.saved);
                        CHECK_EQ(binding.vtx(), vtx);
                        CHECK_EQ(hears_later.count(binding.shift()), 1u);
                    }
                }
            }
        }
    }
}

//===================================================================================
//===================================================================================
// Fresh VTXs that hear two frequencies equally well, as ours does, and get ready at any moment of the search. Each is bound
// at the first try: the one that it heard first is kept.
TEST(Avatar, BindingKeepsTheFrequencyThatWasHeard)
{
    constexpr uint32_t me = 0x19123456;
    for (int ready = 0; ready < 1000; ready += 3)
    {
        Binding binding(me);
        BindingVtx fake(me, 0x19000021, {0, 1});
        fake.hears_later = {0, 1};
        fake.deaf_until = ready;
        std::map<int, Reception> replies;
        int frame = 0;
        for (; frame < ready + 700 && !fake.taken; frame++)
        {
            if (const std::optional<BeaconMessage> beacon = binding.beacon(frame, 5735))
            {
                if (const std::optional<Reception> reply = fake.answer(frame, *beacon, binding.shift()))
                {
                    replies.emplace(frame + Binding::kFramesAhead + 16, *reply);
                }
            }
            if (const auto now = replies.find(frame); now != replies.end())
            {
                binding.received(now->second);
            }
        }
        // Not later than after the third frequency, which it does not hear, and one second of replies.
        CHECK(fake.taken);
        CHECK(frame < ready + 322 + 42 + 200);
    }
}

//===================================================================================
//===================================================================================
// Without a beacon in each frame the VTX leaves, and goes back to its bind mode. So the link goes on after a binding.
TEST(Avatar, BindingBecomesALink)
{
    constexpr uint32_t me = 0x19123456;
    constexpr uint32_t vtx = 0x19000021;
    for (const VideoMode video : {VideoMode::AllBlocks, VideoMode::Rounds})
    {
        LinkSettings settings = kSettings;
        settings.goggles = me;
        settings.vtx = 0x55667788;
        settings.video = video;
        settings.bind = true;
        settings.shift = 1;
        Link link(settings);
        CHECK(link.beacons().empty());
        int assigned = 0;
        int bound = 0;
        int others = 0;
        for (int frame = 0; frame < 6000 && (!bound || frame < bound + 1500); frame++)
        {
            const std::optional<BeaconMessage> beacon = link.beaconFor(frame + Binding::kFramesAhead);
            const bool connected = beacon && ((*beacon)[3] & 0x80) != 0;
            const bool pairing = beacon && ((*beacon)[4] & 1) != 0;
            assigned = !assigned && connected && pairing ? frame : assigned;
            if (bound)
            {
                // Rounds have frames without a beacon and others that only ask for the last blocks again.
                CHECK(beacon || video == VideoMode::Rounds);
                others += beacon && (*beacon)[0] == 0 ? 0 : 1;
                if (beacon && (*beacon)[0] == 0)
                {
                    CHECK(connected && !pairing);
                    CHECK_EQ((*beacon)[24], 0x21);
                    CHECK_EQ((*beacon)[20], 0x56);
                    CHECK_EQ((*beacon)[4] >> 3, (frame + Binding::kFramesAhead) % 32);
                    // The highest level: the link is not new.
                    CHECK_EQ((*beacon)[12], 0x66);
                }
                CHECK_EQ(link.calls(), 1);
                CHECK_EQ(link.shift(), 1u);
            }
            CHECK(bound || beacon);
            Reception reception;
            if (!assigned || (connected && !pairing) || bound)
            {
                reception = assigned ? Reception{} : identityReply(0xffffffffu, vtx);
                reception.synced = true;
                if (assigned)
                {
                    reception.blocks.push_back(blockWith(1, {1, 2, 3}));
                }
            }
            else if (frame > assigned + 120)
            {
                reception = identityReply(me, vtx);
            }
            const RecordingPlan& plan = link.plan();
            const auto recording = static_cast<uint32_t>(plan.starts.size()) * static_cast<uint32_t>(frame / plan.frames_per_round);
            link.received({recording, static_cast<uint32_t>(frame) * kFrameTicks, 0}, reception);
            if (!bound && !link.isBinding())
            {
                bound = frame;
                CHECK(link.bindingStage() == Binding::Stage::Bound);
                CHECK_EQ(link.boundVtx(), vtx);
                CHECK(link.isReceiving());
                CHECK(!link.beacons().empty());
            }
        }
        CHECK(bound > 0);
        CHECK(video == VideoMode::Rounds || others == 0);
    }
}

//===================================================================================
//===================================================================================
// The thread that makes the packets stays ahead, and leaves out what has passed when it was too slow.
TEST(Avatar, BeaconQueueStaysAhead)
{
    std::mutex mutex;
    std::vector<int64_t> made;
    const auto numberOfMade = [&]
    {
        const std::lock_guard<std::mutex> lock(mutex);
        return made.size();
    };
    const auto waitFor = [](const std::function<bool()>& done)
    {
        for (int n = 0; n < 5000 && !done(); n++)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return done();
    };
    bool started = false;
    BeaconQueue queue(
        4,
        [&](int64_t frame) -> BeaconQueue::Packet
        {
            const std::lock_guard<std::mutex> lock(mutex);
            made.push_back(frame);
            return frame == 2 ? nullptr : std::make_shared<const std::vector<uint8_t>>(1, static_cast<uint8_t>(frame));
        },
        [&] { started = true; });
    REQUIRE(waitFor([&] { return numberOfMade() == 4; }));
    CHECK(started);
    for (int64_t frame = 0; frame < 50; frame++)
    {
        // The same one until the next frame is wanted.
        REQUIRE(waitFor([&] { return queue.at(frame).has_value(); }));
        const std::optional<BeaconQueue::Packet> packet = queue.at(frame);
        REQUIRE(packet);
        CHECK(frame == 2 ? *packet == nullptr : (**packet)[0] == frame);
    }
    REQUIRE(waitFor([&] { return numberOfMade() == 53; }));
    CHECK(!queue.at(200));
    REQUIRE(waitFor([&] { return queue.at(200).has_value() && numberOfMade() == 57; }));
    const std::lock_guard<std::mutex> lock(mutex);
    CHECK_EQ(made[52], 52);
    CHECK_EQ(made[53], 200);
    CHECK_EQ(made[56], 203);
}

//===================================================================================
//===================================================================================
// Late radio replies cannot replace a saved pairing after the user cancels or switches methods.
TEST(Avatar, BindingCancellation)
{
    setSettings({});
    // Goggles nearby do not pair unasked.
    CHECK(!pairingWanted());
    finishPairing(1, 2, 5735);
    CHECK(!settings().isPaired());
    startPairing();
    CHECK(pairingWanted());
    finishPairing(1, 2, 5735);
    CHECK(!pairingWanted());
    CHECK(takeUnsaved());
    startBinding();
    const uint32_t id = bindingId();
    CHECK_EQ(id >> 24, 0x19u);
    CHECK(!pairingWanted());
    finishPairing(3, 4, 5770);
    CHECK_EQ(settings().vtx, 2u);
    cancelPairing();
    finishPairing(id, 4, 5770, true);
    CHECK(!takeUnsaved());
    CHECK_EQ(settings().vtx, 2u);
    CHECK_EQ(settings().channel_mhz, 5735);
    startBinding();
    failBinding(bindingId(), "No reply");
    CHECK_EQ(settings().vtx, 2u);
    CHECK_EQ(bindingError(), "No reply");
    startBinding();
    finishPairing(bindingId(), 4, 5770, true);
    CHECK(takeUnsaved());
    CHECK_EQ(settings().vtx, 4u);
    CHECK_EQ(settings().channel_mhz, 5770);
    CHECK(bindingError().empty());
    setSettings({});
}

//===================================================================================
//===================================================================================
// Unpairing also ends a binding. A VTX that is paired again gets its own values back, another one does not get them.
TEST(Avatar, Unpair)
{
    setSettings({});
    startPairing();
    finishPairing(1, 2, 5770);
    CHECK(takeUnsaved());
    Settings changed = settings();
    changed.vtx_values[4] = 9;
    setSettings(changed);
    startBinding();
    const uint32_t id = bindingId();
    unpair();
    CHECK(!settings().isPaired());
    CHECK(settings().vtx_values.empty());
    CHECK_EQ(settings().channel_mhz, 5770);
    CHECK_EQ(bindingId(), 0u);
    CHECK(!pairingWanted());
    finishPairing(id, 2, 5770, true);
    finishPairing(1, 2, 5770);
    CHECK(!settings().isPaired());
    CHECK(!takeUnsaved());
    startPairing();
    finishPairing(1, 3, 5770);
    CHECK(settings().vtx_values.empty());
    startPairing();
    finishPairing(1, 2, 5770);
    CHECK(settings().vtx_values == changed.vtx_values);
    CHECK(takeUnsaved());
    setSettings({});
}

//===================================================================================
//===================================================================================
// Decode video blocks at each supported modulation.
TEST(Avatar, DecodesBlocks)
{
    std::mt19937 random(1);
    for (const auto& [bits, noise_db] : {std::pair(2, 8.0), std::pair(4, 13.0), std::pair(6, 20.0)})
    {
        for (int place = 0; place < kBlocks; place++)
        {
            avatar_test::Conditions conditions;
            conditions.carrier_error = 37000.0 * (place - 1.5);
            conditions.noise_db = noise_db;
            const avatar_test::Content content = makeContent(static_cast<uint8_t>(200 + place), 900, random);
            const std::vector<uint64_t> recording = avatar_test::makeRecording(content, place, bits, conditions, random);
            RecordingDecoder decoder(10);
            const Reception reception = decoder.decode(recording.data(), kUsedSamples, {});
            CHECK(reception.synced);
            CHECK(std::abs(reception.offset * kSampleRate / kFftSize - conditions.carrier_error) < 1000.0);
            CHECK_EQ(reception.blocks.size(), size_t{1});
            if (reception.blocks.empty())
            {
                continue;
            }
            const Block& block = reception.blocks[0];
            CHECK(block.complete);
            CHECK_EQ(block.place, place);
            CHECK_EQ(block.bits_per_carrier, bits);
            CHECK_EQ(block.number, content.number);
            CHECK(block.video == content.video);
            // The start of the burst is known to a small part of a symbol's prefix.
            const double expected = -((kHeaderSymbols + place * kBlockSymbols) * kSymbolUs + conditions.late_us) * 20.0;
            CHECK(std::abs(reception.burst_start - expected) < 12.0);
        }
    }
}

//===================================================================================
//===================================================================================
// A VTX whose two antennas both send, one of them also much weaker, from the first piece on and later without a search. With
// one receiving antenna there are only as many equations as unknown points, so whole pairs of symbols are needed.
TEST(Avatar, DecodesBothAntennasOfTheVtx)
{
    std::mt19937 random(31);
    for (const auto& [bits, noise_db] : {std::pair(2, 9.0), std::pair(4, 16.0), std::pair(6, 24.0)})
    {
        for (const double strength : {1.0, 0.5, 0.15})
        {
            for (const int place : {0, 3})
            {
                avatar_test::Conditions conditions;
                conditions.second_antenna = strength;
                conditions.carrier_error = 37000.0 * (place - 1.5);
                conditions.noise_db = noise_db;
                conditions.late_us = 6.5 + (place >= 2 ? 4 * kSymbolUs : 0.0);
                const avatar_test::Content content = makeContent(static_cast<uint8_t>(100 + place), 900, random);
                RecordingDecoder decoder(10);
                const Reception recorded = decoder.decode(avatar_test::makeRecording(content, place, bits, conditions, random).data(), kUsedSamples, {});
                REQUIRE(recorded.synced);
                REQUIRE(recorded.blocks.size() == 1);
                CHECK(recorded.blocks[0].complete);
                CHECK(recorded.blocks[0].video == content.video);
                CHECK(recorded.blocks[0].messages == content.messages);
                for (const PieceFormat format : {PieceFormat::BothAntennas, PieceFormat::OneAntenna})
                {
                    if (format == PieceFormat::OneAntenna && bits == 6)
                    {
                        // Its converters are too rough for that.
                        continue;
                    }
                    conditions.noise_db = noise_db + (format == PieceFormat::OneAntenna ? 5.0 : 1.0);
                    const std::vector<uint64_t> piece = avatar_test::makePiece(content, place, bits, conditions, random, format);
                    RecordingDecoder pieces(10);
                    std::optional<double> offset;
                    std::optional<double> start;
                    for (int n = 0; n < 5; n++)
                    {
                        const Reception reception = pieces.decodePiece(piece.data(), offset, start, format);
                        REQUIRE(reception.synced);
                        REQUIRE(reception.blocks.size() == 1);
                        CHECK(reception.blocks[0].complete);
                        CHECK_EQ(reception.blocks[0].bits_per_carrier, bits);
                        CHECK(reception.blocks[0].video == content.video);
                        CHECK(reception.blocks[0].error_db < -5.0f);
                        offset = reception.offset;
                        start = reception.burst_start;
                    }
                }
            }
        }
    }
}

//===================================================================================
//===================================================================================
// One VTX after the other with the same decoder, as when another one is switched on: with one antenna, with two and with
// one again. A few pieces may get lost until the decoder looks again.
TEST(Avatar, NoticesHowManyAntennasSend)
{
    std::mt19937 random(32);
    RecordingDecoder decoder(10);
    decoder.expectBits(4);
    std::optional<double> offset;
    std::optional<double> start;
    for (const double strength : {0.0, 1.0, 0.0})
    {
        avatar_test::Conditions conditions;
        conditions.second_antenna = strength;
        conditions.noise_db = 20.0;
        conditions.late_us = 6.5;
        const avatar_test::Content content = makeContent(7, 900, random);
        const std::vector<uint64_t> piece = avatar_test::makePiece(content, 0, 4, conditions, random);
        int lost = 0;
        for (int n = 0; n < 20; n++)
        {
            const Reception reception = decoder.decodePiece(piece.data(), offset, start);
            REQUIRE(reception.synced);
            REQUIRE(reception.blocks.size() == 1);
            const bool read = reception.blocks[0].complete;
            CHECK(!read || reception.blocks[0].video == content.video);
            CHECK(read || lost == n);
            lost += read ? 0 : 1;
            offset = reception.offset;
            start = reception.burst_start;
        }
        CHECK(lost <= 2);
    }
}

//===================================================================================
//===================================================================================
// Pieces of the converters' samples: everything that the unfolding has to put right, on all channels, with both samples
// of a word and the errors of the converters. The start is found with a right, a wrong and no expectation.
TEST(Avatar, DecodesPieces)
{
    std::mt19937 random(21);
    for (const auto& [bits, noise_db] : {std::pair(2, 9.0), std::pair(4, 15.0), std::pair(6, 23.0)})
    {
        for (int place = 0; place < kBlocks; place++)
        {
            avatar_test::Conditions conditions;
            // The channel at 5839 MHz is not a multiple of 10 MHz above that of the adapter.
            conditions.offset_mhz = place % 2 == 0 ? 10.0 : 9.0;
            conditions.carrier_error = 37000.0 * (place - 1.5);
            conditions.noise_db = noise_db;
            conditions.late_us = 6.5 + (place >= 2 ? 4 * kSymbolUs : 0.0);
            const avatar_test::Content content = makeContent(static_cast<uint8_t>(100 + place), 900, random);
            const std::vector<uint64_t> piece = avatar_test::makePiece(content, place, bits, conditions, random);
            const double expected = -((kHeaderSymbols + place * kBlockSymbols) * kSymbolUs + conditions.late_us) * 20.0;
            RecordingDecoder decoder(static_cast<int>(conditions.offset_mhz));
            std::optional<double> offset;
            for (const std::optional<double> start : {std::optional<double>(), std::optional(expected + 20.0), std::optional(expected + 700.0), std::optional(expected - 9000.0)})
            {
                const Reception reception = decoder.decodePiece(piece.data(), offset, start);
                REQUIRE(reception.synced);
                CHECK(std::abs(reception.offset * kSampleRate / kFftSize - conditions.carrier_error) < 1000.0);
                CHECK(std::abs(reception.burst_start - expected) < 12.0);
                REQUIRE(reception.blocks.size() == 1);
                CHECK(reception.blocks[0].complete);
                CHECK_EQ(reception.blocks[0].place, place);
                CHECK(reception.blocks[0].video == content.video);
                CHECK(std::abs(reception.levels[0] - 41.0f) < 4.0f);
                CHECK(std::abs(Unfolder::level(piece.data(), 0) - reception.levels[0]) < 3.0f);
                CHECK(std::abs(Unfolder::level(piece.data(), 1) - reception.levels[1]) < 3.0f);
                offset = reception.offset;
            }
            // One that learns the offset from another decoder.
            RecordingDecoder other(static_cast<int>(conditions.offset_mhz));
            const Reception reception = other.decodePiece(piece.data(), offset, {});
            CHECK(reception.blocks.size() == 1 && reception.blocks[0].complete);
        }
    }
    // Two symbols late, the eight received symbols cross both 64-QAM vector boundaries.
    {
        std::mt19937 shifted_random(126);
        avatar_test::Conditions conditions;
        conditions.noise_db = 25.0;
        conditions.late_us = 6.5 + 2 * kSymbolUs;
        const avatar_test::Content content = makeContent(110, 900, shifted_random);
        const auto piece = avatar_test::makePiece(content, 1, 6, conditions, shifted_random);
        RecordingDecoder decoder(10);
        const Reception reception = decoder.decodePiece(piece.data(), {}, {});
        REQUIRE(reception.blocks.size() == 1);
        CHECK(reception.blocks[0].complete);
        CHECK(reception.blocks[0].video == content.video);
    }
    // An answer of the VTX is known as one, also with a weak signal, and there is no answer in video that cannot be read.
    for (const auto& [noise_db, second_antenna] : {std::pair(25.0, 0.0), std::pair(10.0, 0.0), std::pair(5.0, 0.0), std::pair(25.0, 1.0), std::pair(10.0, 0.7), std::pair(5.0, 0.7)})
    {
        for (const bool answer : {true, false})
        {
            avatar_test::Conditions conditions;
            conditions.second_antenna = second_antenna;
            conditions.noise_db = noise_db;
            conditions.answer = answer;
            RecordingDecoder decoder(static_cast<int>(conditions.offset_mhz));
            const std::vector<uint64_t> piece = avatar_test::makePiece(makeContent(1, 900, random), 1, 2, conditions, random);
            const Reception reception = decoder.decodePiece(piece.data(), {}, {});
            REQUIRE(reception.synced);
            CHECK_EQ(reception.answer, answer);
            REQUIRE(reception.blocks.size() == 1);
            CHECK(!answer || !reception.blocks[0].complete);
        }
    }
    // Of an RTL8822E, which gives one antenna only and some wrong values. Its level is that of the ground station's gain, and up
    // to 2 dB off.
    for (const auto& [bits, noise_db] : {std::pair(2, 12.0), std::pair(4, 19.0)})
    {
        for (int place = 0; place < kBlocks; place++)
        {
            for (const float level : {160.0f, 200.0f, 250.0f})
            {
                avatar_test::Conditions conditions;
                conditions.offset_mhz = place % 2 == 0 ? 10.0 : 9.0;
                conditions.carrier_error = 37000.0 * (place - 1.5);
                conditions.noise_db = noise_db;
                conditions.late_us = 6.5 + (place >= 2 ? 4 * kSymbolUs : 0.0);
                conditions.level = level;
                const avatar_test::Content content = makeContent(static_cast<uint8_t>(100 + place), 900, random);
                const std::vector<uint64_t> piece = avatar_test::makePiece(content, place, bits, conditions, random, PieceFormat::OneAntenna);
                RecordingDecoder decoder(static_cast<int>(conditions.offset_mhz));
                const Reception reception = decoder.decodePiece(piece.data(), {}, {}, PieceFormat::OneAntenna);
                REQUIRE(reception.synced);
                CHECK(std::abs(reception.offset * kSampleRate / kFftSize - conditions.carrier_error) < 1000.0);
                REQUIRE(reception.blocks.size() == 1);
                CHECK(reception.blocks[0].complete);
                CHECK(reception.blocks[0].video == content.video);
                CHECK(std::abs(reception.levels[0] - level / 4.0f) < 0.1f * level / 4.0f);
                CHECK(std::abs(Unfolder::levelOfOne(piece.data()) - reception.levels[0]) < 0.1f * level / 4.0f);
            }
        }
    }
    const std::vector<uint64_t> silence(Unfolder::kWords);
    RecordingDecoder decoder(10);
    CHECK(!decoder.decodePiece(silence.data(), {}, {}, PieceFormat::OneAntenna).synced);
    CHECK_EQ(Unfolder::levelOfOne(silence.data()), 0.0f);
    CHECK(!decoder.decodePiece(silence.data(), {}, {}).synced);
    CHECK_EQ(Unfolder::level(silence.data(), 1), 0.0f);
}

//===================================================================================
//===================================================================================
// The format for a VTX with one antenna, first without knowing anything and then in the quick ways, where it has its own steps.
TEST(Avatar, ReceivesTheLayoutForOneAntenna)
{
    std::mt19937 random(29);
    for (const auto& [bits, noise_db] : {std::pair(2, 12.0), std::pair(4, 20.0), std::pair(4, 13.0), std::pair(6, 28.0)})
    {
        avatar_test::Conditions conditions;
        conditions.noise_db = noise_db;
        conditions.late_us = 6.5;
        conditions.one_antenna_layout = true;
        RecordingDecoder decoder(static_cast<int>(conditions.offset_mhz));
        decoder.expectBits(bits);
        std::optional<double> offset;
        for (int place = 0; place < 4; place++)
        {
            const avatar_test::Content content = makeContent(static_cast<uint8_t>(40 + place), 400, random);
            const std::vector<uint64_t> piece = avatar_test::makePiece(content, place, bits, conditions, random);
            std::optional<double> start;
            for (int n = 0; n < 3; n++)
            {
                const Reception reception = decoder.decodePiece(piece.data(), offset, start);
                const bool complete = std::any_of(reception.blocks.begin(), reception.blocks.end(), [&](const Block& block)
                {
                    return block.complete && block.place == place && block.number == content.number && block.video == content.video;
                });
                CHECK(reception.synced && complete);
                offset = reception.offset;
                start = reception.burst_start;
            }
        }
    }
}

//===================================================================================
//===================================================================================
// One antenna alone when that is enough, whichever it is, and both when it is not. Nothing may get lost with that.
TEST(Avatar, TakesOneAntennaWhereThatIsEnough)
{
    std::mt19937 random(23);
    // Which of the antennas has nothing but noise.
    enum class Broken
    {
        None,
        First,
        Second,
    };
    // With 12 dB at each antenna, 4 bits need both.
    for (const auto& [broken, noise_db] : {std::pair(Broken::None, 20.0), std::pair(Broken::First, 20.0), std::pair(Broken::Second, 20.0), std::pair(Broken::None, 12.0)})
    {
        avatar_test::Conditions conditions;
        conditions.noise_db = noise_db;
        conditions.late_us = 6.5;
        RecordingDecoder decoder(static_cast<int>(conditions.offset_mhz));
        decoder.expectBits(4);
        std::optional<double> offset;
        std::optional<double> start;
        int with_one = 0;
        int second_tries = 0;
        constexpr int kPieces = 100;
        // Making a piece takes much longer than reading it.
        std::vector<std::vector<uint64_t>> pieces;
        std::vector<avatar_test::Content> contents;
        for (int n = 0; n < 10; n++)
        {
            contents.push_back(makeContent(static_cast<uint8_t>(n), 900, random));
            pieces.push_back(avatar_test::makePiece(contents.back(), 0, 4, conditions, random));
            if (broken == Broken::None)
            {
                continue;
            }
            // Its half of each word comes from a piece in which the signal is hardly there.
            avatar_test::Conditions weak = conditions;
            weak.noise_db = 0.0;
            const std::vector<uint64_t> other = avatar_test::makePiece(contents.back(), 0, 4, weak, random);
            const uint64_t half = broken == Broken::First ? 0xffffffffu : ~uint64_t{0xffffffffu};
            for (size_t word = 0; word < other.size(); word++)
            {
                pieces.back()[word] = (pieces.back()[word] & ~half) | (other[word] & half);
            }
        }
        for (int n = 0; n < kPieces; n++)
        {
            const size_t which = static_cast<size_t>(n) % pieces.size();
            const Reception reception = decoder.decodePiece(pieces[which].data(), offset, start);
            REQUIRE(reception.synced);
            REQUIRE(reception.blocks.size() == 1);
            CHECK(reception.blocks[0].complete);
            CHECK(reception.blocks[0].video == contents[which].video);
            with_one += reception.one_antenna ? 1 : 0;
            second_tries += reception.second_try ? 1 : 0;
            offset = reception.offset;
            start = reception.burst_start;
        }
        if (noise_db > 15.0)
        {
            // All but every eighth one and the first.
            CHECK(with_one >= kPieces * 7 / 8 - 3);
            CHECK(second_tries <= 4);
        }
        else
        {
            CHECK(with_one <= 2);
            CHECK(second_tries <= 6);
        }
    }
}

//===================================================================================
//===================================================================================
// The transform of a symbol: a signal between two carriers that is off by the offset comes out as the sum says, with the
// negative carriers first.
TEST(Avatar, TransformsSymbols)
{
    constexpr size_t kSize = SymbolFft::kSize;
    std::mt19937 random(15);
    std::normal_distribution<float> normal;
    std::vector<float> re(kSize);
    std::vector<float> im(kSize);
    std::vector<float> out_re(kSize);
    std::vector<float> out_im(kSize);
    SymbolFft fft;
    for (const double offset : {0.0, 3.4, -0.7})
    {
        for (size_t n = 0; n < kSize; n++)
        {
            re[n] = normal(random);
            im[n] = normal(random);
        }
        fft.setOffset(offset);
        fft.transform(re.data(), im.data(), out_re.data(), out_im.data());
        for (size_t k = 0; k < kSize; k += 5)
        {
            std::complex<double> sum;
            for (size_t n = 0; n < kSize; n++)
            {
                const double carrier = static_cast<double>(k) - kSize / 2.0 + offset;
                sum += std::complex<double>(re[n], im[n]) * std::polar(1.0, -2.0 * std::numbers::pi * carrier * static_cast<double>(n) / kSize);
            }
            REQUIRE(std::abs(sum - std::complex<double>(out_re[k], out_im[k])) < 1e-3);
        }
    }
}

//===================================================================================
//===================================================================================
// The quick error correction fills in missing bits of many words at once and tells which words came out right; the other
// one also corrects wrong bits.
TEST(Avatar, CorrectsWords)
{
    std::mt19937 random(12);
    constexpr size_t kWords = 48;
    constexpr size_t kInfoBytes = kInfoBits / 8;
    std::vector<std::vector<uint8_t>> words(kWords, std::vector<uint8_t>(kCodeBits));
    std::vector<uint8_t> expected(kWords * kInfoBytes);
    for (size_t w = 0; w < kWords; w++)
    {
        for (size_t n = 0; n < kInfoBits; n++)
        {
            words[w][n] = random() & 1;
            expected[w * kInfoBytes + n / 8] |= static_cast<uint8_t>(words[w][n] << (7 - n % 8));
        }
        ldpcEncode(words[w].data());
    }
    const auto sameInfo = [&expected](size_t word, const uint8_t* info) { return std::equal(info, info + kInfoBytes, &expected[word * kInfoBytes]); };

    // One word has a wrong bit, and of another one most bits are missing.
    constexpr size_t kWrong = 5;
    constexpr size_t kMissing = 40;
    constexpr size_t kTurn = 96;
    FillingDecoder filling;
    // More than once, as nothing may be left of the words before.
    for (int time = 0; time < 2; time++)
    {
        filling.begin(kWords);
        for (size_t n = 0; n < kCodeBits; n++)
        {
            std::array<uint16_t, kWords / 16> missing = {};
            std::array<uint16_t, kWords / 16> ones = {};
            for (size_t w = 0; w < kWords; w++)
            {
                // In word zero, force updates to the eight bits with a second copy across each column boundary.
                const bool is_missing = random() % 100 < (w == kMissing ? 70 : w == kWrong ? 0 : w % 30) || (w == 0 && n % kTurn < 8);
                const bool is_one = (words[w][n] != 0) != (w == kWrong && n == 1000);
                missing[w / 16] = static_cast<uint16_t>(missing[w / 16] | (is_missing ? 1 : 0) << w % 16);
                ones[w / 16] = static_cast<uint16_t>(ones[w / 16] | (!is_missing && is_one ? 1 : 0) << w % 16);
            }
            filling.set<kWords / 16>(FillingDecoder::placeOf(n), missing.data(), ones.data());
        }
        const uint64_t all = (uint64_t{1} << kWords) - 1;
        CHECK_EQ(filling.correct(), all & ~(uint64_t{1} << kWrong) & ~(uint64_t{1} << kMissing));
        std::vector<uint8_t> info(kWords * kInfoBytes);
        filling.information(info.data());
        for (size_t w = 0; w < kWords; w++)
        {
            CHECK(w == kWrong || w == kMissing || sameInfo(w, &info[w * kInfoBytes]));
        }
    }

    // A group with no erasures still has to check parity. A fully erased word must never pass,
    // even if all the other words are complete on the first pass.
    filling.begin(16);
    for (size_t n = 0; n < kCodeBits; n++)
    {
        const uint16_t missing = 1u << 15;
        uint16_t ones = 0;
        for (size_t w = 0; w < 15; w++)
        {
            ones |= static_cast<uint16_t>(words[w][n] << w);
        }
        if (n == 0)
        {
            ones ^= 1u;
        }
        filling.set<1>(FillingDecoder::placeOf(n), &missing, &ones);
    }
    CHECK_EQ(filling.correct(), 0x7ffeu);

    LdpcDecoder decoder;
    // Equal magnitudes exercise ties for the least reliable neighbour, including checks that wrap around.
    for (size_t n = 0; n < kCodeBits; n++)
    {
        decoder.bits()[n] = n % kTurn < 8 ? 0 : (words[0][n] != 0 ? -63 : 63);
    }
    REQUIRE(decoder.correct(25));
    std::array<uint8_t, kInfoBytes> tied_info;
    decoder.information(tied_info.data());
    CHECK(sameInfo(0, tied_info.data()));

    std::normal_distribution<float> normal;
    for (size_t w = 0; w < kWords; w++)
    {
        // The last word is only noise.
        const float size = w == kWords - 1 ? 0.0f : 20.0f;
        for (size_t n = 0; n < kCodeBits; n++)
        {
            const float value = (words[w][n] != 0 ? -size : size) + 14.0f * normal(random);
            decoder.bits()[n] = random() % 10 == 0 ? 0 : static_cast<int8_t>(std::clamp(value, -63.0f, 63.0f));
        }
        const bool right = decoder.correct(25);
        CHECK_EQ(right, w != kWords - 1);
        std::vector<uint8_t> info(kInfoBytes);
        decoder.information(info.data());
        CHECK_EQ(right, sameInfo(w, info.data()));
    }
}

//===================================================================================
//===================================================================================
// A block of which not all words can be corrected is not taken, and the next good one is decoded again, also while the
// quick ways rest after several bad blocks.
TEST(Avatar, GoesOnAfterBadBlocks)
{
    std::mt19937 random(13);
    RecordingDecoder decoder(10);
    std::optional<double> offset;
    for (int n = 0; n < 30; n++)
    {
        const bool bad = n >= 3 && n < 9;
        avatar_test::Conditions conditions;
        conditions.noise_db = bad ? 9.0 : 25.0;
        const avatar_test::Content content = makeContent(static_cast<uint8_t>(n), 900, random);
        const std::vector<uint64_t> recording = avatar_test::makeRecording(content, n % kBlocks, 6, conditions, random);
        const Reception reception = decoder.decode(recording.data(), kUsedSamples, offset);
        REQUIRE(reception.synced);
        offset = reception.offset;
        REQUIRE(reception.blocks.size() == 1);
        CHECK_EQ(reception.blocks[0].complete, !bad);
        CHECK(bad || (reception.blocks[0].video == content.video && reception.blocks[0].words == 6 * kWordsPerBit));
    }
}

//===================================================================================
//===================================================================================
// The modulation that the VTX was asked for is tried with every block that cannot be read otherwise, also after many bad
// blocks. Another one still is from time to time.
TEST(Avatar, ReadsBlocksWithTheBitsAskedFor)
{
    std::mt19937 random(14);
    RecordingDecoder decoder(10);
    std::optional<double> offset;
    const auto read = [&](int bits, double noise_db)
    {
        avatar_test::Conditions conditions;
        conditions.noise_db = noise_db;
        const avatar_test::Content content = makeContent(1, 900, random);
        const std::vector<uint64_t> recording = avatar_test::makeRecording(content, 1, bits, conditions, random);
        const Reception reception = decoder.decode(recording.data(), kUsedSamples, offset);
        offset = reception.synced ? std::optional(reception.offset) : offset;
        return reception.blocks.size() == 1 && reception.blocks[0].complete;
    };
    decoder.expectBits(6);
    CHECK(read(6, 25.0));
    for (int n = 0; n < 8; n++)
    {
        CHECK(!read(6, 9.0));
    }
    decoder.expectBits(2);
    CHECK(read(2, 15.0));
    decoder.expectBits(4);
    CHECK(read(4, 20.0));
    // Fewer than the others are left out for.
    for (int n = 0; n < 4; n++)
    {
        CHECK(!read(4, 5.0));
    }
    int tries = 1;
    while (tries < 40 && !read(2, 15.0))
    {
        tries++;
    }
    CHECK(tries > 1 && tries < 25);
}

//===================================================================================
//===================================================================================
TEST(Avatar, FindsNothingInNoise)
{
    std::mt19937 random(2);
    std::normal_distribution<float> normal(0.0f, 100.0f);
    std::vector<uint64_t> recording(16384);
    for (uint64_t& sample : recording)
    {
        const auto part = [&] { return static_cast<uint64_t>(static_cast<int>(normal(random)) & 0xfff); };
        sample = part() | part() << 12 | part() << 32 | part() << 44;
    }
    RecordingDecoder decoder(10);
    CHECK(!decoder.decode(recording.data(), kUsedSamples, {}).synced);
    CHECK(decoder.decode(recording.data(), kUsedSamples, 0.0).blocks.empty());
}

//===================================================================================
//===================================================================================
// The VTX repeats blocks and sends them in another order; a NAL unit can begin and end anywhere, also in the middle of
// a start code.
TEST(Avatar, JoinsStream)
{
    std::mt19937 random(3);
    std::vector<std::vector<uint8_t>> units;
    std::vector<uint8_t> stream;
    for (int n = 0; n < 200; n++)
    {
        std::vector<uint8_t> unit(1 + random() % 300);
        std::generate(unit.begin(), unit.end(), [&random] { return static_cast<uint8_t>(1 + random() % 255); });
        stream.insert(stream.end(), {0, 0, 0, 1});
        stream.insert(stream.end(), unit.begin(), unit.end());
        units.push_back(unit);
    }
    stream.insert(stream.end(), {0, 0, 1});
    std::vector<std::vector<uint8_t>> pieces;
    for (size_t at = 0; at < stream.size();)
    {
        const size_t size = std::min<size_t>(1 + random() % 40, stream.size() - at);
        pieces.emplace_back(&stream[at], &stream[at] + size);
        at += size;
    }
    CHECK(pieces.size() > 300);
    StreamJoiner joiner;
    std::vector<std::vector<uint8_t>> received;
    joiner.on_nal = [&received](const uint8_t* data, size_t size) { received.emplace_back(data, data + size); };
    const auto add = [&](size_t n)
    {
        if (n < pieces.size())
        {
            joiner.add(blockWith(static_cast<uint8_t>(250 + n), pieces[n]));
        }
    };
    add(0);
    for (size_t n = 1; n < pieces.size() + 6; n += 2)
    {
        add(n + 1);
        add(n);
        if (n >= 5)
        {
            add(n - 5);
        }
    }
    CHECK_EQ(joiner.lost(), uint64_t{0});
    CHECK_EQ(joiner.received(), static_cast<uint64_t>(pieces.size()));
    CHECK(received == units);

    // Without one block only the units in it are missing.
    int gaps = 0;
    joiner.on_lost = [&gaps] { gaps++; };
    received.clear();
    joiner.reset();
    for (size_t n = 0; n < pieces.size(); n++)
    {
        if (n != 100)
        {
            add(n);
        }
    }
    CHECK_EQ(joiner.lost(), uint64_t{1});
    CHECK_EQ(gaps, 1);
    CHECK(received.size() >= units.size() - 41 && received.size() < units.size());
    CHECK(std::all_of(received.begin(), received.end(), [&units](const auto& unit) { return std::find(units.begin(), units.end(), unit) != units.end(); }));
}

//===================================================================================
//===================================================================================
// The unit after the last slice tells that the picture is complete, before the next picture begins. Its type may be in
// another block than its start code.
TEST(Avatar, TellsTheEndOfAPictureAtOnce)
{
    const std::vector<uint8_t> slices = {0, 0, 1, 0x02, 1, 0x80, 7, 7, 0, 0, 1, 0x02, 1, 0x40, 9};
    const std::vector<uint8_t> after = {0, 0, 1, 0x50, 1, 5, 5};
    for (size_t cut = 0; cut <= after.size(); cut++)
    {
        StreamJoiner joiner;
        std::vector<int> events;
        joiner.on_nal = [&events](const uint8_t* data, size_t) { events.push_back(data[0] >> 1); };
        joiner.on_picture_end = [&events] { events.push_back(-1); };
        for (uint8_t picture = 0; picture < 2; picture++)
        {
            events.clear();
            std::vector<uint8_t> first = slices;
            first.insert(first.end(), after.begin(), after.begin() + static_cast<ptrdiff_t>(cut));
            joiner.add(blockWith(static_cast<uint8_t>(2 * picture), first));
            joiner.add(blockWith(static_cast<uint8_t>(2 * picture + 1), {after.begin() + static_cast<ptrdiff_t>(cut), after.end()}));
            // The unit itself is only complete with the next picture.
            CHECK(events == (picture == 0 ? std::vector<int>{1, 1, -1} : std::vector<int>{40, 1, 1, -1}));
        }
    }
}

//===================================================================================
//===================================================================================
// A missing block does not hold up those behind it when it will not come again.
TEST(Avatar, WaitsOnlyForBlocksThatAreRepeated)
{
    for (const bool repeated : {true, false})
    {
        StreamJoiner joiner;
        int units = 0;
        joiner.on_nal = [&units](const uint8_t*, size_t) { units++; };
        joiner.setRepeated(repeated);
        const std::vector<uint8_t> unit = {0, 0, 1, 0x02, 1, 0x80, 7};
        joiner.add(blockWith(0, unit));
        joiner.add(blockWith(2, unit));
        joiner.add(blockWith(3, unit));
        CHECK_EQ(joiner.lost(), uint64_t{repeated ? 0u : 1u});
        CHECK_EQ(units, repeated ? 0 : 1);
        joiner.add(blockWith(1, unit));
        CHECK_EQ(joiner.lost(), uint64_t{repeated ? 0u : 1u});
        CHECK_EQ(units, repeated ? 3 : 1);
    }
}

//===================================================================================
//===================================================================================
TEST(Avatar, ReadsMessages)
{
    std::vector<uint8_t> messages = {0, 0, 0, 0, 0x99};
    const auto append = [&messages](const std::vector<uint8_t>& frame) { messages.insert(messages.end(), frame.begin(), frame.end()); };
    append(frameOf({0x20, 0x42, '$', 'M', '>'}));
    std::vector<uint8_t> damaged = frameOf({0x20, 0x42, 1, 2, 3});
    damaged[8] ^= 1;
    append(damaged);
    std::vector<uint8_t> status(80);
    status[0] = 0x20;
    status[1] = 0x0e;
    status[15] = 0xfe;
    // 8.0 V, 45 degrees, 20 dB.
    const std::array<int, 3> values = {451, 254, 6400};
    for (size_t n = 0; n < values.size(); n++)
    {
        status[16 + 2 * n] = static_cast<uint8_t>(values[n] >> 8);
        status[17 + 2 * n] = static_cast<uint8_t>(values[n]);
    }
    append(frameOf(status));
    std::vector<uint8_t> identity(29);
    identity[0] = 1;
    const std::array<uint8_t, 8> ids = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
    std::copy(ids.begin(), ids.end(), identity.begin() + 3);
    append(frameOf(identity));
    std::vector<uint8_t> size(50);
    size[0] = 4;
    size[17] = 100;
    size[9] = 0x80;
    size[10] = 0x07;
    size[13] = 0x38;
    size[14] = 0x04;
    size[46] = 0xaa;
    size[49] = 0xdd;
    append(frameOf(size));

    MessageReader reader;
    int calls = 0;
    reader.on_flight_controller = [&](const uint8_t* data, size_t length)
    {
        calls++;
        CHECK(std::string(data, data + length) == "$M>");
    };
    int empty = 0;
    reader.on_empty = [&empty] { empty++; };
    reader.read(std::vector<uint8_t>(41));
    CHECK_EQ(empty, 1);
    reader.on_status = [&](const VtxStatus& read)
    {
        calls++;
        CHECK(std::abs(read.volts - 8.0f) < 0.1f);
        CHECK(std::abs(read.celsius - 45.0f) < 1.0f);
        CHECK(std::abs(read.snr_db - 20.0f) < 0.1f);
    };
    reader.on_identity = [&](uint32_t goggles, uint32_t vtx)
    {
        calls++;
        CHECK_EQ(goggles, 0x11223344u);
        CHECK_EQ(vtx, 0x55667788u);
    };
    reader.on_picture_size = [&](const PictureSize& read, const std::vector<uint8_t>& answer)
    {
        calls++;
        CHECK((read == PictureSize{1920, 1080, 100}));
        CHECK(answer == frameOf({0x08, 0xaa, 0, 0, 0xdd}));
        const std::vector<std::vector<uint8_t>> pieces = commandPieces(answer);
        CHECK_EQ(pieces.size(), size_t{2});
        CHECK_EQ(pieces[0].size(), size_t{11});
        CHECK_EQ(pieces[0][0], uint8_t{40});
        CHECK_EQ(pieces[1][0], uint8_t{12});
    };
    reader.read(messages);
    CHECK_EQ(calls, 4);

    // Two real reports about its memory, the second one while it records, and the one with all settings.
    std::vector<VtxStorage> storage;
    reader.on_storage = [&storage](const VtxStorage& now) { storage.push_back(now); };
    std::vector<uint8_t> reports(4);
    for (const uint8_t flag : {uint8_t{0}, uint8_t{1}})
    {
        const std::vector<uint8_t> report = frameOf({0x20, 0x2f, 0xff, 0x5a, 0x00, 0x00, 0x00, 0x00, 0x06, 0x00, 0x00, 0x00, 0x5f,
                                                     static_cast<uint8_t>(0x0b + flag), 0x00, 0x01, flag, 0x0a, 0x00, 0x00, 0x00});
        reports.insert(reports.end(), report.begin(), report.end());
    }
    std::vector<uint8_t> all_settings(63, 2);
    const std::array<uint8_t, 13> begin = {0x20, 0x2f, 0xff, 0x5a, 0x00, 0x00, 0x00, 0x00, 0x30, 0x00, 0x00, 0x00, 0x89};
    std::copy(begin.begin(), begin.end(), all_settings.begin());
    const std::vector<uint8_t> all_settings_frame = frameOf(all_settings);
    reports.insert(reports.end(), all_settings_frame.begin(), all_settings_frame.end());
    // Without a memory, and the shorter one of firmware 34.40 with 25.8 GB.
    const std::vector<uint8_t> missing = frameOf({0x20, 0x2f, 0xff, 0x5a, 0x00, 0x00, 0x00, 0x00, 0x06, 0x00, 0x00, 0x00, 0x5f, 0x03, 0x00, 0x01, 0x02, 0x00, 0x00, 0x00, 0x00});
    const std::vector<uint8_t> old = frameOf({0x20, 0x2f, 0xff, 0x5a, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x5d, 0x05, 0x00, 0x01, 0x01, 0x02, 0x01});
    reports.insert(reports.end(), missing.begin(), missing.end());
    reports.insert(reports.end(), old.begin(), old.end());
    // The last two bytes of the longer one are something else.
    const std::vector<uint8_t> more = frameOf({0x20, 0x2f, 0xff, 0x5a, 0x00, 0x00, 0x00, 0x00, 0x06, 0x00, 0x00, 0x00, 0x5f, 0x07, 0x00, 0x01, 0x00, 0x02, 0x01, 0x02, 0x01});
    reports.insert(reports.end(), more.begin(), more.end());
    // The list of all settings may be as short as a report about the memory: its first byte tells them apart.
    const std::vector<uint8_t> list = frameOf({0x20, 0x2f, 0xff, 0x5a, 0x00, 0x00, 0x00, 0x00, 0x06, 0x00, 0x00, 0x00, 0x5f, 0x03, 0x00, 0x02, 0x01, 0x00, 0x00, 0x00, 0x00});
    reports.insert(reports.end(), list.begin(), list.end());
    reader.read(reports);
    CHECK((storage == std::vector<VtxStorage>{{false, false, 10}, {true, false, 10}, {false, true, 0}, {true, false, 258}, {false, false, 258}}));
    CHECK(gs::avatar::storageName(10, false) == "1.0 GB");
    CHECK(gs::avatar::storageName(258, false) == "25.8 GB");
    CHECK(gs::avatar::storageName(0, false) == "Full");
    CHECK(gs::avatar::storageName(0, true) == "None");

    // Low is less than 5% of the memory: of 8 GB at first, then of the most that was ever free, for each VTX.
    gs::avatar::setSettings({});
    gs::avatar::takeUnsaved();
    using gs::avatar::isVtxStorageLow;
    gs::avatar::learnVtxStorage(1, 0);
    gs::avatar::learnVtxStorage(1, 75);
    CHECK(!gs::avatar::takeUnsaved());
    CHECK(isVtxStorageLow(1, 0, false));
    CHECK(isVtxStorageLow(1, 3, false));
    CHECK(!isVtxStorageLow(1, 4, false));
    CHECK(!isVtxStorageLow(1, 0, true));
    gs::avatar::learnVtxStorage(1, 284);
    CHECK(gs::avatar::takeUnsaved());
    gs::avatar::learnVtxStorage(1, 14);
    CHECK(!gs::avatar::takeUnsaved());
    CHECK(isVtxStorageLow(1, 14, false));
    CHECK(!isVtxStorageLow(1, 15, false));
    CHECK(!isVtxStorageLow(2, 4, false));
    gs::avatar::learnVtxStorage(0, 284);
    CHECK(!gs::avatar::takeUnsaved());
    gs::avatar::setSettings({});

    // The short status of a real VTX.
    std::vector<uint8_t> from_vtx(4);
    const std::vector<uint8_t> frame = frameOf({0x20, 0x0e, 0xff, 0x5a, 0x00, 0x04, 0x00, 0x00, 0x12, 0x00, 0x00, 0x00, 0x6f, 0x76, 0x04, 0xfe, 0x00,
                                                0xc8, 0x01, 0x06, 0x00, 0x45, 0x25, 0x6f, 0x98, 0x98, 0x95, 0x01, 0x00, 0x0a, 0x00, 0x00, 0x00});
    from_vtx.insert(from_vtx.end(), frame.begin(), frame.end());
    std::optional<VtxStatus> shorter;
    reader.on_status = [&shorter](const VtxStatus& read) { shorter = read; };
    reader.read(from_vtx);
    REQUIRE(shorter.has_value());
    CHECK(std::abs(shorter->volts - 3.55f) < 0.01f);
    CHECK(std::abs(shorter->celsius - 48.7f) < 0.1f);
    CHECK(std::abs(shorter->snr_db - 0.33f) < 0.01f);
}

//===================================================================================
//===================================================================================
// Byte for byte, and read back as the VTX confirms it.
TEST(Avatar, SetsVtx)
{
    constexpr uint8_t kRotation = 6;
    const std::vector<uint8_t> command = settingCommand(kRotation, settingValue(180), 0x0102);
    CHECK(command == frameOf({0x20, 0x1c, 0xff, 0x5a, 0x00, 0x06, 0x02, 0x01, 0x04, 0x00, 0x00, 0x00, 0x66, 0xb4, 0x00, 0xb4, 0x00, 0x00, 0x00}));
    const std::vector<uint8_t> size = settingCommand(kPictureSizeSetting, settingValue(PictureSize{1920, 1080, 100}), 3);
    CHECK(size == frameOf({0x20, 0x1c, 0xff, 0x5a, 0x00, 0x08, 0x03, 0x00, 0x06, 0x00, 0x00, 0x00, 0x6a, 0x27, 0x01, 0x00, 0x80, 0x07, 0x38, 0x04, 0x64}));
    // 200 mW, and full power at once. The answers do not tell the value.
    CHECK(settingCommand(kPowerSetting, settingValue(19), 9) ==
          frameOf({0x20, 0x0d, 0xff, 0x5a, 0x00, 0x04, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x60, 0x48, 0x00, 0x35, 0x13, 0x00}));
    CHECK(settingCommand(kFullPowerAtOnceSetting, settingValue(1), 9) ==
          frameOf({0x20, 0x0d, 0xff, 0x5a, 0x00, 0x04, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x5f, 0x62, 0x00, 0x61, 0x01}));
    const std::vector<uint8_t> answer = frameOf({0x20, 0x0d, 0xff, 0x5a, 0x00, 0x04, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x5f, 0x35, 0x00, 0x35, 0x00});
    CHECK(settingValue(-10) == std::vector<uint8_t>({0xf6, 0xff, 0xff, 0xff}));
    MessageReader reader;
    std::vector<std::pair<uint8_t, std::vector<uint8_t>>> confirmed;
    reader.on_setting = [&confirmed](uint8_t setting, const std::vector<uint8_t>& value) { confirmed.emplace_back(setting, value); };
    for (const std::vector<uint8_t>& frame : {command, size, answer})
    {
        std::vector<uint8_t> messages(4);
        messages.insert(messages.end(), frame.begin(), frame.end());
        reader.read(messages);
    }
    REQUIRE(confirmed.size() == 3);
    CHECK(confirmed[2].first == kPowerSetting);
    CHECK(confirmed[0] == std::pair(kRotation, settingValue(180)));
    CHECK((confirmed[1] == std::pair(kPictureSizeSetting, settingValue(PictureSize{1920, 1080, 100}))));
}

//===================================================================================
//===================================================================================
// One key begins and ends the recording in the VTX.
TEST(Avatar, TogglesTheRecordingOfTheVtx)
{
    const auto wanted = [] { return gs::avatar::waitingRequests().recording; };
    gs::avatar::setVtxReport({});
    gs::avatar::toggleVtxRecording();
    CHECK(!wanted().has_value());
    gs::avatar::VtxReport report;
    report.connected = true;
    gs::avatar::setVtxReport(report);
    gs::avatar::toggleVtxRecording();
    CHECK(wanted() == true);
    // Not confirmed yet.
    gs::avatar::toggleVtxRecording();
    CHECK(wanted() == false);
    gs::avatar::toggleVtxRecording();
    CHECK(wanted() == true);
    report.recording = true;
    gs::avatar::setVtxReport(report);
    gs::avatar::finishRequests({std::nullopt, true});
    CHECK(!wanted().has_value());
    gs::avatar::toggleVtxRecording();
    CHECK(wanted() == false);
    gs::avatar::finishRequests({std::nullopt, false});
    gs::avatar::setVtxReport({});
}

//===================================================================================
//===================================================================================
// It deletes recordings, so it only happens to the VTX that is connected now, and once.
TEST(Avatar, FormatsTheStorageOfTheConnectedVtxOnly)
{
    const auto wanted = [] { return gs::avatar::waitingRequests().format_storage; };
    gs::avatar::VtxReport report;
    gs::avatar::setVtxReport(report);
    gs::avatar::formatVtxStorage();
    CHECK(!wanted());
    // One without a memory.
    report.connected = true;
    gs::avatar::setVtxReport(report);
    gs::avatar::formatVtxStorage();
    CHECK(!wanted());
    report.has_storage = true;
    gs::avatar::setVtxReport(report);
    gs::avatar::formatVtxStorage();
    CHECK(wanted());
    // Other requests are finished without it.
    gs::avatar::finishRequests({std::nullopt, true});
    gs::avatar::setVtxReport(report);
    CHECK(wanted());
    gs::avatar::finishRequests({std::nullopt, std::nullopt, true});
    CHECK(!wanted());
    // The link ends before the VTX has confirmed it.
    gs::avatar::formatVtxStorage();
    CHECK(wanted());
    gs::avatar::setVtxReport({});
    CHECK(!wanted());
    gs::avatar::setVtxReport(report);
    CHECK(!wanted());
    gs::avatar::formatVtxStorage();
    gs::avatar::startBinding();
    CHECK(!wanted());
    gs::avatar::cancelPairing();
    gs::avatar::setVtxReport({});
}

//===================================================================================
//===================================================================================
// The VTX is told all settings, with the values of a VRX that nobody has changed, until others are chosen. Each VTX has its
// own ones.
TEST(Avatar, KeepsSettingsOfEachVtx)
{
    const auto told = []
    {
        std::map<uint8_t, int> values;
        for (const gs::avatar::VtxSetting& setting : gs::avatar::vtxSettings())
        {
            CHECK(setting.usual >= 0 && static_cast<size_t>(setting.usual) < setting.choices.size());
            values[setting.number] = gs::avatar::settings().vtxValue(setting);
        }
        return values;
    };
    const auto choose = [](uint8_t number, int value)
    {
        gs::avatar::Settings settings = gs::avatar::settings();
        settings.vtx_values[number] = value;
        gs::avatar::setSettings(settings);
    };
    const std::map<uint8_t, int> usual = {{1, 0},  {2, 0},  {3, 5},  {4, 5},  {5, 0},  {6, 0},  {7, 1},  {11, 0}, {19, 0}, {20, 0},
                                          {21, 0}, {22, 5}, {24, 0}, {25, 5}, {26, 5}, {27, 0}, {28, 0}, {29, 0}, {31, 0}, {kPowerSetting, 10}, {kFullPowerAtOnceSetting, 1}};
    gs::avatar::setSettings({});
    CHECK(told() == usual);
    // Chosen before the first one is paired.
    choose(kRotationSetting, 180);
    gs::avatar::finishPairing(1, 0x11);
    CHECK_EQ(told().at(kRotationSetting) + 0, 180);
    choose(kPowerSetting, 24);
    gs::avatar::finishPairing(1, 0x22);
    CHECK(told() == usual);
    choose(3, 7);
    gs::avatar::finishPairing(1, 0x11);
    CHECK_EQ(told().at(kRotationSetting) + 0, 180);
    CHECK_EQ(told().at(kPowerSetting) + 0, 24);
    CHECK_EQ(told().at(3) + 0, 5);
    gs::avatar::finishPairing(2, 0x22);
    CHECK_EQ(told().at(3) + 0, 7);
    CHECK_EQ(told().at(kPowerSetting) + 0, 10);

    // Each page can be reset, but the picture stays the right way up.
    using Page = gs::avatar::VtxSetting::Page;
    const std::map<uint8_t, int> power = {{kRotationSetting, 180}, {kPowerSetting, 24}};
    gs::avatar::Settings settings;
    settings.vtx_values = {{3, 9}};
    for (const gs::avatar::VtxSetting& setting : gs::avatar::vtxSettings())
    {
        CHECK(settings.vtxValue(setting) == (setting.number == 3 ? 9 : usual.at(setting.number)));
    }
    settings.vtx_values = {{kRotationSetting, 180}, {3, 9}, {20, 800}, {27, 4}, {kPowerSetting, 24}};
    settings.resetVtxValues(Page::Picture);
    CHECK(settings.vtx_values == power);
    settings.resetVtxValues(Page::Vtx);
    CHECK((settings.vtx_values == std::map<uint8_t, int>{{kRotationSetting, 180}}));
    gs::avatar::setSettings({});
}

//===================================================================================
//===================================================================================
// The packet, sent as WiFi, looks like the beacon at its place in the channel.
TEST(Avatar, PacketContainsBeacon)
{
    BeaconContent content;
    content.channel_mhz = 5735;
    content.goggles = 0x11223344;
    content.vtx = 0x55667788;
    content.connected_for = 100;
    content.number = 250;
    const BeaconMessage message = makeBeaconMessage(content);
    const std::vector<Complex> beacon = makeBeaconWave(message);
    for (const Channel& channel : channels())
    {
        const double offset = channel.beaconOffsetHz() + kCallShiftsHz[static_cast<size_t>(&channel - channels().data()) % kCallShiftsHz.size()];
        const std::vector<uint8_t> packet = BeaconPacketMaker(offset).make(message);
        CHECK_EQ(packet.size(), kBeaconPacketBytes);
        const std::vector<Complex> signal = modulateWifi(packet);
        // A filter that lets 4.7 MHz around the beacon pass, taken at each of its samples that falls on one of the packet.
        constexpr int kReach = 60;
        constexpr double kWidth = 0.13;
        Complex product;
        double power = 0.0;
        double beacon_power = 0.0;
        for (size_t n = 14; n < beacon.size(); n += 7)
        {
            const int at = static_cast<int>(2 * 144 + n / 7 * 50);
            Complex sum;
            for (int k = -kReach; k <= kReach; k++)
            {
                const double x = std::numbers::pi * kWidth * k;
                const double tap = (k == 0 ? 1.0 : std::sin(x) / x) * (0.5 + 0.5 * std::cos(std::numbers::pi * k / kReach));
                sum += signal[static_cast<size_t>(at + k)] * tap * std::polar(1.0, -2.0 * std::numbers::pi * offset * (at + k) / 40e6);
            }
            product += sum * std::conj(beacon[n]);
            power += std::norm(sum);
            beacon_power += std::norm(beacon[n]);
        }
        const double likeness = std::norm(product) / power / beacon_power;
        CHECK(likeness > 0.75);
    }
}

//===================================================================================
//===================================================================================
// A recording with a beacon at its place in the channel, which starts so long after the recording.
std::vector<uint64_t> recordBeacon(const BeaconMessage& message, double offset_hz, double start_us, double noise, std::mt19937& random,
                                   BeaconForm form = BeaconForm::kOneMessage)
{
    const std::vector<Complex> beacon = makeBeaconWave(message, form);
    std::normal_distribution<double> spread(0.0, noise * 200.0 / std::sqrt(2.0));
    std::vector<uint64_t> samples(16384);
    for (size_t n = 0; n < samples.size(); n++)
    {
        // Between the samples of the beacon in a straight line, which is good for 25 dB, of a filter that is long enough.
        const auto at = [&](double us)
        {
            const double place = (us - start_us) * kBeaconSampleRate / 1e6;
            Complex sum;
            const int middle = static_cast<int>(std::floor(place));
            for (int k = std::max(0, middle - 7); k <= std::min(static_cast<int>(beacon.size()) - 1, middle + 8); k++)
            {
                const double x = std::numbers::pi * (place - k);
                sum += beacon[static_cast<size_t>(k)] * (std::abs(x) < 1e-9 ? 1.0 : std::sin(x) / x) * (0.5 + 0.5 * std::cos(x / 8.0));
            }
            return sum;
        };
        const double us = static_cast<double>(n) / 20.0;
        const Complex turn = std::polar(200.0, 2.0 * std::numbers::pi * offset_hz * us / 1e6);
        const Complex a = (at(us) + 0.4 * at(us - 0.2)) * turn + Complex(spread(random), spread(random));
        const Complex b = Complex(0.0, 0.7) * at(us - 0.05) * turn + Complex(spread(random), spread(random));
        const auto pack = [](double value, int shift) { return static_cast<uint64_t>(std::lround(value) & 0xfff) << shift; };
        samples[n] = pack(a.real(), 0) | pack(a.imag(), 12) | pack(b.real(), 44) | pack(b.imag(), 32);
    }
    return samples;
}

//===================================================================================
//===================================================================================
// Beacons are read when most of them is in the recording, and nothing else is taken for one.
TEST(Avatar, ReadsBeacons)
{
    std::mt19937 random(5);
    BeaconContent content;
    content.channel_mhz = 5770;
    content.goggles = 0x11223344;
    content.number = 7;
    const BeaconMessage searching = makeBeaconMessage(content);
    content.vtx = 0x55667788;
    content.connected_for = 100;
    const BeaconMessage connected = makeBeaconMessage(content);
    const BeaconIds before = beaconIds(searching).value_or(BeaconIds{});
    CHECK_EQ(before.goggles, 0x11223344u);
    CHECK(!before.vtx.has_value());
    const BeaconIds after = beaconIds(connected).value_or(BeaconIds{});
    CHECK_EQ(after.vtx.value_or(0), 0x55667788u);
    CHECK(!beaconIds(BeaconMessage{}).has_value());

    const double offset = channels()[0].beaconOffsetHz();
    BeaconReader reader(offset);
    for (const double start : {-205.0, -165.0, -130.0})
    {
        for (const double error : {-52000.0, 0.0, 3000.0, 71000.0})
        {
            const auto found = reader.read(recordBeacon(connected, offset + error, start, 0.35, random).data(), 16384);
            REQUIRE(found.has_value());
            CHECK(std::abs(found->start_us - start) < 3.0);
            REQUIRE(found->message.has_value());
            CHECK(*found->message == connected);
        }
    }
    // Goggles on which the signal of a VTX lies, or whose signal is weak: many of the coded bits are wrong.
    for (int n = 0; n < 20; n++)
    {
        const auto weak = reader.read(recordBeacon(connected, offset, -165.0, 2.5, random).data(), 16384);
        REQUIRE(weak.has_value());
        REQUIRE(weak->message.has_value());
        CHECK(*weak->message == connected);
    }
    // Connected goggles with a new firmware send two messages, with half the energy for each bit.
    for (int n = 0; n < 20; n++)
    {
        content.goggles = static_cast<uint32_t>(random());
        content.vtx = static_cast<uint32_t>(random());
        const BeaconMessage message = makeBeaconMessage(content);
        const double strong_noise = n < 10 ? 0.35 : 1.5;
        const auto two = reader.read(recordBeacon(message, offset, -165.0, strong_noise, random, BeaconForm::kTwoMessages).data(), 16384);
        REQUIRE(two.has_value());
        REQUIRE(two->message.has_value());
        CHECK(*two->message == message);
    }
    // Its first symbols tell where it is.
    const auto late = reader.read(recordBeacon(connected, offset, 300.0, 0.35, random).data(), 16384);
    REQUIRE(late.has_value());
    CHECK(std::abs(late->start_us - 300.0) < 3.0);
    CHECK(!late->message.has_value());

    std::normal_distribution<double> noise(0.0, 90.0);
    for (int n = 0; n < 20; n++)
    {
        std::vector<uint64_t> samples(16384);
        for (uint64_t& sample : samples)
        {
            for (const int shift : {0, 12, 32, 44})
            {
                sample |= static_cast<uint64_t>(std::lround(noise(random)) & 0xfff) << shift;
            }
        }
        CHECK(!reader.read(samples.data(), samples.size()).has_value());
        avatar_test::Content block;
        block.video.assign(500, static_cast<uint8_t>(n));
        CHECK(!reader.read(avatar_test::makeRecording(block, n % 4, 2 + n % 3 * 2, {}, random).data(), 16384).has_value());
    }

    // What an adapter records without any goggles: a click at the start that dies away, and a steady tone.
    for (int n = 0; n < 20; n++)
    {
        std::vector<uint64_t> samples(16384);
        const double tone_hz = offset + n * 20000.0;
        for (size_t at = 0; at < samples.size(); at++)
        {
            const double us = static_cast<double>(at) / 20.0;
            const Complex signal = 300.0 * std::exp(-us / (2.0 + n)) + 8.0 * std::polar(1.0, 2.0 * std::numbers::pi * tone_hz * us / 1e6);
            const std::array<double, 4> parts = {signal.real(), signal.imag(), signal.imag(), signal.real()};
            constexpr std::array<int, 4> kShifts = {0, 12, 32, 44};
            for (size_t part = 0; part < parts.size(); part++)
            {
                samples[at] |= static_cast<uint64_t>(std::lround(parts[part] + noise(random) / 50.0) & 0xfff) << kShifts[part];
            }
        }
        CHECK(!reader.read(samples.data(), samples.size()).has_value());
    }
}

//===================================================================================
//===================================================================================
// Wrong bits of a beacon are corrected, and noise is not taken for a message.
TEST(Avatar, CorrectsBeacons)
{
    std::mt19937 random(7);
    std::normal_distribution<float> noise(0.0f, 0.75f);
    BeaconContent content;
    content.channel_mhz = 5735;
    content.goggles = 0x11223344;
    content.vtx = 0x55667788;
    content.connected_for = 100;
    int wrong_bits = 0;
    constexpr int kBeacons = 200;
    for (int n = 0; n < kBeacons; n++)
    {
        content.number = n;
        const BeaconMessage message = makeBeaconMessage(content);
        const std::array<uint8_t, 576> bits = codeBeacon(message);
        std::array<float, 576> exact{};
        std::array<float, 576> received{};
        std::array<float, 576> nothing{};
        for (size_t bit = 0; bit < bits.size(); bit++)
        {
            exact[bit] = bits[bit] != 0 ? -1.0f : 1.0f;
            received[bit] = exact[bit] + noise(random);
            nothing[bit] = noise(random);
            wrong_bits += (received[bit] < 0.0f) != (bits[bit] != 0) ? 1 : 0;
        }
        CHECK(decodeBeacon(exact) == message);
        CHECK(decodeBeacon(received) == message);
        CHECK(!decodeBeacon(nothing).has_value());
    }
    // About one bit of eleven.
    CHECK(wrong_bits > 40 * kBeacons);
}

//===================================================================================
//===================================================================================
// Pictures that come in groups get even times, and a recording is as long as it took.
TEST(Avatar, TimesPictures)
{
    for (const double rate : {60.0, 100.0})
    {
        PictureClock clock;
        constexpr double kGroup = 0.021489;
        constexpr int kPictures = 6000;
        std::vector<double> times;
        for (int n = 0; n < kPictures; n++)
        {
            const double arrival = 100000.0 + std::ceil(n / rate / kGroup) * kGroup;
            times.push_back(clock.next(arrival) / 90000.0);
        }
        const double length = times.back() - times.front();
        CHECK(std::abs(length - (kPictures - 1) / rate) < 0.05);
        double least = 1.0;
        double most = 0.0;
        for (size_t n = kPictures / 2; n < kPictures; n++)
        {
            least = std::min(least, times[n] - times[n - 1]);
            most = std::max(most, times[n] - times[n - 1]);
        }
        CHECK(least > 0.8 / rate);
        CHECK(most < 1.2 / rate);
        // After a pause the times go on from the arrival.
        const double before = clock.next(100000.0 + kPictures / rate) / 90000.0;
        CHECK(std::abs(clock.next(100005.0 + kPictures / rate) / 90000.0 - before - 5.0) < 0.1);
    }
}

//===================================================================================
//===================================================================================
// The recordings come to lie on the blocks within a short time, wherever the bursts are, and take four different ones in
// each round, whatever the clock of the adapter does.
TEST(Avatar, RecordsBlocks)
{
    for (const double phase : {100.0, 9000.0, 20000.0, 35700.0})
    {
        FakeLink fake(kSettings, phase);
        fake.run(400, true);
        CHECK(fake.link.isInStep());
        CHECK(fake.link.isReceiving());
        CHECK_EQ(fake.link.calls(), 1);
        fake.blocks.clear();
        fake.recordings = 0;
        fake.run(3000, true);
        CHECK(fake.recordings >= 3990);
        CHECK(static_cast<int>(fake.blocks.size()) >= fake.recordings - 2);
        for (const auto& [frame, block] : fake.blocks)
        {
            // The last beacon came in this frame or in one of the two before.
            const int64_t after = (frame - 220) % 3;
            const bool planned = (after == 0 && (block == 0 || block == 3)) || (after == 1 && block == 3) || (after == 2 && block == 2);
            CHECK(planned);
        }
        CHECK_EQ(fake.link.calls(), 1);
    }
}

//===================================================================================
//===================================================================================
// With pieces, all four blocks of every burst are recorded, at any distance of the VTX.
TEST(Avatar, RecordsAllBlocks)
{
    // They end before the next one but one starts, and leave a pause before the next frame.
    const std::array<uint32_t, 4> intervals = piecePlan().intervals();
    CHECK_EQ(std::accumulate(intervals.begin(), intervals.end(), 0u), static_cast<uint32_t>(kFrameTicks));
    for (size_t n = 0; n < 4; n++)
    {
        const int end = static_cast<int>(kPieceEvents[2 * n]);
        CHECK(std::abs(end - kPieceStarts[n] - kPieceTicks) <= 10);
        CHECK_EQ(n == 0 ? 0 : static_cast<int>(kPieceEvents[2 * n - 1]), kPieceStarts[n]);
        CHECK(end < (n < 3 ? kPieceStarts[n + 1] : kFrameTicks));
    }
    LinkSettings settings = kSettings;
    settings.video = VideoMode::AllBlocks;
    for (const double phase : {kRealPhase - 1400.0, kRealPhase, kRealPhase + 1400.0})
    {
        FakeLink fake(settings, phase);
        fake.run(400, true);
        CHECK(fake.link.isInStep());
        CHECK(fake.link.isReceiving());
        fake.blocks.clear();
        fake.recordings = 0;
        fake.run(3000, true);
        CHECK(fake.recordings >= 11990);
        CHECK(static_cast<int>(fake.blocks.size()) >= fake.recordings - 2);
        CHECK_EQ(fake.link.calls(), 1);
        // A beacon in every frame, and each one asks for new blocks.
        CHECK(fake.beacons.size() >= 3399);
        const std::vector<BeaconMessage> prepared = fake.link.beacons();
        CHECK(std::all_of(fake.beacons.begin(), fake.beacons.end(), [&](const auto& beacon)
        {
            return beacon.second[0] == 0 && std::find(prepared.begin(), prepared.end(), beacon.second) != prepared.end();
        }));
    }
}

//===================================================================================
//===================================================================================
// First every frame has a beacon that asks for new blocks, later every third one, and one of the others asks for the same
// blocks again. All of them were announced.
TEST(Avatar, SendsBeacons)
{
    FakeLink fake(kSettings, 5000.0);
    fake.run(700, true);
    const std::vector<BeaconMessage> prepared = fake.link.beacons();
    int late = 0;
    int requests = 0;
    for (const auto& [frame, beacon] : fake.beacons)
    {
        CHECK(std::find(prepared.begin(), prepared.end(), beacon) != prepared.end());
        const bool connected = beacon[3] >> 6 == 3;
        CHECK_EQ(connected, frame >= 150);
        CHECK_EQ(beacon[4] >> 3, static_cast<int>(frame % 32));
        const bool repeat = beacon[0] != 0;
        CHECK(beacon[0] == 0 || beacon[0] == 0x0f);
        CHECK_EQ(repeat, frame >= 220 && (frame - 220) % 3 == 2);
        CHECK(frame < 220 || (frame - 220) % 3 != 1);
        late += frame > 220 && !repeat;
        requests += repeat;
    }
    CHECK(fake.beacons.contains(219));
    CHECK(late > 155 && late < 162);
    CHECK(requests > 155 && requests < 162);
}

//===================================================================================
//===================================================================================
// The pieces stay away from the openings of the transmitter when a VTX does not follow the beacons yet, or belongs to
// others. A VTX that was called to bind heard nothing more when the pieces had followed its first bursts.
TEST(Avatar, IgnoresSignalsOutOfStep)
{
    LinkSettings settings = kSettings;
    settings.video = VideoMode::AllBlocks;
    for (const bool bind : {false, true})
    {
        settings.bind = bind;
        for (const double first : {25572.0, 20942.0, 100.0})
        {
            FakeLink fake(settings, first);
            fake.run(6, true);
            fake.phase = kRealPhase;
            fake.run(400, true);
            CHECK(fake.link.isInStep());
            CHECK(fake.farthest > 0);
            CHECK(fake.farthest < 1000);

            FakeLink other(settings, first);
            other.run(400, true);
            CHECK_EQ(other.farthest, 0);
            CHECK(!other.link.isInStep());
        }
    }
}

//===================================================================================
//===================================================================================
// With all blocks recorded, the steps with a weak signal ask for each block several times, and always for the modulation of
// the step. A message gets through with them as well. All beacons were announced.
TEST(Avatar, AsksForRepeats)
{
    for (const VideoStep& step : kVideoSteps)
    {
        LinkSettings settings = kSettings;
        settings.video = VideoMode::AllBlocks;
        FakeLink fake(settings, kRealPhase);
        fake.link.askFor(step);
        fake.link.send(std::vector<uint8_t>(13, 0x77));
        fake.run(700, true);
        const std::vector<BeaconMessage> prepared = fake.link.beacons();
        std::vector<uint8_t> sizes;
        for (const auto& [frame, beacon] : fake.beacons)
        {
            const bool stands = frame >= 288;
            const int64_t in_round = stands ? (frame - 220) % step.frames : 0;
            CHECK_EQ(beacon[0], static_cast<uint8_t>(in_round == 0 ? 0 : 0x0f));
            CHECK(in_round == 0 || in_round == step.frames - 1);
            if (frame >= 150)
            {
                CHECK_EQ(beacon[7] & 7, stands ? step.modulation : 4);
            }
            if (frame >= 150 && beacon[25] != 0)
            {
                sizes.push_back(beacon[25] >> 2);
                CHECK_EQ(in_round, 0);
            }
            else
            {
                CHECK(std::find(prepared.begin(), prepared.end(), beacon) != prepared.end());
            }
        }
        CHECK(sizes == std::vector<uint8_t>({10, 3, 10, 3}));
    }
}

//===================================================================================
//===================================================================================
// A VTX that is switched on late, and goes away for a while.
TEST(Avatar, CallsAgain)
{
    FakeLink fake(kSettings, 5000.0);
    fake.run(1000, false);
    CHECK(!fake.link.isReceiving());
    // Each of these calls is short, as nothing answers.
    CHECK_EQ(fake.link.calls(), 3);
    fake.run(1300, true);
    CHECK(fake.link.isReceiving());
    const int calls = fake.link.calls();
    fake.run(500, false);
    CHECK_EQ(fake.link.calls(), calls + 1);
    // Silence, so that the VTX gives up the old connection.
    const int64_t call = fake.link.callFrame();
    const auto next = fake.beacons.lower_bound(call - 330);
    CHECK(next == fake.beacons.end() || next->first >= call);
    fake.run(1300, true);
    CHECK(fake.link.isReceiving());
    CHECK(fake.link.isInStep());
    // A message for this connection is not for the next one.
    while (fake.link.calls() == calls + 1)
    {
        fake.link.send(std::vector<uint8_t>(13, 0x77));
        CHECK(fake.link.isSending());
        fake.run(1, false);
    }
    CHECK(!fake.link.isSending());
}

//===================================================================================
//===================================================================================
// A VTX hears only calls near its own frequency. The one that it answers is kept, also when it goes away.
TEST(Avatar, CallsAtOtherFrequencies)
{
    for (const VideoMode mode : {VideoMode::Rounds, VideoMode::AllBlocks})
    {
        LinkSettings settings = kSettings;
        settings.video = mode;
        FakeLink fake(settings, kRealPhase);
        // All of them have their turn in the time of one call that is answered but brings no video.
        for (size_t n = 0; n <= kCallShiftsHz.size(); n++)
        {
            CHECK_EQ(fake.link.shift(), n % kCallShiftsHz.size());
            CHECK_EQ(fake.link.callFrame(), static_cast<int64_t>(n) * 401);
            while (fake.link.calls() == static_cast<int>(n) + 1)
            {
                fake.run(1, false);
            }
        }
        while (fake.link.shift() != 2)
        {
            fake.run(1, false);
        }
        fake.run(1300, true);
        CHECK(fake.link.isReceiving());
        CHECK_EQ(fake.link.shift(), 2u);
        const int calls = fake.link.calls();
        while (fake.link.calls() == calls)
        {
            fake.run(1, false);
        }
        CHECK_EQ(fake.link.shift(), 2u);
        // Nothing answers this time.
        while (fake.link.calls() == calls + 1)
        {
            fake.run(1, false);
        }
        CHECK_EQ(fake.link.shift(), 0u);
        settings.shift = 1;
        CHECK_EQ(Link(settings).shift(), 1u);
    }
}

//===================================================================================
//===================================================================================
// A message goes out twice, in pieces, one in every beacon.
TEST(Avatar, SendsCommand)
{
    for (const VideoMode video : {VideoMode::Rounds, VideoMode::AllBlocks})
    {
        LinkSettings settings = kSettings;
        settings.video = video;
        FakeLink fake(settings, kRealPhase);
        fake.link.send(std::vector<uint8_t>(13, 0x77));
        fake.run(700, true);
        std::vector<uint8_t> sizes;
        for (const auto& [frame, beacon] : fake.beacons)
        {
            if (frame >= 150 && beacon[25] != 0)
            {
                sizes.push_back(beacon[25] >> 2);
                CHECK_EQ(beacon[2], 22 + (beacon[25] >> 2) + 1);
            }
        }
        CHECK(sizes == std::vector<uint8_t>({10, 3, 10, 3}));
    }
}

//===================================================================================
//===================================================================================
// The level comes to the wanted one and stays there without changes.
TEST(Avatar, SetsGain)
{
    GainControl gain;
    float strength_db = 58.0f;
    int changes = 0;
    for (int n = 0; n < 3000; n++)
    {
        const float level = std::pow(10.0f, (strength_db - static_cast<float>(gain.index() - 0x3c)) / 20.0f);
        const bool changed = gain.add(n % 3 == 0 ? level * 0.1f : level).has_value();
        changes += n > 1500 && changed;
    }
    CHECK_EQ(changes, 0);
    CHECK(gain.index() > 0x3c + 7 && gain.index() < 0x3c + 16);
    CHECK(std::abs(gain.strengthOf(200.0f) - static_cast<float>(gain.index())) < 0.01f);
    CHECK(std::abs(gain.strengthOf(20.0f) - static_cast<float>(gain.index() - 20)) < 0.01f);
}

//===================================================================================
//===================================================================================
// For pieces, each antenna by itself and once in a frame: at once when the signal gets stronger, a frame later when it gets
// weaker, and not at all for small changes or for pieces without a signal.
TEST(Avatar, SetsGainForPieces)
{
    PieceGain gain;
    uint32_t number = 0;
    const auto frame = [&](float strength_db)
    {
        int changes = 0;
        for (int n = 0; n < 4; n++, number++)
        {
            const float level = 42.0f * std::pow(10.0f, (strength_db - static_cast<float>(gain.index())) / 20.0f);
            const int64_t start = static_cast<int64_t>(number / 4) * kFrameTicks + kPieceStarts[static_cast<size_t>(n)];
            const bool changed = gain.add(number, start, n == 1 ? level : level * 0.05f).has_value();
            CHECK(!changed || n == 2);
            if (changed)
            {
                gain.changed(start + kPieceTicks, start + kPieceTicks + 1000);
            }
            changes += changed;
        }
        return changes;
    };
    CHECK_EQ(frame(60.0f), 1);
    CHECK_EQ(gain.index(), 60);
    CHECK_EQ(frame(60.4f) + frame(59.0f) + frame(58.5f), 0);
    CHECK_EQ(frame(50.0f), 0);
    CHECK_EQ(frame(50.0f), 1);
    CHECK_EQ(gain.index(), 50);
    CHECK_EQ(frame(100.0f), 1);
    CHECK_EQ(gain.index(), GainControl::kMost);
    // A level that is hardly there tells little, so it takes some more.
    for (int n = 0; n < 4; n++)
    {
        frame(10.0f);
    }
    CHECK_EQ(gain.index(), PieceGain::kLeast);
    frame(10.0f);
    CHECK(std::abs(gain.strength() - 10.0f) < 0.1f);
}

//===================================================================================
//===================================================================================
// A busy headset looks at a piece some frames after it was recorded, and a new gain comes as much later. The gain must
// neither overshoot nor swing.
TEST(Avatar, SetsGainForPiecesThatComeLate)
{
    for (const int64_t delay : {0, 9000, 50000, 5 * kFrameTicks, 9 * kFrameTicks})
    {
        PieceGain gain;
        struct Order
        {
            int64_t time;
            int index;
        };
        // What the adapter does, and when.
        std::vector<Order> orders = {{-1, PieceGain::kLeast}};
        int64_t free = 0;
        int highest = 0;
        int late_changes = 0;
        for (uint32_t number = 0; number < 4 * 200; number++)
        {
            const int64_t start = static_cast<int64_t>(number / 4) * kFrameTicks + kPieceStarts[number % 4];
            const auto order = std::find_if(orders.rbegin(), orders.rend(), [start](const Order& o) { return o.time <= start; });
            // 10 dB more from the frame 50 on, and 20 dB less from the frame 120 on.
            const float strength_db = number < 200 ? 60.0f : number < 480 ? 70.0f : 50.0f;
            const float level = std::min(130.0f, 42.0f * std::pow(10.0f, (strength_db - static_cast<float>(order->index)) / 20.0f));
            const int64_t seen = std::max(free, start + kPieceTicks + delay);
            if (const std::optional<int> index = gain.add(number, start, level))
            {
                orders.push_back({seen + 2000, *index});
                free = seen + 3000;
                gain.changed(seen, free);
                const uint32_t frame = number / 4;
                late_changes += (frame > 40 && frame < 50) || (frame > 90 && frame < 120) || frame > 160;
            }
            highest = std::max(highest, gain.index());
        }
        CHECK_EQ(late_changes, 0);
        CHECK(highest >= 69 && highest <= 71);
        CHECK(std::abs(gain.index() - 50) <= 2);
    }
}

//===================================================================================
//===================================================================================
// Recordings that several threads decode give the video in order, and the link learns of each.
TEST(Avatar, ReceivesOnSeveralThreads)
{
    std::mt19937 random(9);
    constexpr int kBlockCount = 40;
    // A stream of NAL units that are cut anywhere.
    std::vector<uint8_t> stream;
    std::vector<std::vector<uint8_t>> units;
    for (int n = 0; n < 60; n++)
    {
        std::vector<uint8_t> unit(100 + random() % 700);
        std::generate(unit.begin(), unit.end(), [&random] { return static_cast<uint8_t>(random() % 255 + 1); });
        stream.insert(stream.end(), {0, 0, 1});
        stream.insert(stream.end(), unit.begin(), unit.end());
        units.push_back(std::move(unit));
    }
    std::vector<std::vector<uint64_t>> recordings;
    for (int n = 0; n < kBlockCount; n++)
    {
        avatar_test::Content content;
        content.number = static_cast<uint8_t>(240 + n);
        const size_t from = stream.size() * static_cast<size_t>(n) / kBlockCount;
        const size_t to = stream.size() * static_cast<size_t>(n + 1) / kBlockCount;
        content.video.assign(stream.begin() + static_cast<ptrdiff_t>(from), stream.begin() + static_cast<ptrdiff_t>(to));
        recordings.push_back(avatar_test::makeRecording(content, kRecordingSlots[static_cast<size_t>(n % 4)].block, 2 + n % 3 * 2, {}, random));
    }

    std::vector<std::vector<uint8_t>> received;
    std::atomic<int> threads = {0};
    Receiver::Output output;
    output.nal = [&received](const uint8_t* data, size_t size) { received.emplace_back(data, data + size); };
    output.prepare_thread = [&threads] { threads++; };
    Receiver receiver(kSettings, 3, output);
    const auto waitFor = [](const std::function<bool()>& done)
    {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (!done() && std::chrono::steady_clock::now() < end)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return done();
    };
    uint32_t start = 0xffff0000;
    for (int n = 0; n < kBlockCount; n++)
    {
        const std::vector<uint64_t>& samples = recordings[static_cast<size_t>(n)];
        receiver.add({static_cast<uint32_t>(n), start, 1}, samples.data(), samples.data() + 8192, 8192, 16320);
        start += roundPlan().intervals()[static_cast<size_t>(n % 4)];
        // Not faster than it is decoded, so that nothing is left out.
        REQUIRE(waitFor([&] { return receiver.status().with_signal + 1 >= static_cast<uint64_t>(n); }));
    }
    CHECK(waitFor([&] { return receiver.status().blocks >= kBlockCount; }));
    const Receiver::Status status = receiver.status();
    CHECK_EQ(threads.load(), 3);
    CHECK_EQ(status.blocks_lost, uint64_t{0});
    CHECK_EQ(status.left_out, uint64_t{0});
    CHECK(status.receiving);
    CHECK(status.quality_db > 20.0f);
    // The end of the last unit is not known yet.
    REQUIRE(received.size() == units.size() - 1);
    CHECK(std::equal(received.begin(), received.end(), units.begin()));
}

//===================================================================================
//===================================================================================
// The same with pieces: every thread decodes them although only one of them has searched the signal, and none is left out.
void receivePieces(PieceFormat format)
{
    std::mt19937 random(22);
    constexpr int kFrames = 12;
    std::vector<uint8_t> stream;
    std::vector<std::vector<uint64_t>> pieces;
    for (int n = 0; n < 4 * kFrames; n++)
    {
        avatar_test::Content content;
        content.number = static_cast<uint8_t>(230 + n);
        content.video.resize(600);
        std::generate(content.video.begin(), content.video.end(), [&random] { return static_cast<uint8_t>(random() % 255 + 1); });
        // One long NAL unit between two start codes.
        constexpr std::array<uint8_t, 3> kStartCode = {0, 0, 1};
        if (n == 0)
        {
            std::copy(kStartCode.begin(), kStartCode.end(), content.video.begin());
        }
        if (n == 4 * kFrames - 1)
        {
            std::copy(kStartCode.begin(), kStartCode.end(), content.video.end() - 3);
        }
        stream.insert(stream.end(), content.video.begin(), content.video.end());
        avatar_test::Conditions conditions;
        conditions.late_us = 6.5 + (n % 4 >= 2 ? 4 * kSymbolUs : 0.0);
        pieces.push_back(avatar_test::makePiece(content, n % 4, 4, conditions, random, format));
    }
    std::vector<uint8_t> received;
    Receiver::Output output;
    output.nal = [&received](const uint8_t* data, size_t size) { received.insert(received.end(), data, data + size); };
    LinkSettings settings = kSettings;
    settings.video = VideoMode::AllBlocks;
    settings.pieces = format;
    Receiver receiver(settings, 4, output);
    const auto waitFor = [](const std::function<bool()>& done)
    {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (!done() && std::chrono::steady_clock::now() < end)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return done();
    };
    uint32_t start = 0xffff0000;
    for (int n = 0; n < 4 * kFrames; n++)
    {
        const Link::Recording recording = {static_cast<uint32_t>(n), start, 1};
        auto& piece = pieces[static_cast<size_t>(n)];
        if (n % 2 == 0)
        {
            receiver.addPiece(recording, piece.data());
        }
        else
        {
            const uint64_t* original = piece.data();
            receiver.exchangePiece(recording, piece);
            CHECK(piece.data() != original);
        }
        // The next USB transfer can immediately overwrite the spare buffer.
        piece.assign(Unfolder::kWords, 0);
        start += piecePlan().intervals()[static_cast<size_t>(n % 4)];
        REQUIRE(waitFor([&] { return receiver.status().with_signal + 2 >= static_cast<uint64_t>(n); }));
    }
    CHECK(waitFor([&] { return receiver.status().blocks >= 4 * kFrames; }));
    const Receiver::Status status = receiver.status();
    CHECK_EQ(status.blocks_lost, uint64_t{0});
    CHECK_EQ(status.left_out, uint64_t{0});
    CHECK(status.receiving);
    CHECK(!receiver.newGain().has_value());
    CHECK(received.size() > 0 && received == std::vector<uint8_t>(stream.begin() + 3, stream.end() - 3));
}

TEST(Avatar, ReceivesPieces) { receivePieces(PieceFormat::BothAntennas); }
TEST(Avatar, ReceivesPiecesOfOneAntenna) { receivePieces(PieceFormat::OneAntenna); }

//===================================================================================
//===================================================================================
// A setting is sent again and again, each time with another number, until the VTX confirms it. After a break it is sent once
// more: the VTX may have been switched off, and forgets that its picture is turned.
TEST(Avatar, SendsSettingUntilConfirmed)
{
    constexpr uint8_t kRotation = 6;
    std::mt19937 random(10);
    const auto recordingWith = [&random](uint8_t number, int place, const std::vector<uint8_t>& messages)
    {
        avatar_test::Content content;
        content.number = number;
        content.messages = messages;
        return avatar_test::makeRecording(content, place, 2, {}, random);
    };
    std::vector<std::vector<uint64_t>> usual;
    for (size_t n = 0; n < kRecordingSlots.size(); n++)
    {
        usual.push_back(recordingWith(static_cast<uint8_t>(n), kRecordingSlots[n].block, {}));
    }
    std::vector<uint8_t> confirmation(4);
    const std::vector<uint8_t> copy = settingCommand(kRotation, settingValue(180), 2);
    confirmation.insert(confirmation.end(), copy.begin(), copy.end());
    const std::vector<uint64_t> confirming = recordingWith(4, kRecordingSlots[0].block, confirmation);

    Receiver receiver(kSettings, 3, {});
    receiver.setVtx({{kRotation, settingValue(180)}});
    uint32_t start = 0;
    uint32_t number = 0;
    std::vector<uint8_t> sent;
    std::vector<uint64_t> silence(16384);
    std::generate(silence.begin(), silence.end(), [&random] { return (static_cast<uint64_t>(random()) << 32 | random()) & 0x0003000300030003u; });
    bool silent = false;
    // Goes on for so many rounds of four recordings in three frames.
    const auto run = [&](int rounds, const std::vector<uint64_t>* first)
    {
        for (int n = 0; n < rounds * 4; n++)
        {
            const std::vector<uint64_t>& samples = silent ? silence : n == 0 && first != nullptr ? *first : usual[number % 4];
            const double decoded = receiver.status().decoding_ms;
            receiver.add({number, start, 1}, samples.data(), samples.data() + 8192, 8192, 16320);
            start += roundPlan().intervals()[number % 4];
            number++;
            const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(20);
            while (receiver.status().decoding_ms == decoded && std::chrono::steady_clock::now() < end)
            {
                std::this_thread::sleep_for(std::chrono::microseconds(100));
            }
            if (number % 4 != 0)
            {
                continue;
            }
            for (int64_t frame = number / 4 * 3 - 3; frame < number / 4 * 3; frame++)
            {
                const std::optional<BeaconMessage> beacon = receiver.beaconFor(frame);
                // Those that search have the clock there.
                const bool connected = beacon && ((*beacon)[3] & 0x80) != 0;
                if (connected && (*beacon)[0] == 0 && frame >= 256 && (*beacon)[25] != 0)
                {
                    sent.insert(sent.end(), beacon->begin() + 26, beacon->begin() + 26 + ((*beacon)[25] >> 2));
                }
            }
        }
    };
    run(260, nullptr);
    std::vector<uint8_t> expected;
    for (const uint16_t count : {1, 1, 2, 2})
    {
        const std::vector<uint8_t> command = settingCommand(kRotation, settingValue(180), count);
        expected.insert(expected.end(), command.begin(), command.end());
    }
    REQUIRE(sent.size() >= expected.size());
    CHECK(std::equal(expected.begin(), expected.end(), sent.begin()));
    CHECK(receiver.status().settings_taken.empty());

    run(80, &confirming);
    CHECK(receiver.status().settings_taken == std::set<uint8_t>({kRotation}));
    sent.clear();
    run(80, nullptr);
    CHECK(sent.empty());
    const int calls = receiver.status().calls;
    silent = true;
    for (int n = 0; n < 100 && receiver.status().calls == calls; n++)
    {
        run(10, nullptr);
    }
    REQUIRE(receiver.status().calls > calls);
    silent = false;
    sent.clear();
    run(300, nullptr);
    CHECK(!sent.empty());
    CHECK(receiver.status().settings_taken.empty());
    run(80, &confirming);
    CHECK(receiver.status().settings_taken == std::set<uint8_t>({kRotation}));
    // Another wish is sent again.
    receiver.setVtx({{kRotation, settingValue(0)}});
    CHECK(receiver.status().settings_taken.empty());
    run(80, nullptr);
    CHECK(!sent.empty());
    // One that is not wanted any more is not sent, once the message that has begun is out.
    receiver.setVtx({});
    run(80, nullptr);
    sent.clear();
    run(80, nullptr);
    CHECK(sent.empty());
    // Formatting is not for the VTX of the next connection.
    receiver.setVtx({{kFormatStorageSetting, settingValue(0)}});
    run(20, nullptr);
    CHECK(!sent.empty());
    CHECK(receiver.status().settings_ignored.empty());
    const int calls_before = receiver.status().calls;
    silent = true;
    for (int n = 0; n < 100 && receiver.status().calls == calls_before; n++)
    {
        run(10, nullptr);
    }
    REQUIRE(receiver.status().calls > calls_before);
    silent = false;
    sent.clear();
    run(300, nullptr);
    CHECK(sent.empty());
    CHECK(receiver.status().settings_ignored == std::set<uint8_t>({kFormatStorageSetting}));
}

//===================================================================================
//===================================================================================
// An adapter that records one antenna at a time follows the stronger one, but not each small difference, and both have their
// gain.
TEST(Avatar, ChoosesTheAntenna)
{
    AntennaChoice choice;
    std::mt19937 random(5);
    std::normal_distribution<float> look_error(0.0f, 1.0f);
    std::array<int, 2> gains = {PieceGain::kLeast, PieceGain::kLeast};
    int antenna = 0;
    int changes = 0;
    uint32_t number = 0;
    // The index that each antenna needs.
    const auto run = [&](int frames, const std::array<float, 2>& strengths)
    {
        const auto levelOf = [&](size_t of) { return 50.0f * std::pow(10.0f, (strengths[of] - static_cast<float>(gains[of])) / 20.0f); };
        for (int frame = 0; frame < frames; frame++)
        {
            // The adapter changes everything at the start of the next frame.
            std::array<int, 2> next_gains = gains;
            int next_antenna = antenna;
            for (int piece = 0; piece < 4; piece++, number++)
            {
                const auto recorded = static_cast<size_t>(antenna);
                const std::optional<float> look = piece == 2 ? std::optional(levelOf(1 - recorded) * std::pow(10.0f, look_error(random) / 20.0f)) : std::nullopt;
                const AntennaChoice::Change change = choice.add(number, antenna, gains, levelOf(recorded), look);
                for (size_t n = 0; n < 2; n++)
                {
                    next_gains[n] = change.gains[n].value_or(next_gains[n]);
                }
                changes += change.antenna ? 1 : 0;
                next_antenna = change.antenna.value_or(next_antenna);
            }
            gains = next_gains;
            antenna = next_antenna;
        }
    };
    run(400, {60.0f, 60.0f});
    CHECK_EQ(changes, 0);
    CHECK(std::abs(gains[0] - 60) <= 2);
    CHECK(std::abs(gains[1] - 60) <= 4);
    run(40, {50.0f, 56.0f});
    CHECK_EQ(antenna, 1);
    CHECK_EQ(changes, 1);
    CHECK(std::abs(gains[1] - 56) <= 2);
    // One dB is not worth it.
    run(400, {57.0f, 56.0f});
    CHECK_EQ(changes, 1);
    run(40, {61.0f, 48.0f});
    CHECK_EQ(antenna, 0);
    CHECK_EQ(changes, 2);
}

//===================================================================================
//===================================================================================
// The ZERO 3 has more room at 24 Mbit/s, but still backs off on loss, queue growth or sustained overload.
TEST(Avatar, RadxaVideoLoadLimit)
{
    const auto run = [](double limit, double piece_ms, size_t waiting, bool loss)
    {
        VideoRate rate(limit);
        VideoRate::Totals totals;
        const auto feed = [&](int pieces, double ms, bool good)
        {
            for (int n = 0; n < pieces; n++)
            {
                totals.pieces++;
                totals.decoded++;
                totals.complete += good ? 1 : 0;
                totals.decoding_ms += ms;
                rate.add(totals, 22.0f, 4);
            }
        };
        feed(560, 2.5, true);
        CHECK_EQ(rate.step(), VideoRate::kMost);
        feed(35 * 560, piece_ms, true);
        const int steady = rate.step();
        if (waiting || loss)
        {
            CHECK_EQ(steady, VideoRate::kMost);
            totals.waiting = waiting;
            feed(200, piece_ms, !loss);
            CHECK_EQ(rate.fellBehind(), !loss);
        }
        return rate.step();
    };
    // Four threads have 7.163 ms per piece. The limits are 5.014 and 6.232 ms respectively.
    CHECK_EQ(run(VideoRate::kMostLoad, 5.9, 0, false), 2);
    CHECK_EQ(run(VideoRate::kRadxaZero3Load, 6.22, 0, false), 3);
    CHECK_EQ(run(VideoRate::kRadxaZero3Load, 6.24, 0, false), 2);
    CHECK_EQ(run(VideoRate::kRadxaZero3Load, 5.9, VideoRate::kBacklog, false), 2);
    CHECK(run(VideoRate::kRadxaZero3Load, 5.9, 0, true) < 3);
}

//===================================================================================
//===================================================================================
// The VTX sends as much as the signal and the processor manage, and each failed attempt for more delays the next one.
TEST(Avatar, ChoosesTheVideoRate)
{
    constexpr int kThreads = 4;
    struct Bench
    {
        VideoRate rate;
        VideoRate::Totals totals;
        std::mt19937 random{1};
        int ups = 0;
        int step = VideoRate::kFirst;
        int left_out = 0;
        // Pieces since the start, and where the step last changed.
        int pieces = 0;
        int changed = 0;
        // Work that waits for the threads.
        double waiting_ms = 0.0;
        // Pieces that come while the threads get no time at all.
        int held_up = 0;

        // With this signal, and a part of all pieces broken by something else; a piece takes so long with 4, 3 and 2.
        void run(double seconds, float snr_db, const std::array<double, 3>& ms, double broken = 0.0)
        {
            const std::array<float, 3> needed = {18.5f, 11.0f, 6.0f};
            std::uniform_real_distribution<double> chance(0.0, 1.0);
            for (int n = 0; n < static_cast<int>(seconds * 558); n++)
            {
                const VideoStep& now = kVideoSteps[static_cast<size_t>(step)];
                const auto at = static_cast<size_t>(4 - now.modulation);
                // Four threads have 7.1 ms for each piece, and a piece that finds too many before it is left out.
                waiting_ms = std::max(0.0, waiting_ms - (held_up > 0 ? 0.0 : 7.1));
                held_up = std::max(0, held_up - 1);
                const bool late = waiting_ms > 140 * ms[at];
                left_out += late ? 1 : 0;
                waiting_ms += late ? 0.0 : ms[at];
                totals.waiting = static_cast<size_t>(waiting_ms / ms[at]);
                const double bad = snr_db > needed[at] ? broken : 0.67;
                totals.pieces++;
                totals.decoded += late ? 0 : 1;
                totals.complete += !late && chance(random) >= bad ? 1 : 0;
                totals.blocks_lost += n % now.frames == 0 && chance(random) < std::pow(late ? 1.0 : bad, now.frames) ? 1 : 0;
                totals.decoding_ms += late ? 0.0 : ms[at];
                pieces++;
                if (const std::optional<int> next = rate.add(totals, snr_db + 1.5f, kThreads))
                {
                    ups += *next > step ? 1 : 0;
                    step = *next;
                    changed = pieces;
                }
            }
        }
    };
    constexpr std::array<double, 3> kFast = {2.0, 1.6, 1.4};
    {
        // An adapter that cannot receive the best one.
        Bench bench;
        bench.rate.limitTo(2);
        bench.run(20.0, 24.0f, kFast);
        CHECK_EQ(bench.step, 2);
    }
    {
        // Straight to the best one at the start.
        Bench bench;
        bench.run(1.0, 24.0f, kFast);
        CHECK_EQ(bench.step, 3);
        CHECK_EQ(bench.ups, 1);
        // The signal gets weak: down within a third of a second.
        const int then = bench.pieces;
        bench.run(1.0, 8.0f, kFast);
        CHECK_EQ(bench.step, 1);
        CHECK(bench.changed - then < 200);
        bench.run(30.0, 15.0f, kFast);
        CHECK_EQ(bench.step, 2);
        CHECK_EQ(bench.ups, 2);
        // While the VTX is off, nothing is decided, and then it begins anew.
        bench.rate.pause();
        CHECK_EQ(bench.rate.step(), VideoRate::kFirst);
        bench.step = bench.rate.step();
        bench.totals.decoded += 5000;
        bench.run(0.4, 24.0f, kFast);
        CHECK_EQ(bench.step, VideoRate::kFirst);
    }
    // Too weak even for the slowest modulation, or many pieces broken by something else: each block several times.
    {
        Bench bench;
        bench.run(5.0, 5.0f, kFast);
        CHECK_EQ(bench.step, 0);
        bench.run(5.0, 24.0f, kFast);
        CHECK_EQ(bench.step, 3);
    }
    {
        Bench bench;
        bench.run(60.0, 24.0f, kFast, 0.05);
        CHECK_EQ(bench.step, 0);
        CHECK(bench.ups <= 5);
    }
    // A few lost ones are no reason to change.
    {
        Bench bench;
        bench.run(60.0, 24.0f, kFast, 0.003);
        CHECK_EQ(bench.step, 3);
        CHECK_EQ(bench.ups, 1);
    }
    // A processor that is nearly full does not even try.
    {
        Bench bench;
        bench.run(60.0, 24.0f, {7.5, 5.3, 4.5});
        CHECK_EQ(bench.step, 2);
        CHECK_EQ(bench.ups, 1);
    }
    // It manages only because one antenna is enough for each piece: it does not try a step where both would be needed.
    {
        Bench bench;
        bench.totals.one_antenna_db = 17.0f;
        bench.totals.both_take = 1.6f;
        bench.run(60.0, 24.0f, {5.0, 2.9, 2.6});
        CHECK_EQ(bench.step, 2);
        CHECK_EQ(bench.ups, 1);
        bench.totals.one_antenna_db = 22.0f;
        bench.run(10.0, 24.0f, {3.3, 2.9, 2.6});
        CHECK_EQ(bench.step, 3);
    }
    // One that looked as if it could tries it twice. The other way up is the one at the start.
    {
        Bench bench;
        bench.run(300.0, 24.0f, {7.5, 2.9, 2.6});
        CHECK_EQ(bench.step, 2);
        CHECK(bench.ups >= 2 && bench.ups <= 3);
    }
    // No piece waits, but the threads take all cores and leave no time to show the pictures: back after some seconds, and
    // after a second attempt not again.
    {
        Bench bench;
        bench.run(3.0, 24.0f, {5.9, 2.9, 2.6});
        CHECK_EQ(bench.step, 3);
        bench.run(3.0, 24.0f, {5.9, 2.9, 2.6});
        CHECK_EQ(bench.step, 2);
        CHECK(bench.rate.fellBehind());
        const int then = bench.pieces;
        bench.run(100.0, 24.0f, {5.9, 2.9, 2.6});
        CHECK(bench.changed <= then);
        CHECK_EQ(bench.ups, 1);
        bench.run(500.0, 24.0f, {5.9, 2.9, 2.6});
        CHECK_EQ(bench.step, 2);
        CHECK_EQ(bench.ups, 2);
        CHECK_EQ(bench.left_out, 0);
        // It does as soon as there is enough time.
        bench.run(10.0, 24.0f, {3.8, 2.2, 2.0});
        CHECK_EQ(bench.step, 3);
        CHECK_EQ(bench.ups, 3);
        CHECK_EQ(bench.left_out, 0);
    }
    // The same with a signal that gets better and worse all the time, as on a Radxa ZERO 3, and after losing it.
    {
        Bench bench;
        for (int time = 0; time < 40; time++)
        {
            bench.run(10.0, time % 2 == 0 ? 20.5f : 24.0f, {5.5, 3.0, 2.7});
        }
        CHECK_EQ(bench.step, 2);
        CHECK(bench.ups <= 3);
        const int ups = bench.ups;
        bench.rate.pause();
        bench.step = bench.rate.step();
        bench.run(60.0, 24.0f, {5.5, 3.0, 2.7});
        CHECK_EQ(bench.step, 2);
        CHECK_EQ(bench.ups, ups + 1);
    }
    // Something else took the processor during the first attempt, or for a moment later on: it goes back to the best one.
    {
        Bench bench;
        bench.run(1.0, 24.0f, {3.4, 2.7, 2.5});
        CHECK_EQ(bench.step, 3);
        bench.run(4.0, 24.0f, {6.0, 2.7, 2.5});
        CHECK_EQ(bench.step, 2);
        bench.run(130.0, 24.0f, {3.4, 2.7, 2.5});
        CHECK_EQ(bench.step, 3);
        bench.run(30.0, 24.0f, {3.4, 2.7, 2.5});
        for (int time = 0; time < 3; time++)
        {
            bench.run(4.0, 24.0f, {6.0, 4.5, 4.0});
            CHECK_EQ(bench.step, 2);
            bench.run(40.0, 24.0f, {3.4, 2.7, 2.5});
            CHECK_EQ(bench.step, 3);
        }
    }
    // As measured on a Raspberry Pi 4, which is not even to try, and on an Oculus Go.
    {
        Bench bench;
        bench.run(120.0, 24.0f, {5.9, 3.8, 3.1});
        CHECK_EQ(bench.step, 2);
        CHECK_EQ(bench.ups, 1);
        Bench go;
        go.run(120.0, 24.0f, {3.4, 2.7, 2.5});
        CHECK_EQ(go.step, 3);
        CHECK(go.ups <= 2);
    }
    // The processor has something else to do for 0.2 s: the threads catch up, and nothing changes.
    {
        Bench bench;
        bench.run(5.0, 24.0f, kFast);
        CHECK_EQ(bench.step, 3);
        const int then = bench.changed;
        for (int time = 0; time < 5; time++)
        {
            bench.held_up = 112;
            bench.run(3.0, 24.0f, kFast);
        }
        CHECK_EQ(bench.changed, then);
        CHECK_EQ(bench.left_out, 0);
    }
    // It becomes too slow for good, by a quarter: down before a piece is left out, but not to more copies.
    {
        Bench bench;
        bench.run(5.0, 24.0f, kFast);
        CHECK_EQ(bench.step, 3);
        bench.run(1.0, 24.0f, {9.0, 6.0, 5.0});
        CHECK_EQ(bench.step, 2);
        CHECK(bench.rate.fellBehind());
        CHECK_EQ(bench.left_out, 0);
        bench.run(5.0, 24.0f, {12.0, 12.0, 12.0});
        CHECK_EQ(bench.step, 1);
        bench.run(20.0, 24.0f, kFast);
        CHECK_EQ(bench.step, 3);
    }
}

//===================================================================================
//===================================================================================
// Up to two beacons wait in the adapter, and one of them leaves at each opening.
TEST(Avatar, KeepsABeaconInStock)
{
    constexpr int64_t kFirst = 27500;
    constexpr int kGone = BeaconSchedule::kGone;
    BeaconSchedule schedule(kFirst, kGone, true);
    // Nothing is in the adapter yet: the first one would leave at the opening before its own.
    const int64_t before = kFirst - kFrameTicks;
    CHECK_EQ(schedule.next(before).wait, BeaconSchedule::kClosed);
    CHECK_EQ(schedule.next(before).wait_to_check, 0);
    CHECK_EQ(schedule.next(before + kGone).wait, 0);
    CHECK_EQ(schedule.next(before + kGone).waiting, 0);
    schedule.done(true);
    // The second one follows in the same frame, when USB has sent the first two pieces.
    CHECK_EQ(schedule.frame(), 1);
    CHECK_EQ(schedule.next(before + kGone + 1).wait, BeaconSchedule::kBusyUntil - kGone - 1);
    CHECK_EQ(schedule.next(before + kGone + 1).waiting, 1);
    schedule.done(true);
    // The third one has to wait until the first is gone, or there would be three.
    CHECK_EQ(schedule.next(kFirst).wait, BeaconSchedule::kBusyUntil);
    CHECK_EQ(schedule.next(kFirst).wait_to_check, kGone);
    CHECK_EQ(schedule.next(kFirst + kGone).waiting, 1);
    // Nearly a whole frame late is early enough, when the second one is gone too.
    CHECK(!schedule.next(kFirst + kFrameTicks + kGone).late);
    CHECK_EQ(schedule.next(kFirst + kFrameTicks + kGone).waiting, 0);
    CHECK(schedule.next(kFirst + 2 * kFrameTicks - 1000).late);
    // Not while USB sends the first two pieces of a frame.
    CHECK_EQ(schedule.next(kFirst + BeaconSchedule::kBusyFrom + 1000).wait, BeaconSchedule::kBusyUntil - BeaconSchedule::kBusyFrom - 1000);
    // A thread that is so late has no time to wait for that.
    CHECK_EQ(schedule.next(kFirst + kFrameTicks + BeaconSchedule::kBusyFrom + 1000).wait, 0);
    CHECK_EQ(schedule.next(kFirst + kFrameTicks + BeaconSchedule::kBusyFromAlone + 1).wait, BeaconSchedule::kBusyUntil - BeaconSchedule::kBusyFromAlone - 1);
    CHECK_EQ(schedule.next(kFirst + 10000).wait, BeaconSchedule::kBusyUntil - 10000);
    CHECK_EQ(schedule.next(kFirst + kFrameTicks + 20000).wait, BeaconSchedule::kBusyUntil - 20000);
    CHECK_EQ(schedule.next(kFirst + BeaconSchedule::kBusyUntil).wait, 0);
    // After a frame without a beacon it begins anew. That one has less time, so it goes a little later too.
    schedule.done(false);
    CHECK_EQ(schedule.next(kFirst + 2 * kFrameTicks).wait, BeaconSchedule::kClosed);
    CHECK_EQ(schedule.next(kFirst + 2 * kFrameTicks + BeaconSchedule::kBusyFromAlone).wait, 0);

    // Without a stock.
    BeaconSchedule single(kFirst, 8500, false);
    single.done(true);
    CHECK_EQ(single.next(kFirst).wait, 8500);
    CHECK_EQ(single.next(kFirst + 8500).waiting, 0);
    CHECK_EQ(single.next(kFirst + 10000).wait, 0);
}

//===================================================================================
//===================================================================================
// The third piece is recorded over the first one, the fourth over the second, and the next frame over these two.
TEST(Avatar, KnowsWhichPiecesAreDamaged)
{
    constexpr uint32_t kStart = 0xfffffff0;
    const std::array<uint32_t, 4> latest = {14400, 20571, kFrameTicks, kFrameTicks + 6171};
    for (uint32_t n = 0; n < 4; n++)
    {
        CHECK(!isPieceDamaged(40 + n, kStart, kStart + latest[n]));
        CHECK(isPieceDamaged(40 + n, kStart, kStart + latest[n] + 100));
    }
}

//===================================================================================
//===================================================================================
// Late messages do not put the clock of the adapter back, a single wrong one does not move it, and it may run slower.
TEST(Avatar, FollowsAdapterClock)
{
    std::mt19937 random(3);
    AdapterClock clock;
    CHECK(!clock.at(0).has_value());
    constexpr uint32_t kFirst = 0xfffff000;
    constexpr double kSlower = 0.99998;
    for (int n = 0; n < 4000; n++)
    {
        const int64_t now = 1000000 + n * 13430LL;
        const double sent = static_cast<double>(now - 1000000) * kSlower + 5000.0;
        const uint32_t late = random() % 8 == 0 ? random() % 30000 : random() % 200;
        const uint32_t wrong = n == 2000 ? 400000 : 0;
        clock.add(kFirst, kFirst + static_cast<uint32_t>(static_cast<int64_t>(sent)) + wrong, now + late);
        // The wrong one is the only one with a clock that is ahead, so the next one goes back.
        if (n > 20)
        {
            CHECK(std::abs(static_cast<double>(*clock.at(now)) - sent) < 400.0);
        }
    }
}
