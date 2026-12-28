#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "gs_yuv_picture.h"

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

// Whether the camera squeezes a 16:9 picture into the 4:3 of the video signal, set in the menu: nothing
// in the signal tells it.
bool widePicture();
void setWidePicture(bool wide);

// Whether to receive twice as many samples for a sharper picture, set in the menu. That needs an RTL8812BU or RTL8822BU
// with USB 3, and about twice the processor time. The receiver looks at it on its own, and says what became of it.
enum class HighDetailState
{
    // Not wanted, or no adapter so far.
    Unknown,
    On,
    // Wanted, but it is received with the normal one: the adapter or its port has no USB 3, or it did not work.
    NoUsb3,
};
bool highDetail();
void setHighDetail(bool high);
HighDetailState highDetailState();
void setHighDetailState(HighDetailState state);

// Whether the picture on the screen is an old one: the last good one stays there without a reception. Set by the receiver.
bool pictureStalled();
void setPictureStalled(bool stalled);

//===================================================================================
//===================================================================================
// How the picture is drawn, set in the menu. It is done on the way to the screen, so recordings are without it:
// by the video shader, or on Linux by PicturePainter without the GPU.
struct PictureSettings
{
    // The steps of each value go from -kSteps to kSteps, 0 leaves the picture as it is.
    static constexpr int kSteps = 2;

    // Enlarges the picture along its edges instead of evenly. The default on Linux is for a processor that is not known
    // to be fast enough, see IRuntimePlatformServices::prefersSharpAnalogByDefault().
#if defined(__ANDROID__)
    bool sharp_scaling = true;
#else
    bool sharp_scaling = false;
#endif
    int sharpness = 0;
    int brightness = 0;
    int contrast = 0;
    int saturation = 0;
};

PictureSettings pictureSettings();
void setPictureSettings(const PictureSettings& settings);

//===================================================================================
//===================================================================================
// What the steps for the colours come to. The defaults change nothing.
struct PictureColours
{
    // Multiples of the colour, and of the difference to a middle grey.
    float saturation = 1.0f;
    float contrast = 1.0f;
    // Added to a picture that goes from 0 to 1.
    float brightness = 0.0f;
};

PictureColours pictureColours(const PictureSettings& settings);
// The same for a picture in planes.
YuvChange yuvChange(const PictureColours& colours);
// Copies the pixels of an RGBA picture to RGB and changes their colours as the video shader does.
void copyPicture(const uint8_t* rgba, uint8_t* rgb, size_t pixels, const PictureColours& colours);

// Noise of the brightness in the present picture as a share of white, root mean square. The decoding
// thread sets it; the more there is, the less the shader sharpens.
float pictureNoise();
void setPictureNoise(float noise);

// Wi-Fi channel number the receiver is tuned to for an analog channel. See the definition.
int tuneChannel(int mhz);

// Highest gain and lowest gain the receiver is set to.
constexpr int kMinGainIndex = 0x1c;
constexpr int kMaxGainIndex = 0x5e;
// Gain index for samples with this root mean square; 1 dB less gain per step.
int nextGainIndex(int index, float level);

// Power of the signal at the antenna, as a multiple of the receiver's own noise, for samples with this
// root mean square at this gain. noise_level: see the definition.
float signalPower(int index, float level, float noise_level);
// The same as a share of the range from the weakest usable picture to a camera in the same room, 0 to 1,
// even in dB.
float signalStrength(float power);

//===================================================================================
//===================================================================================
// Whether to receive with one antenna or with both, for a receiver that can deliver the first antenna
// a second time instead of the other one. See the definition of update().
class AntennaChoice
{
public:
    // To be called every 100 ms with the power of the first antenna, as signalPower() gives it, whether there
    // is video, and how well the first antenna receives it (AnalogDecoder::Stats::antenna_snr_db). Returns
    // whether to use both antennas.
    bool update(float power, bool video, float snr_db);
    bool both() const { return m_both; }

private:
    bool m_both = false;
    int m_good_updates = 0;
    int m_updates_without_video = 0;
};

} // namespace gs::analog
