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
std::array<uint32_t, 4> recordingIntervals()
{
    std::array<uint32_t, 4> intervals{};
    for (size_t n = 0; n < intervals.size(); n++)
    {
        const bool last = n + 1 == intervals.size();
        const double next = last ? kRecordingSlots[0].ticks() + kFramesPerRound * kFrameTicks : kRecordingSlots[n + 1].ticks();
        intervals[n] = static_cast<uint32_t>(std::lround(next - kRecordingSlots[n].ticks()));
    }
    return intervals;
}

//===================================================================================
//===================================================================================
uint32_t firstRecordingStart(uint32_t number, uint32_t start)
{
    const std::array<uint32_t, 4> intervals = recordingIntervals();
    const uint32_t rounds = number / static_cast<uint32_t>(intervals.size());
    uint32_t before = rounds * kFramesPerRound * kFrameTicks;
    for (uint32_t n = 0; n < number % intervals.size(); n++)
    {
        before += intervals[n];
    }
    return start - before;
}

//===================================================================================
//===================================================================================
Link::Link(const LinkSettings& settings) : m_settings(settings)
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
        if (number >= kEveryFrame && !m_settings.more_video)
        {
            messages.push_back(repeatRequest(number));
        }
    }
    for (int number = kLoop; m_settings.more_video && number < kLoop + kLoopLength; number++)
    {
        messages.push_back(message(number, kMoreModulation));
        messages.push_back(message(number, kLowModulation));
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
    const int64_t in_round = number < kEveryFrame ? 0 : (number - kEveryFrame) % kFramesPerRound;
    if (in_round != 0)
    {
        // Not tried together with the changing modulations.
        return in_round == kRequestFrame && !m_settings.more_video ? std::optional(repeatRequest(in_loop)) : std::nullopt;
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
        const size_t piece = static_cast<size_t>(number - m_command_start) / kFramesPerRound;
        if (piece < m_command.size())
        {
            return message(in_loop, kUsualModulation, m_command[piece]);
        }
        constexpr int kTries = 2;
        m_command_start = -1;
        if (m_command_tries >= kTries)
        {
            m_command.clear();
        }
    }
    int modulation = kUsualModulation;
    if (m_settings.more_video && number >= kLoop + kLoopLength)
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
        m_last_start = firstRecordingStart(recording.number, recording.start);
    }
    m_clock += static_cast<int32_t>(recording.start - m_last_start);
    m_last_start = recording.start;
    m_frame = std::max<int64_t>(0, (m_clock - kFirstBeaconTicks) / kFrameTicks);

    const bool complete = std::any_of(reception.blocks.begin(), reception.blocks.end(), [](const Block& block) { return block.complete; });
    if (complete)
    {
        m_last_block = m_frame;
    }
    if (reception.synced)
    {
        constexpr float kTwoPoints = 1.2f;
        (reception.shape < kTwoPoints ? m_answers : m_videos)++;
        const double start = static_cast<double>(m_clock) + reception.burst_start * kTicksPerUs * 1e6 / kRecordingRate;
        followSignal(start);
    }
    followOffset(reception);

    m_correction = 0;
    if (!m_phase || recording.steering != m_steering)
    {
        // The last change does not show yet.
        return;
    }
    // Where this recording should have been: with frame 0 a beacon came, and with every third one after it.
    constexpr double kRound = kFramesPerRound * static_cast<double>(kFrameTicks);
    // The recording starts a little after the block, so that all of its symbols have a part of their prefix in front.
    constexpr double kLate = 17.0;
    const double beacon = static_cast<double>(kFirstBeaconTicks) + static_cast<double>(m_call + kEveryFrame) * kFrameTicks;
    const double wanted = beacon + *m_phase + kRecordingSlots[recording.number % kRecordingSlots.size()].ticks() + kLate;
    const double error = std::remainder(wanted - static_cast<double>(m_clock), kRound);
    constexpr double kClose = 25.0;
    m_in_step = std::abs(error) < kClose ? m_in_step + 1 : 0;
    // The start is only known to about a microsecond, and the prefix leaves room for that.
    constexpr double kGoodEnough = 5.0;
    m_correction = std::abs(error) < kGoodEnough ? 0 : static_cast<int32_t>(std::lround(error));
    // The next recording cannot be much earlier than planned: USB needs the time.
    constexpr int32_t kEarliest = -3000;
    if (m_correction < kEarliest)
    {
        m_correction += static_cast<int32_t>(kRound);
    }
}

//===================================================================================
//===================================================================================
// The start of the burst in the frame. The VTX follows our clock, so it moves only a little.
void Link::followSignal(double start)
{
    const double phase = std::remainder(start - kFirstBeaconTicks, static_cast<double>(kFrameTicks));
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
    m_correction = 0;
    return steering;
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
    constexpr float kWanted = 200.0f;
    constexpr float kTolerance = 2.5f;
    const float too_high_db = 20.0f * std::log10(std::max(*high, 1.0f) / kWanted);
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

} // namespace gs::avatar
