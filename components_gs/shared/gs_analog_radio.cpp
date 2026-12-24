#include "gs_analog_radio.h"

#include <algorithm>
#include <atomic>
#include <cmath>

namespace gs::analog
{
namespace
{

std::atomic<int> s_selected_channel = {0};
std::atomic<bool> s_colour_wanted = {true};

} // namespace

//===================================================================================
//===================================================================================
// The bands of analog 5.8 GHz video with the frequencies of their channels.
const std::array<Band, 6>& bands()
{
    static const std::array<Band, 6> s_bands = {{
        {'A', {5865, 5845, 5825, 5805, 5785, 5765, 5745, 5725}},
        {'B', {5733, 5752, 5771, 5790, 5809, 5828, 5847, 5866}},
        {'E', {5705, 5685, 5665, 5645, 5885, 5905, 5925, 5945}},
        {'F', {5740, 5760, 5780, 5800, 5820, 5840, 5860, 5880}},
        {'R', {5658, 5695, 5732, 5769, 5806, 5843, 5880, 5917}},
        {'L', {5362, 5399, 5436, 5473, 5510, 5547, 5584, 5621}},
    }};
    return s_bands;
}

//===================================================================================
//===================================================================================
// All channels in the order of the menu, "A1" first.
const std::vector<Channel>& channels()
{
    static const std::vector<Channel> s_channels = []
    {
        std::vector<Channel> result;
        for (const Band& band : bands())
        {
            for (size_t n = 0; n < band.mhz.size(); n++)
            {
                result.push_back({band.letter + std::to_string(n + 1), band.mhz[n]});
            }
        }
        return result;
    }();
    return s_channels;
}

//===================================================================================
//===================================================================================
// The position of a channel in channels(), -1 for an unknown name.
int channelIndex(std::string_view name)
{
    const std::vector<Channel>& all = channels();
    const auto it = std::find_if(all.begin(), all.end(), [name](const Channel& channel) { return channel.name == name; });
    return it != all.end() ? static_cast<int>(it - all.begin()) : -1;
}

//===================================================================================
//===================================================================================
// The channel the user has chosen, as a position in channels().
int selectedChannel()
{
    return s_selected_channel;
}

//===================================================================================
//===================================================================================
// Chooses a channel. The receiver follows by itself.
void selectChannel(int index)
{
    s_selected_channel = std::clamp(index, 0, static_cast<int>(channels().size()) - 1);
}

//===================================================================================
//===================================================================================
// Whether the user wants a picture in colour.
bool colourWanted()
{
    return s_colour_wanted;
}

//===================================================================================
//===================================================================================
// Switches the colour. The decoder follows by itself.
void setColourWanted(bool wanted)
{
    s_colour_wanted = wanted;
}

//===================================================================================
//===================================================================================
// The receiver is blind right at the frequency it is tuned to, and a black picture stays there: so
// it is tuned 5 to 7 MHz beside the channel. It can be tuned in steps of 5 MHz.
int tuneChannel(int mhz)
{
    const int rest = mhz % 5;
    // 5, 6 or 7 MHz below the channel, or else 7 or 6 MHz above it.
    const int tuned = rest <= 2 ? mhz - rest - 5 : mhz - rest + 10;
    return (tuned - 5000) / 5;
}

//===================================================================================
//===================================================================================
// The samples reach from -2048 to 2047. At a level of 170 the picture was clean and a signal ten
// times stronger still fits, for the time until the gain follows.
int nextGainIndex(int index, float level)
{
    constexpr float kTarget = 170.0f;
    constexpr float kTolerated = 3.0f;
    const float db = 20.0f * std::log10(std::max(level, 1.0f) / kTarget);
    if (std::fabs(db) < kTolerated)
    {
        return index;
    }
    // Overloaded samples look weaker than the signal is, so there may be more than one step.
    const int change = static_cast<int>(std::lround(std::clamp(db, -12.0f, 12.0f)));
    return std::clamp(index + change, kMinGainIndex, kMaxGainIndex);
}

//===================================================================================
//===================================================================================
// The gain is set so that the samples always have about the same level: the strength of the signal is
// in the level and the gain together. Without a signal an RTL8812BU gives a level of 48 at the highest
// gain, which is its own noise.
float signalPower(int index, float level)
{
    constexpr float kNoiseLevel = 48.0f;
    const float ratio = level / kNoiseLevel;
    const float power = ratio * ratio * std::pow(10.0f, 0.1f * static_cast<float>(index - kMinGainIndex));
    return std::max(power - 1.0f, 0.0f);
}

//===================================================================================
//===================================================================================
// At 8 dB above the noise the picture breaks up. A camera in the same room has 45 dB and more.
float signalStrength(float power)
{
    constexpr float kWeakest = 8.0f;
    constexpr float kStrongest = 45.0f;
    const float db = 10.0f * std::log10(std::max(power, 1e-3f));
    return std::clamp((db - kWeakest) / (kStrongest - kWeakest), 0.0f, 1.0f);
}

} // namespace gs::analog
