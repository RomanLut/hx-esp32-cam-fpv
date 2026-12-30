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

// Smooth and Normal share the same receiver rate. Only High requests USB 3 and twice as many samples.
enum class Detail
{
    Smooth,
    Normal,
    High,
};
Detail detail();
void setDetail(Detail value);
bool highDetail();

// The actual receiver state can differ from the requested detail when USB 3 is unavailable.
enum class HighDetailState
{
    // Not wanted, or no adapter so far.
    Unknown,
    On,
    // Wanted, but it is received with the normal one: the adapter or its port has no USB 3, or it did not work.
    NoUsb3,
};
HighDetailState highDetailState();
void setHighDetailState(HighDetailState state);

// Whether Smooth and Normal take pairs of the converters while the signal is strong, see gs_analog_pairs.h: finer detail over
// USB 2 for more work of the processor. Set in the menu.
bool finerDetails();
void setFinerDetails(bool wanted);
// Whether the adapter and the ground station can do that. True until an adapter says something else.
bool finerDetailsPossible();
void setFinerDetailsPossible(bool possible);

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

    // Negative softens, zero leaves the upscaled picture alone, positive sharpens.
    int sharpness = 0;
    int brightness = 0;
    int contrast = 0;
    int saturation = 0;

    float sharpnessGain() const
    {
        return static_cast<float>(sharpness) * (sharpness > 0 ? 0.6f : 0.4f);
    }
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
// Root mean square that the samples shall have. At a level of 170 the picture was clean and a signal ten times stronger still
// fits, for the time until the gain follows.
constexpr float kNormalLevel = 170.0f;
// Pairs of the converters have 8 bits only and no filter before them, which needs more gain. A pair of level 1 is received
// where a normal sample has this one: measured at the same gain, 7.1 to 7.4 with an RTL8822B and 7.6 with an RTL8822E.
constexpr float kPairLevel = 7.2f;
// 70 of 127. In recordings with half of that the picture had more noise, and with 136 samples of antenna A were cut off.
constexpr float kPairsLevel = 70.0f * kPairLevel;
// What the gain index is lower by for pairs, in steps of 1 dB.
constexpr int kPairsGain = 9;
// Gain index for samples with this root mean square; 1 dB less gain per step.
int nextGainIndex(int index, float level, float wanted = kNormalLevel);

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

//===================================================================================
//===================================================================================
// Whether to receive pairs of the converters instead of normal samples: they show finer detail, but need a stronger signal.
// See the definition of update().
class PairsChoice
{
public:
    // Signal to noise ratios in dB.
    struct Limits
    {
        // Normal samples of at least this ratio are changed to pairs.
        float strong = 24.0f;
        // Pairs of a lower ratio are given up.
        float weak = 18.0f;
    };

    PairsChoice() = default;
    explicit PairsChoice(const Limits& limits) : m_limits(limits) {}

    // To be called again and again with the time since the last call, whether the lines of a camera are received, their signal to
    // noise ratio and which samples that is of (AnalogDecoder::Stats). Returns whether to use pairs.
    bool update(float seconds, bool video, float snr_db, bool of_pairs);
    bool pairs() const { return m_pairs; }

private:
    static constexpr float kFirstWait = 1.0f;

    Limits m_limits;
    bool m_pairs = false;
    // How long the signal has been strong, or how long the pairs have been in use.
    float m_time = 0;
    // So long it has to be strong first.
    float m_wait = kFirstWait;
};

} // namespace gs::analog
