#include "avatar_link.h"

#include <algorithm>
#include <cmath>

#include "avatar_stream.h"

namespace gs::avatar
{

namespace
{

// In frames of 7.2 ms. The VTX gives up 2 s after the last beacon, and has to before it can be called again.
constexpr int64_t kSilence = 340;
constexpr int64_t kShortSilence = 100;
// A call takes up to 6 s until the video comes.
constexpr int64_t kPatience = 840;
constexpr int64_t kLost = 420;

// The VTX repeats its blocks as well when it hears nothing, but it takes each frame without a beacon for a fault: with the
// first beacon of a round alone it counts 92 % of errors. With a request in this frame of the round too, those are 50 %,
// and it gives the video 2 Mbit/s instead of 1.3. Do not send one in every frame: the VTX then takes the connection for a
// perfect one and gives the video 8 Mbit/s, more than goes through with all the repetitions. That leaves 20 pictures a
// second, and the video stopped within a minute.
constexpr int64_t kRequestFrame = 2;
// The first byte of a beacon has a bit for each block of the last burst that was not received. The VTX repeats all four
// then, in the same order as when it hears nothing.
constexpr uint8_t kAllBlocks = 0x0f;

// The modulations to ask for: this one always works, and with the others the VTX sends more.
constexpr int kUsualModulation = 4;
constexpr int kMoreModulation = 3;
constexpr int kLowModulation = 2;
// Those that askFor() takes. With 0, 1, 5 and 6 a VTX sent no video that could be read.
constexpr std::array<int, 3> kModulations = {2, 3, 4};

// Start of a block after that of its burst.
double blockTicks(int block)
{
    return (kHeaderSymbols + block * kBlockSymbols) * kSymbolTicks;
}

} // namespace

//===================================================================================
//===================================================================================
// The channels that the goggles offer. The beacon must not meet a pilot of the WiFi packet, see BeaconPacketMaker.
const std::vector<Channel>& channels()
{
    static const std::vector<Channel> s_channels = {{5735, 5725}, {5770, 5760}, {5805, 5795}, {5839, 5830}};
    return s_channels;
}

//===================================================================================
//===================================================================================
const Channel* findChannel(int mhz)
{
    const auto found = std::find_if(channels().begin(), channels().end(), [mhz](const Channel& channel) { return channel.mhz == mhz; });
    return found != channels().end() ? &*found : nullptr;
}

//===================================================================================
//===================================================================================
std::array<uint32_t, 4> RecordingPlan::intervals() const
{
    std::array<uint32_t, 4> intervals{};
    for (size_t n = 0; n < intervals.size(); n++)
    {
        const bool last = n + 1 == intervals.size();
        intervals[n] = static_cast<uint32_t>((last ? starts[0] + frames_per_round * kFrameTicks : starts[n + 1]) - starts[n]);
    }
    return intervals;
}

//===================================================================================
//===================================================================================
uint32_t RecordingPlan::firstStart(uint32_t number, uint32_t start) const
{
    const uint32_t rounds = number / static_cast<uint32_t>(starts.size());
    return start - rounds * static_cast<uint32_t>(frames_per_round * kFrameTicks) - static_cast<uint32_t>(starts[number % starts.size()] - starts[0]);
}

//===================================================================================
//===================================================================================
const RecordingPlan& roundPlan()
{
    static const RecordingPlan s_plan = []
    {
        RecordingPlan plan = {3, {}, {true, true, true, true}, 20000, 5.0, -3000, 0};
        // A little after the block, so that all of its symbols have a part of their prefix in front.
        constexpr double kLate = 17.0;
        for (size_t n = 0; n < plan.starts.size(); n++)
        {
            plan.starts[n] = static_cast<int>(std::lround(kRecordingSlots[n].frame * kFrameTicks + blockTicks(kRecordingSlots[n].block) + kLate));
        }
        return plan;
    }();
    return s_plan;
}

//===================================================================================
//===================================================================================
// Late enough for the end of the eighth symbol, and before the prefix of the first one is over. There is no room for more, as
// the pieces that do not start exactly begin with some words of the end of the one before.
const RecordingPlan& piecePlan()
{
    static const RecordingPlan s_plan = []
    {
        RecordingPlan plan = {1, {}, {true, false, true, false}, 27500, 2.5, -1000, 32};
        constexpr double kLate = 32.5;
        for (size_t n = 0; n < plan.starts.size(); n++)
        {
            plan.starts[n] = static_cast<int>(std::lround(blockTicks(0) + kLate)) + kPieceStarts[n];
        }
        return plan;
    }();
    return s_plan;
}

//===================================================================================
//===================================================================================
bool isPieceDamaged(uint32_t number, uint32_t frame_start, uint32_t sent)
{
    const size_t place = number % 4;
    // There is only room for two.
    const int over = place < 2 ? kPieceStarts[place + 2] : kFrameTicks + kPieceStarts[place - 2];
    // The program waits for the start of the recording just before it, which can delay this time by 12 us.
    constexpr int kWaiting = 14 * kTicksPerUs;
    return static_cast<int32_t>(sent - frame_start) > over + kWaiting;
}

//===================================================================================
//===================================================================================
Link::Link(const LinkSettings& settings) : m_settings(settings), m_plan(settings.video == VideoMode::AllBlocks ? piecePlan() : roundPlan()), m_modulation(VideoRate::kFirst)
{
}

//===================================================================================
//===================================================================================
// `number` counts from the first beacon of the call.
BeaconMessage Link::message(int number, int modulation, const std::vector<uint8_t>& command) const
{
    BeaconContent content;
    content.channel_mhz = m_settings.channel_mhz;
    content.goggles = m_settings.goggles;
    content.number = number;
    if (number >= kSearching)
    {
        content.vtx = m_settings.vtx;
        content.connected_for = number - kSearching;
        content.modulation = modulation;
        content.command = command;
    }
    return makeBeaconMessage(content);
}

//===================================================================================
//===================================================================================
// Asks for the last blocks once more.
BeaconMessage Link::repeatRequest(int number) const
{
    BeaconMessage request = message(number, kUsualModulation);
    request[0] = kAllBlocks;
    return request;
}

//===================================================================================
//===================================================================================
std::vector<BeaconMessage> Link::beacons() const
{
    std::vector<BeaconMessage> messages;
    for (int number = 0; number < kLoop + kLoopLength; number++)
    {
        messages.push_back(message(number, kUsualModulation));
        if (number >= kEveryFrame && m_settings.video == VideoMode::Rounds)
        {
            messages.push_back(repeatRequest(number));
        }
    }
    for (int number = kLoop; m_settings.video == VideoMode::RoundsWithMore && number < kLoop + kLoopLength; number++)
    {
        messages.push_back(message(number, kMoreModulation));
        messages.push_back(message(number, kLowModulation));
    }
    for (int number = kLoop; m_settings.video == VideoMode::AllBlocks && number < kLoop + kLoopLength; number++)
    {
        for (const int modulation : kModulations)
        {
            messages.push_back(message(number, modulation));
        }
    }
    return messages;
}

//===================================================================================
//===================================================================================
// The VTX starts anew too, so nothing is known about its signal but where it is.
void Link::callAgain(int64_t frame)
{
    m_call = frame;
    m_calls++;
    m_command_start = -1;
}

//===================================================================================
//===================================================================================
// First beacons of goggles that search, then of goggles that are connected with this VTX. That works without waiting
// for its answer.
std::optional<BeaconMessage> Link::beaconFor(int64_t frame)
{
    if (frame < m_call)
    {
        return {};
    }
    const int64_t since_block = frame - std::max(m_last_block, m_call);
    const int64_t number = frame - m_call;
    if (number <= kEveryFrame + 30)
    {
        m_answers = 0;
        m_videos = 0;
    }
    // Sometimes the VTX answers for good but never goes on to the video. It does after another call.
    const bool stuck = number > kLost && since_block > 170 && m_answers >= 30 && m_videos * 4 < m_answers;
    if (stuck || (number > kPatience && since_block > kLost))
    {
        callAgain(frame + (stuck ? kShortSilence : kSilence));
        return {};
    }
    const int in_loop = static_cast<int>(number < kLoop ? number : kLoop + (number - kLoop) % kLoopLength);
    const int64_t in_round = number < kEveryFrame ? 0 : (number - kEveryFrame) % m_plan.frames_per_round;
    if (in_round != 0)
    {
        // Not tried together with the changing modulations.
        return in_round == kRequestFrame && m_settings.video == VideoMode::Rounds ? std::optional(repeatRequest(in_loop)) : std::nullopt;
    }
    if (number < kLoop)
    {
        return message(in_loop, kUsualModulation);
    }

    if (!m_command.empty() && m_command_start < 0 && number >= kLoop + 2 * kLoopLength && in_loop == kLoop)
    {
        m_command_start = number;
        m_command_tries++;
    }
    if (m_command_start >= 0)
    {
        const size_t piece = static_cast<size_t>((number - m_command_start) / m_plan.frames_per_round);
        if (piece < m_command.size())
        {
            // Not another modulation than the video has: the VTX would follow at once.
            return message(in_loop, m_settings.video == VideoMode::AllBlocks ? m_modulation : kUsualModulation, m_command[piece]);
        }
        constexpr int kTries = 2;
        m_command_start = -1;
        if (m_command_tries >= kTries)
        {
            m_command.clear();
        }
    }
    int modulation = m_settings.video == VideoMode::AllBlocks && number >= kLoop + kLoopLength ? m_modulation : kUsualModulation;
    if (m_settings.video == VideoMode::RoundsWithMore && number >= kLoop + kLoopLength)
    {
        // Asked for the same all the time, the VTX sends less than it could. It has to be up first and then down, or it
        // takes the change for good, which stops its video for a while.
        constexpr uint32_t kPattern = 6;
        const uint32_t step = m_asked++ % kPattern;
        modulation = step == 0 ? kUsualModulation : step == 1 ? kLowModulation : kMoreModulation;
    }
    return message(in_loop, modulation);
}

//===================================================================================
//===================================================================================
void Link::send(const std::vector<uint8_t>& message)
{
    if (m_command.empty())
    {
        m_command = commandPieces(message);
        m_command_tries = 0;
        m_command_start = -1;
    }
}

//===================================================================================
//===================================================================================
bool Link::isReceiving() const
{
    return m_frame - m_last_block < 140;
}

//===================================================================================
//===================================================================================
void Link::received(const Recording& recording, const Reception& reception)
{
    if (!m_started)
    {
        m_started = true;
        m_last_start = m_plan.firstStart(recording.number, recording.start);
    }
    m_clock += static_cast<int32_t>(recording.start - m_last_start);
    m_last_start = recording.start;
    m_frame = std::max<int64_t>(0, (m_clock - m_plan.first_beacon) / kFrameTicks);

    const bool complete = std::any_of(reception.blocks.begin(), reception.blocks.end(), [](const Block& block) { return block.complete; });
    if (complete)
    {
        m_last_block = m_frame;
    }
    if (reception.synced)
    {
        constexpr float kTwoPoints = 1.2f;
        (reception.shape < kTwoPoints ? m_answers : m_videos)++;
        if (m_plan.exact[recording.number % m_plan.exact.size()])
        {
            followSignal(static_cast<double>(m_clock) + reception.burst_start * kTicksPerUs * 1e6 / kRecordingRate);
        }
    }
    followOffset(reception);

    m_correction = 0;
    if (!m_phase || recording.steering != m_steering)
    {
        // The last change does not show yet.
        return;
    }
    if (m_settling > 0)
    {
        m_settling--;
        return;
    }
    // Where this recording should have been: the first round begins with frame kEveryFrame of the call.
    const double round = m_plan.frames_per_round * static_cast<double>(kFrameTicks);
    const double beacon = static_cast<double>(m_plan.first_beacon) + static_cast<double>(m_call + kEveryFrame) * kFrameTicks;
    const double wanted = beacon + *m_phase + m_plan.starts[recording.number % m_plan.starts.size()];
    const double error = std::remainder(wanted - static_cast<double>(m_clock), round);
    constexpr double kClose = 25.0;
    m_in_step = std::abs(error) < kClose ? m_in_step + 1 : 0;
    // The start is only known to about a microsecond, and the prefix leaves room for that.
    m_correction = std::abs(error) < m_plan.good_enough ? 0 : static_cast<int32_t>(std::lround(error));
    // The next recording cannot be much earlier than planned: USB needs the time.
    if (m_correction < m_plan.earliest)
    {
        m_correction += static_cast<int32_t>(round);
    }
}

//===================================================================================
//===================================================================================
// The start of the burst in the frame. The VTX follows our clock, so it moves only a little.
void Link::followSignal(double start)
{
    const double phase = std::remainder(start - m_plan.first_beacon, static_cast<double>(kFrameTicks));
    if (!m_phase)
    {
        // Nothing depends on the frame it is counted for, but it has to stay the same one.
        m_phase = phase < 0.0 ? phase + kFrameTicks : phase;
        m_strange = 0;
        return;
    }
    const double error = std::remainder(phase - *m_phase, static_cast<double>(kFrameTicks));
    constexpr double kMostError = 200.0;
    constexpr int kMostStrange = 8;
    if (std::abs(error) > kMostError)
    {
        m_strange++;
        if (m_strange > kMostStrange)
        {
            m_phase.reset();
        }
        return;
    }
    m_strange = 0;
    constexpr double kSmoothing = 0.15;
    *m_phase += kSmoothing * error;
}

//===================================================================================
//===================================================================================
// A single measurement can be off by half a carrier with a noisy oscillator, and then the next one would be taken for the
// neighbouring carrier. So it is smoothed. Only blocks that are received prove that it is right.
void Link::followOffset(const Reception& reception)
{
    if (reception.synced)
    {
        constexpr double kSmoothing = 0.1;
        m_offset = m_offset ? *m_offset + kSmoothing * (reception.offset - *m_offset) : reception.offset;
    }
    const bool complete = std::any_of(reception.blocks.begin(), reception.blocks.end(), [](const Block& block) { return block.complete; });
    m_without_block = complete ? 0 : m_without_block + 1;
    constexpr int kEnough = 40;
    if (m_without_block > kEnough)
    {
        m_offset.reset();
        m_without_block = 0;
    }
}

//===================================================================================
//===================================================================================
std::optional<Link::Steering> Link::steering()
{
    if (m_correction == 0)
    {
        return {};
    }
    m_steering = m_steering == 255 ? 1 : static_cast<uint8_t>(m_steering + 1);
    const Steering steering = {m_steering, m_correction};
    m_settling = m_plan.settling;
    m_correction = 0;
    return steering;
}

//===================================================================================
//===================================================================================
BeaconSchedule::Next BeaconSchedule::next(int64_t now) const
{
    // The upload of a beacon takes 1.2 ms, more on a busy USB.
    constexpr int64_t kLatest = 29000;
    const int64_t opening_before = m_first_beacon + (m_frame - 1) * kFrameTicks;
    const bool ahead = m_ahead && m_sent;
    const int64_t gone = opening_before - kFrameTicks + kGone;
    // When no beacon leaves at the opening before, there is no need to wait until it is gone.
    const int64_t earliest = ahead ? gone : opening_before + (m_ahead ? kClosed : m_earliest);
    Next next;
    int64_t start = std::max(earliest, now);
    if (m_ahead)
    {
        const int64_t since_opening = ((start - m_first_beacon) % kFrameTicks + kFrameTicks) % kFrameTicks;
        start += since_opening > kBusyFrom && since_opening < kBusyUntil ? kBusyUntil - since_opening : 0;
    }
    next.wait = start - now;
    next.wait_to_check = std::max<int64_t>(0, gone - now);
    next.late = now > opening_before + kLatest;
    next.waiting = ahead && now < opening_before + kGone ? 1 : 0;
    return next;
}

//===================================================================================
//===================================================================================
void BeaconSchedule::done(bool sent)
{
    m_sent = sent;
    m_frame++;
}

//===================================================================================
//===================================================================================
// Some recordings are made between the bursts, so the level that counts is one that most of them do not reach.
std::optional<int> GainControl::add(float level)
{
    if (m_old > 0)
    {
        m_old--;
        return {};
    }
    constexpr size_t kEnough = 40;
    m_levels.push_back(level);
    if (m_levels.size() < kEnough)
    {
        return {};
    }
    const auto high = m_levels.begin() + kEnough * 3 / 4;
    std::nth_element(m_levels.begin(), high, m_levels.end());
    constexpr float kTolerance = 2.5f;
    const float too_high_db = strengthOf(*high) - static_cast<float>(m_index);
    m_levels.clear();
    const int index = std::clamp(m_index + static_cast<int>(std::lround(too_high_db * 0.7f)), kLeast, kMost);
    if (std::abs(too_high_db) < kTolerance || index == m_index)
    {
        return {};
    }
    constexpr int kUnderWay = 24;
    m_old = kUnderWay;
    m_index = index;
    return index;
}

//===================================================================================
//===================================================================================
// One step of the gain is 1 dB.
float GainControl::strengthOf(float level) const
{
    constexpr float kWanted = 200.0f;
    return static_cast<float>(m_index) + 20.0f * std::log10(std::max(level, 1.0f) / kWanted);
}

//===================================================================================
//===================================================================================
// The VTX does not fill all pieces while it is searched, so the loudest one of a frame counts. That of the frame before
// counts too: too much gain does more harm than too little.
std::optional<int> PieceGain::add(uint32_t number, int64_t start, float level)
{
    if (number / 4 != m_frame)
    {
        m_frame = number / 4;
        m_wanted.reset();
    }
    if (const std::optional<int> index = indexAt(start))
    {
        constexpr float kWanted = 42.0f;
        // One step is 1 dB.
        const float wanted = static_cast<float>(*index) + 20.0f * std::log10(std::max(level, 1.0f) / kWanted);
        m_wanted = std::max(m_wanted.value_or(wanted), wanted);
    }
    if (number % 4 != 2 || !m_wanted)
    {
        return {};
    }
    const float highest = std::max(*m_wanted, m_before);
    m_before = *m_wanted;
    const float change = highest - static_cast<float>(m_index);
    const int index = std::clamp(static_cast<int>(std::lround(highest)), kLeast, GainControl::kMost);
    if ((change < 1.0f && change > -2.0f) || index == m_index)
    {
        return {};
    }
    m_index = index;
    return index;
}

//===================================================================================
//===================================================================================
void PieceGain::changed(int64_t from, int64_t to)
{
    // More than there are frames between a piece and what comes of it.
    constexpr size_t kKept = 32;
    if (m_changes.size() == kKept)
    {
        m_changes.erase(m_changes.begin());
    }
    m_changes.push_back({m_index, from, to});
}

//===================================================================================
//===================================================================================
std::optional<int> PieceGain::indexAt(int64_t start) const
{
    for (size_t n = m_changes.size(); n-- > 1;)
    {
        const Change& change = m_changes[n];
        if (change.to <= start)
        {
            return change.index;
        }
        if (change.from < start + kPieceTicks)
        {
            return {};
        }
    }
    return m_changes.front().index;
}

//===================================================================================
//===================================================================================
// A period is about a second. With noise added to a made signal, all blocks were complete from 6 dB on with 8 Mbit/s, 11 dB
// with 16 and 18.5 dB with 23; the quality shows 1.5 dB more than that.
std::optional<int> VideoRate::add(const Totals& totals, float quality_db, int threads)
{
    constexpr uint64_t kPeriod = 560;
    if (!m_before || totals.pieces < m_before->pieces)
    {
        m_before = totals;
        return {};
    }
    const uint64_t pieces = totals.pieces - m_before->pieces;
    if (pieces < kPeriod)
    {
        return {};
    }
    const Totals before = *m_before;
    m_before = totals;
    if (m_settling > 0)
    {
        m_settling--;
        return {};
    }
    const uint64_t left_out = totals.left_out - before.left_out;
    const uint64_t decoded = totals.decoded - before.decoded;
    const uint64_t failed = decoded - (totals.complete - before.complete);
    // More than one of 50 without a thread, or of 25 not decoded.
    if (left_out * 50 > pieces || failed * 25 > decoded)
    {
        if (m_modulation == kLeast)
        {
            m_good = 0;
            return {};
        }
        // Each failed attempt is seen in the picture, so the next one waits twice as long.
        constexpr int kLongest = 300;
        m_needed = m_went_up ? std::min(2 * m_needed, kLongest) : m_needed;
        m_went_up = false;
        return change(m_modulation - 1);
    }
    m_good++;
    if (m_went_up && m_good >= 30)
    {
        m_needed = kGoodPeriods;
    }
    if (m_modulation == kMost || m_good < m_needed)
    {
        return {};
    }
    const float needed_db = m_modulation == kLeast ? 14.5f : 21.0f;
    // The part of the time that the threads were at work. The next modulation takes up to 1.3 times as long.
    const double time_ms = static_cast<double>(pieces) / kPieceStarts.size() * kFrameTicks / kTicksPerUs / 1000;
    const double load = (totals.decoding_ms - before.decoding_ms) / (time_ms * std::max(threads, 1));
    constexpr double kMostLoad = 0.8;
    if (quality_db < needed_db || load * 1.3 > kMostLoad)
    {
        return {};
    }
    m_went_up = true;
    return change(m_modulation + 1);
}

//===================================================================================
//===================================================================================
void VideoRate::pause()
{
    m_before.reset();
    m_good = 0;
    m_settling = 2;
}

//===================================================================================
//===================================================================================
std::optional<int> VideoRate::change(int modulation)
{
    m_modulation = modulation;
    m_good = 0;
    m_settling = 2;
    return modulation;
}

} // namespace gs::avatar
