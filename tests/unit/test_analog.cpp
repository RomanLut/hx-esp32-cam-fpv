#include "test_framework.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "analog_signal.h"
#include "gs_analog_decoder.h"
#include "gs_analog_radio.h"

using gs::analog::AnalogDecoder;

namespace
{

constexpr size_t kBlock = 8192;

//===================================================================================
//===================================================================================
// Grey steps from left to right, a dark upper left corner and a bright line across.
float testPicture(float x, float y)
{
    if (x < 0.25f && y < 0.25f)
    {
        return 0.05f;
    }
    if (y > 0.70f && y < 0.75f)
    {
        return 0.95f;
    }
    return 0.15f + 0.2f * std::floor(x * 4.0f);
}

//===================================================================================
//===================================================================================
// A decoded field with its own copy of the pixels.
struct Picture
{
    int width = 0;
    int height = 0;
    bool pal = false;
    bool second = false;
    std::vector<uint8_t> pixels;

    float at(float x, float y) const
    {
        const int column = std::clamp(static_cast<int>(x * static_cast<float>(width)), 0, width - 1);
        const int row = std::clamp(static_cast<int>(y * static_cast<float>(height)), 0, height - 1);
        return static_cast<float>(pixels[static_cast<size_t>(row * width + column)]) / 255.0f;
    }
};

//===================================================================================
//===================================================================================
// Decodes a signal and keeps its fields.
class Reception
{
public:
    Reception()
        : m_decoder([this](const AnalogDecoder::Field& field)
          {
              fields.push_back({field.width, field.height, field.pal, field.second,
                                std::vector<uint8_t>(field.pixels, field.pixels + field.width * field.height)});
          })
    {
    }

    void receive(AnalogSignal& signal, int blocks)
    {
        for (int n = 0; n < blocks; n++)
        {
            m_decoder.push(signal.read(kBlock).data(), kBlock);
        }
    }

    AnalogDecoder& decoder() { return m_decoder; }

    std::vector<Picture> fields;

private:
    AnalogDecoder m_decoder;
};

//===================================================================================
//===================================================================================
// Largest and mean difference from testPicture() in the middle of its areas.
std::pair<float, float> pictureError(const Picture& picture)
{
    float worst = 0.0f;
    float sum = 0.0f;
    int count = 0;
    for (float y : {0.1f, 0.2f, 0.35f, 0.5f, 0.6f, 0.725f, 0.85f, 0.95f})
    {
        for (float x : {0.12f, 0.37f, 0.62f, 0.87f})
        {
            const float error = std::fabs(picture.at(x, y) - testPicture(x, y));
            worst = std::max(worst, error);
            sum += error;
            count++;
        }
    }
    return {worst, sum / static_cast<float>(count)};
}

//===================================================================================
//===================================================================================
// White, yellow, cyan, green, magenta, red, blue and black at three quarters of the full size.
std::array<float, 3> colourBars(float x, float)
{
    const int bar = std::clamp(static_cast<int>(x * 8.0f), 0, 7);
    return {(bar & 2) == 0 ? 0.75f : 0.0f, (bar & 4) == 0 ? 0.75f : 0.0f, (bar & 1) == 0 ? 0.75f : 0.0f};
}

//===================================================================================
//===================================================================================
// Decodes a signal in colour and keeps the last picture as it is shown.
class ColourReception
{
public:
    ColourReception()
        : m_decoder([this](const AnalogDecoder::Field& field)
          {
              fields++;
              coloured = field.colour_u != nullptr;
              m_width = field.width;
              m_height = field.height;
              m_rgba.resize(static_cast<size_t>(4 * field.width * field.height));
              gs::analog::drawField(field, m_rgba.data());
          })
    {
        m_decoder.setColour(true);
    }

    void receive(AnalogSignal& signal, int blocks)
    {
        for (int n = 0; n < blocks; n++)
        {
            m_decoder.push(signal.read(kBlock).data(), kBlock);
        }
    }

    // Largest difference in the middle of the bars, over areas large enough for the noise to cancel.
    float worstError(const AnalogSignal::Colours& colours) const
    {
        float worst = 0.0f;
        for (int bar = 0; bar < 8; bar++)
        {
            for (const float y : {0.1f, 0.5f, 0.9f})
            {
                const float x = (static_cast<float>(bar) + 0.5f) / 8.0f;
                const std::array<float, 3> wanted = colours(x, y);
                const int column = static_cast<int>(x * static_cast<float>(m_width));
                const int row = static_cast<int>(y * static_cast<float>(m_height));
                for (size_t part = 0; part < 3; part++)
                {
                    float sum = 0.0f;
                    for (int n = 0; n < 64; n++)
                    {
                        const int place = (row + n / 8) * m_width + column - 4 + n % 8;
                        sum += static_cast<float>(m_rgba[static_cast<size_t>(4 * place) + part]) / 255.0f / 64.0f;
                    }
                    worst = std::max(worst, std::fabs(sum - wanted[part]));
                }
            }
        }
        return worst;
    }

    // Largest difference between the red, green and blue of a pixel, away from the edges.
    float largestColour() const
    {
        int largest = 0;
        for (int row = 10; row < m_height - 10; row++)
        {
            for (int column = 10; column < m_width - 10; column++)
            {
                const uint8_t* pixel = &m_rgba[static_cast<size_t>(4 * (row * m_width + column))];
                const auto [low, high] = std::minmax({pixel[0], pixel[1], pixel[2]});
                largest = std::max(largest, high - low);
            }
        }
        return static_cast<float>(largest) / 255.0f;
    }

    // Largest difference of a single green value from the mean of its bar: dots of the carrier.
    float dots() const
    {
        float worst = 0.0f;
        for (int bar = 0; bar < 8; bar++)
        {
            const int column = m_width * (2 * bar + 1) / 16 - 6;
            float sum = 0.0f;
            float low = 255.0f;
            float high = 0.0f;
            for (int n = 0; n < 144; n++)
            {
                const float value = static_cast<float>(m_rgba[static_cast<size_t>(4 * ((100 + n / 12) * m_width + column + n % 12) + 1)]);
                sum += value / 144.0f;
                low = std::min(low, value);
                high = std::max(high, value);
            }
            worst = std::max({worst, high - sum, sum - low});
        }
        return worst / 255.0f;
    }

    AnalogDecoder& decoder() { return m_decoder; }

    int fields = 0;
    bool coloured = false;

private:
    int m_width = 0;
    int m_height = 0;
    std::vector<uint8_t> m_rgba;
    AnalogDecoder m_decoder;
};

} // namespace

TEST(Analog, DecodesBothStandards)
{
    for (const bool pal : {false, true})
    {
        AnalogSignal signal(pal, testPicture);
        signal.setOffset(1.3);
        Reception reception;
        reception.receive(signal, 92);                // 150 ms
        const AnalogDecoder::Stats stats = reception.decoder().stats();
        CHECK(stats.locked);
        CHECK_EQ(stats.pal, pal);
        CHECK_EQ(stats.acquisitions, 1u);
        CHECK(stats.snr_db > 25.0f);
        REQUIRE(reception.fields.size() >= 5);
        for (size_t n = 1; n < reception.fields.size(); n++)
        {
            const Picture& field = reception.fields[n];
            CHECK_EQ(field.pal, pal);
            CHECK_EQ(field.width, pal ? 384 : 320);
            CHECK_EQ(field.height, pal ? 288 : 240);
            CHECK(field.second != reception.fields[n - 1].second);
            CHECK(pictureError(field).first < 0.08f);
        }
    }
}

// Where the receiver is tuned beside the channel must not matter: the samples show the frequency
// only up to a multiple of 5 MHz.
TEST(Analog, DecodesAtEveryOffset)
{
    for (const double offset : {-2.0, -0.6, 0.0, 1.0, 2.4, 5.7})
    {
        AnalogSignal signal(false, testPicture);
        signal.setOffset(offset);
        Reception reception;
        reception.receive(signal, 50);
        REQUIRE(reception.fields.size() >= 2);
        CHECK(pictureError(reception.fields.back()).first < 0.08f);
    }
}

TEST(Analog, WeakSignalKeepsItsPicture)
{
    AnalogSignal signal(false, testPicture);
    signal.setOffset(0.4);
    signal.setNoise(0.2f);                            // 14 dB
    Reception reception;
    reception.receive(signal, 92);
    const AnalogDecoder::Stats stats = reception.decoder().stats();
    CHECK_EQ(stats.acquisitions, 1u);
    // Two antennas give 3 dB more than one.
    CHECK(std::fabs(stats.snr_db - 17.0f) < 2.5f);
    REQUIRE(reception.fields.size() >= 5);
    CHECK(pictureError(reception.fields.back()).second < 0.08f);
}

// Where the paths of the signal cancel each other at one antenna, the other one has to do alone. It may
// change at any time, and the picture may also begin with one bad antenna.
TEST(Analog, OneAntennaIsEnough)
{
    for (const bool pal : {false, true})
    {
        for (const bool bad_a : {false, true})
        {
            AnalogSignal signal(pal, testPicture);
            signal.setOffset(0.4);
            const float noise = 0.5f;                 // 6 dB
            signal.setNoise(bad_a ? noise : 0.05f, bad_a ? 0.05f : noise);
            Reception reception;
            reception.receive(signal, 60);
            REQUIRE(reception.fields.size() >= 3);
            CHECK(pictureError(reception.fields.back()).first < 0.15f);
            signal.setNoise(bad_a ? 0.05f : noise, bad_a ? noise : 0.05f);
            reception.receive(signal, 40);
            CHECK(pictureError(reception.fields.back()).first < 0.15f);
            CHECK_EQ(reception.decoder().stats().acquisitions, 1u);
        }
    }
}

// There must be no picture of noise.
TEST(Analog, NoSignalGivesNoPicture)
{
    AnalogSignal signal(false, testPicture);
    signal.setNoise(100.0f);
    Reception reception;
    reception.receive(signal, 200);
    CHECK_EQ(reception.fields.size(), 0u);
    CHECK_EQ(reception.decoder().stats().acquisitions, 0u);
}

// Samples that got lost on the way cost only the lines in the gap: the picture does not roll.
TEST(Analog, GoesOnAfterAGap)
{
    for (const bool pal : {false, true})
    {
        AnalogSignal signal(pal, testPicture);
        signal.setOffset(-0.8);
        Reception reception;
        reception.receive(signal, 40);
        const size_t before = reception.fields.size();
        for (const size_t gap : {kBlock, 7 * kBlock, 25 * kBlock})
        {
            signal.skip(gap);
            reception.decoder().skip(gap);
            reception.receive(signal, 25);
        }
        CHECK_EQ(reception.decoder().stats().acquisitions, 1u);
        REQUIRE(reception.fields.size() >= before + 4);
        CHECK(pictureError(reception.fields.back()).first < 0.08f);
    }
}

TEST(Analog, FollowsAChangeOfTheCamera)
{
    AnalogSignal ntsc(false, testPicture);
    AnalogSignal pal(true, testPicture);
    pal.setOffset(1.7);
    Reception reception;
    reception.receive(ntsc, 40);
    CHECK(!reception.decoder().stats().pal);
    reception.receive(pal, 92);
    CHECK(reception.decoder().stats().pal);
    REQUIRE(!reception.fields.empty());
    CHECK(reception.fields.back().pal);
    CHECK(pictureError(reception.fields.back()).first < 0.08f);

    reception.decoder().reset();
    CHECK(!reception.decoder().stats().locked);
}

// A sloping edge must lie at the same height in both fields, or the picture trembles.
TEST(Analog, BothFieldsLieAtTheSameHeight)
{
    // Steep enough that rounding does not matter: 3.4 brighter from row to row.
    AnalogSignal signal(false, [](float, float y) { return 0.1f + 0.8f * (4.0f * y - std::floor(4.0f * y)); });
    std::array<std::optional<double>, 2> means;
    AnalogDecoder decoder([&means](const AnalogDecoder::Field& field)
    {
        std::vector<uint8_t> rgba(static_cast<size_t>(4 * field.width * field.height));
        gs::analog::drawField(field, rgba.data());
        double sum = 0.0;
        for (int row = 65; row < 115; row++)
        {
            const uint8_t* pixel = &rgba[static_cast<size_t>(4 * (row * field.width + field.width / 2))];
            CHECK_EQ(pixel[0], pixel[2]);
            CHECK_EQ(pixel[3], 255);
            sum += pixel[1];
        }
        means[field.second ? 1 : 0] = sum / 50;
    });
    for (int n = 0; n < 92; n++)
    {
        decoder.push(signal.read(kBlock).data(), kBlock);
    }
    REQUIRE(means[0].has_value() && means[1].has_value());
    // Half a line would be 1.7.
    CHECK(std::fabs(*means[0] - *means[1]) < 0.4);
}

// The colour bars come out as they were sent, also from a camera with a weak carrier.
TEST(Analog, DecodesColour)
{
    for (const float carrier : {1.0f, 0.25f})
    {
        for (const bool pal : {false, true})
        {
            AnalogSignal signal(pal, testPicture);
            signal.setColours(colourBars, carrier);
            signal.setOffset(pal ? -1.4 : 0.3);
            ColourReception reception;
            reception.receive(signal, 184);
            CHECK_EQ(reception.decoder().stats().colour, 1.0f);
            CHECK(std::fabs(reception.decoder().stats().burst_mhz - 1.05f * carrier) < 0.25f * carrier);
            CHECK_EQ(reception.decoder().stats().pal, pal);
            CHECK(reception.worstError(colourBars) < 0.08f);
            CHECK(reception.dots() < 0.03f);
        }
    }
}

// An offset in the receiver turns the phase with the signal. Without its correction a grey slope has
// coloured rings.
TEST(Analog, ReceiverErrorsGiveNoColour)
{
    const auto slope = [](float x, float)
    {
        const float grey = 0.1f + 0.8f * x;
        return std::array<float, 3>{grey, grey, grey};
    };
    AnalogSignal signal(false, testPicture);
    signal.setColours(slope, 0.25f);
    signal.setReceiverError(24.0f, -5.0f, 1.03f);
    ColourReception reception;
    reception.receive(signal, 150);
    CHECK_EQ(reception.decoder().stats().colour, 1.0f);
    CHECK(reception.largestColour() < 0.06f);
}

// Lost samples turn the carrier by an unknown number of turns unless it is followed exactly.
TEST(Analog, ColourGoesOnAfterAGap)
{
    for (const bool pal : {false, true})
    {
        AnalogSignal signal(pal, testPicture);
        signal.setColours(colourBars);
        ColourReception reception;
        reception.receive(signal, 100);
        for (const size_t gap : {kBlock, 25 * kBlock})
        {
            signal.skip(gap);
            reception.decoder().skip(gap);
            reception.receive(signal, 25);
            CHECK(reception.worstError(colourBars) < 0.1f);
        }
    }
}

// The mean over some fields must not leave the old colour behind where the picture changes.
TEST(Analog, ColourFollowsAMovement)
{
    bool turned = false;
    const auto picture = [&turned](float x, float y) { return colourBars(turned ? 1.0f - x : x, y); };
    AnalogSignal signal(false, testPicture);
    signal.setColours(picture);
    ColourReception reception;
    reception.receive(signal, 100);
    turned = true;
    reception.receive(signal, 22);                    // two fields
    CHECK(reception.worstError(picture) < 0.12f);
}

// Without a carrier, or with one lost in the noise, there are no colours of noise.
TEST(Analog, StaysBlackAndWhiteWithoutColour)
{
    AnalogSignal grey(false, testPicture);
    AnalogSignal grey_with_noise(false, testPicture);
    grey_with_noise.setNoise(0.1f);
    AnalogSignal weak(false, testPicture);
    weak.setColours(colourBars, 0.15f);
    weak.setNoise(0.2f);
    AnalogSignal pal(true, testPicture);
    for (AnalogSignal* signal : {&grey, &grey_with_noise, &weak, &pal})
    {
        ColourReception reception;
        reception.receive(*signal, 92);
        CHECK(reception.fields > 5);
        CHECK_EQ(reception.decoder().stats().colour, 0.0f);
        CHECK(!reception.coloured);
    }
    // Nor when it is switched off.
    AnalogSignal colour(false, testPicture);
    colour.setColours(colourBars);
    ColourReception reception;
    reception.decoder().setColour(false);
    reception.receive(colour, 92);
    CHECK(reception.fields > 5);
    CHECK(!reception.coloured);
}

TEST(Analog, Channels)
{
    const std::vector<gs::analog::Channel>& channels = gs::analog::channels();
    CHECK_EQ(channels.size(), 48u);
    std::set<std::string> names;
    for (const gs::analog::Channel& channel : channels)
    {
        names.insert(channel.name);
        CHECK_EQ(channels[static_cast<size_t>(gs::analog::channelIndex(channel.name))].mhz, channel.mhz);
        // Far enough from the frequency the receiver is tuned to, and within its 20 MHz.
        const int offset = std::abs(channel.mhz - 5000 - 5 * gs::analog::tuneChannel(channel.mhz));
        CHECK(offset >= 5 && offset <= 7);
    }
    CHECK_EQ(names.size(), channels.size());
    CHECK_EQ(channels[static_cast<size_t>(gs::analog::channelIndex("A3"))].mhz, 5825);
    CHECK_EQ(gs::analog::tuneChannel(5825), 164);
    CHECK_EQ(gs::analog::channelIndex(""), -1);
    CHECK_EQ(gs::analog::channelIndex("A9"), -1);

    gs::analog::selectChannel(1000);
    CHECK_EQ(gs::analog::selectedChannel(), 47);
    gs::analog::selectChannel(-1);
    CHECK_EQ(gs::analog::selectedChannel(), 0);
}

// From either end the gain gets to a level near the wanted one, and stays there.
TEST(Analog, GainSettles)
{
    for (const float strength : {0.5f, 20.0f, 170.0f, 5000.0f, 60000.0f})
    {
        for (int index : {gs::analog::kMinGainIndex, gs::analog::kMaxGainIndex})
        {
            const auto level = [&]()
            {
                // The strength is the level at index 0x38. Samples end at 2047.
                return std::min(strength * std::pow(10.0f, static_cast<float>(0x38 - index) / 20.0f), 2000.0f);
            };
            for (int n = 0; n < 8; n++)
            {
                index = gs::analog::nextGainIndex(index, level());
            }
            CHECK_EQ(gs::analog::nextGainIndex(index, level()), index);
            const bool at_the_end = index == gs::analog::kMinGainIndex || index == gs::analog::kMaxGainIndex;
            CHECK(at_the_end || (level() > 110.0f && level() < 250.0f));
        }
    }
}
