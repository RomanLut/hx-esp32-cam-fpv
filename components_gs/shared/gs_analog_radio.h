#pragma once

#include <array>
#include <string>
#include <string_view>
#include <vector>

// Channels of analog video cameras, and how to set a Wi-Fi receiver for them.
namespace gs::analog
{

//===================================================================================
//===================================================================================
// A band of eight analog video channels, named by its letter: A1, A2...
struct Band
{
    char letter;
    std::array<int, 8> mhz;
};

const std::array<Band, 6>& bands();

struct Channel
{
    std::string name;
    int mhz;
};

// The channels of all bands, in the order of the menu.
const std::vector<Channel>& channels();
// Index of a channel name in channels(), -1 for an unknown one.
int channelIndex(std::string_view name);

// The channel the Analog mode receives, an index in channels(). The menu and the keys change it on
// the render thread, the receiver looks at it on its own.
int selectedChannel();
void selectChannel(int index);

// Whether the Analog mode shows the colours of the camera, set in the menu.
bool colourWanted();
void setColourWanted(bool wanted);

// Wi-Fi channel number the receiver is tuned to for an analog channel. See the definition.
int tuneChannel(int mhz);

// Highest gain and lowest gain the receiver is set to.
constexpr int kMinGainIndex = 0x1c;
constexpr int kMaxGainIndex = 0x5e;
// Gain index for samples with this root mean square; 1 dB less gain per step.
int nextGainIndex(int index, float level);

// Power of the signal at the antenna, as a multiple of the receiver's own noise, for samples with this
// root mean square at this gain.
float signalPower(int index, float level);
// The same as a share of the range from the weakest usable picture to a camera in the same room, 0 to 1,
// even in dB.
float signalStrength(float power);

} // namespace gs::analog
