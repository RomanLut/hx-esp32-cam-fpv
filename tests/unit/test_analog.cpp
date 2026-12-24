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

// The time between the antennas tells the frequency. Echoes change it: with a real camera by 40 ns within
// a few fields, while somebody walked by. Beyond 200 ns black and white change places, and there is no
// noise that would warn of it: the decoder has to learn what the echoes do.
TEST(Analog, EchoesMayMoveTheAntennasApart)
{
    // White strokes with black edges, like the text of an OSD, on a grey ground.
    const auto text = [](float x, float y)
    {
        const float place = x * 24.0f - std::floor(x * 24.0f);
        const bool row = y * 12.0f - std::floor(y * 12.0f) > 0.5f;
        return !row || place > 0.4f ? 0.3f + 0.4f * y : place > 0.1f && place < 0.3f ? 1.0f : 0.0f;
    };
    for (const bool pal : {false, true})
    {
        AnalogSignal clean(pal, text);
        AnalogSignal echoed(pal, text);
        clean.setNoise(0.03f);
        echoed.setNoise(0.03f);
        Reception expected;
        Reception reception;
        for (int block = 0; block < 90; block++)
        {
            // A fade within three fields.
            echoed.setEcho(0.7f * std::min(static_cast<float>(block) / 40.0f, 1.0f), 2, 0.4);
            expected.receive(clean, 1);
            reception.receive(echoed, 1);
        }
        CHECK_EQ(reception.decoder().stats().acquisitions, 1u);
        REQUIRE(reception.fields.size() >= 5);
        REQUIRE(reception.fields.size() == expected.fields.size());
        int wrong = 0;
        int all = 0;
        for (size_t n = reception.fields.size() - 3; n < reception.fields.size(); n++)
        {
            const std::vector<uint8_t>& pixels = reception.fields[n].pixels;
            for (size_t place = 0; place < pixels.size(); place++)
            {
                wrong += std::abs(pixels[place] - expected.fields[n].pixels[place]) > 80 ? 1 : 0;
                all++;
            }
        }
        // Without learning it was more than a third.
        CHECK(wrong * 50 < all);
    }
}

// While an echo makes the frequency uncertain, the fields still have to begin at the right half line: one
// beside it, and the picture jumps by a row.
TEST(Analog, FieldsKeepTheirPlaceWithEchoes)
{
    for (const bool pal : {false, true})
    {
        AnalogSignal clean(pal, testPicture);
        AnalogSignal echoed(pal, testPicture);
        clean.setNoise(0.03f);
        echoed.setNoise(0.03f);
        Reception expected;
        Reception reception;
        for (int block = 0; block < 200; block++)
        {
            // Up to the opposite phase, where there is least of the signal.
            const double turns = 0.25 + 0.3 * std::max(block - 40, 0) / 160.0;
            echoed.setEcho(0.7f * std::min(static_cast<float>(block) / 40.0f, 1.0f), 1, turns);
            expected.receive(clean, 1);
            reception.receive(echoed, 1);
        }
        CHECK_EQ(reception.decoder().stats().acquisitions, 1u);
        REQUIRE(reception.fields.size() == expected.fields.size());
        REQUIRE(reception.fields.size() >= 10);
        for (size_t n = 0; n < reception.fields.size(); n++)
        {
            CHECK_EQ(reception.fields[n].second, expected.fields[n].second);
        }
    }
}

// Samples of zero have no noise either, and must not count as a perfect signal.
TEST(Analog, DeadAntennaIsLeftOut)
{
    // Without white, which one antenna cannot tell from black.
    const auto steps = [](float x, float) { return 0.15f + 0.15f * std::floor(x * 4.0f); };
    for (const int dead : {0, 1})
    {
        AnalogSignal signal(true, steps);
        signal.setNoise(0.05f);
        Reception reception;
        reception.receive(signal, 60);
        signal.setDead(dead);
        reception.receive(signal, 60);
        CHECK_EQ(reception.decoder().stats().acquisitions, 1u);
        REQUIRE(reception.fields.size() >= 6);
        for (const float x : {0.12f, 0.37f, 0.62f, 0.87f})
        {
            CHECK(std::fabs(reception.fields.back().at(x, 0.5f) - steps(x, 0.5f)) < 0.1f);
        }
    }
}

// The samples may come in pieces of any size.
TEST(Analog, PiecesOfAnySize)
{
    AnalogSignal signal(true, testPicture);
    signal.setNoise(0.05f);
    Reception reception;
    reception.receive(signal, 30);
    for (int n = 0; n < 40; n++)
    {
        signal.skip(kBlock + static_cast<size_t>(n) * 7);
        reception.decoder().skip(kBlock + static_cast<size_t>(n) * 7);
        for (int piece = 0; piece < 60; piece++)
        {
            reception.decoder().push(signal.read(10).data(), 10);
        }
    }
    reception.receive(signal, 40);
    CHECK_EQ(reception.decoder().stats().acquisitions, 1u);
    CHECK(pictureError(reception.fields.back()).first < 0.08f);

    // One piece in which the signal ends: 130 lines, then only noise.
    AnalogDecoder decoder([](const AnalogDecoder::Field&) {});
    std::vector<uint64_t> samples = signal.read(130 * 320);
    std::mt19937_64 random(1);
    for (int n = 0; n < 400 * 320; n++)
    {
        samples.push_back(random() & 0x0ff0ff0ff0ffull);
    }
    decoder.push(samples.data(), samples.size());
    CHECK(!decoder.stats().locked);
    CHECK(decoder.stats().acquisitions <= 2u);
}

// After a reset, and after a change of the camera, nothing of the old picture may come back.
TEST(Analog, ForgetsTheOldColours)
{
    const auto turned = [](float x, float y) { return colourBars(1.0f - x, y); };
    for (const bool reset : {false, true})
    {
        AnalogSignal ntsc(false, testPicture);
        ntsc.setColours(turned);
        AnalogSignal pal(true, testPicture);
        pal.setColours([](float, float) { return std::array<float, 3>{0.4f, 0.4f, 0.4f}; });
        ColourReception reception;
        reception.receive(ntsc, 100);
        if (reset)
        {
            reception.decoder().reset();
        }
        const int before = reception.fields;
        while (reception.fields < before + 2 || !reception.decoder().stats().pal)
        {
            reception.receive(pal, 1);
        }
        CHECK(reception.largestColour() < 0.25f);
    }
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

// White letters look darker than black when nothing but one antenna tells about them. No camera sends
// that, so they have to stay white. With the depth of a real PAL camera: white of one with more is nearer
// to 5 MHz above black, and with a single antenna nothing tells the two apart.
TEST(Analog, WhiteLettersStayWhite)
{
    const auto text = [](float x, float y)
    {
        const float place = x * 24.0f - std::floor(x * 24.0f);
        const bool row = y * 12.0f - std::floor(y * 12.0f) > 0.5f;
        return !row || place > 0.4f ? 0.3f + 0.4f * y : place > 0.1f && place < 0.3f ? 1.0f : 0.0f;
    };
    for (const bool bad_a : {false, true})
    {
        AnalogSignal clean(true, text);
        AnalogSignal weak(true, text);
        clean.setDepth(1.8);
        weak.setDepth(1.8);
        clean.setNoise(0.03f);
        weak.setNoise(bad_a ? 1.0f : 0.05f, bad_a ? 0.05f : 1.0f);
        Reception expected;
        Reception reception;
        expected.receive(clean, 60);
        reception.receive(weak, 60);
        REQUIRE(reception.fields.size() >= 3);
        REQUIRE(reception.fields.size() == expected.fields.size());
        int white = 0;
        int dark = 0;
        for (size_t place = 0; place < expected.fields.back().pixels.size(); place++)
        {
            if (expected.fields.back().pixels[place] > 200)
            {
                white++;
                dark += reception.fields.back().pixels[place] < 120 ? 1 : 0;
            }
        }
        REQUIRE(white > 1000);
        CHECK(dark * 100 < white);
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
    for (const bool moving : {false, true})
    {
        // Steep enough that rounding does not matter: 3.4 brighter from row to row. What moves is a second
        // brightness in every other frame.
        int fields = 0;
        const auto lifted = [&fields, moving] { return moving && fields / 2 % 2 != 0; };
        AnalogSignal signal(false, [&lifted](float, float y) { return (lifted() ? 0.18f : 0.02f) + 0.8f * (4.0f * y - std::floor(4.0f * y)); });
        std::array<std::array<std::optional<double>, 2>, 2> means;
        AnalogDecoder decoder([&](const AnalogDecoder::Field& field)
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
            means[lifted() ? 1 : 0][field.second ? 1 : 0] = sum / 50;
            fields++;
        });
        for (int n = 0; n < 92; n++)
        {
            decoder.push(signal.read(kBlock).data(), kBlock);
        }
        for (size_t lift = 0; lift < (moving ? 2u : 1u); lift++)
        {
            REQUIRE(means[lift][0].has_value() && means[lift][1].has_value());
            // Half a line would be 1.7.
            CHECK(std::fabs(*means[lift][0] - *means[lift][1]) < 0.4);
        }
        // The new brightness is there at once: a mean with the frame before would lie in between.
        CHECK(!moving || *means[1][0] - *means[0][0] > 36.0);
    }
}

// The OSD of a camera writes the same rows into both fields. Its letters must not nod.
TEST(Analog, LettersOfTheOsdStandStill)
{
    AnalogSignal signal(true, [](float, float y) { return static_cast<int>(y * 288.0f) / 3 % 2 != 0 ? 0.8f : 0.2f; });
    signal.setNoise(0.03f);
    // Green of a column of the last two fields as they are shown.
    std::array<std::array<int, 288>, 2> columns = {};
    int fields = 0;
    AnalogDecoder decoder([&columns, &fields](const AnalogDecoder::Field& field)
    {
        std::vector<uint8_t> rgba(static_cast<size_t>(4 * field.width * field.height));
        gs::analog::drawField(field, rgba.data());
        for (size_t row = 0; row < 288; row++)
        {
            columns[field.second ? 1 : 0][row] = rgba[4 * (row * static_cast<size_t>(field.width) + static_cast<size_t>(field.width / 2)) + 1];
        }
        fields++;
    });
    for (int n = 0; n < 110; n++)
    {
        decoder.push(signal.read(kBlock).data(), kBlock);
    }
    REQUIRE(fields > 6);
    int largest = 0;
    for (size_t row = 10; row < 278; row++)
    {
        largest = std::max(largest, std::abs(columns[0][row] - columns[1][row]));
    }
    CHECK(largest < 20);
}

// A letter of the OSD beyond the right edge, close to the sync pulse, was taken for its beginning and moved the
// row to the side. White of a camera with such a small depth looks like the level of the pulse.
TEST(Analog, LetterBeforeTheSyncMovesNothing)
{
    const auto stripes = [](float x, float) { return static_cast<int>(x * 24.0f) % 2 != 0 ? 0.6f : 0.3f; };
    AnalogSignal clean(true, stripes);
    AnalogSignal lettered(true, stripes);
    lettered.setLateLetter(true);
    std::array<Reception, 2> receptions;
    for (size_t n = 0; n < 2; n++)
    {
        AnalogSignal& signal = n == 0 ? clean : lettered;
        signal.setDepth(1.8);
        signal.setNoise(0.03f);
        receptions[n].receive(signal, 110);
        REQUIRE(receptions[n].fields.size() > 6);
    }
    const Picture& expected = receptions[0].fields.back();
    const Picture& picture = receptions[1].fields.back();
    float sum = 0.0f;
    for (int row = 80; row < 160; row++)
    {
        for (int column = 20; column < 360; column++)
        {
            const size_t place = static_cast<size_t>(row * expected.width + column);
            sum += static_cast<float>(std::abs(expected.pixels[place] - picture.pixels[place])) / (80.0f * 340.0f);
        }
    }
    CHECK(sum < 4.0f);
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

// With one antenna in a fade the colour is weaker than its noise in every line, but steady. Grey stays grey.
TEST(Analog, WeakSignalKeepsItsColour)
{
    const auto even = [](float, float) { return std::array<float, 3>{0.4f, 0.4f, 0.4f}; };
    for (const bool pal : {false, true})
    {
        for (const bool bad_a : {false, true})
        {
            AnalogSignal bars(pal, testPicture);
            AnalogSignal grey(pal, testPicture);
            bars.setColours(colourBars, 0.25f);
            grey.setColours(even, 0.25f);
            std::array<ColourReception, 2> receptions;
            for (size_t n = 0; n < 2; n++)
            {
                AnalogSignal& signal = n == 0 ? bars : grey;
                signal.setNoise(bad_a ? 0.2f : 0.08f, bad_a ? 0.08f : 0.2f);
                // The colours are there at once, but the mean needs about 40 fields to get calm.
                receptions[n].receive(signal, n == 0 ? 300 : 500);
                CHECK_EQ(receptions[n].decoder().stats().colour, 1.0f);
            }
            CHECK(receptions[0].worstError(colourBars) < 0.15f);
            CHECK(receptions[1].largestColour() < 0.25f);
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

// The bar on the screen must not jump when the gain follows the signal.
TEST(Analog, StrengthDoesNotDependOnTheGain)
{
    // The level of the samples for a signal of so many dB above the noise.
    const auto level = [](float db, int index)
    {
        const float power = std::pow(10.0f, db / 10.0f) + 1.0f;
        return 48.0f * std::sqrt(power * std::pow(10.0f, static_cast<float>(gs::analog::kMinGainIndex - index) / 10.0f));
    };
    float last = 0.0f;
    for (const float db : {10.0f, 20.0f, 30.0f, 40.0f})
    {
        const float strength = gs::analog::signalStrength(gs::analog::signalPower(0x28, level(db, 0x28)));
        CHECK(strength > last + 0.03f);
        CHECK(strength < 0.95f);
        CHECK(std::fabs(gs::analog::signalStrength(gs::analog::signalPower(0x40, level(db, 0x40))) - strength) < 0.01f);
        last = strength;
    }
    CHECK_EQ(gs::analog::signalStrength(gs::analog::signalPower(gs::analog::kMinGainIndex, 48.0f)), 0.0f);
    CHECK_EQ(gs::analog::signalStrength(gs::analog::signalPower(0x44, 170.0f)), 1.0f);
    CHECK_EQ(gs::analog::signalStrength(gs::analog::signalPower(0x1c, 0.0f)), 0.0f);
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
