#include "avatar_link.h"

#include <algorithm>
#include <cmath>
#include <limits>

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
// A VTX that hears a call answers within 60 beacons, one that has just started within 160. When nothing came until here, the
// next call follows soon, at another frequency: no VTX has to give up a connection first. So all frequencies together take no
// longer than one call that is answered but brings no video.
constexpr int64_t kUnanswered = 300;

// The VTX repeats its blocks as well when it hears nothing, but it takes each frame without a beacon for a fault: with the
// first beacon of three frames alone it counts 92 % of errors. With a request for the same blocks in the last frame too,
// those are 50 %, and it gives the video 2 Mbit/s instead of 1.3. Do not send one in every frame when only a part of the
// blocks is recorded: the VTX then takes the connection for a perfect one and gives the video 8 Mbit/s, more than goes
// through with all the repetitions. That leaves 20 pictures a second, and the video stopped within a minute.
// The first byte of a beacon has a bit for each block of the last burst that was not received. The VTX repeats all four
// then, in the same order as when it hears nothing.
constexpr uint8_t kAllBlocks = 0x0f;

// The one that goggles ask for.
constexpr int kUsualModulation = 4;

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
// Begin the AVATAR-OPENRF binding sequence with a fresh receiver ID.
Binding::Binding(uint32_t goggles, size_t shift) : m_goggles(goggles), m_shift(shift % kCallShiftsHz.size())
{
}

//===================================================================================
//===================================================================================
// Each handshake step has its own confirmation window.
void Binding::enter(Stage stage)
{
    m_stage = stage;
    m_since = m_last_signal = m_now;
    m_replies = 0;
    m_unassigned = 0;
    m_answered_since.reset();
}

//===================================================================================
//===================================================================================
// A VTX hears only beacons near its own frequency while it binds too, see kCallShiftsHz. The search stays where something
// answers, but not for long without enough replies that name a VTX: a late one may belong to the frequency before, or the
// VTX is gone or another one. After its restart the VTX looks for us on ten channels. That took it 2 to 11 s, so each
// frequency gets longer then. Another one is needed when our oscillator has moved in the meantime.
//
// A VTX that has heard one beacon stops searching. It follows that frequency only, until it heard nothing for 2 s. Its
// first answer came up to 0.2 s after a beacon was asked for. When the next frequency followed at once, that answer seemed to
// belong to it, and the VTX heard nothing any more. So there is a pause before each other frequency, long enough for an
// answer to the one before, which goes on then.
void Binding::searchElsewhere()
{
    constexpr int64_t kSearchMs = 2000;
    constexpr int64_t kAnswerMs = 700;
    constexpr int64_t kConfirmMs = 4000;
    constexpr int64_t kRestartMs = 20000;
    constexpr int64_t kPauseMs = 300;
    bool over = false;
    if (m_stage == Stage::Searching)
    {
        const bool silent = !m_last_answer || m_now - *m_last_answer >= kAnswerMs;
        over = (m_candidates.empty() && silent && m_now - m_shifted >= kSearchMs) || (m_answered_since && m_now - *m_answered_since >= kConfirmMs);
    }
    else if (m_stage == Stage::Reconnecting)
    {
        over = m_now - std::max(m_since, m_shifted) >= kRestartMs;
    }
    if (over)
    {
        m_shift = (m_shift + 1) % kCallShiftsHz.size();
        m_shifted = m_now + kPauseMs;
        m_left_unanswered = !m_answered_since;
        m_replies = 0;
        m_candidates.clear();
        m_answered_since.reset();
        m_last_answer.reset();
    }
}

//===================================================================================
//===================================================================================
// Only replies explicitly advertising bind mode can select a target. The VTX must
// name our new ID before video can confirm the binding.
void Binding::received(const Reception& reception)
{
    if ((m_stage == Stage::Searching || m_stage == Stage::Reconnecting) && reception.answer)
    {
        // A VTX that has just restarted answers three frames after the first call, and beacons are asked for ahead. An earlier
        // answer is one to the frequency before, and the VTX hears no other one. The search goes back there, but not to a VTX
        // that had answered for long enough without a reply that counts.
        constexpr auto kSoonestAnswerMs = static_cast<int64_t>((kFramesAhead + 2) * kFrameUs / 1000);
        if (!m_last_answer && m_shifted > 0 && m_now - m_shifted < kSoonestAnswerMs)
        {
            if (!m_left_unanswered)
            {
                return;
            }
            m_shift = (m_shift + kCallShiftsHz.size() - 1) % kCallShiftsHz.size();
            m_shifted = m_now;
        }
        m_last_answer = m_now;
        if (!m_answered_since)
        {
            m_answered_since = m_now;
        }
    }
    if (m_stage == Stage::Assigning && reception.synced)
    {
        m_last_signal = m_now;
    }
    for (const Block& block : reception.blocks)
    {
        if (m_stage == Stage::Verifying && block.complete && !block.video.empty())
        {
            if (m_replies == 0 || m_now - m_last_signal > 1000)
            {
                m_video_start = m_now;
                m_replies = 0;
            }
            m_last_signal = m_now;
            if (++m_replies >= 10 && m_now - m_video_start >= 5000)
            {
                enter(Stage::Bound);
            }
            return;
        }
        if (block.messages.empty() || (m_stage != Stage::Searching && m_stage != Stage::Assigning && m_stage != Stage::Reconnecting))
        {
            continue;
        }
        MessageReader reader;
        bool counted = false;
        reader.on_identity = [&](uint32_t goggles, uint32_t vtx)
        {
            constexpr uint32_t any = 0xffffffffu;
            if (counted || !vtx || vtx == any)
            {
                return;
            }
            counted = true;
            if (m_stage == Stage::Searching && goggles == any)
            {
                if (m_first_reply < 0)
                {
                    m_first_reply = m_now;
                }
                if (m_candidates.empty())
                {
                    m_answered_since = m_now;
                }
                ++m_candidates[vtx];
            }
            else if (m_stage == Stage::Searching && goggles == m_goggles && ++m_replies >= 2)
            {
                // Nobody else has our new ID, so this VTX took it before. The adapter had left the USB port at that moment, and
                // the binding began again: only a VTX without an ID counted then, and this one was ignored for good.
                m_target = vtx;
                enter(Stage::Verifying);
            }
            else if (m_stage != Stage::Searching && goggles == m_goggles && vtx == m_target && ++m_replies >= 2)
            {
                enter(Stage::Verifying);
            }
            else if (m_stage == Stage::Reconnecting && goggles == any && vtx == m_target && ++m_unassigned >= 2)
            {
                // It had only lost us, and has not taken the ID yet.
                enter(Stage::Assigning);
            }
        };
        // BPSK device records can start immediately, without the four video prefix bytes.
        reader.read(block.messages, 0);
    }
}

//===================================================================================
//===================================================================================
// Use the adapter frame clock so the search timestamp and the connected level ramp
// stay aligned even when USB skips a packet. The pair bit stays until the VTX names
// our ID: silence may also mean that it lost us before it took the ID, and it takes
// one only from beacons with this bit. It saves the ID when the bit is gone.
std::optional<BeaconMessage> Binding::beacon(int64_t frame, int channel_mhz)
{
    m_now = static_cast<int64_t>(frame * kFrameUs / 1000.0);
    const int64_t elapsed = m_now - m_since;
    if (m_stage == Stage::Failed || m_stage == Stage::Multiple || m_stage == Stage::Bound)
    {
        return {};
    }
    // The VTX leaves bind mode after about two minutes.
    if (m_first_reply < 0 ? m_now >= 60000 : m_now - m_first_reply >= 115000)
    {
        enter(Stage::Failed);
        return {};
    }
    if (m_stage == Stage::Searching && !m_candidates.empty() && m_now - *m_answered_since >= 1000)
    {
        uint32_t candidate = 0;
        for (const auto& [id, replies] : m_candidates)
        {
            if (replies >= 2)
            {
                if (candidate)
                {
                    enter(Stage::Multiple);
                    return {};
                }
                candidate = id;
            }
        }
        // Only right after a reply: late ones from the frequency before have ended by now, and the VTX would not hear us here.
        constexpr int64_t kFreshMs = 200;
        if (candidate && m_candidates.at(candidate) >= 3 && m_last_answer && m_now - *m_last_answer < kFreshMs)
        {
            m_target = candidate;
            enter(Stage::Assigning);
        }
    }
    else if (m_stage == Stage::Assigning && (m_now - m_last_signal >= 700 || elapsed >= 6000))
    {
        enter(Stage::Reconnecting);
    }
    else if (m_stage == Stage::Verifying && m_now - m_last_signal >= 2500)
    {
        enter(Stage::Reconnecting);
    }

    searchElsewhere();
    if (m_now < m_shifted)
    {
        return {};
    }

    BeaconContent content;
    content.channel_mhz = channel_mhz;
    content.number = static_cast<int>(frame);
    content.goggles = m_goggles;
    if (m_target)
    {
        content.vtx = m_target;
    }
    if (m_stage == Stage::Assigning || m_stage == Stage::Verifying)
    {
        content.connected_for = static_cast<int>(std::lround((m_now - m_since) * 1000.0 / kFrameUs));
        // Use the ordinary connected beacon for assignment. Verify at the lowest
        // video rate, which both adapter families can decode without rate negotiation.
        content.modulation = m_stage == Stage::Assigning ? kUsualModulation : 2;
    }
    BeaconMessage message = makeBeaconMessage(content);
    if (m_stage != Stage::Verifying)
    {
        message[4] |= 1;
    }
    // Both binding searches use 03 here, including the addressed search after restart.
    message[15] = 3;
    return message;
}

//===================================================================================
//===================================================================================
// A binding owns the beacons until it confirms video or fails.
Link::Link(const LinkSettings& settings) : m_settings(settings), m_plan(settings.video == VideoMode::AllBlocks ? piecePlan() : roundPlan()), m_shift(settings.shift % kCallShiftsHz.size()), m_step(kVideoSteps[VideoRate::kFirst])
{
    if (settings.bind)
    {
        m_binding.emplace(settings.goggles, settings.shift);
    }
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
BeaconMessage Link::repeatRequest(int number, int modulation) const
{
    BeaconMessage request = message(number, modulation);
    request[0] = kAllBlocks;
    return request;
}

//===================================================================================
//===================================================================================
std::vector<BeaconMessage> Link::beacons() const
{
    std::vector<BeaconMessage> messages;
    if (isBinding())
    {
        return messages;
    }
    for (int number = 0; number < kLoop + kLoopLength; number++)
    {
        messages.push_back(message(number, kUsualModulation));
        if (number >= kEveryFrame && m_settings.video == VideoMode::Rounds)
        {
            messages.push_back(repeatRequest(number, kUsualModulation));
        }
    }
    // Some steps differ in the number of repeats only.
    const auto addNew = [&messages](const BeaconMessage& one)
    {
        if (std::find(messages.begin(), messages.end(), one) == messages.end())
        {
            messages.push_back(one);
        }
    };
    for (int number = kLoop; m_settings.video == VideoMode::AllBlocks && number < kLoop + kLoopLength; number++)
    {
        for (const VideoStep& step : kVideoSteps)
        {
            if (step.modulation != kUsualModulation)
            {
                addNew(message(number, step.modulation));
            }
            if (step.frames > 1)
            {
                addNew(repeatRequest(number, step.modulation));
            }
        }
    }
    return messages;
}

//===================================================================================
//===================================================================================
// The VTX starts anew too, so nothing is known about its signal but where it is. The frequency stays when it heard this one.
// What was not sent completely is dropped: it may be another VTX, which must not format its memory for the one before.
void Link::callAgain(int64_t frame)
{
    m_call = frame;
    m_calls++;
    m_command.clear();
    m_command_piece.reset();
    if (!m_answered)
    {
        m_shift = (m_shift + 1) % kCallShiftsHz.size();
    }
    m_answered = false;
}

//===================================================================================
//===================================================================================
// The VTX hears no difference: the next beacon is one of a link that stands since long. It left after two pairings of three
// when a new call began instead, as nothing was sent for more than a second while the radio started again. It was in its
// bind mode then, without another press of the button, and answered no ordinary call.
void Link::goOnAfterBinding()
{
    m_settings.vtx = m_binding->vtx();
    m_shift = m_binding->shift();
    // The numbers of the beacons go on, as only their last five bits are sent.
    static_assert(kLoop % 32 == 0 && kLoopLength == 32);
    m_call = m_frame / kLoopLength * kLoopLength - kLoop - kLoopLength;
    m_last_block = m_frame;
    m_answered = true;
    m_answers = 0;
    m_videos = 0;
}

//===================================================================================
//===================================================================================
// First beacons of goggles that search, then of goggles that are connected with this VTX. That works without waiting
// for its answer.
std::optional<BeaconMessage> Link::beaconFor(int64_t frame)
{
    if (isBinding())
    {
        return m_binding->beacon(frame, m_settings.channel_mhz);
    }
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
    const bool unanswered = number > kUnanswered && !m_answered;
    if (stuck || unanswered || (number > kPatience && since_block > kLost))
    {
        callAgain(frame + (stuck || unanswered ? kShortSilence : kSilence));
        return {};
    }
    const int in_loop = static_cast<int>(number < kLoop ? number : kLoop + (number - kLoop) % kLoopLength);
    const VideoStep step = stepOf(number);
    const int64_t in_round = number < kEveryFrame ? 0 : (number - kEveryFrame) % step.frames;
    if (in_round != 0)
    {
        // In the last frame of the round.
        return in_round == step.frames - 1 ? std::optional(repeatRequest(in_loop, step.modulation)) : std::nullopt;
    }
    if (number < kLoop)
    {
        return message(in_loop, kUsualModulation);
    }

    if (!m_command.empty() && !m_command_piece && number >= kLoop + 2 * kLoopLength && in_loop == kLoop)
    {
        m_command_piece = 0;
        m_command_tries++;
    }
    if (m_command_piece)
    {
        if (*m_command_piece < m_command.size())
        {
            // Not another modulation than the video has: the VTX would follow at once.
            return message(in_loop, step.modulation, m_command[(*m_command_piece)++]);
        }
        constexpr int kTries = 2;
        m_command_piece.reset();
        if (m_command_tries >= kTries)
        {
            m_command.clear();
        }
    }
    return message(in_loop, step.modulation);
}

//===================================================================================
//===================================================================================
// What the beacon with this number belongs to. The first ones of a call are always the same.
VideoStep Link::stepOf(int64_t number) const
{
    if (m_settings.video == VideoMode::AllBlocks)
    {
        return number >= kLoop + kLoopLength ? m_step : VideoStep{kUsualModulation, 1, 0.0f};
    }
    return {kUsualModulation, m_plan.frames_per_round, 0.0f};
}

//===================================================================================
//===================================================================================
void Link::send(const std::vector<uint8_t>& message)
{
    if (m_command.empty())
    {
        m_command = commandPieces(message);
        m_command_tries = 0;
        m_command_piece.reset();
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
    const bool was_binding = isBinding();
    if (was_binding)
    {
        m_binding->received(reception);
    }
    if (!m_started)
    {
        m_started = true;
        m_last_start = m_plan.firstStart(recording.number, recording.start);
    }
    m_clock += static_cast<int32_t>(recording.start - m_last_start);
    m_last_start = recording.start;
    m_frame = std::max<int64_t>(0, (m_clock - m_plan.first_beacon) / kFrameTicks);
    if (was_binding && !isBinding())
    {
        goOnAfterBinding();
    }

    const bool complete = std::any_of(reception.blocks.begin(), reception.blocks.end(), [](const Block& block) { return block.complete; });
    if (complete)
    {
        m_last_block = m_frame;
    }
    if (reception.synced)
    {
        // Not what is left of the connection before this call.
        m_answered = m_answered || m_frame >= m_call;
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
//
// The first bursts of a VTX in bind mode can be anywhere in the frame: in 3 of 30 trials they were up to half a frame off,
// and in step 20 to 40 ms later. The pieces must not follow them, nor a VTX that still keeps the time of an earlier link.
// The adapter switches its OFDM part off between the pieces, and a beacon hangs when that meets its opening. It could go on
// like that when the pieces were back at their place, with beacons 0.46 ms too early. The VTX heard nothing more, went silent
// after 2 s, and the pairing failed.
void Link::followSignal(double start)
{
    const double phase = std::remainder(start - m_plan.first_beacon, static_cast<double>(kFrameTicks));
    // A VTX in step sends 7740 to 7785 after the opening (measured with an RTL8822BU). The pieces may be this far from there
    // without harm, which is also enough for a VTX 40 km away.
    constexpr double kInStep = 7756.0;
    constexpr double kHarmless = 1500.0;
    if (m_settings.video == VideoMode::AllBlocks && std::abs(std::remainder(phase - kInStep, static_cast<double>(kFrameTicks))) > kHarmless)
    {
        return;
    }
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
        // While another one waits for its opening there is a whole frame of time, and nearly all uploads start at kBusyUntil.
        // Not any more after that opening, when the thread was late: this one could then miss its own.
        const int busy_from = ahead && start < opening_before ? kBusyFrom : kBusyFromAlone;
        const int64_t since_opening = ((start - m_first_beacon) % kFrameTicks + kFrameTicks) % kFrameTicks;
        start += since_opening > busy_from && since_opening < kBusyUntil ? kBusyUntil - since_opening : 0;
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
std::optional<int> PieceGain::addAt(uint32_t number, std::optional<int> recorded_with, float level)
{
    if (number / 4 != m_frame)
    {
        m_frame = number / 4;
        m_wanted.reset();
    }
    if (recorded_with)
    {
        // One step is 1 dB.
        const float wanted = static_cast<float>(*recorded_with) + 20.0f * std::log10(std::max(level, 1.0f) / m_wanted_level);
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
AntennaChoice::Change AntennaChoice::add(uint32_t number, int antenna, const std::array<int, 2>& gains, float level, std::optional<float> other_level)
{
    const auto recorded = static_cast<size_t>(antenna);
    const size_t other = 1 - recorded;
    Change change;
    change.gains[recorded] = m_gains[recorded].addAt(number, gains[recorded], level);
    if (!other_level)
    {
        return change;
    }
    change.gains[other] = m_gains[other].addAt(number, gains[other], *other_level);
    if (antenna != m_antenna)
    {
        // The change is still under way.
        return change;
    }
    // A look is so short that its level is up to 2 dB off, so ten frames count, 70 ms.
    constexpr float kSmoothing = 0.1f;
    constexpr float kClearlyStrongerDb = 2.0f;
    m_lead += kSmoothing * (m_gains[other].strength() - m_gains[recorded].strength() - m_lead);
    if (m_lead > kClearlyStrongerDb)
    {
        m_antenna = static_cast<int>(other);
        m_lead = -m_lead;
        change.antenna = m_antenna;
    }
    return change;
}

//===================================================================================
//===================================================================================
// With noise added to a made signal, all blocks were complete from 6 dB on with 8 Mbit/s, 11 dB with 16 and 18.5 dB with 23;
// the quality shows 1.5 dB more than that.
std::optional<int> VideoRate::add(const Totals& totals, float quality_db, int threads)
{
    if (!m_before || totals.pieces < m_before->pieces)
    {
        m_before = totals;
        return {};
    }
    if (totals.pieces - m_before->pieces < kSlot)
    {
        return {};
    }
    const Totals before = *m_before;
    m_before = totals;
    m_since_too_much = std::min(m_since_too_much + 1, kLongestWait);
    if (m_settling > 0)
    {
        m_settling--;
        return {};
    }
    // A slower modulation needs a little less time. With modulation 2 already, more copies would not help.
    if (totals.waiting < kBacklog)
    {
        m_behind = 0;
    }
    else if (totals.waiting >= before.waiting)
    {
        m_behind++;
    }
    if (m_behind >= kSlotsBehind && kVideoSteps[static_cast<size_t>(m_step)].modulation > kVideoSteps[kLeast].modulation)
    {
        learnLoad(threads);
        wentWrong();
        m_fell_behind = true;
        return change(m_step - 1);
    }
    // Pieces that were left out do not count: they say nothing about the signal.
    Slot slot;
    slot.failed = totals.decoded - before.decoded - (totals.complete - before.complete);
    const int frames = kVideoSteps[static_cast<size_t>(m_step)].frames;
    slot.holes = frames == 1 ? slot.failed : (totals.blocks_lost - before.blocks_lost) * static_cast<uint64_t>(frames);
    slot.decoding_ms = totals.decoding_ms - before.decoding_ms;
    slot.quality_db = quality_db;
    slot.one_antenna_db = totals.one_antenna_db;
    slot.both_take = totals.both_take;
    m_slots.push_back(slot);
    if (m_slots.size() > kUsualWait)
    {
        m_slots.pop_front();
    }
    m_passed++;
    if (m_step == kMost && m_passed >= kSoon)
    {
        m_too_much = 0;
    }

    // Of 80 pieces, and of 560.
    constexpr uint64_t kAtOnce = 6;
    constexpr uint64_t kInASecond = 9;
    if (const uint64_t at_once = holes(2); at_once >= kAtOnce || holes(kSlotsPerSecond) >= kInASecond)
    {
        wentWrong();
        m_fell_behind = false;
        if (m_step == kLeast)
        {
            // Nothing more can be done, and none of these slots is a reason to go up.
            m_slots.clear();
            return {};
        }
        // With so many of them, one step is not enough.
        constexpr uint64_t kMany = 24;
        return change(std::max(kLeast, m_step - (at_once >= kMany ? 2 : 1)));
    }
    // Of three seconds, so that something else that needs the processor for a moment does not count. The slower modulations
    // differ too little from each other for that.
    if (m_step == kMost && m_slots.size() >= static_cast<size_t>(kUsualWait) && load(m_slots.size(), threads) > m_most_load)
    {
        learnLoad(threads);
        wentWrong();
        m_fell_behind = true;
        return change(m_step - 1);
    }
    constexpr float kClearlyBetterDb = 1.5f;
    if (quality_db > m_tried_db + kClearlyBetterDb)
    {
        m_wait = kUsualWait;
    }
    // At the start half a second is enough: until then the picture is worse than it could be.
    constexpr size_t kSlotsAtStart = kSlotsPerSecond / 2;
    const size_t needed = m_starting ? kSlotsAtStart : static_cast<size_t>(kUsualWait);
    if (m_behind > 0 || m_slots.size() < needed || (!m_starting && m_passed < m_wait))
    {
        return {};
    }
    m_starting = false;
    const Choice best = bestStep(needed, threads);
    if (best.step <= m_step)
    {
        return {};
    }
    m_went_up = true;
    m_tried_db = quality_db;
    m_expected_load = best.expected_load;
    return change(best.step);
}

//===================================================================================
//===================================================================================
// The best step was too much for the processor. A Radxa ZERO 3 needed 1.4 to 1.6 times as long for it as for the one
// before, not 1.3 times. It tried it every 20 s, as the signal seemed to get better each time, and lost 5 to 13 pictures each time.
// When the step worked for a while before, something else has changed, which says nothing about the next attempt.
void VideoRate::learnLoad(int threads)
{
    if (m_step != kMost || !m_went_up || m_passed >= kSoon || m_expected_load <= 0.0)
    {
        return;
    }
    // Threads that fall behind are too busy as well, even if there are only a few slots to see it by.
    const double got = std::max(m_slots.empty() ? 0.0 : load(m_slots.size(), threads), m_most_load);
    // More than that is not the step itself but something else, so a fast processor is not held back for long by it.
    constexpr double kMostTimes = 1.5;
    const double times = std::clamp(got / m_expected_load, 1.0, kMostTimes);
    m_times_expected = m_too_much == 0 ? times : std::min(m_times_expected, times);
    m_too_much++;
    m_since_too_much = 0;
}

//===================================================================================
//===================================================================================
// Whether the best step would fail as it did before. One failure may have had another reason, such as a program that was
// starting, so there is a second attempt after some time. From then on the load has to be lower than it was.
bool VideoRate::isKnownTooMuch(double expected_load) const
{
    if (m_too_much == 0 || (m_too_much == 1 && m_since_too_much >= kLongestWait))
    {
        return false;
    }
    return expected_load * m_times_expected > kMostKnownLoad;
}

//===================================================================================
//===================================================================================
// This step is too much. When it was chosen only a moment ago, the next attempt has to wait longer.
void VideoRate::wentWrong()
{
    m_starting = false;
    if (m_went_up && m_passed < kSoon)
    {
        m_wait = std::min(2 * m_wait, kLongestWait);
    }
    m_went_up = false;
}

//===================================================================================
//===================================================================================
uint64_t VideoRate::holes(size_t slots) const
{
    uint64_t sum = 0;
    for (size_t n = m_slots.size() - std::min(slots, m_slots.size()); n < m_slots.size(); n++)
    {
        sum += m_slots[n].holes;
    }
    return sum;
}

//===================================================================================
//===================================================================================
double VideoRate::load(size_t slots, int threads) const
{
    double decoding_ms = 0.0;
    for (size_t n = m_slots.size() - slots; n < m_slots.size(); n++)
    {
        decoding_ms += m_slots[n].decoding_ms;
    }
    const double slot_ms = static_cast<double>(kSlot) / kPieceStarts.size() * kFrameTicks / kTicksPerUs / 1000;
    return decoding_ms / (static_cast<double>(slots) * slot_ms * std::max(threads, 1));
}

//===================================================================================
//===================================================================================
// The best one that the signal and the processor should manage, by the newest slots.
VideoRate::Choice VideoRate::bestStep(size_t slots, int threads) const
{
    float mean_db = 0.0f;
    float worst_db = std::numeric_limits<float>::max();
    double failed = 0.0;
    const auto count = static_cast<double>(slots);
    for (size_t n = m_slots.size() - slots; n < m_slots.size(); n++)
    {
        mean_db += m_slots[n].quality_db / static_cast<float>(slots);
        worst_db = std::min(worst_db, m_slots[n].quality_db);
        failed += static_cast<double>(m_slots[n].failed) / static_cast<double>(kSlot) / count;
    }
    // A piece takes 1.15 times as long with modulation 3 as with 2, and up to 1.3 times as long with 4 as with 3, when the
    // processor has enough time.
    double expected_load = load(slots, threads);
    Choice best = {m_step, expected_load};
    for (int step = m_step + 1; step <= m_most; step++)
    {
        const VideoStep& next = kVideoSteps[static_cast<size_t>(step)];
        expected_load *= next.modulation == kVideoSteps[static_cast<size_t>(step - 1)].modulation ? 1.0 : next.modulation == kUsualModulation ? 1.3 : 1.15;
        // What one antenna is not enough for any more takes both.
        const Slot& newest = m_slots.back();
        const bool needs_both = newest.one_antenna_db && *newest.one_antenna_db < next.needed_db;
        // With fewer copies, each block has fewer chances.
        constexpr double kMostHoles = 0.01;
        const double with_antennas = expected_load * (needs_both ? newest.both_take : 1.0f);
        const double most_load = step == kMost ? kMostExpectedLoad : kMostExpectedOfOthers;
        constexpr float kFadeDb = 1.5f;
        if (std::pow(failed, next.frames) > kMostHoles || with_antennas > most_load || (step == kMost && isKnownTooMuch(with_antennas)) || mean_db < next.needed_db || worst_db < next.needed_db - kFadeDb)
        {
            break;
        }
        best = {step, with_antennas};
    }
    return best;
}

//===================================================================================
//===================================================================================
void VideoRate::pause()
{
    m_step = kFirst;
    m_before.reset();
    m_slots.clear();
    m_settling = kSettling;
    m_starting = true;
    m_passed = 0;
    m_behind = 0;
    m_went_up = false;
}

//===================================================================================
//===================================================================================
std::optional<int> VideoRate::change(int step)
{
    m_step = step;
    m_slots.clear();
    m_settling = kSettling;
    m_passed = 0;
    m_behind = 0;
    return step;
}

} // namespace gs::avatar
