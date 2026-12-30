#include "test_framework.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <complex>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "analog_signal.h"
#include "gs_analog_decoder.h"
#include "gs_analog_enlarger.h"
#include "gs_analog_painter.h"
#include "gs_analog_radio.h"
#include "gs_picture_rate.h"

using gs::analog::AnalogDecoder;
using gs::analog::PictureEnlarger;
using gs::analog::PicturePainter;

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
    explicit Reception(AnalogDecoder::Rate rate = AnalogDecoder::Rate::Normal)
        : m_decoder([this](const AnalogDecoder::Field& field)
          {
              fields.push_back({field.width, field.lines, field.pal, field.second,
                                std::vector<uint8_t>(field.pixels, field.pixels + field.width * field.lines)});
          }, false, nullptr, rate)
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
    explicit ColourReception(AnalogDecoder::Rate rate = AnalogDecoder::Rate::Normal)
        : m_decoder([this](const AnalogDecoder::Field& field)
          {
              fields++;
              coloured = field.colour_u != nullptr;
              m_width = field.width;
              m_height = field.height;
              m_rgba.resize(static_cast<size_t>(4 * field.width * field.height));
              gs::analog::drawField(field, m_rgba.data());
          }, false, nullptr, rate)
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

    // Size of the stripes with this frequency in the middle of the picture, root mean square of the lines, as a share of white.
    float stripes(float mhz, float visible_us) const
    {
        const int width = m_width / 2;
        float squares = 0.0f;
        int rows = 0;
        for (int row = m_height / 4; row < m_height * 3 / 4; row += 2)
        {
            std::complex<float> sum;
            std::complex<float> mean;
            float window = 0.0f;
            for (const bool second : {false, true})
            {
                for (int n = 0; n < width; n++)
                {
                    const float bell = 0.5f - 0.5f * std::cos(6.2831853f * static_cast<float>(n) / static_cast<float>(width));
                    const float level = static_cast<float>(m_rgba[static_cast<size_t>(4 * (row * m_width + width / 2 + n) + 1)]) / 255.0f;
                    const std::complex<float> turn = std::polar(1.0f, 6.2831853f * mhz * visible_us * static_cast<float>(n) / static_cast<float>(m_width));
                    if (!second)
                    {
                        mean += bell * level;
                        window += bell;
                    }
                    else
                    {
                        sum += bell * (level - mean.real() / window) * turn;
                    }
                }
            }
            squares += 2.0f * std::norm(sum / window);
            rows++;
        }
        return std::sqrt(squares / static_cast<float>(rows));
    }

    // What of the brightness changes within two pixels in the middle of the picture, root mean square, as a share of white.
    float fineBrightness() const
    {
        const auto brightness = [this](int row, int column)
        {
            const uint8_t* pixel = &m_rgba[static_cast<size_t>(4 * (row * m_width + column))];
            return (0.299f * static_cast<float>(pixel[0]) + 0.587f * static_cast<float>(pixel[1]) + 0.114f * static_cast<float>(pixel[2])) / 255.0f;
        };
        float squares = 0.0f;
        for (int row = m_height / 4; row < m_height * 3 / 4; row++)
        {
            for (int column = m_width / 4; column < m_width * 3 / 4; column++)
            {
                const float change = brightness(row, column) - 0.5f * (brightness(row, column - 2) + brightness(row, column + 2));
                squares += change * change;
            }
        }
        return std::sqrt(squares / static_cast<float>((m_height / 2) * (m_width / 2)));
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


//===================================================================================
//===================================================================================
// A small picture with all that matters for enlarging: noise, lines of one pixel, letters, slanted edges, colours,
// black and white. Its width is no multiple of eight.
constexpr int kDetailedWidth = 107;
constexpr int kDetailedHeight = 60;
std::vector<uint8_t> detailedPicture()
{
    std::vector<uint8_t> result;
    uint32_t random = 1;
    for (int y = 0; y < kDetailedHeight; y++)
    {
        for (int x = 0; x < kDetailedWidth; x++)
        {
            random = random * 1664525u + 1013904223u;
            const int noise = static_cast<int>(random >> 24);
            std::array<int, 3> pixel = {40 + x, 60 + 2 * y, 200 - x};
            if (x > 70)
            {
                pixel.fill(x + y < 110 ? 30 : 220);
            }
            else if (y > 40)
            {
                pixel = {noise, noise, 255 - noise};
            }
            else if (y > 20)
            {
                pixel.fill((x * 7 + y * 3) % 11 < 4 ? 255 : 0);
            }
            else if (x > 35)
            {
                pixel = {100 + noise / 16, 120 + noise / 16, 90 + noise / 16};
            }
            for (const int value : pixel)
            {
                result.push_back(static_cast<uint8_t>(std::clamp(value, 0, 255)));
            }
        }
    }
    return result;
}

//===================================================================================
//===================================================================================
// Enlarges the detailed picture at once.
std::vector<uint8_t> enlarge(const std::vector<uint8_t>& small, const PictureEnlarger::Detail& detail)
{
    std::vector<uint8_t> large(4 * small.size());
    PictureEnlarger enlarger;
    enlarger.begin(kDetailedWidth, kDetailedHeight, detail, large.data());
    CHECK_EQ(enlarger.add(small.data(), kDetailedHeight), 2 * kDetailedHeight);
    return large;
}

//===================================================================================
//===================================================================================
// A pixel of a picture of twice the size, as adjustedPicture() in gs_video_shader_renderer.cpp computes it. Only the
// least sum of the weights is not from there.
std::array<float, 3> shaderPixel(const std::vector<uint8_t>& small, int column, int row, const PictureEnlarger::Detail& detail)
{
    const auto pixel = [&small](int x, int y, size_t c)
    {
        const int place = std::clamp(y, 0, kDetailedHeight - 1) * kDetailedWidth + std::clamp(x, 0, kDetailedWidth - 1);
        return static_cast<float>(small[static_cast<size_t>(3 * place) + c]) / 255.0f;
    };
    const auto luma = [&pixel](int x, int y) { return 0.299f * pixel(x, y, 0) + 0.587f * pixel(x, y, 1) + 0.114f * pixel(x, y, 2); };
    const float place_x = (static_cast<float>(column) + 0.5f) / 2.0f - 0.5f;
    const float place_y = (static_cast<float>(row) + 0.5f) / 2.0f - 0.5f;
    const int x = static_cast<int>(std::floor(place_x));
    const int y = static_cast<int>(std::floor(place_y));
    const float fx = place_x - static_cast<float>(x);
    const float fy = place_y - static_cast<float>(y);
    const auto mixed = [fx, fy](float a, float b, float c, float d) { return (1.0f - fy) * ((1.0f - fx) * a + fx * b) + fy * ((1.0f - fx) * c + fx * d); };
    const std::array<float, 4> near = {luma(x, y), luma(x + 1, y), luma(x, y + 1), luma(x + 1, y + 1)};
    const float brightness = mixed(near[0], near[1], near[2], near[3]);
    const float lowest = std::min({near[0], near[1], near[2], near[3]});
    const float highest = std::max({near[0], near[1], near[2], near[3]});
    const float mean = 0.25f * (near[0] + near[1] + near[2] + near[3]);
    // The picture has its contrast already, the shader changes it at the end.
    const float edge = detail.follow_edges ? std::clamp((highest - lowest) / detail.contrast / (0.03f + 2.0f * detail.noise) - 0.5f, 0.0f, 1.0f) : 0.0f;
    float spread = 0.0f;
    for (const auto& [right, down] : PictureEnlarger::kPlaces)
    {
        spread += std::fabs(luma(x + right, y + down) - mean);
    }
    std::array<float, 2> sums = {};
    for (const auto& [right, down] : PictureEnlarger::kPlaces)
    {
        const float value = luma(x + right, y + down) - mean;
        const float square = (fx - static_cast<float>(right)) * (fx - static_cast<float>(right)) + (fy - static_cast<float>(down)) * (fy - static_cast<float>(down));
        const float curve = 0.55f * square + std::clamp(std::fabs(value) * 2.181818f / std::max(spread, 0.024f * detail.contrast), 0.0f, 1.0f);
        const float weight = (curve - 1.0f) * std::pow(curve - 4.0f, 3.0f);
        sums[0] += weight;
        sums[1] += weight * value;
    }
    const float sharp = std::clamp(mean + 2.0f * sums[1] / std::max(sums[0], PictureEnlarger::kLeastWeight), lowest, highest);
    const float most = 0.09f * detail.contrast;
    const float wanted = brightness + edge * std::clamp(sharp - brightness, -most, most);
    std::array<float, 3> result;
    for (size_t c = 0; c < 3; c++)
    {
        result[c] = std::clamp(mixed(pixel(x, y, c), pixel(x + 1, y, c), pixel(x, y + 1, c), pixel(x + 1, y + 1, c)) + wanted - brightness, 0.0f, 1.0f);
    }
    return result;
}

//===================================================================================
//===================================================================================
// An RGBA picture of a single grey.
constexpr int kPlainWidth = 32;
constexpr int kPlainHeight = 24;
PicturePainter::Pixels plainPicture(uint8_t grey)
{
    return std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(4 * kPlainWidth * kPlainHeight), grey);
}

//===================================================================================
//===================================================================================
// Keeps the number and the grey of the pictures that a painter shows, -1 for one that is not grey all over.
class PaintedPictures final : public PicturePainter::Target
{
public:
    PicturePainter::Look look() override
    {
        PicturePainter::Look look;
        look.enlarge = enlarge;
        look.detail.follow_edges = follow_edges;
        look.sharpness = settings.sharpnessGain();
        return look;
    }
    uint8_t* beginPicture(int width, int height) override
    {
        planes = {};
        m_pixels.assign(static_cast<size_t>(3 * width * height), 0);
        size = {width, height};
        begun++;
        painted_rows = 0;
        waiting = true;
        const std::lock_guard<std::mutex> lock(mutex);
        return m_pixels.data();
    }
    void rowsPainted(int rows) override { painted_rows = rows; }
    bool beginPlanes(const gs::YuvPicture& picture, const gs::analog::PictureColours&) override
    {
        if (!takes_planes)
        {
            return false;
        }
        size = {picture.width, picture.height};
        // The painter fills a filtered plane only after the target accepts it.
        planes = picture;
        begun++;
        plane_pictures++;
        painted_rows = 0;
        return true;
    }
    void planeRowsReady(int rows) override { painted_rows = rows; }
    void finishPicture(uint32_t number) override
    {
        if (planes.luma)
        {
            m_pixels.assign(1, planes.luma[0]);
        }
        const bool same = std::all_of(m_pixels.begin(), m_pixels.end(), [this](uint8_t value) { return value == m_pixels[0]; });
        shown.emplace_back(number, same ? m_pixels[0] : -1);
        ended++;
    }
    void abandonPicture() override
    {
        painted_rows = 0;
        ended++;
    }

    gs::analog::PictureSettings settings;
    bool follow_edges = true;
    gs::YuvPicture planes;
    const std::vector<uint8_t>& rgb() const { return m_pixels; }
    std::atomic<bool> enlarge = {false};
    std::atomic<bool> takes_planes = {false};
    std::atomic<int> plane_pictures = {0};
    std::atomic<int> painted_rows = {0};
    // Pictures whose memory was asked for, and those whose memory is free again.
    std::atomic<int> begun = {0};
    std::atomic<int> ended = {0};
    // Of the last picture.
    std::pair<int, int> size;
    // Whoever holds this stops the painter at the start of a picture.
    std::mutex mutex;
    std::atomic<bool> waiting = {false};
    std::vector<std::pair<uint32_t, int>> shown;

private:
    std::vector<uint8_t> m_pixels;
};

//===================================================================================
//===================================================================================
// Receives a camera with a weak colour carrier for 4 seconds and expects colour in every field.
void checkWeakColourStays(bool pal, float noise)
{
    AnalogSignal signal(pal, testPicture);
    signal.setColours(colourBars, 0.25f);
    signal.setNoise(noise);
    ColourReception reception;
    reception.receive(signal, 60);
    int without = 0;
    for (int n = 0; n < 240; n++)
    {
        // A field takes 10 to 12 blocks.
        reception.receive(signal, 10);
        without += reception.decoder().stats().colour > 0.0f ? 0 : 1;
    }
    CHECK_EQ(without, 0);
    CHECK(reception.worstError(colourBars) < 0.15f);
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

// With 10 MS/s the samples show the frequency only up to a multiple of 10 MHz.
TEST(Analog, FineDecodesAtEveryOffset)
{
    for (const bool pal : {false, true})
    {
        for (const double offset : {-4.6, -2.0, -0.6, 0.0, 1.0, 2.4, 3.6, 5.7, 8.0})
        {
            AnalogSignal signal(pal, testPicture);
            signal.setFine();
            signal.setOffset(offset);
            Reception reception(AnalogDecoder::Rate::Fine);
            reception.receive(signal, 110);
            CHECK_EQ(reception.decoder().stats().pal, pal);
            CHECK_EQ(reception.decoder().stats().acquisitions, 1u);
            REQUIRE(reception.fields.size() >= 2);
            CHECK_EQ(reception.fields.back().width, pal ? 768 : 640);
            CHECK(pictureError(reception.fields.back()).first < 0.08f);
        }
    }
}

// Stripes of 3.5 MHz, as wide as the finest strokes of an OSD: grey with the normal rate, clear with the fine one.
TEST(Analog, FineShowsWhatTheNormalRateCannot)
{
    const auto stripes = [](float x, float) { return 0.5f + 0.4f * std::sin(6.2831853f * 3.5f * 52.0f * x); };
    std::array<float, 2> contrast = {};
    for (const bool fine : {false, true})
    {
        AnalogSignal signal(true, stripes);
        if (fine)
        {
            signal.setFine();
        }
        signal.setOffset(1.3);
        signal.setNoise(0.03f);                       // 30 dB
        Reception reception(fine ? AnalogDecoder::Rate::Fine : AnalogDecoder::Rate::Normal);
        reception.receive(signal, fine ? 184 : 92);
        REQUIRE(!reception.fields.empty());
        // The part of the brightness that goes with the stripes.
        const Picture& picture = reception.fields.back();
        float along = 0.0f;
        float across = 0.0f;
        constexpr int kPoints = 4000;
        for (int n = 0; n < kPoints; n++)
        {
            const float x = 0.1f + 0.8f * static_cast<float>(n) / kPoints;
            const float place = (std::floor(x * static_cast<float>(picture.width)) + 0.5f) / static_cast<float>(picture.width);
            const float angle = 6.2831853f * 3.5f * 52.0f * place;
            along += 2.0f * picture.at(x, 0.5f) * std::sin(angle) / kPoints;
            across += 2.0f * picture.at(x, 0.5f) * std::cos(angle) / kPoints;
        }
        contrast[fine ? 1 : 0] = std::hypot(along, across);
    }
    CHECK(contrast[0] < 0.1f);
    CHECK(contrast[1] > 0.25f);
}

// Each antenna alone is enough, also with much noise.
TEST(Analog, FineNeedsOnlyOneAntenna)
{
    for (const auto& [dead, noise] : {std::pair{0, 0.05f}, std::pair{1, 0.05f}, std::pair{0, 0.2f}, std::pair{-1, 0.25f}})
    {
        AnalogSignal signal(true, testPicture);
        signal.setFine();
        signal.setOffset(0.4);
        signal.setNoise(noise);
        signal.setDead(dead);
        Reception reception(AnalogDecoder::Rate::Fine);
        reception.receive(signal, 184);
        CHECK_EQ(reception.decoder().stats().acquisitions, 1u);
        REQUIRE(reception.fields.size() >= 5);
        CHECK(pictureError(reception.fields.back()).second < (noise > 0.1f ? 0.08f : 0.04f));
    }
}

// The samples may come in pieces of any size, and any number of them may be missing: then a sample between two others can
// be the first one after the gap.
TEST(Analog, FinePiecesAndGapsOfAnySize)
{
    std::vector<uint64_t> samples;
    {
        AnalogSignal signal(true, testPicture);
        signal.setFine();
        samples = signal.read(150 * kBlock);
    }
    const auto decode = [&samples](const std::vector<size_t>& pieces, size_t gap)
    {
        Reception reception(AnalogDecoder::Rate::Fine);
        size_t place = 0;
        for (size_t n = 0; place < samples.size(); n++)
        {
            const size_t count = std::min(pieces[n % pieces.size()], samples.size() - place);
            reception.decoder().push(&samples[place], count);
            place += count;
            if (gap > 0 && place < samples.size() / 2 && place + count >= samples.size() / 2)
            {
                reception.decoder().skip(gap);
                place += gap;
            }
        }
        CHECK_EQ(reception.decoder().stats().acquisitions, 1u);
        return std::move(reception.fields);
    };
    const std::vector<Picture> whole = decode({kBlock}, 0);
    REQUIRE(whole.size() >= 5);
    for (const size_t gap : {size_t{0}, size_t{1}, size_t{8191}, size_t{8192}, size_t{20001}})
    {
        const std::vector<Picture> fields = decode({4097, 1, 2, 777, 8192}, gap);
        CHECK_EQ(fields.size(), whole.size());
        CHECK(pictureError(fields.back()).first < 0.08f);
        // Only the size of the pieces for the balance of the receiver differs.
        float difference = 0.0f;
        for (size_t n = 0; n < whole.back().pixels.size(); n++)
        {
            difference = std::max(difference, std::fabs(static_cast<float>(fields.back().pixels[n]) - static_cast<float>(whole.back().pixels[n])));
        }
        CHECK(difference <= 12.0f);
    }
}

// The colours are right, and the carrier leaves no dots in the brightness.
TEST(Analog, FineDecodesColour)
{
    for (const bool pal : {false, true})
    {
        std::array<float, 2> dots = {};
        for (const bool fine : {false, true})
        {
            AnalogSignal signal(pal, testPicture);
            signal.setColours(colourBars);
            if (fine)
            {
                signal.setFine();
            }
            ColourReception reception(fine ? AnalogDecoder::Rate::Fine : AnalogDecoder::Rate::Normal);
            reception.receive(signal, fine ? 368 : 184);
            CHECK(reception.coloured);
            CHECK(reception.worstError(colourBars) < 0.06f);
            dots[fine ? 1 : 0] = reception.dots();
        }
        CHECK(dots[1] < std::max(1.5f * dots[0], 0.04f));
    }
}

// Taking the carrier out of the brightness must not put a pattern of its own there. It did: stripes of a quarter and half of
// the sample rate, on every even area.
TEST(Analog, FineLeavesEvenAreasEven)
{
    for (const bool pal : {false, true})
    {
        for (const float grey : {0.3f, 0.8f})
        {
            AnalogSignal signal(pal, [grey](float, float) { return grey; });
            signal.setFine();
            signal.setNoise(0.03f);
            signal.setColours([grey](float x, float) { return x < 0.1f ? std::array{0.2f, 0.4f, 0.9f} : std::array{grey, grey, grey}; });
            ColourReception reception(AnalogDecoder::Rate::Fine);
            reception.receive(signal, 150);
            CHECK(reception.coloured);
            const float visible_us = pal ? 52.0f : 52.6f;
            for (const float mhz : {2.5f, 5.0f, pal ? 4.43f : 3.58f})
            {
                // Up to 0.011 before, 0.0004 now.
                CHECK(reception.stripes(mhz, visible_us) < 0.001f);
            }
        }
    }
}

// Detail with the frequency of the colour carrier is seen, also where it leans. It was all taken for colour: of the stripes of
// 3.5 MHz nothing was left in NTSC, and of those of 4 MHz a fifth in PAL.
TEST(Analog, FineTellsDetailFromColour)
{
    for (const bool pal : {false, true})
    {
        const float visible_us = pal ? 52.0f : 52.6f;
        for (const float mhz : {3.0f, pal ? 4.0f : 3.5f})
        {
            for (const float turns : {0.0f, 8.0f})
            {
                AnalogSignal signal(pal, [](float, float) { return 0.5f; });
                signal.setFine();
                signal.setNoise(0.03f);
                signal.setColours([=](float x, float y)
                {
                    const float level = 0.5f + 0.15f * std::sin(6.2831853f * (mhz * visible_us * x + turns * y));
                    return std::array{level, level, level};
                });
                ColourReception reception(AnalogDecoder::Rate::Fine);
                reception.receive(signal, 150);
                CHECK(reception.coloured);
                // 0.106 is all of it.
                CHECK(reception.stripes(mhz, visible_us) > 0.6f * 0.106f);
            }
        }
    }
}

// Two colours with the same brightness beside each other, above each other and leaning: at their edges the lines cannot be
// compared, or have the carrier in another place, and it must not come back as dots.
TEST(Analog, FineLeavesFewDotsAtTheEdgesOfColours)
{
    for (const bool pal : {false, true})
    {
        for (const auto& [across, down] : {std::pair{10.0f, 0.0f}, std::pair{0.0f, 10.0f}, std::pair{10.0f, 8.0f}})
        {
            AnalogSignal signal(pal, [](float, float) { return 0.5f; });
            signal.setFine();
            signal.setNoise(0.03f);
            signal.setColours([across = across, down = down](float x, float y)
            {
                return std::fmod(x * across + y * down, 1.0f) < 0.5f ? std::array{0.8f, 0.33f, 0.5f} : std::array{0.2f, 0.604f, 0.6f};
            });
            ColourReception reception(AnalogDecoder::Rate::Fine);
            reception.receive(signal, 150);
            CHECK(reception.coloured);
            // Up to 0.030 in NTSC and 0.049 in PAL. With a filter of 17 samples alone it was 0.045 and 0.059.
            CHECK(reception.fineBrightness() < (pal ? 0.054f : 0.036f));
        }
    }
}

// Somebody covers the antenna of the transmitter, and its frequency runs away: black and white stay.
TEST(Analog, FineFollowsAFrequencyThatRunsAway)
{
    AnalogSignal signal(true, testPicture);
    signal.setFine();
    signal.setNoise(0.05f);
    Reception reception(AnalogDecoder::Rate::Fine);
    reception.receive(signal, 110);
    for (int n = 0; n < 60; n++)
    {
        signal.setOffset(0.1 * n);
        reception.receive(signal, 1);
    }
    signal.setOffset(2.0);                            // all at once
    reception.receive(signal, 110);
    CHECK_EQ(reception.decoder().stats().acquisitions, 1u);
    CHECK(pictureError(reception.fields.back()).first < 0.10f);
}

// Pairs of the converters show the frequency only up to a multiple of 160 MHz. With the tuning of the ground station black is
// at about 3.4 MHz.
TEST(Analog, PairsDecodeAtEveryOffset)
{
    for (const bool pal : {false, true})
    {
        for (const double offset : {0.8, 2.1, 3.4, 4.6, 5.9})
        {
            AnalogSignal signal(pal, testPicture);
            if (offset > 3.0)
            {
                // Those of an RTL8822E.
                signal.setOneAntennaPairs();
            }
            signal.setPairs();
            signal.setOffset(offset);
            Reception reception(AnalogDecoder::Rate::Paired);
            reception.receive(signal, 60);
            CHECK_EQ(reception.decoder().stats().pal, pal);
            CHECK_EQ(reception.decoder().stats().acquisitions, 1u);
            REQUIRE(reception.fields.size() >= 2);
            CHECK_EQ(reception.fields.back().width, pal ? 768 : 640);
            CHECK(pictureError(reception.fields.back()).first < 0.08f);
        }
    }
}

// Each antenna alone is enough.
TEST(Analog, PairsNeedOnlyOneAntenna)
{
    for (const int dead : {0, 1})
    {
        AnalogSignal signal(true, testPicture);
        signal.setPairs();
        signal.setOffset(3.4);
        signal.setNoise(0.03f);
        signal.setDead(dead);
        Reception reception(AnalogDecoder::Rate::Paired);
        reception.receive(signal, 92);
        CHECK_EQ(reception.decoder().stats().acquisitions, 1u);
        REQUIRE(reception.fields.size() >= 5);
        CHECK(pictureError(reception.fields.back()).second < 0.04f);
    }
}

// Stripes of 3 MHz, above what 5 MS/s can show otherwise.
TEST(Analog, PairsShowWhatTheNormalRateCannot)
{
    std::array<float, 2> contrast = {};
    for (const bool pairs : {false, true})
    {
        AnalogSignal signal(true, [](float, float) { return 0.5f; });
        if (pairs)
        {
            signal.setPairs();
        }
        signal.setOffset(3.4);
        signal.setNoise(0.02f);
        signal.setColours([](float x, float)
        {
            const float level = 0.5f + 0.15f * std::sin(6.2831853f * 3.0f * 52.0f * x);
            return std::array{level, level, level};
        });
        ColourReception reception(AnalogDecoder::Rate::Paired);
        reception.receive(signal, 92);
        CHECK(reception.coloured);
        contrast[pairs ? 1 : 0] = reception.stripes(3.0f, 52.0f);
    }
    // 0.106 is all of it.
    CHECK(contrast[0] < 0.4f * 0.106f);
    CHECK(contrast[1] > 0.6f * 0.106f);
}

// A strong colour swings the frequency by more than 2 MHz between two samples. When the mean of the two momentary frequencies
// beside a step chose its multiple of 5 MHz, there were white dots on blue and orange things.
TEST(Analog, PairsLeaveNoDotsOnStrongColours)
{
    // Red and blue in turn. The colours of the bars swing just too little for the fault.
    const auto strong = [](float x, float)
    {
        return static_cast<int>(x * 8.0f) % 2 == 0 ? std::array{0.95f, 0.1f, 0.1f} : std::array{0.1f, 0.15f, 0.95f};
    };
    for (const bool pal : {false, true})
    {
        AnalogSignal signal(pal, testPicture);
        signal.setPairs();
        signal.setOffset(3.4);
        signal.setNoise(0.02f);
        signal.setColours(strong);
        ColourReception reception(AnalogDecoder::Rate::Paired);
        reception.receive(signal, 184);
        CHECK(reception.coloured);
        CHECK(reception.worstError(strong) < 0.08f);
        // 0.061 in NTSC and 0.022 in PAL. With the fault it was 0.45 in NTSC.
        CHECK(reception.dots() < 0.08f);
    }
}

// The adapter changes between normal samples and pairs at any sample: the lines go on in their place, and no picture is lost.
TEST(Analog, PairsComeAndGo)
{
    for (const auto& [pal, one_antenna] : {std::pair{false, false}, {true, false}, {false, true}, {true, true}})
    {
        AnalogSignal signal(pal, testPicture);
        if (one_antenna)
        {
            signal.setOneAntennaPairs();
        }
        signal.setPairs(false);
        signal.setOffset(3.4);
        signal.setNoise(0.03f);
        Reception reception(AnalogDecoder::Rate::Paired);
        reception.receive(signal, 60);
        const size_t before = reception.fields.size();
        const uint64_t good = reception.decoder().stats().good_lines;
        const uint64_t lines = reception.decoder().stats().lines;
        bool pairs = false;
        size_t count = 0;
        for (const size_t length : {30011u, 9u, 65537u, 1u, 40000u, 317u, 8192u, 25u, 70001u, 100003u, 16u, 50000u, 80000u})
        {
            pairs = !pairs;
            signal.setPairs(pairs);
            const std::vector<uint64_t> samples = signal.read(length);
            for (size_t from = 0; from < length; from += kBlock)
            {
                reception.decoder().push(&samples[from], std::min(kBlock, length - from));
            }
            count += length;
        }
        CHECK_EQ(reception.decoder().stats().acquisitions, 1u);
        const uint64_t new_lines = reception.decoder().stats().lines - lines;
        CHECK(reception.decoder().stats().good_lines - good + 2 >= new_lines);
        CHECK(reception.fields.size() + 1 >= before + count / (pal ? 100000 : 83417));
        for (size_t n = before; n < reception.fields.size(); n++)
        {
            CHECK(pictureError(reception.fields[n]).first < 0.10f);
        }
    }
}

// The camera goes away while its signal comes in pairs, and is searched in normal samples.
TEST(Analog, CameraIsFoundAgainAfterPairs)
{
    AnalogSignal signal(true, testPicture);
    signal.setPairs();
    signal.setOffset(3.4);
    Reception reception(AnalogDecoder::Rate::Paired);
    reception.receive(signal, 60);
    CHECK(reception.decoder().stats().locked);
    signal.setPairs(false);
    signal.setNoise(50.0f);
    reception.receive(signal, 2400);
    CHECK(!reception.decoder().stats().locked);
    signal.setNoise(0.02f);
    signal.setPairs();
    reception.receive(signal, 92);
    CHECK(reception.decoder().stats().locked);
    CHECK_EQ(reception.fields.back().width, 768);
    CHECK(pictureError(reception.fields.back()).first < 0.08f);
}

// A picture has the size of what it was received with, unless a recording needs one size.
TEST(Analog, PairsMakeThePictureLarger)
{
    AnalogSignal signal(true, testPicture);
    signal.setPairs(false);
    signal.setOffset(3.4);
    Reception reception(AnalogDecoder::Rate::Paired);
    const auto sizes = [&](bool pairs, bool keep)
    {
        signal.setPairs(pairs);
        reception.decoder().keepLarge(keep);
        reception.receive(signal, 30);
        const size_t before = reception.fields.size();
        reception.receive(signal, 60);
        REQUIRE(reception.fields.size() > before);
        for (size_t n = before; n < reception.fields.size(); n++)
        {
            const bool large = pairs || keep;
            CHECK_EQ(reception.fields[n].width, large ? 768 : 384);
            CHECK(pictureError(reception.fields[n]).first < 0.08f);
        }
    };
    sizes(false, false);
    sizes(true, false);
    sizes(false, false);
    sizes(false, true);
    sizes(true, true);
    sizes(false, false);
    CHECK_EQ(reception.decoder().stats().acquisitions, 1u);
}

// The first larger picture has a hole where the adapter lost samples: it shows the last smaller one there, not black.
TEST(Analog, FirstLargePictureMayHaveAHole)
{
    AnalogSignal signal(true, [](float, float) { return 0.7f; });
    signal.setPairs(false);
    signal.setOffset(3.4);
    Reception reception(AnalogDecoder::Rate::Paired);
    reception.receive(signal, 60);
    signal.setPairs();
    const size_t before = reception.fields.size();
    for (int n = 0; n < 400 && (reception.fields.size() == before || reception.fields.back().width != 768); n++)
    {
        // Four of the 13 blocks of a field are lost.
        if (n % 13 < 4)
        {
            signal.skip(kBlock);
            reception.decoder().skip(kBlock);
            continue;
        }
        const std::vector<uint64_t> samples = signal.read(kBlock);
        reception.decoder().push(samples.data(), samples.size());
    }
    REQUIRE(reception.fields.back().width == 768);
    for (int row = 1; row < 48; row++)
    {
        CHECK(std::fabs(reception.fields.back().at(0.5f, static_cast<float>(row) / 48.0f) - 0.7f) < 0.08f);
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

// Also when it is dead from the start, so that the lines have to be found with the other one.
TEST(Analog, DeadAntennaFromTheStart)
{
    for (const bool pal : {false, true})
    {
        for (const int dead : {0, 1})
        {
            AnalogSignal signal(pal, [](float x, float) { return 0.15f + 0.45f * x; });
            signal.setNoise(0.05f);
            signal.setDead(dead);
            Reception reception;
            // Without antenna B the first one or two fields of PAL are missed, by chance.
            reception.receive(signal, 80);
            CHECK_EQ(reception.decoder().stats().acquisitions, 1u);
            CHECK_EQ(reception.decoder().stats().pal, pal);
            CHECK(reception.fields.size() >= 2);
        }
    }
}

// After an empty channel the gain is the highest one, and a near camera overloads the receiver until it is
// lower. The decoder must not learn a balance from that which keeps the picture away afterwards.
TEST(Analog, OverloadLeavesNoTrace)
{
    for (const int first_gain : {0x20, 0x1c})
    {
        AnalogSignal signal(false, testPicture);
        AnalogReceiver receiver(88.0f);
        size_t fields = 0;
        AnalogDecoder decoder([&fields](const AnalogDecoder::Field&) { fields++; });
        std::vector<uint64_t> samples(kBlock);
        const auto receive = [&](int blocks, int gain)
        {
            for (int n = 0; n < blocks; n++)
            {
                signal.read(samples.data(), samples.size());
                receiver.receive(samples.data(), samples.size(), {}, {gain, gain});
                decoder.push(samples.data(), samples.size());
            }
        };
        receive(60, first_gain);
        receive(60, first_gain + 12);
        fields = 0;
        receive(300, 0x38);
        CHECK(fields >= 28);
        CHECK(decoder.stats().snr_db > 25.0f);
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

// Black beside a bright picture looks like white to a single antenna when white is 5 MHz above black. The end of a
// line is always black, though, and tells which of the two it is.
TEST(Analog, BlackEdgeStaysBlack)
{
    const auto wall = [](float x, float) { return x < 0.95f ? 0.9f : 0.0f; };
    AnalogSignal signal(false, wall);
    signal.setDepth(2.1);
    signal.setNoise(0.45f, 2.0f);
    Reception reception;
    reception.receive(signal, 150);
    REQUIRE(reception.fields.size() >= 10);
    int white = 0;
    int rows = 0;
    for (size_t field = 5; field < reception.fields.size(); field++)
    {
        const Picture& picture = reception.fields[field];
        for (int row = 0; row < picture.height; row++)
        {
            white += picture.pixels[static_cast<size_t>((row + 1) * picture.width - 4)] > 110 ? 1 : 0;
            rows++;
        }
    }
    CHECK(white * 25 < rows);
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

// This tells a picture from the snow that comes when the camera goes away in the middle of a field.
TEST(Analog, SnowHasFewGoodLines)
{
    for (const bool pal : {false, true})
    {
        std::vector<float> good_lines;
        AnalogDecoder decoder([&](const AnalogDecoder::Field& field) { good_lines.push_back(field.good_lines); });
        AnalogSignal signal(pal, testPicture);
        signal.setNoise(0.3f);
        std::vector<uint64_t> samples(kBlock);
        const auto receive = [&](int blocks)
        {
            for (int n = 0; n < blocks; n++)
            {
                signal.read(samples.data(), samples.size());
                decoder.push(samples.data(), samples.size());
            }
        };
        receive(150);
        REQUIRE(good_lines.size() > 4);
        for (size_t n = 1; n < good_lines.size(); n++)
        {
            CHECK(good_lines[n] > 0.97f);
        }
        const size_t before = good_lines.size();
        signal.setNoise(100.0f);
        receive(60);
        REQUIRE(good_lines.size() > before);
        CHECK(good_lines.back() < 0.9f);
    }
}

// When somebody moves, the phase between the antennas turns round and round, and one of them fades again and again. The
// decoder follows, and must not count the turns: after three of them black and white were taken for each other, for good.
TEST(Analog, MovingKeepsBlackAndWhite)
{
    for (const double turns_per_second : {-60.0, 60.0})
    {
        // Two fields on grey, a black and a white one. They change places after the movement, so that the last picture tells
        // nothing.
        bool changed = false;
        AnalogSignal signal(true, [&changed](float x, float y)
        {
            const bool left = x > 0.1f && x < 0.4f;
            const bool right = x > 0.6f && x < 0.9f;
            return y < 0.3f || y > 0.7f || (!left && !right) ? 0.5f : left != changed ? 0.0f : 1.0f;
        });
        signal.setNoise(0.0f);
        Reception reception;
        std::mt19937 random(5);
        // The noise of the receiver, which does not fade with the signal.
        std::normal_distribution<float> noise(0.0f, 7.0f);
        double turns = 0.0;
        for (int block = 0; block < 1300; block++)
        {
            const bool moving = block >= 100 && block < 1200;
            changed = block >= 1220;
            // 40 ms each.
            const double strength = moving && block % 48 < 24 ? 0.05 : 1.0;
            std::vector<uint64_t> samples = signal.read(kBlock);
            for (uint64_t& sample : samples)
            {
                turns += moving ? turns_per_second / 5e6 : 0.0;
                const auto part = [sample](int shift) { return static_cast<double>(static_cast<int32_t>(static_cast<uint32_t>(sample >> shift & 0xfff) << 20) >> 20); };
                const auto bits = [&](double value) { return static_cast<uint64_t>(static_cast<uint32_t>(std::lround(value + noise(random))) & 0xfffu); };
                const std::complex<double> b = std::complex<double>(part(24), part(36)) * std::polar(strength, 6.283185307179586 * turns);
                sample = bits(part(0)) | bits(part(12)) << 12 | bits(b.real()) << 24 | bits(b.imag()) << 36;
            }
            reception.decoder().push(samples.data(), samples.size());
        }
        REQUIRE(!reception.fields.empty());
        CHECK(reception.fields.back().at(0.25f, 0.5f) > 0.9f);
        CHECK(reception.fields.back().at(0.75f, 0.5f) < 0.1f);
    }
}

// Without a signal the lines go on as snow, and when it comes back the picture is in its place at once.
TEST(Analog, SnowUntilTheSignalIsBack)
{
    for (const bool pal : {false, true})
    {
        AnalogSignal signal(pal, testPicture);
        signal.setOffset(-0.8);
        signal.setNoise(0.3f);
        std::vector<Picture> fields;
        std::vector<bool> snow;
        AnalogDecoder decoder([&](const AnalogDecoder::Field& field)
        {
            fields.push_back({field.width, field.height, field.pal, field.second,
                              std::vector<uint8_t>(field.pixels, field.pixels + field.width * field.height)});
            snow.push_back(field.snow);
        });
        const auto receive = [&](int blocks)
        {
            for (int n = 0; n < blocks; n++)
            {
                decoder.push(signal.read(kBlock).data(), kBlock);
            }
        };
        receive(250);
        CHECK(std::none_of(snow.begin(), snow.end(), [](bool value) { return value; }));
        // Half a second, a second and a moment.
        for (const int blocks : {305, 610, 20})
        {
            signal.setNoise(100.0f);
            const size_t before = fields.size();
            receive(blocks);
            // 10 or 12 blocks a field.
            CHECK(fields.size() >= before + static_cast<size_t>(blocks / 13));
            if (blocks > 100)
            {
                CHECK(snow.back());
                CHECK(decoder.stats().snow);
            }
            signal.setNoise(0.3f);
            receive(30);
            CHECK(!snow.back());
            CHECK(!decoder.stats().snow);
            // With this much noise a single field is up to 0.1 off at some place, also without a loss before it.
            CHECK(pictureError(fields.back()).first < 0.12f);
            receive(150);
        }
        CHECK_EQ(decoder.stats().acquisitions, 1u);
    }
}

// Snow has the brightness of the picture here and there by chance. Nothing of it may be left in the first whole field
// after it.
TEST(Analog, NoSnowInTheFirstPictureAfterIt)
{
    for (const bool pal : {false, true})
    {
        AnalogSignal signal(pal, testPicture);
        signal.setNoise(0.05f);
        std::vector<float> errors;
        bool lost = false;
        AnalogDecoder decoder([&](const AnalogDecoder::Field& field)
        {
            if (!lost && !field.snow && field.good_lines > 0.99f)
            {
                errors.push_back(pictureError({field.width, field.height, field.pal, field.second,
                                               std::vector<uint8_t>(field.pixels, field.pixels + field.width * field.height)}).first);
            }
        });
        const auto receive = [&](int blocks)
        {
            for (int n = 0; n < blocks; n++)
            {
                decoder.push(signal.read(kBlock).data(), kBlock);
            }
        };
        receive(160);
        for (int round = 0; round < 16; round++)
        {
            lost = true;
            signal.setNoise(100.0f);
            // The signal is back at another place of the field every time.
            receive(25 + round % 12);
            CHECK(decoder.stats().snow);
            lost = false;
            signal.setNoise(0.05f);
            errors.clear();
            receive(32);
            REQUIRE(!errors.empty());
            CHECK(errors.front() < 0.04f);
        }
    }
}

// A strong echo moves the lines a little, and then the signal is gone. Lines that were somewhere else for a moment only
// must not end the snow: the picture stopped for some fields.
TEST(Analog, SnowAlsoAfterTheLinesMoved)
{
    for (const bool pal : {false, true})
    {
        // In samples: an echo, and a camera that starts again.
        for (const uint64_t moved : {5, 1000})
        {
            AnalogSignal signal(pal, testPicture);
            Reception reception;
            reception.receive(signal, 250);
            for (int round = 0; round < 3; round++)
            {
                const size_t before = reception.fields.size();
                signal.skip(moved);
                reception.receive(signal, 20);
                CHECK(!reception.decoder().stats().snow);
                signal.setNoise(100.0f);
                reception.receive(signal, 100);
                CHECK(reception.decoder().stats().locked);
                CHECK(reception.decoder().stats().snow);
                // 10 or 12 blocks a field, and one that is not complete where the lines are found anew.
                CHECK(reception.fields.size() >= before + static_cast<size_t>(120 / (pal ? 12.3 : 10.3)) - 1);
                signal.setNoise(0.0f);
                // Also with an edge of the picture where the lines were before.
                reception.receive(signal, 60);
                CHECK(!reception.decoder().stats().snow);
                CHECK(pictureError(reception.fields.back()).first < 0.08f);
            }
        }
    }
}

// After the end of the snow the same camera is known again at once. Its signal may go on breaking off, so that it is
// never there long enough to learn where the lines are, and every short loss stopped the picture.
TEST(Analog, SameCameraIsKnownAfterTheSnow)
{
    for (const bool pal : {false, true})
    {
        AnalogSignal signal(pal, testPicture);
        Reception reception;
        reception.receive(signal, 250);
        signal.setNoise(100.0f);
        reception.receive(signal, 1950);
        CHECK(!reception.decoder().stats().locked);
        const uint32_t before = reception.decoder().stats().acquisitions;
        signal.setNoise(0.0f);
        reception.receive(signal, 25);
        const size_t fields = reception.fields.size();
        for (int round = 0; round < 8; round++)
        {
            signal.setNoise(100.0f);
            reception.receive(signal, 40);
            CHECK(reception.decoder().stats().locked);
            signal.setNoise(0.0f);
            reception.receive(signal, 25);
        }
        CHECK_EQ(reception.decoder().stats().acquisitions, before + 1);
        // 520 blocks, 10 or 12 a field.
        CHECK(reception.fields.size() >= fields + (pal ? 41u : 49u));
        // Another channel may have another camera, whose lines are there for a moment only.
        reception.decoder().reset();
        reception.receive(signal, 40);
        signal.setNoise(100.0f);
        reception.receive(signal, 40);
        CHECK(!reception.decoder().stats().locked);
    }
}

// A hand on the antenna of the transmitter pulls its frequency away by some MHz, also while the signal breaks off. The
// lines stay where they are, and the brightness has to be right at once, not after the next search.
TEST(Analog, FollowsAFrequencyThatRunsAway)
{
    for (const bool pal : {false, true})
    {
        for (const bool breaks_off : {false, true})
        {
            AnalogSignal signal(pal, testPicture);
            signal.setNoise(0.1f);
            Reception reception;
            reception.receive(signal, 250);
            const uint32_t good_before = reception.decoder().stats().good_lines;
            const uint32_t lines_before = reception.decoder().stats().lines;
            // It moves by up to 10 kHz with every line, over all levels, and jumps every 25 ms.
            constexpr int kSteps = 960;
            double offset = 0.0;
            for (int n = 0; n < kSteps; n++)
            {
                const int block = n / 8;
                offset += n % 128 == 0 ? 1.9 : 0.03 * std::sin(0.02 * n);
                signal.setOffset(offset);
                signal.setNoise(breaks_off && block % 40 < 10 ? 100.0f : 0.1f);
                reception.decoder().push(signal.read(kBlock / 8).data(), kBlock / 8);
            }
            const AnalogDecoder::Stats stats = reception.decoder().stats();
            CHECK_EQ(stats.acquisitions, 1u);
            const float good = static_cast<float>(stats.good_lines - good_before) / static_cast<float>(stats.lines - lines_before);
            // A quarter of the time there is no signal.
            CHECK(good > (breaks_off ? 0.72f : 0.95f));
            signal.setNoise(0.1f);
            reception.receive(signal, 30);
            CHECK(pictureError(reception.fields.back()).first < 0.08f);
        }
    }
}

// The snow ends after three seconds, and a signal that was there for a moment only leaves none.
TEST(Analog, SnowEnds)
{
    for (const int signal_blocks : {250, 60})
    {
        AnalogSignal signal(true, testPicture);
        Reception reception;
        reception.receive(signal, signal_blocks);
        const size_t before = reception.fields.size();
        signal.setNoise(100.0f);
        reception.receive(signal, 1950);
        CHECK(!reception.decoder().stats().locked);
        const size_t snow = reception.fields.size() - before;
        CHECK(signal_blocks < 100 ? snow <= 3 : snow >= 145 && snow <= 157);
        const size_t end = reception.fields.size();
        reception.receive(signal, 60);
        CHECK_EQ(reception.fields.size(), end);
        signal.setNoise(0.0f);
        reception.receive(signal, 40);
        REQUIRE(reception.fields.size() > end);
        CHECK(pictureError(reception.fields.back()).first < 0.08f);
    }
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

// Also while the lines of the last camera still go on.
TEST(Analog, FollowsAChangeOfTheCamera)
{
    AnalogSignal ntsc(false, testPicture);
    AnalogSignal pal(true, testPicture);
    pal.setOffset(1.7);
    Reception reception;
    reception.receive(ntsc, 40);
    CHECK(!reception.decoder().stats().pal);
    reception.receive(pal, 250);
    CHECK(reception.decoder().stats().pal);
    AnalogSignal other(false, testPicture);
    other.setOffset(-1.2);
    reception.receive(other, 250);
    CHECK(!reception.decoder().stats().pal);
    CHECK(pictureError(reception.fields.back()).first < 0.08f);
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

// Other threads draw the lines and finish the picture, but the pictures are the same, also after gaps, without a signal in between,
// and when the colour is switched off and on.
TEST(Analog, MoreThreadsDrawTheSame)
{
    // The number of a field, the sample at which it was complete, and its pixels in RGBA.
    using Drawn = std::tuple<uint32_t, uint64_t, std::vector<uint8_t>>;
    for (const auto& [pal, fine] : {std::pair{false, false}, std::pair{true, false}, std::pair{false, true}, std::pair{true, true}})
    {
        const size_t block = fine ? 2 * kBlock : kBlock;
        std::array<std::vector<Drawn>, AnalogDecoder::kMostThreads> all;
        for (int threads = 1; threads <= AnalogDecoder::kMostThreads; threads++)
        {
            std::vector<Drawn>& drawn = all[static_cast<size_t>(threads - 1)];
            AnalogSignal signal(pal, testPicture);
            signal.setColours(colourBars);
            signal.setNoise(0.05f);
            if (fine)
            {
                signal.setFine();
            }
            std::thread::id drawing_thread;
            {
                AnalogDecoder decoder([&](const AnalogDecoder::Field& field)
                {
                    std::vector<uint8_t> rgba(static_cast<size_t>(4 * field.width * field.height));
                    gs::analog::drawField(field, rgba.data());
                    drawn.emplace_back(field.number, field.sample, std::move(rgba));
                    drawing_thread = std::this_thread::get_id();
                }, threads, nullptr, fine ? AnalogDecoder::Rate::Fine : AnalogDecoder::Rate::Normal);
                decoder.setColour(true);
                for (int n = 0; n < 140; n++)
                {
                    if (n == 70 || n == 90)
                    {
                        // Lost blocks, the second time up to the same rows of the next field.
                        signal.skip(block);
                        decoder.skip(block);
                        continue;
                    }
                    if (n == 100)
                    {
                        decoder.reset();
                    }
                    if (n == 60 || n == 64)
                    {
                        decoder.setColour(n == 64);
                    }
                    decoder.push(signal.read(block).data(), block);
                }
                decoder.finish();
                CHECK(drawn.size() > 8);
                // What is left in the ring is drawn when the decoder goes away.
                decoder.push(signal.read(block * 12).data(), block * 12);
            }
            CHECK_EQ(drawing_thread != std::this_thread::get_id(), threads > 1);
            CHECK_EQ(all[0].size(), drawn.size());
            CHECK(all[0] == drawn);
        }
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

// The colours set in the menu come out as from the video shader, whose formula this is. Steps of 0 leave every pixel as
// it is.
TEST(Analog, ColoursAreChangedAsInTheShader)
{
    std::vector<uint8_t> rgba;
    for (int n = 0; n < 9 * 9 * 9; n++)
    {
        for (const int step : {n % 9, n / 9 % 9, n / 81})
        {
            rgba.push_back(static_cast<uint8_t>(std::min(32 * step, 255)));
        }
        rgba.push_back(255);
    }
    const size_t pixels = rgba.size() / 4;
    std::vector<uint8_t> rgb(3 * pixels);
    for (int steps = 0; steps < 5 * 5 * 5; steps++)
    {
        gs::analog::PictureSettings settings;
        settings.saturation = steps % 5 - 2;
        settings.contrast = steps / 5 % 5 - 2;
        settings.brightness = steps / 25 - 2;
        const gs::analog::PictureColours colours = gs::analog::pictureColours(settings);
        gs::analog::copyPicture(rgba.data(), rgb.data(), pixels, colours);
        const bool unchanged = settings.saturation == 0 && settings.contrast == 0 && settings.brightness == 0;
        float worst = 0.0f;
        int most_colour = 0;
        for (size_t n = 0; n < pixels; n++)
        {
            const uint8_t* in = &rgba[4 * n];
            const uint8_t* out = &rgb[3 * n];
            const float luma = 0.299f * in[0] + 0.587f * in[1] + 0.114f * in[2];
            for (int c = 0; c < 3; c++)
            {
                const float color = luma + (in[c] - luma) * colours.saturation;
                const float wanted = std::clamp((color - 127.5f) * colours.contrast + 127.5f + 255.0f * colours.brightness, 0.0f, 255.0f);
                worst = std::max(worst, std::fabs(static_cast<float>(out[c]) - wanted));
            }
            const auto [low, high] = std::minmax({out[0], out[1], out[2]});
            most_colour = std::max(most_colour, high - low);
        }
        CHECK(worst < (unchanged ? 0.001f : 1.0f));
        CHECK_EQ(most_colour == 0, settings.saturation == -2);
    }
}

// The pictures come twice as large out of the processor as out of the video shader, whose formula shaderPixel() is. The
// numbers of the NEON version have 16 bits, and its weights are not exact: it may be off a little more in rare places.
TEST(Analog, EnlargesLikeTheShader)
{
    const std::vector<uint8_t> small = detailedPicture();
    for (const PictureEnlarger::Detail& detail : std::initializer_list<PictureEnlarger::Detail>{
             {true, 0.005f, 1.0f}, {true, 0.05f, 1.3f}, {true, 0.02f, 0.7f}, {false, 0.0f, 1.0f}})
    {
        const std::vector<uint8_t> large = enlarge(small, detail);
        int worst = 0;
        int more = 0;
        float sum = 0.0f;
        for (int y = 0; y < 2 * kDetailedHeight; y++)
        {
            for (int x = 0; x < 2 * kDetailedWidth; x++)
            {
                const std::array<float, 3> wanted = shaderPixel(small, x, y, detail);
                for (size_t c = 0; c < 3; c++)
                {
                    const int off = std::abs(large[static_cast<size_t>(3 * (2 * y * kDetailedWidth + x)) + c] - static_cast<int>(std::lround(255.0f * wanted[c])));
                    worst = std::max(worst, off);
                    more += off > 2 ? 1 : 0;
                    sum += static_cast<float>(off * off);
                }
            }
        }
        const float count = static_cast<float>(large.size());
        CHECK(std::sqrt(sum / count) < 0.7f);
        CHECK(static_cast<float>(more) < 0.02f * count);
        CHECK(worst <= (PictureEnlarger::kFast && detail.follow_edges ? 40 : 1));
    }
}

// The rows may come in any pieces, and what is reported as finished does not change any more.
TEST(Analog, EnlargesRowByRow)
{
    const std::vector<uint8_t> small = detailedPicture();
    const PictureEnlarger::Detail detail = {true, 0.005f, 1.0f};
    const std::vector<uint8_t> whole = enlarge(small, detail);
    for (const int step : {1, 2, 3, 8, 50})
    {
        std::vector<uint8_t> large(whole.size());
        PictureEnlarger enlarger;
        enlarger.begin(kDetailedWidth, kDetailedHeight, detail, large.data());
        int finished = 0;
        bool right = true;
        for (int row = 0; row < kDetailedHeight; row += step)
        {
            const int rows = std::min(step, kDetailedHeight - row);
            const int now = enlarger.add(small.data() + 3 * row * kDetailedWidth, rows);
            // Only the last two source rows may be waited for.
            right = right && now >= finished && now >= 2 * (row + rows) - 3;
            finished = now;
            right = right && std::equal(large.begin(), large.begin() + 6 * finished * kDetailedWidth, whole.begin());
        }
        CHECK(right);
        CHECK_EQ(finished, 2 * kDetailedHeight);
        CHECK(large == whole);
    }
}

// The scaler can reuse its row buffers immediately. Check its output against a separate whole-frame filter,
// including the SIMD tail, both picture boundaries and a switch back to zero on the same scaler.
TEST(Analog, SharpnessAsRowsAreEnlarged)
{
    const auto small = detailedPicture();
    constexpr int width = 2 * kDetailedWidth;
    constexpr int height = 2 * kDetailedHeight;
    PictureEnlarger scaler;
    gs::analog::PictureSharpness filter;
    for (bool edges : {false, true})
    {
        const PictureEnlarger::Detail detail = {edges, 0.02f, 1.0f};
        const auto plain = enlarge(small, detail);
        const auto luma = [&](int x, int y)
        {
            const auto* p = plain.data() + 3 * (std::clamp(y, 0, height - 1) * width + std::clamp(x, 0, width - 1));
            return (77 * p[0] + 150 * p[1] + 29 * p[2] + 128) >> 8;
        };
        for (const float gain : {1.2f, -0.8f, 0.0f})
        {
            std::vector<uint8_t> expected = plain;
            if (gain != 0.0f)
            {
                filter.prepare(gain, detail.noise, detail.contrast);
                for (int y = 0; y < height; y++)
                {
                    for (int x = 0; x < width; x++)
                    {
                        const int mean = (luma(x - 1, y) + luma(x + 1, y) + luma(x, y - 1) + luma(x, y + 1) + 2) / 4;
                        float fine = 0.5f * static_cast<float>(luma(x, y) - mean);
                        if (gain > 0)
                        {
                            fine *= fine * fine / (fine * fine + 255.0f * 255.0f * (2.25f * detail.noise * detail.noise + 0.0001f));
                        }
                        const int delta = static_cast<int>(std::lround(gain * fine));
                        for (int c = 0; c < 3; c++)
                        {
                            auto& channel = expected[static_cast<size_t>(3 * (y * width + x) + c)];
                            channel = static_cast<uint8_t>(std::clamp(channel + delta, 0, 255));
                        }
                    }
                }
            }
            std::vector<uint8_t> result(plain.size(), 0);
            scaler.begin(kDetailedWidth, kDetailedHeight, detail, result.data(), gain == 0 ? nullptr : &filter);
            for (int row = 0; row < kDetailedHeight; row++)
            {
                const int done = scaler.add(small.data() + 3 * row * kDetailedWidth, 1);
                const int ready = std::max(0, 2 * (row + 1) - (gain == 0 ? 3 : 4));
                CHECK_EQ(done, row + 1 == kDetailedHeight ? height : ready);
                CHECK(std::equal(result.begin(), result.begin() + 3 * width * done, expected.begin()));
            }
        }
    }
}

// The painter shows complete pictures only, and paints rows as they come.
TEST(Analog, PainterShowsCompletePictures)
{
    PaintedPictures screen;
    PicturePainter painter(screen);
    const PicturePainter::Pixels first = plainPicture(10);
    const PicturePainter::Pixels second = plainPicture(20);
    const PicturePainter::Pixels third = plainPicture(30);
    for (const bool enlarge : {false, true})
    {
        screen.enlarge = enlarge;
        screen.shown.clear();
        painter.addRows(first, kPlainWidth, kPlainHeight, 8);
        painter.finish();
        CHECK(screen.painted_rows >= 8);
        CHECK(screen.shown.empty());
        // The signal broke off, and another picture begins.
        painter.addRows(second, kPlainWidth, kPlainHeight, 16);
        painter.addPicture(second, kPlainWidth, kPlainHeight, 2);
        painter.finish();
        painter.addPicture(third, kPlainWidth, kPlainHeight, 3);
        painter.finish();
        CHECK((screen.shown == std::vector<std::pair<uint32_t, int>>{{2, 20}, {3, 30}}));
        CHECK((screen.size == std::pair<int, int>(enlarge ? 2 * kPlainWidth : kPlainWidth, enlarge ? 2 * kPlainHeight : kPlainHeight)));
        CHECK_EQ(screen.painted_rows, screen.size.second);
        // After this nothing more is shown.
        painter.addRows(first, kPlainWidth, kPlainHeight, kPlainHeight);
        painter.clear();
        painter.finish();
        CHECK_EQ(screen.shown.size(), 2u);
        CHECK_EQ(screen.ended, screen.begun);
    }
    CHECK_EQ(painter.leftOut(), 0u);
}

// What is cleared is not shown, even when it is being painted. Nobody waits for that, and its memory becomes free
// although no other picture follows.
TEST(Analog, PainterGivesUpClearedPictures)
{
    PaintedPictures screen;
    PicturePainter painter(screen);
    for (const bool pause : {false, true})
    {
        screen.waiting = false;
        {
            std::unique_lock<std::mutex> stop(screen.mutex);
            painter.addPicture(plainPicture(1), kPlainWidth, kPlainHeight, 1);
            while (!screen.waiting)
            {
                std::this_thread::yield();
            }
            // With the painter stopped this would never return if it waited.
            if (pause)
            {
                painter.pause(true);
            }
            else
            {
                painter.clear();
            }
        }
        painter.finish();
        CHECK(screen.shown.empty());
        CHECK_EQ(screen.ended, screen.begun);
    }
    const int begun = screen.begun;
    painter.addRows(plainPicture(2), kPlainWidth, kPlainHeight, 8);
    painter.addPicture(plainPicture(3), kPlainWidth, kPlainHeight, 3);
    painter.finish();
    CHECK_EQ(screen.begun, begun);
    painter.pause(false);
    painter.addPicture(plainPicture(4), kPlainWidth, kPlainHeight, 4);
    painter.finish();
    CHECK((screen.shown == std::vector<std::pair<uint32_t, int>>{{4, 4}}));
}

// A setting changed in the middle of a picture counts from the next one.
TEST(Analog, PainterKeepsTheLookOfAPicture)
{
    PaintedPictures screen;
    PicturePainter painter(screen);
    const PicturePainter::Pixels first = plainPicture(10);
    painter.addRows(first, kPlainWidth, kPlainHeight, 8);
    painter.finish();
    screen.enlarge = true;
    painter.addPicture(first, kPlainWidth, kPlainHeight, 1);
    painter.finish();
    CHECK((screen.size == std::pair<int, int>(kPlainWidth, kPlainHeight)));
    painter.addPicture(plainPicture(20), kPlainWidth, kPlainHeight, 2);
    painter.finish();
    CHECK((screen.size == std::pair<int, int>(2 * kPlainWidth, 2 * kPlainHeight)));
    CHECK((screen.shown == std::vector<std::pair<uint32_t, int>>{{1, 10}, {2, 20}}));
}

// A picture in planes goes to the target as it is if that takes it, and as RGB if not.
TEST(Analog, PainterPassesPlanesOn)
{
    PaintedPictures screen;
    PicturePainter painter(screen);
    const auto grey = [](uint8_t value)
    {
        auto pixels = std::make_shared<std::vector<uint8_t>>(gs::planesSize(kPlainWidth, kPlainHeight), uint8_t{128});
        std::fill_n(pixels->begin(), kPlainWidth * kPlainHeight, value);
        return pixels;
    };
    for (const bool takes : {true, false, true})
    {
        screen.takes_planes = takes;
        const uint8_t value = takes ? 40 : 50;
        const PicturePainter::Pixels pixels = grey(value);
        painter.addRows(pixels, kPlainWidth, kPlainHeight, 8, true);
        painter.finish();
        CHECK_EQ(screen.painted_rows.load(), 8);
        painter.addPicture(pixels, kPlainWidth, kPlainHeight, value, true);
        painter.finish();
        CHECK_EQ(screen.painted_rows.load(), kPlainHeight);
        CHECK((screen.size == std::pair<int, int>(kPlainWidth, kPlainHeight)));
    }
    // The next one in RGBA.
    painter.addPicture(plainPicture(60), kPlainWidth, kPlainHeight, 60);
    painter.finish();
    CHECK_EQ(screen.plane_pictures.load(), 2);
    CHECK((screen.shown == std::vector<std::pair<uint32_t, int>>{{40, 40}, {50, 50}, {40, 40}, {60, 60}}));
}

// All five levels keep the same scale. The edge must get stronger with each step, including the step through zero.
TEST(Analog, SharpnessAcrossDetailLevels)
{
    constexpr int width = 32;
    PaintedPictures screen;
    screen.enlarge = true;
    PicturePainter painter(screen);
    for (const auto& [height, edges] : {std::pair{240, false}, {240, true}, {288, false}, {288, true}, {480, false}, {576, false}})
    {
        screen.follow_edges = edges;
        const int scale = height <= 288 ? 2 : 1;
        for (const bool planes : {false, true})
        {
            const int channels = planes ? 1 : 4;
            const size_t count = static_cast<size_t>(width * height);
            auto input = std::make_shared<std::vector<uint8_t>>(planes ? gs::planesSize(width, height) : 4 * count, 128);
            for (int i = 0; i < width * height; i++)
            {
                std::fill_n(input->begin() + i * channels, channels, i % width < width / 2 ? 72 : 184);
            }
            const auto original = *input;
            for (const bool direct : {false, true})
            {
                if (direct && (!planes || scale == 2))
                {
                    continue;
                }
                screen.takes_planes = direct;
                int previous = 0;
                gs::YuvPicture retained;
                for (int level = -2; level <= 2; level++)
                {
                    screen.settings.sharpness = level;
                    painter.addRows(input, width, height, 8, planes);
                    painter.finish();
                    if (scale == 1)
                    {
                        CHECK_EQ(screen.painted_rows.load(), level == 0 ? 8 : planes ? 6 : 7);
                    }
                    else
                    {
                        CHECK_EQ(screen.painted_rows.load(), level == 0 ? 13 : 12);
                    }
                    painter.addPicture(input, width, height, static_cast<uint32_t>(level + 3), planes);
                    painter.finish();
                    CHECK_EQ(screen.size.first, scale * width);
                    CHECK_EQ(screen.size.second, scale * height);
                    CHECK_EQ(screen.painted_rows.load(), scale * height);
                    const int stride = direct ? 1 : 3;
                    const uint8_t* pixels = direct ? screen.planes.luma : screen.rgb().data();
                    const int edge = stride * scale * width / 2;
                    const int contrast = pixels[edge] - pixels[edge - stride];
                    if (level == 0 && scale == 2)
                    {
                        // Bilinear interpolation places the two middle pixels at 1/4 and 3/4 of the step.
                        CHECK(edges ? contrast > 56 : contrast == 56);
                    }
                    CHECK(contrast > previous);
                    previous = contrast;
                    for (int y : {5, 6, 7, 8, scale * height - 1})
                    {
                        const int pos = edge + stride * scale * width * y;
                        CHECK_EQ(pixels[pos] - pixels[pos - stride], contrast);
                    }
                    if (direct)
                    {
                        CHECK(std::equal(original.begin() + static_cast<ptrdiff_t>(count), original.end(), screen.planes.chroma));
                        if (level == 0)
                        {
                            CHECK(screen.planes.luma == input->data());
                            CHECK_EQ(contrast, 112);
                        }
                        if (level == -2)
                        {
                            retained = screen.planes;
                        }
                        CHECK(retained.luma[width / 2] < 184);
                    }
                    CHECK(*input == original);
                }
            }
        }
    }
}

// Sending the unsharpened interpolation back as a High frame must give identical pixels at every gain.
TEST(Analog, SharpnessUsesTheSameGridAfterInterpolation)
{
    PaintedPictures screen;
    screen.enlarge = true;
    PicturePainter painter(screen);
    for (const auto& [width, height] : {std::pair{320, 240}, {384, 288}})
    {
        const size_t count = static_cast<size_t>(width * height);
        auto source = std::make_shared<std::vector<uint8_t>>(4 * count, 255);
        for (size_t i = 0; i < count; i++)
        {
            std::fill_n(source->begin() + static_cast<ptrdiff_t>(4 * i), 3, (i / 9 + i / width) % 2 ? 80 : 160);
        }
        for (bool edges : {false, true})
        {
            screen.follow_edges = edges;
            screen.settings.sharpness = 0;
            painter.addPicture(source, width, height, 1);
            painter.finish();
            CHECK_EQ(screen.size.first, width * 2);
            CHECK_EQ(screen.size.second, height * 2);
            auto high = std::make_shared<std::vector<uint8_t>>(16 * count, 255);
            for (size_t i = 0; i < 4 * count; i++)
            {
                std::copy_n(screen.rgb().data() + 3 * i, 3, high->data() + 4 * i);
            }
            for (int level : {-2, -1, 0, 1, 2})
            {
                screen.settings.sharpness = level;
                painter.addRows(source, width, height, 17);
                painter.finish();
                painter.addPicture(source, width, height, 2);
                painter.finish();
                const auto scaled = screen.rgb();
                painter.addPicture(high, 2 * width, 2 * height, 3);
                painter.finish();
                CHECK(scaled == screen.rgb());
            }
        }
    }
}

// A painter that is too slow leaves out pictures, but shows the newest one, and nobody waits for it.
TEST(Analog, PainterLeavesOutPictures)
{
    PaintedPictures screen;
    PicturePainter painter(screen);
    {
        std::unique_lock<std::mutex> stop(screen.mutex);
        painter.addPicture(plainPicture(1), kPlainWidth, kPlainHeight, 1);
        while (!screen.waiting)
        {
            std::this_thread::yield();
        }
        for (uint32_t number = 2; number <= 5; number++)
        {
            const PicturePainter::Pixels pixels = plainPicture(static_cast<uint8_t>(number));
            painter.addRows(pixels, kPlainWidth, kPlainHeight, 8);
            painter.addPicture(pixels, kPlainWidth, kPlainHeight, number);
        }
    }
    painter.finish();
    CHECK((screen.shown == std::vector<std::pair<uint32_t, int>>{{1, 1}, {5, 5}}));
    CHECK_EQ(painter.leftOut(), 3u);
}

// The rows of a field that are ready early are those of the complete field, also after a gap and in colour.
TEST(Analog, RowsComeBeforeTheField)
{
    for (const auto& [pal, fine] : {std::pair{false, false}, std::pair{true, false}, std::pair{false, true}, std::pair{true, true}})
    {
        for (int threads = 1; threads <= AnalogDecoder::kMostThreads; threads++)
        {
            std::vector<uint8_t> rows;
            std::vector<uint8_t> planes;
            int next = 0;
            int parts = 0;
            int fields = 0;
            int wrong = 0;
            AnalogDecoder decoder([&](const AnalogDecoder::Field& field)
            {
                std::vector<uint8_t> whole(static_cast<size_t>(4 * field.width * field.height));
                gs::analog::drawField(field, whole.data());
                wrong += next != field.height || parts < 20 || rows != whole ? 1 : 0;
                CHECK_EQ(gs::analog::hasPlanes(field), fine);
                if (fine)
                {
                    std::vector<uint8_t> whole_planes(gs::planesSize(field.width, field.height));
                    gs::analog::drawPlanes(field, whole_planes.data(), 0, field.height);
                    wrong += planes != whole_planes ? 1 : 0;
                }
                fields++;
            }, threads, [&](const AnalogDecoder::Field& field, int from, int to)
            {
                if (from == 0)
                {
                    rows.assign(static_cast<size_t>(4 * field.width * field.height), 0);
                    planes.assign(gs::planesSize(field.width, field.height), 0);
                    parts = 0;
                }
                else if (from != next)
                {
                    wrong++;
                }
                gs::analog::drawField(field, rows.data(), from, to);
                if (fine)
                {
                    gs::analog::drawPlanes(field, planes.data(), from, to);
                }
                next = to;
                parts++;
            }, fine ? AnalogDecoder::Rate::Fine : AnalogDecoder::Rate::Normal);
            decoder.setColour(true);
            AnalogSignal signal(pal, testPicture);
            signal.setColours(colourBars);
            if (fine)
            {
                signal.setFine();
            }
            for (int n = 0; n < (fine ? 320 : 160); n++)
            {
                if (n == 100)
                {
                    signal.read(kBlock);
                    decoder.skip(kBlock);
                }
                decoder.push(signal.read(kBlock).data(), kBlock);
            }
            decoder.finish();
            CHECK(fields > 8);
            CHECK_EQ(wrong, 0);
        }
    }
}

// The planes show the picture that drawField() draws, in colour and in black and white.
TEST(Analog, PlanesAreTheSamePicture)
{
    for (const auto& [pal, coloured] : {std::pair{true, true}, std::pair{false, true}, std::pair{true, false}})
    {
        int compared = 0;
        AnalogDecoder decoder([&, coloured = coloured](const AnalogDecoder::Field& field)
        {
            if (field.number < 6 || (coloured && field.colour_u == nullptr))
            {
                return;
            }
            const size_t pixels = static_cast<size_t>(field.width * field.height);
            std::vector<uint8_t> rgba(4 * pixels);
            gs::analog::drawField(field, rgba.data());
            const auto planes = std::make_shared<std::vector<uint8_t>>(gs::planesSize(field.width, field.height));
            gs::analog::drawPlanes(field, planes->data(), 0, field.height);
            std::vector<uint8_t> shown(4 * pixels);
            gs::convertYuvRows(gs::planesPicture(planes, field.width, field.height), 0, field.height, {}, true, shown.data());
            double sum = 0.0;
            size_t far = 0;
            for (size_t n = 0; n < 4 * pixels; n++)
            {
                const int difference = std::abs(rgba[n] - shown[n]);
                sum += difference;
                far += difference > 6 ? 1 : 0;
            }
            // Beside the edges of the bars two pixels share a colour.
            CHECK(sum / static_cast<double>(4 * pixels) < (coloured ? 0.7 : 0.01));
            CHECK(static_cast<double>(far) / static_cast<double>(4 * pixels) < (coloured ? 0.02 : 0.0001));
            compared++;
        }, 1, nullptr, AnalogDecoder::Rate::Fine);
        decoder.setColour(coloured);
        AnalogSignal signal(pal, testPicture);
        if (coloured)
        {
            signal.setColours(colourBars);
        }
        signal.setFine();
        for (int n = 0; n < 320; n++)
        {
            decoder.push(signal.read(kBlock).data(), kBlock);
        }
        decoder.finish();
        CHECK(compared > 3);
    }
}

// The settings of the menu do the same to planes as to RGB. The planes have two steps of rounding more.
TEST(Analog, ColoursOfPlanesAreChangedAsThoseOfRgb)
{
    // Soft colours, so that nothing reaches the ends of the range: there the two differ a little.
    constexpr int kColours = 6 * 6 * 6;
    std::vector<uint8_t> rgba;
    const auto planes = std::make_shared<std::vector<uint8_t>>(gs::planesSize(2 * kColours, 2));
    for (int n = 0; n < 2 * kColours; n++)
    {
        const std::array<double, 3> rgb = {90.0 + 15 * (n / 2 % 6), 90.0 + 15 * (n / 2 / 6 % 6), 90.0 + 15 * (n / 2 / 36)};
        const double luma = 0.299 * rgb[0] + 0.587 * rgb[1] + 0.114 * rgb[2];
        for (const double value : rgb)
        {
            rgba.push_back(static_cast<uint8_t>(value));
        }
        rgba.push_back(255);
        const size_t x = static_cast<size_t>(n);
        (*planes)[x] = (*planes)[x + 2 * kColours] = static_cast<uint8_t>(std::lround(luma));
        (*planes)[x + 4 * kColours] = static_cast<uint8_t>(std::lround(128.0 + (n % 2 == 0 ? (rgb[2] - luma) / 1.772 : (rgb[0] - luma) / 1.402)));
    }
    std::vector<uint8_t> rgb(6 * kColours);
    std::vector<uint8_t> shown(6 * kColours);
    for (int steps = 0; steps < 5 * 5 * 5; steps++)
    {
        gs::analog::PictureSettings settings;
        settings.saturation = steps % 5 - 2;
        settings.contrast = steps / 5 % 5 - 2;
        settings.brightness = steps / 25 - 2;
        const gs::analog::PictureColours colours = gs::analog::pictureColours(settings);
        const gs::YuvChange change = gs::analog::yuvChange(colours);
        CHECK_EQ(change.changesNothing(), settings.saturation == 0 && settings.contrast == 0 && settings.brightness == 0);
        gs::analog::copyPicture(rgba.data(), rgb.data(), 2 * kColours, colours);
        gs::convertYuvRows(gs::planesPicture(planes, 2 * kColours, 2), 0, 1, change, false, shown.data());
        int worst = 0;
        for (size_t n = 0; n < rgb.size(); n++)
        {
            if (rgb[n] > 0 && rgb[n] < 255)
            {
                worst = std::max(worst, std::abs(rgb[n] - shown[n]));
            }
        }
        CHECK(worst <= 5);
    }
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
            CHECK(reception.worstError(colourBars) < 0.03f);
            CHECK(reception.dots() < 0.03f);
        }
    }
}

// An echo at one antenna changes the carrier there. The colour used to become too strong by it, with an error of 0.13.
TEST(Analog, EchoKeepsTheColour)
{
    AnalogSignal signal(true, testPicture);
    signal.setColours(colourBars, 0.25f);
    signal.setEcho(0.5f, 3, 0.25);
    ColourReception reception;
    reception.receive(signal, 184);
    CHECK_EQ(reception.decoder().stats().colour, 1.0f);
    CHECK(reception.worstError(colourBars) < 0.07f);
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
            // The worst of all pixels: with other noise it comes to 0.14..0.26.
            CHECK(receptions[1].largestColour() < 0.3f);
        }
    }
}

// Where the burst is about as strong as its noise, the colour came and went every second: one field in which it looked
// weaker than it is ended the mean over the fields. It takes many fields to see that, so each case is a test, and they
// can run at the same time.
TEST(Analog, WeakColourStaysNtscNoisy)
{
    checkWeakColourStays(false, 0.18f);
}

TEST(Analog, WeakColourStaysNtscNoisier)
{
    checkWeakColourStays(false, 0.22f);
}

// The burst is far below its noise here, like in recordings at 8 dB.
TEST(Analog, WeakColourStaysNtscFaint)
{
    checkWeakColourStays(false, 0.35f);
}

TEST(Analog, WeakColourStaysPalNoisy)
{
    checkWeakColourStays(true, 0.18f);
}

TEST(Analog, WeakColourStaysPalNoisier)
{
    checkWeakColourStays(true, 0.22f);
}

// An offset in the receiver turns the phase with the signal. Without its correction a grey slope has
// coloured rings. The offsets are those of an RTL8812BU and, half as large as the signal, an RTL8812EU.
TEST(Analog, ReceiverErrorsGiveNoColour)
{
    const auto slope = [](float x, float)
    {
        const float grey = 0.1f + 0.8f * x;
        return std::array<float, 3>{grey, grey, grey};
    };
    for (const auto& [offset_i, offset_q] : {std::pair{24.0f, -5.0f}, std::pair{-125.0f, 15.0f}})
    {
        AnalogSignal signal(false, testPicture);
        signal.setColours(slope, 0.25f);
        signal.setReceiverError(offset_i, offset_q, 1.03f);
        ColourReception reception;
        reception.receive(signal, 150);
        CHECK_EQ(reception.decoder().stats().colour, 1.0f);
        CHECK(reception.largestColour() < 0.06f);
    }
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
    weak.setColours(colourBars, 0.08f);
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

TEST(Analog, WidensThePicture)
{
    CHECK_EQ(gs::analog::wideWidth(240), 426);
    CHECK_EQ(gs::analog::wideWidth(288), 512);
    CHECK_EQ(gs::analog::wideWidth(480), 852);
    CHECK_EQ(gs::analog::wideWidth(576), 1024);
    // The layout on the screen, whether the display stretches the picture or gets it stretched.
    CHECK_EQ(gs::analog::shownWidth(384, 288, false), 384);
    CHECK_EQ(gs::analog::shownWidth(384, 288, true), 512);
    CHECK_EQ(gs::analog::shownWidth(640, 480, true), 852);
    CHECK_EQ(gs::analog::shownWidth(852, 480, true), 852);
    for (const auto& [width, height] : {std::pair{320, 240}, std::pair{384, 288}, std::pair{640, 480}, std::pair{768, 576}})
    {
        // Brighter from left to right, green from top to bottom, blue full.
        std::vector<uint8_t> narrow;
        for (int y = 0; y < height; y++)
        {
            for (int x = 0; x < width; x++)
            {
                narrow.insert(narrow.end(), {static_cast<uint8_t>(x * 255 / (width - 1)), static_cast<uint8_t>(y * 255 / (height - 1)), 255, 255});
            }
        }
        const int wide_width = gs::analog::wideWidth(height);
        std::vector<uint8_t> wide(static_cast<size_t>(4 * wide_width * height));
        gs::analog::widenPicture(narrow.data(), width, height, wide.data());
        int worst = 0;
        bool others_kept = true;
        for (int y = 0; y < height; y++)
        {
            for (int x = 0; x < wide_width; x++)
            {
                const uint8_t* pixel = wide.data() + 4 * (y * wide_width + x);
                worst = std::max(worst, std::abs(pixel[0] - x * 255 / (wide_width - 1)));
                others_kept = others_kept && pixel[1] == y * 255 / (height - 1) && pixel[2] == 255 && pixel[3] == 255;
            }
        }
        CHECK(worst <= 2);
        CHECK(others_kept);
    }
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
    constexpr float kNoiseLevel = 48.0f;
    // The level of the samples for a signal of so many dB above the noise.
    const auto level = [](float db, int index)
    {
        const float power = std::pow(10.0f, db / 10.0f) + 1.0f;
        return kNoiseLevel * std::sqrt(power * std::pow(10.0f, static_cast<float>(gs::analog::kMinGainIndex - index) / 10.0f));
    };
    float last = 0.0f;
    for (const float db : {10.0f, 20.0f, 30.0f, 40.0f})
    {
        const float strength = gs::analog::signalStrength(gs::analog::signalPower(0x28, level(db, 0x28), kNoiseLevel));
        CHECK(strength > last + 0.03f);
        CHECK(strength < 0.95f);
        CHECK(std::fabs(gs::analog::signalStrength(gs::analog::signalPower(0x40, level(db, 0x40), kNoiseLevel)) - strength) < 0.01f);
        last = strength;
    }
    CHECK_EQ(gs::analog::signalStrength(gs::analog::signalPower(gs::analog::kMinGainIndex, kNoiseLevel, kNoiseLevel)), 0.0f);
    CHECK_EQ(gs::analog::signalStrength(gs::analog::signalPower(0x44, 170.0f, kNoiseLevel)), 1.0f);
    CHECK_EQ(gs::analog::signalStrength(gs::analog::signalPower(0x1c, 0.0f, kNoiseLevel)), 0.0f);
}

// Both antennas at once when the first one gets weak or has no video, and back only when it stays strong and
// receives the video.
TEST(Analog, SecondAntennaIsForAWeakFirstOne)
{
    gs::analog::AntennaChoice choice;
    const auto update = [&choice](float db, bool video = true, float snr_db = 30.0f) { return choice.update(std::pow(10.0f, db / 10.0f), video, snr_db); };
    const auto stays = [&update](int updates, bool both, float db, bool video = true, float snr_db = 30.0f)
    {
        for (int n = 0; n < updates; n++)
        {
            CHECK_EQ(update(db, video, snr_db), both);
        }
    };
    CHECK(!choice.both());
    stays(100, false, 40.0f);
    CHECK(!update(21.0f));
    CHECK(update(19.0f));
    // Between the limits nothing changes, however long.
    stays(100, true, 23.0f);
    stays(19, true, 30.0f);
    CHECK(update(23.0f));
    stays(19, true, 30.0f);
    CHECK(!update(30.0f));
    CHECK(!update(23.0f));

    // A short time without video is normal after tuning.
    stays(9, false, 40.0f, false);
    CHECK(!update(40.0f));
    stays(9, false, 40.0f, false);
    CHECK(update(40.0f, false));
    // The second antenna has the video, the first one something else.
    stays(100, true, 40.0f, false);
    stays(100, true, 40.0f, true, 3.0f);
    stays(19, true, 40.0f);
    CHECK(!update(40.0f));
}

// Tells which antenna receives the camera.
TEST(Analog, EachAntennaHasItsSignalToNoiseRatio)
{
    AnalogSignal signal(false, testPicture);
    signal.setNoise(50.0f, 0.05f);
    Reception reception;
    reception.receive(signal, 92);
    const AnalogDecoder::Stats stats = reception.decoder().stats();
    CHECK(stats.locked);
    CHECK(stats.antenna_snr_db[0] < 5.0f);
    CHECK(std::fabs(stats.antenna_snr_db[1] - 26.0f) < 3.0f);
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

// The same with pairs of the converters, and the change of the kind leaves the gain about right.
TEST(Analog, GainSettlesWithPairs)
{
    for (const float strength : {20.0f, 170.0f, 1500.0f})
    {
        int index = 0x38;
        const auto level = [&]() { return std::min(strength * std::pow(10.0f, static_cast<float>(0x38 - index) / 20.0f), 127.0f * gs::analog::kPairLevel); };
        const auto settle = [&](float wanted)
        {
            int changes = 0;
            for (int next = gs::analog::nextGainIndex(index, level(), wanted); next != index && changes < 20; next = gs::analog::nextGainIndex(index, level(), wanted))
            {
                index = next;
                changes++;
            }
            return changes;
        };
        settle(gs::analog::kNormalLevel);
        index -= gs::analog::kPairsGain;
        CHECK(settle(gs::analog::kPairsLevel) <= 1);
        // Neither few bits nor cut off.
        CHECK(level() > 45.0f * gs::analog::kPairLevel && level() < 105.0f * gs::analog::kPairLevel);
    }
}

// Pairs need a strong signal for a while and end at once with a weak one. Where they do not last they are tried less often.
TEST(Analog, PairsAreForAStrongSignal)
{
    constexpr float kStep = 0.02f;
    gs::analog::PairsChoice choice;
    const auto stays = [&](float seconds, bool pairs, float db, bool video = true)
    {
        for (int n = 0; n < std::lround(seconds / kStep); n++)
        {
            CHECK_EQ(choice.update(kStep, video, db, pairs), pairs);
        }
    };
    // Seconds until the pairs begin.
    const auto waits = [&](float db)
    {
        int n = 1;
        while (!choice.update(kStep, true, db, false) && n < 10000)
        {
            n++;
        }
        return static_cast<float>(n) * kStep;
    };
    // Pairs that are too weak from the start: their ratio has to settle first.
    const auto fails = [&](float db)
    {
        stays(0.22f, true, db);
        choice.update(kStep, true, db, true);
        CHECK(!choice.update(kStep, true, db, true));
    };
    stays(30.0f, false, 22.0f);
    stays(30.0f, false, 35.0f, false);
    CHECK(std::fabs(waits(26.0f) - 1.0f) < 0.1f);
    // A ratio from before the change does not count.
    CHECK(choice.update(kStep, true, 10.0f, false));
    stays(30.0f, true, 20.0f);
    CHECK(!choice.update(kStep, true, 17.0f, true));
    // Nor does one of pairs after it.
    CHECK(!choice.update(5.0f, true, 30.0f, true));
    CHECK(std::fabs(waits(26.0f) - 1.0f) < 0.1f);
    CHECK(!choice.update(kStep, false, 0.0f, true));
    CHECK(std::fabs(waits(26.0f) - 2.0f) < 0.1f);
    fails(10.0f);
    CHECK(std::fabs(waits(26.0f) - 4.0f) < 0.1f);
    for (int n = 0; n < 5; n++)
    {
        fails(10.0f);
        waits(26.0f);
    }
    fails(10.0f);
    CHECK(std::fabs(waits(26.0f) - 30.0f) < 0.1f);
    stays(11.0f, true, 30.0f);
    CHECK(!choice.update(kStep, true, 10.0f, true));
    CHECK(std::fabs(waits(26.0f) - 1.0f) < 0.1f);

    // The decoder still has the ratio of the pairs before the camera was gone for a moment: it does not end the new ones.
    CHECK(!choice.update(kStep, false, 0.0f, true));
    waits(35.0f);
    stays(0.1f, true, 8.0f);
    stays(1.0f, true, 34.0f);

    // With other limits.
    choice = gs::analog::PairsChoice({30.0f, 16.0f});
    stays(30.0f, false, 29.0f);
    CHECK(std::fabs(waits(31.0f) - 1.0f) < 0.1f);
    stays(0.2f, true, 10.0f);
    stays(1.0f, true, 17.0f);
    CHECK(!choice.update(kStep, true, 15.0f, true));
    CHECK(std::fabs(waits(31.0f) - 2.0f) < 0.1f);
    CHECK(!choice.update(kStep, false, 0.0f, true));
}

//===================================================================================
//===================================================================================
// The number of pictures per second stands still while nothing changes, and shows a freeze at once.
TEST(Analog, PictureRateIsSteadyAndShowsAFreeze)
{
    gs::PictureRate rate;
    CHECK_EQ(std::lround(rate.update(30, 0.5)), 60L);
    // The 59.94 fields of NTSC per second: now and then one less is counted.
    for (int n = 0; n < 100; n++)
    {
        CHECK_EQ(std::lround(rate.update(n % 17 == 16 ? 29 : 30, 0.5)), 60L);
    }
    // A quarter of a second without a picture.
    CHECK_EQ(std::lround(rate.update(15, 0.5)), 30L);
    CHECK_EQ(std::lround(rate.update(30, 0.5)), 60L);
    // The next count comes late because nothing was received: the time counts, not the samples.
    CHECK_EQ(std::lround(rate.update(30, 1.0)), 30L);
    CHECK_EQ(std::lround(rate.update(0, 0.5)), 0L);
}

TEST(Analog, LowRateAlarmComesAfterASecond)
{
    gs::PictureRate rate;
    gs::LowRateAlarm alarm;
    const auto count = [&](uint32_t pictures, float full_rate) { return alarm.update(rate.update(pictures, 0.5), full_rate, 0.5); };
    // The first count is not a whole one, and the next may be one short.
    CHECK(!count(12, 60.0f));
    CHECK(!count(29, 60.0f));
    for (int n = 0; n < 100; n++)
    {
        CHECK(!count(n % 17 == 16 ? 29 : 30, 60.0f));
    }
    // A short freeze, also when it falls into two counts.
    CHECK(!count(22, 60.0f));
    CHECK(!count(22, 60.0f));
    CHECK(!count(30, 60.0f));
    // A long one: the number has been low for a second with the third count.
    CHECK(!count(25, 60.0f));
    CHECK(!count(25, 60.0f));
    CHECK(count(25, 60.0f));
    CHECK(count(25, 60.0f));
    CHECK(!count(30, 60.0f));
    // The full rate of PAL is 50.
    for (int n = 0; n < 10; n++)
    {
        CHECK(!count(25, 50.0f));
    }
}

//===================================================================================
//===================================================================================
// Digital video with a count a second. Pictures lost on the air are missing in both numbers and are no alarm.
TEST(Analog, ShownPicturesAreComparedWithTheReceivedOnes)
{
    gs::ShownPictures pictures;
    // They arrive in groups, so the counts differ although all of them are shown.
    for (int n = 0; n < 20; n++)
    {
        pictures.update(n % 2 == 0 ? 61 : 59, n % 2 == 0 ? 59 : 61, 1.0);
        CHECK(!pictures.low() || n < 2);
    }
    CHECK(!pictures.low());
    for (int n = 0; n < 5; n++)
    {
        pictures.update(41, 41, 1.0);
        CHECK(!pictures.low());
    }
    pictures.update(60, 48, 1.0);
    CHECK(!pictures.low());
    pictures.update(60, 48, 1.0);
    CHECK(pictures.low());
    CHECK(std::lround(pictures.received()) == 60);
    CHECK(std::lround(pictures.shown()) == 48);
    pictures.update(60, 60, 1.0);
    CHECK(!pictures.low());
}
