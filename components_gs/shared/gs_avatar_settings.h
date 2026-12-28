#pragma once

#include <array>
#include <cstdint>
#include <optional>

// Settings of the Walksnail Avatar mode.
namespace gs::avatar
{

// The channels of the goggles that the mode can receive, in the order of the menu.
inline constexpr std::array<int, 4> kChannelsMhz = {5735, 5770, 5805, 5839};

//===================================================================================
//===================================================================================
struct Settings
{
    // The channel as the goggles show it.
    int channel_mhz = 5735;
    // The goggles that the VTX was bound with, and the VTX itself. 0 is not known yet.
    uint32_t goggles = 0;
    uint32_t vtx = 0;
    // Power of the beacons that the VTX needs all the time.
    enum class Power
    {
        Low,
        Medium,
        High,
    };
    Power power = Power::Medium;
    // For good reception: an RTL8822B receives everything that the VTX sends, and with an RTL8822E the VTX is asked for more
    // video than it sends otherwise. See gs::avatar::VideoMode.
    bool more_video = false;
    // By how much the VTX turns the picture of its camera, 0 or 180 degrees. Nothing: it is not told, and does what it was
    // set to with its goggles.
    std::optional<int> rotation;

    bool isPaired() const { return goggles != 0 && vtx != 0; }
    bool operator==(const Settings& other) const
    {
        return channel_mhz == other.channel_mhz && goggles == other.goggles && vtx == other.vtx && power == other.power && more_video == other.more_video &&
               rotation == other.rotation;
    }
    bool operator!=(const Settings& other) const { return !(*this == other); }
};

// The menu changes them on the render thread, the receiver looks at them on its own.
Settings settings();
void setSettings(const Settings& settings);

// To pair, the IDs are read from the goggles while they are connected with the VTX. Goes on until both are known. Without
// IDs that is all the mode can do.
void startPairing();
void cancelPairing();
bool pairingWanted();
// By the receiver: the IDs were read.
void finishPairing(uint32_t goggles, uint32_t vtx);
// Whether that happened since the last call; the settings have to be saved then.
bool takePaired();

} // namespace gs::avatar
