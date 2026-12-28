#include "gs_nv12_picture.h"
#include "gs_yuv_picture.h"
#include "test_framework.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace
{

using gs::Nv12Picture;
using gs::Nv12LensCorrector;
using gs::RowWorkers;
using gs::YuvMatrix;
using gs::render::LensCorrectionParams;

//===================================================================================
//===================================================================================
// A picture in columns, and the same with whole rows.
struct TestPicture
{
    int width = 0;
    int height = 0;
    std::vector<uint8_t> columns;
    Nv12Picture view;
    std::vector<uint8_t> luma;
    std::vector<uint8_t> chroma;
    // The same as the view, of "luma" and "chroma".
    Nv12Picture rows() const
    {
        return {luma.data(), chroma.data(), static_cast<size_t>(width), 0, width, height};
    }
};

//===================================================================================
//===================================================================================
// Fills a picture without sharp edges. The spare rows and bytes of the columns have a value that is not in it.
TestPicture makePicture(int width, int height)
{
    TestPicture picture;
    picture.width = width;
    picture.height = height;
    picture.luma.resize(static_cast<size_t>(width) * height);
    picture.chroma.resize(static_cast<size_t>(width) * height / 2);
    for (int y = 0; y < height; y++)
    {
        for (int x = 0; x < width; x++)
        {
            picture.luma[static_cast<size_t>(y) * width + x] = static_cast<uint8_t>(125.0 + 100.0 * std::sin(x * 0.043) * std::cos(y * 0.061));
        }
    }
    for (int y = 0; y < height / 2; y++)
    {
        for (int x = 0; x < width; x++)
        {
            picture.chroma[static_cast<size_t>(y) * width + x] =
                static_cast<uint8_t>(128.0 + 100.0 * std::sin((x / 2) * 0.05 + (x & 1) * 2.0) * std::cos(y * 0.07));
        }
    }
    const int luma_rows = (height + 15) / 16 * 16;
    const int column_rows = luma_rows + luma_rows / 2;
    const int columns = (width + 127) / 128;
    picture.columns.assign(static_cast<size_t>(columns) * column_rows * 128, 255);
    for (int x = 0; x < width; x++)
    {
        uint8_t* column = picture.columns.data() + static_cast<size_t>(x / 128) * column_rows * 128 + x % 128;
        for (int y = 0; y < height; y++)
        {
            column[y * 128] = picture.luma[static_cast<size_t>(y) * width + x];
        }
        for (int y = 0; y < height / 2; y++)
        {
            column[(luma_rows + y) * 128] = picture.chroma[static_cast<size_t>(y) * width + x];
        }
    }
    picture.view.luma = picture.columns.data();
    picture.view.chroma = picture.columns.data() + static_cast<size_t>(luma_rows) * 128;
    picture.view.stride = 128;
    picture.view.column_step = static_cast<size_t>(column_rows) * 128;
    picture.view.width = width;
    picture.view.height = height;
    return picture;
}

//===================================================================================
//===================================================================================
// A calibrated lens.
LensCorrectionParams makeLens(float k1, float k2)
{
    LensCorrectionParams lens;
    lens.enabled = true;
    lens.has_camera_matrix = true;
    lens.fx_norm = 0.6f;
    lens.fy_norm = 0.6f * 16.0f / 9.0f;
    lens.cx_norm = 0.51f;
    lens.cy_norm = 0.48f;
    lens.k1 = k1;
    lens.k2 = k2;
    lens.p1 = 0.002f;
    lens.p2 = -0.003f;
    return lens;
}

//===================================================================================
//===================================================================================
// One value of a corrected plane, calculated as the display shader does it.
double referenceValue(const std::vector<uint8_t>& plane, int width, int height, int channels, int channel,
                      double x, double y, double aspect, const LensCorrectionParams& lens, double outside)
{
    const gs::render::Vec2 from = gs::render::calculateLensCorrectedSampleCoord({static_cast<float>(x), static_cast<float>(y)}, static_cast<float>(aspect), lens);
    if (from.x < 0.0f || from.x > 1.0f || from.y < 0.0f || from.y > 1.0f)
    {
        return outside;
    }
    const double column = std::clamp(from.x * width - 0.5, 0.0, width - 1.0);
    const double row = std::clamp(from.y * height - 0.5, 0.0, height - 1.0);
    const int left = static_cast<int>(column);
    const int top = static_cast<int>(row);
    const auto pixel = [&](int px, int py)
    {
        return static_cast<double>(plane[(static_cast<size_t>(std::min(py, height - 1)) * width + std::min(px, width - 1)) * channels + channel]);
    };
    const double u = column - left;
    const double v = row - top;
    return (pixel(left, top) * (1 - u) + pixel(left + 1, top) * u) * (1 - v) + (pixel(left, top + 1) * (1 - u) + pixel(left + 1, top + 1) * u) * v;
}

//===================================================================================
//===================================================================================
// Compares a corrected picture with the reference. At the edge of the black area a tiny difference of the coordinate
// decides between black and the picture, so a few pixels may differ.
void checkCorrection(int width, int height, int output_width, int output_height, const LensCorrectionParams& lens, bool full_range)
{
    const TestPicture picture = makePicture(width, height);
    RowWorkers workers(2);
    Nv12LensCorrector corrector;
    const size_t stride = static_cast<size_t>(output_width) + 24;
    std::vector<uint8_t> luma(stride * output_height, 77);
    std::vector<uint8_t> chroma(stride * output_height / 2, 77);
    // Whole rows are read where they are, columns from a copy.
    CHECK(corrector.prepare(picture.rows(), output_width, output_height, lens, workers));
    corrector.correct(picture.rows(), full_range, luma.data(), chroma.data(), stride, workers);
    const std::vector<uint8_t> luma_from_rows = luma;
    const std::vector<uint8_t> chroma_from_rows = chroma;
    CHECK(corrector.prepare(picture.view, output_width, output_height, lens, workers));
    corrector.correct(picture.view, full_range, luma.data(), chroma.data(), stride, workers);
    CHECK(luma == luma_from_rows && chroma == chroma_from_rows);
    const double aspect = static_cast<double>(width) / height;
    double worst = 0.0;
    int wrong = 0;
    int black = 0;
    for (int y = 0; y < output_height; y++)
    {
        for (int x = 0; x < output_width; x++)
        {
            const double expected = referenceValue(picture.luma, width, height, 1, 0, (x + 0.5) / output_width, (y + 0.5) / output_height, aspect, lens, full_range ? 0 : 16);
            const double difference = std::abs(luma[y * stride + x] - expected);
            wrong += difference > 2.0 ? 1 : 0;
            worst = std::max(worst, difference > 2.0 ? 0.0 : difference);
            black += expected == (full_range ? 0 : 16) ? 1 : 0;
        }
        CHECK_EQ(static_cast<int>(luma[y * stride + output_width]), 77);
    }
    for (int y = 0; y < output_height / 2; y++)
    {
        for (int x = 0; x < output_width; x++)
        {
            const double expected = referenceValue(picture.chroma, width / 2, height / 2, 2, x & 1, (x / 2 + 0.5) / (output_width / 2),
                                                   (y + 0.5) / (output_height / 2), aspect, lens, 128);
            wrong += std::abs(chroma[y * stride + x] - expected) > 3.0 ? 1 : 0;
        }
        CHECK_EQ(static_cast<int>(chroma[y * stride + output_width]), 77);
    }
    std::printf("  %dx%d -> %dx%d: %d pixels differ, others by %.2f at most, %d black\n", width, height, output_width, output_height, wrong, worst, black);
    CHECK(wrong <= (output_width + output_height) / 50);
    // Pincushion: black corners.
    CHECK(lens.k1 < 0.0f || black > 0);
}

//===================================================================================
//===================================================================================
// Converts a pixel as the standards define it.
void referenceRgb(int y, int u, int v, double kr, double kb, bool full_range, double rgb[3])
{
    const double light = full_range ? y / 255.0 : (y - 16) / 219.0;
    const double cb = (u - 128) / (full_range ? 255.0 : 224.0);
    const double cr = (v - 128) / (full_range ? 255.0 : 224.0);
    rgb[0] = light + 2 * (1 - kr) * cr;
    rgb[2] = light + 2 * (1 - kb) * cb;
    rgb[1] = (light - kr * rgb[0] - kb * rgb[2]) / (1 - kr - kb);
    for (int n = 0; n < 3; n++)
    {
        rgb[n] = std::clamp(rgb[n] * 255.0, 0.0, 255.0);
    }
}

}

//===================================================================================
//===================================================================================
TEST(Nv12, WorkersDoEveryPartOnce)
{
    RowWorkers workers(3);
    for (int run = 0; run < 300; run++)
    {
        const int parts = run % 40;
        std::vector<std::atomic<int>> done(static_cast<size_t>(parts));
        workers.run(parts, [&done](int part) { done[static_cast<size_t>(part)]++; });
        for (const std::atomic<int>& count : done)
        {
            CHECK_EQ(count.load(), 1);
        }
    }
}

//===================================================================================
//===================================================================================
TEST(Nv12, ColumnsBecomeRows)
{
    for (const int width : {128, 200, 640, 1280, 1920})
    {
        const TestPicture picture = makePicture(width, 50);
        std::vector<uint8_t> copy(static_cast<size_t>(width) * 50);
        for (const Nv12Picture& view : {picture.view, picture.rows()})
        {
            std::fill(copy.begin(), copy.end(), 0);
            gs::copyLumaRows(view, 0, 17, copy.data(), static_cast<size_t>(width));
            gs::copyLumaRows(view, 17, 33, copy.data() + 17 * width, static_cast<size_t>(width));
            CHECK(copy == picture.luma);
            std::fill(copy.begin(), copy.end(), 0);
            gs::copyChromaRows(view, 0, 25, copy.data(), static_cast<size_t>(width));
            CHECK(std::equal(picture.chroma.begin(), picture.chroma.end(), copy.begin()));
        }
    }
}

//===================================================================================
//===================================================================================
TEST(Nv12, IsConvertedToRgb)
{
    const struct { YuvMatrix matrix; double kr; double kb; } matrices[] = {
        {YuvMatrix::Bt601, 0.299, 0.114}, {YuvMatrix::Bt709, 0.2126, 0.0722}, {YuvMatrix::Bt2020, 0.2627, 0.0593}};
    // 16 pixels at a time by the vector code, the rest without it.
    constexpr int kWidth = 38;
    for (const auto& matrix : matrices)
    {
        for (const bool full_range : {false, true})
        {
            double worst = 0.0;
            for (int u = 0; u < 256; u += 15)
            {
                for (int v = 0; v < 256; v += 15)
                {
                    uint8_t luma[kWidth];
                    uint8_t chroma[kWidth];
                    uint8_t rgb[kWidth * 3];
                    for (int x = 0; x < kWidth; x++)
                    {
                        luma[x] = static_cast<uint8_t>((x * 7 + u + v) & 255);
                        chroma[x] = static_cast<uint8_t>(x & 1 ? v : u);
                    }
                    gs::convertNv12Row(luma, chroma, kWidth, matrix.matrix, full_range, rgb);
                    for (int x = 0; x < kWidth; x++)
                    {
                        double expected[3];
                        referenceRgb(luma[x], u, v, matrix.kr, matrix.kb, full_range, expected);
                        for (int n = 0; n < 3; n++)
                        {
                            worst = std::max(worst, std::abs(rgb[x * 3 + n] - expected[n]));
                        }
                    }
                }
            }
            CHECK(worst < 1.2);
        }
    }
    // The whole picture: each row and column at its place.
    const TestPicture picture = makePicture(392, 70);
    RowWorkers workers(2);
    std::vector<uint8_t> rgb;
    gs::convertToRgb(picture.view, YuvMatrix::Bt709, false, workers, rgb);
    std::vector<uint8_t> from_rows;
    gs::convertToRgb(picture.rows(), YuvMatrix::Bt709, false, workers, from_rows);
    CHECK(rgb == from_rows);
    CHECK_EQ(rgb.size(), static_cast<size_t>(392 * 70 * 3));
    std::vector<uint8_t> row(392 * 3);
    for (int y = 0; y < 70; y++)
    {
        gs::convertNv12Row(picture.luma.data() + y * 392, picture.chroma.data() + y / 2 * 392, 392, YuvMatrix::Bt709, false, row.data());
        CHECK(std::equal(row.begin(), row.end(), rgb.begin() + y * 392 * 3));
    }
}

//===================================================================================
//===================================================================================
// Also the sizes that NEON does not do as a whole, and nothing is written beside the picture.
TEST(Nv12, RgbaForAVideoEncoder)
{
    for (const auto& [width, height] : {std::pair{768, 576}, std::pair{426, 240}, std::pair{852, 480}, std::pair{18, 2}, std::pair{2, 2}})
    {
        const size_t stride = static_cast<size_t>(width + 31) / 32 * 32;
        std::vector<uint8_t> rgba(static_cast<size_t>(width) * height * 4);
        uint32_t random = 1;
        for (size_t i = 0; i < rgba.size(); i++)
        {
            random = random * 1664525 + 1013904223;
            // Rows of black, white and noise.
            const size_t row = i / (static_cast<size_t>(width) * 4) / 2 % 4;
            rgba[i] = row == 0 ? 0 : row == 1 ? 255 : static_cast<uint8_t>(random >> 24);
        }
        const auto sizeOf = [&](int rows) { return stride * static_cast<size_t>(rows); };
        std::vector<uint8_t> luma(sizeOf(height), 1);
        std::vector<uint8_t> chroma(sizeOf(height / 2), 1);
        gs::convertRgbaToNv12(rgba.data(), width, height, luma.data(), chroma.data(), stride);
        const auto color = [&](int x, int y, int channel) { return double{1} * rgba[(static_cast<size_t>(y) * width + x) * 4 + channel]; };
        double worst = 0.0;
        int beside = 0;
        for (int y = 0; y < height; y++)
        {
            for (int x = 0; x < static_cast<int>(stride); x++)
            {
                const int value = luma[sizeOf(y) + x];
                if (x >= width)
                {
                    beside += value != 1;
                    continue;
                }
                const double expected = 16.0 + (65.481 * color(x, y, 0) + 128.553 * color(x, y, 1) + 24.966 * color(x, y, 2)) / 255.0;
                worst = std::max(worst, std::abs(value - expected));
            }
        }
        CHECK(worst < 1.5);
        worst = 0.0;
        for (int y = 0; y < height; y += 2)
        {
            const uint8_t* row = chroma.data() + sizeOf(y / 2);
            for (int x = 0; x < width; x += 2)
            {
                const auto mean = [&](int channel)
                {
                    return (color(x, y, channel) + color(x + 1, y, channel) + color(x, y + 1, channel) + color(x + 1, y + 1, channel)) / 4.0 / 255.0;
                };
                const double u = 128.0 - 37.797 * mean(0) - 74.203 * mean(1) + 112.0 * mean(2);
                const double v = 128.0 + 112.0 * mean(0) - 93.786 * mean(1) - 18.214 * mean(2);
                worst = std::max({worst, std::abs(row[x] - u), std::abs(row[x + 1] - v)});
            }
            beside += static_cast<int>(std::count_if(row + width, row + stride, [](uint8_t value) { return value != 1; }));
        }
        CHECK(worst < 1.5);
        CHECK_EQ(beside, 0);
    }
}

//===================================================================================
//===================================================================================
// Pictures in planes with gaps, as a decoder makes them, arrive as NV12: unchanged, changed, and in parts.
TEST(Nv12, CopiesPlanes)
{
    for (const auto& [width, height] : {std::pair{768, 576}, std::pair{426, 240}, std::pair{18, 6}, std::pair{2, 2}})
    {
        const size_t from_stride = static_cast<size_t>(width) + 14;
        const size_t stride = static_cast<size_t>(width + 63) / 64 * 64 + 64;
        std::vector<uint8_t> luma(from_stride * static_cast<size_t>(height));
        std::vector<uint8_t> pairs(luma.size() / 2);
        std::vector<uint8_t> u(luma.size() / 2);
        std::vector<uint8_t> v(luma.size() / 2);
        uint32_t random = 7;
        for (std::vector<uint8_t>* plane : {&luma, &u, &v})
        {
            for (uint8_t& value : *plane)
            {
                random = random * 1664525 + 1013904223;
                value = static_cast<uint8_t>(random >> 24);
            }
        }
        for (int row = 0; row < height / 2; row++)
        {
            for (int x = 0; x < width; x++)
            {
                const size_t at = static_cast<size_t>(row) * from_stride + static_cast<size_t>(x / 2);
                pairs[static_cast<size_t>(row) * from_stride + static_cast<size_t>(x)] = x % 2 == 0 ? u[at] : v[at];
            }
        }
        for (const bool apart : {true, false})
        {
            gs::YuvPicture picture;
            picture.width = width;
            picture.height = height;
            picture.luma = luma.data();
            picture.luma_stride = from_stride;
            picture.chroma = apart ? u.data() : pairs.data();
            picture.chroma_v = apart ? v.data() : nullptr;
            picture.chroma_stride = from_stride;
            for (const gs::YuvChange& change : {gs::YuvChange{}, gs::YuvChange::toLimitedRange(), gs::YuvChange{1.3f, -45.0f, 2.6f}, gs::YuvChange{0.7f, 60.0f, 0.0f}})
            {
                std::vector<uint8_t> luma_out(stride * static_cast<size_t>(height), 1);
                std::vector<uint8_t> chroma_out(stride * static_cast<size_t>(height / 2), 1);
                for (int row = 0; row < height; row += 4)
                {
                    gs::copyYuvRows(picture, row, std::min(row + 4, height), change, luma_out.data(), chroma_out.data(), stride);
                }
                double worst = 0.0;
                int beside = 0;
                for (int row = 0; row < height; row++)
                {
                    for (size_t x = 0; x < stride; x++)
                    {
                        const size_t to = static_cast<size_t>(row) * stride + x;
                        const size_t from = static_cast<size_t>(row) * from_stride + x;
                        if (x >= static_cast<size_t>(width))
                        {
                            beside += luma_out[to] != 1 || (row % 2 == 0 && chroma_out[to / 2 / stride * stride + x] != 1) ? 1 : 0;
                            continue;
                        }
                        worst = std::max(worst, std::abs(luma_out[to] - std::clamp(change.luma * luma[from] + change.luma_rest, 0.0f, 255.0f)) * 1.0);
                        if (row < height / 2)
                        {
                            worst = std::max(worst, std::abs(chroma_out[to] - std::clamp(128.0f + change.chroma * (pairs[from] - 128), 0.0f, 255.0f)) * 1.0);
                        }
                    }
                }
                CHECK(change.changesNothing() ? worst == 0.0 : worst < 0.6);
                CHECK_EQ(beside, 0);
            }
        }
    }
}

//===================================================================================
//===================================================================================
// An encoder gets the same from planes as from the RGBA picture that they are.
TEST(Nv12, PlanesForAVideoEncoder)
{
    constexpr int kWidth = 64;
    constexpr int kHeight = 32;
    const auto planes = std::make_shared<std::vector<uint8_t>>(gs::planesSize(kWidth, kHeight));
    for (int row = 0; row < kHeight * 3 / 2; row++)
    {
        for (int x = 0; x < kWidth; x++)
        {
            // The same in 2x2 pixels, and no colours that RGB does not have.
            (*planes)[static_cast<size_t>(row * kWidth + x)] =
                static_cast<uint8_t>(row < kHeight ? 70 + x / 2 * 2 + row / 2 * 2 : 100 + (x % 2 == 0 ? x : 60 - x) + (row - kHeight));
        }
    }
    const gs::YuvPicture picture = gs::planesPicture(planes, kWidth, kHeight);
    std::vector<uint8_t> rgba(4 * kWidth * kHeight);
    gs::convertYuvRows(picture, 0, kHeight, {}, true, rgba.data());
    std::vector<uint8_t> expected(planes->size());
    std::vector<uint8_t> found(planes->size());
    gs::convertRgbaToNv12(rgba.data(), kWidth, kHeight, expected.data(), expected.data() + kWidth * kHeight, kWidth);
    gs::copyYuvRows(picture, 0, kHeight, gs::YuvChange::toLimitedRange(), found.data(), found.data() + kWidth * kHeight, kWidth);
    int worst = 0;
    for (size_t n = 0; n < found.size(); n++)
    {
        worst = std::max(worst, std::abs(expected[n] - found[n]));
    }
    CHECK(worst <= 2);

    // RGB and rows from the middle are the same pixels.
    std::vector<uint8_t> rgb(3 * kWidth * 10);
    gs::convertYuvRows(picture, 6, 16, {}, false, rgb.data());
    int wrong = 0;
    for (size_t n = 0; n < kWidth * 10; n++)
    {
        for (size_t c = 0; c < 3; c++)
        {
            wrong += rgb[3 * n + c] != rgba[4 * (n + 6 * kWidth) + c] ? 1 : 0;
        }
    }
    CHECK_EQ(wrong, 0);
}

//===================================================================================
//===================================================================================
TEST(Nv12, LensCorrectionIsTheShaders)
{
    checkCorrection(1280, 720, 1280, 720, makeLens(-0.31f, 0.09f), false);
    checkCorrection(1280, 720, 1280, 720, makeLens(0.2f, 0.0f), false);
    checkCorrection(1920, 1080, 1280, 720, makeLens(-0.31f, 0.09f), true);
    checkCorrection(636, 358, 630, 354, makeLens(0.2f, 0.0f), true);
}

//===================================================================================
//===================================================================================
TEST(Nv12, LensCorrectionRefusesWhatItCannotDo)
{
    RowWorkers workers(1);
    Nv12LensCorrector corrector;
    LensCorrectionParams off = makeLens(-0.3f, 0.0f);
    off.enabled = false;
    const auto rows = [](int width, int height) { return Nv12Picture{nullptr, nullptr, static_cast<size_t>(width), 0, width, height}; };
    CHECK(!corrector.prepare(rows(1280, 720), 1280, 720, off, workers));
    CHECK(!corrector.prepare(rows(3840, 2160), 1280, 720, makeLens(-0.3f, 0.0f), workers));
    CHECK(corrector.prepare(rows(1920, 1088), 1280, 720, makeLens(-0.3f, 0.0f), workers));
}
