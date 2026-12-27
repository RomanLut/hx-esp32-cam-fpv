#include "avatar_finder.h"

#include <array>
#include <cmath>

#include "avatar_decoder.h"

namespace gs::avatar
{

namespace
{

// The same as channels() in avatar_link.cpp, which the Linux ground stations do not have.
constexpr std::array<int, 4> kChannels = {5735, 5770, 5805, 5839};
// The signal is 19 MHz wide. With a middle further away it is another one, or power that the VTX spreads.
constexpr float kReachMhz = 8.0f;

// Computed signals give 0.65 at 4 dB above the noise, 0.72 at 6 dB, 0.80 at 10 dB and 0.87 at 20 dB and more. What a real
// VTX spreads to the next channel, 35 MHz away, reached 0.65: its pilots are all there, but weak and bent.
constexpr float kSurePilots = 0.7f;
constexpr float kClearPilots = 0.8f;

// Less repetition than this is no signal for RecordingDecoder either, see kLeastRepetition there.
constexpr float kLeastSymbols = 0.35f;

} // namespace

//===================================================================================
//===================================================================================
// Returns the closest channel, if it is close enough.
std::optional<int> channelNear(float mhz)
{
    for (const int channel : kChannels)
    {
        if (std::abs(static_cast<float>(channel) - mhz) <= kReachMhz)
        {
            return channel;
        }
    }
    return std::nullopt;
}

//===================================================================================
//===================================================================================
// Whether the pilots match better than by chance or in a neighbour's leftovers.
bool Sighting::found() const
{
    return pilots >= kSurePilots;
}

//===================================================================================
//===================================================================================
// Whether the signal is at least 10 dB above the noise. With less, even the most robust modulation loses blocks.
bool Sighting::clear() const
{
    return pilots >= kClearPilots;
}

//===================================================================================
//===================================================================================
// The decoder is created when it is needed: most bands have no Avatar.
SignalFinder::SignalFinder() = default;

//===================================================================================
//===================================================================================
// Here, because the header does not know the decoder.
SignalFinder::~SignalFinder() = default;

//===================================================================================
//===================================================================================
// Runs the decoder of the Avatar mode, up to the pilots.
Sighting SignalFinder::look(const std::vector<uint64_t>& samples, int offset_mhz)
{
    if (!m_decoder || m_offset_mhz != offset_mhz)
    {
        m_decoder = std::make_unique<RecordingDecoder>(offset_mhz);
        m_offset_mhz = offset_mhz;
    }
    const Reception reception = m_decoder->decode(samples.data(), samples.size(), std::nullopt);
    return {reception.repetition >= kLeastSymbols, reception.pilots};
}

} // namespace gs::avatar
