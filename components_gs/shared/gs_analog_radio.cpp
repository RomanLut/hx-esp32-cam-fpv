#include "gs_analog_radio.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>

#include "gs_analog_neon.h"

namespace gs::analog
{
namespace
{

std::atomic<int> s_selected_channel = {0};
std::atomic<bool> s_wide_picture = {false};
std::atomic<Detail> s_detail = {Detail::Normal};
std::atomic<bool> s_finer_details = {true};
std::atomic<bool> s_finer_details_possible = {true};
std::atomic<HighDetailState> s_high_detail_state = {HighDetailState::Unknown};
std::atomic<bool> s_picture_stalled = {false};
std::atomic<float> s_picture_noise = {0.0f};
// Guards the settings of the picture: they are too large for an atomic.
std::mutex s_picture_settings_mutex;
PictureSettings s_picture_settings;

//===================================================================================
//===================================================================================
// The numbers of copyPicture(): shares of the pixel itself and of its red, green and blue, and what is added.
struct PictureShares
{
    int16_t own;
    std::array<int16_t, 3> grey;
    int16_t rest;
};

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
// Whether the picture of the camera is 16:9 and not 4:3.
bool widePicture()
{
    return s_wide_picture;
}

//===================================================================================
//===================================================================================
// Chooses the shape of the picture. It changes with the next field.
void setWidePicture(bool wide)
{
    s_wide_picture = wide;
}

//===================================================================================
//===================================================================================
// The requested interpolation or capture mode.
Detail detail()
{
    return s_detail;
}

//===================================================================================
//===================================================================================
// Changing between Smooth and Normal affects the next picture without interrupting reception.
void setDetail(Detail value)
{
    s_detail = value;
}

//===================================================================================
//===================================================================================
// Only transitions into or out of High require a change of receiver rate.
bool highDetail()
{
    return detail() == Detail::High;
}

//===================================================================================
//===================================================================================
// The setting of the menu, which does not count for High.
bool finerDetails()
{
    return s_finer_details;
}

//===================================================================================
//===================================================================================
// The receiver starts the channel anew for it, as for High.
void setFinerDetails(bool wanted)
{
    s_finer_details = wanted;
}

//===================================================================================
//===================================================================================
// What the receiver told last, for the menu.
bool finerDetailsPossible()
{
    return s_finer_details_possible;
}

//===================================================================================
//===================================================================================
// Called by the receiver for each adapter.
void setFinerDetailsPossible(bool possible)
{
    s_finer_details_possible = possible;
}

//===================================================================================
//===================================================================================
// Whether there is one, for the menu.
HighDetailState highDetailState()
{
    return s_high_detail_state;
}

//===================================================================================
//===================================================================================
// Set by the receiver.
void setHighDetailState(HighDetailState state)
{
    s_high_detail_state = state;
}

//===================================================================================
//===================================================================================
// Whether to draw the red frame around the picture.
bool pictureStalled()
{
    return s_picture_stalled;
}

//===================================================================================
//===================================================================================
// Set by the receiver, also on the threads of the decoder.
void setPictureStalled(bool stalled)
{
    s_picture_stalled = stalled;
}

//===================================================================================
//===================================================================================
// How the picture shall be drawn.
PictureSettings pictureSettings()
{
    std::lock_guard<std::mutex> lock(s_picture_settings_mutex);
    return s_picture_settings;
}

//===================================================================================
//===================================================================================
// Changes how the picture is drawn, from the next one on. Values out of range are limited: they can
// come from a settings file.
void setPictureSettings(const PictureSettings& settings)
{
    PictureSettings limited = settings;
    for (int* value : {&limited.sharpness, &limited.brightness, &limited.contrast, &limited.saturation})
    {
        *value = std::clamp(*value, -PictureSettings::kSteps, PictureSettings::kSteps);
    }
    std::lock_guard<std::mutex> lock(s_picture_settings_mutex);
    s_picture_settings = limited;
}

//===================================================================================
//===================================================================================
// Turns the steps of the menu into numbers. The lowest saturation is black and white.
PictureColours pictureColours(const PictureSettings& settings)
{
    PictureColours result;
    result.saturation = 1.0f + 0.5f * static_cast<float>(settings.saturation);
    result.contrast = 1.0f + 0.15f * static_cast<float>(settings.contrast);
    result.brightness = 0.06f * static_cast<float>(settings.brightness);
    return result;
}

//===================================================================================
//===================================================================================
// The colours are differences to the brightness there, so the saturation only concerns them.
YuvChange yuvChange(const PictureColours& colours)
{
    return {colours.contrast, 255.0f * (0.5f - 0.5f * colours.contrast + colours.brightness), colours.contrast * colours.saturation};
}

//===================================================================================
//===================================================================================
// The end of adjustedPicture() in gs_video_shader_renderer.cpp, in 16 bit numbers: a share of the pixel, a share of
// its brightness and a constant. The Radxa shows such a picture without the GPU, which saves more than 30 ms.
void copyPicture(const uint8_t* rgba, uint8_t* rgb, size_t pixels, const PictureColours& colours)
{
    // The shares are up to 2.6, and a product loses 15 bits: pixels with 6 more bits become sums with 4 more.
    const auto share = [](float value)
    {
        return static_cast<int16_t>(std::lround(8192.0f * value));
    };
    const float grey = colours.contrast * (1.0f - colours.saturation);
    const PictureShares shares = {
        share(colours.contrast * colours.saturation),
        {share(0.299f * grey), share(0.587f * grey), share(0.114f * grey)},
        static_cast<int16_t>(std::lround(16.0f * 255.0f * (0.5f - 0.5f * colours.contrast + colours.brightness))),
    };
    size_t n = 0;
#if GS_ANALOG_NEON
    n = neon::copyPicture(rgba, rgb, pixels, shares);
#endif
    const auto product = [](int value, int16_t factor)
    {
        return (64 * value * factor + (1 << 14)) >> 15;
    };
    // Written out for each colour: so the compiler makes vector instructions of it, which is six times faster.
    for (; n < pixels; n++)
    {
        const int r = rgba[4 * n];
        const int g = rgba[4 * n + 1];
        const int b = rgba[4 * n + 2];
        const int same = product(r, shares.grey[0]) + product(g, shares.grey[1]) + product(b, shares.grey[2]) + shares.rest + 8;
        rgb[3 * n] = static_cast<uint8_t>(std::clamp((product(r, shares.own) + same) >> 4, 0, 255));
        rgb[3 * n + 1] = static_cast<uint8_t>(std::clamp((product(g, shares.own) + same) >> 4, 0, 255));
        rgb[3 * n + 2] = static_cast<uint8_t>(std::clamp((product(b, shares.own) + same) >> 4, 0, 255));
    }
}

//===================================================================================
//===================================================================================
// The noise of the present picture.
float pictureNoise()
{
    return s_picture_noise;
}

//===================================================================================
//===================================================================================
// Tells the noise of the pictures that follow.
void setPictureNoise(float noise)
{
    s_picture_noise = noise;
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
// The samples reach from -2048 to 2047.
int nextGainIndex(int index, float level, float wanted)
{
    constexpr float kTolerated = 3.0f;
    const float db = 20.0f * std::log10(std::max(level, 1.0f) / wanted);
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
// in the level and the gain together. noise_level is what the receiver gives without a signal at the
// highest gain: its own noise.
float signalPower(int index, float level, float noise_level)
{
    const float ratio = level / noise_level;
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

//===================================================================================
//===================================================================================
// The decoder tells white from black by how far the signal turns in the 175 ns between the two halves of
// a sample. For one antenna taken twice that depends on the filters only. Between two antennas the
// echoes of the room change it, for each frequency differently, and in bad places so much that bright
// areas become black. So the second antenna is for a first one that is too weak for a clean picture.
// The colour is unsteady for a few fields after a change: it must not go back and forth.
//
// The first antenna may also hear another transmitter that is stronger than the camera, which only the
// second one receives. So a strong first antenna without video is not enough, and with both antennas it has
// to receive the video itself before the second one is given up.
bool AntennaChoice::update(float power, bool video, float snr_db)
{
    constexpr float kWeak = 100.0f;      // 20 dB
    constexpr float kStrong = 400.0f;    // 26 dB
    constexpr float kUsableSnrDb = 14.0f;
    constexpr int kGoodUpdates = 20;
    // Finding the video takes a part of a second.
    constexpr int kMissingUpdates = 10;
    if (!m_both)
    {
        m_updates_without_video = video ? 0 : m_updates_without_video + 1;
        m_both = power < kWeak || m_updates_without_video >= kMissingUpdates;
        m_good_updates = 0;
        return m_both;
    }
    m_good_updates = power > kStrong && video && snr_db > kUsableSnrDb ? m_good_updates + 1 : 0;
    m_both = m_good_updates < kGoodUpdates;
    m_updates_without_video = 0;
    return m_both;
}

//===================================================================================
//===================================================================================
// Pairs make a better picture down to about 21 dB. At 34 dB both kinds of samples show the same ratio, but with a weak signal it
// falls faster with pairs. So each kind has a limit of its own.
//
// Back as soon as the ratio is known, as a weak signal makes dots, but to the pairs only after a while. Where they do not last, for example because
// of a transmitter beside the channel, which the filters keep away from normal samples only, that while becomes longer each time:
// the picture must not change back and forth.
bool PairsChoice::update(float seconds, bool video, float snr_db, bool of_pairs)
{
    constexpr float kLasting = 10.0f;
    constexpr float kLongestWait = 30.0f;
    // The decoder follows the ratio of the pairs over some 500 lines and keeps it while there are none. So right after a change it
    // is that of the pairs before, or of very few lines. Seen with a camera that had been gone for a moment: the old 8 dB ended
    // the pairs of a 35 dB signal within 20 ms, eight times in a row. A quarter of a second is 3900 lines.
    constexpr float kSettling = 0.25f;
    if (!m_pairs)
    {
        // A ratio of pairs is from before the change.
        m_time = video && !of_pairs && snr_db >= m_limits.strong ? m_time + seconds : 0.0f;
        if (m_time >= m_wait)
        {
            m_pairs = true;
            m_time = 0.0f;
        }
        return m_pairs;
    }
    m_time += seconds;
    if (m_time >= kLasting)
    {
        m_wait = kFirstWait;
    }
    if (!video || (of_pairs && m_time > kSettling && snr_db < m_limits.weak))
    {
        m_wait = m_time < kLasting ? std::min(2.0f * m_wait, kLongestWait) : kFirstWait;
        m_pairs = false;
        m_time = 0.0f;
    }
    return m_pairs;
}

} // namespace gs::analog
