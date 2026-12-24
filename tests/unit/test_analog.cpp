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
    CHECK(std::fabs(stats.snr_db - 14.0f) < 2.5f);
    REQUIRE(reception.fields.size() >= 5);
    CHECK(pictureError(reception.fields.back()).second < 0.08f);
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
