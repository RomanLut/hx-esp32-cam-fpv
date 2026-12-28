#include "gs_lens_correction_cpu.h"
#include "gs_video_layout_shared.h"
#include "test_framework.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace gs::calibration
{

//===================================================================================
//===================================================================================
// The real one belongs to the calibration with OpenCV.
bool wantsLensCorrectionDisabled()
{
    return false;
}

}

namespace
{

using gs::render::CpuLensCorrector;
using gs::render::LensCorrectionParams;

//===================================================================================
//===================================================================================
// A calibrated lens.
LensCorrectionParams makeLens(float focal, float k1, float k2, float p1 = 0.0f, float p2 = 0.0f)
{
    LensCorrectionParams lens;
    lens.enabled = true;
    lens.has_camera_matrix = true;
    lens.fx_norm = focal;
    lens.fy_norm = focal * 16.0f / 9.0f;
    lens.cx_norm = 0.51f;
    lens.cy_norm = 0.48f;
    lens.k1 = k1;
    lens.k2 = k2;
    lens.p1 = p1;
    lens.p2 = p2;
    return lens;
}

//===================================================================================
//===================================================================================
// A frame without sharp edges but with every value.
std::vector<uint8_t> makeFrame(int width, int height, int stride)
{
    std::vector<uint8_t> frame(static_cast<size_t>(stride) * height);
    for (int y = 0; y < height; y++)
    {
        for (int x = 0; x < width; x++)
        {
            uint8_t* pixel = &frame[static_cast<size_t>(y) * stride + 3 * x];
            pixel[0] = static_cast<uint8_t>(127.0 + 120.0 * std::sin(0.05 * x + 0.02 * y));
            pixel[1] = static_cast<uint8_t>(127.0 + 120.0 * std::cos(0.04 * y));
            pixel[2] = static_cast<uint8_t>(40 + (x / 8 + y / 4) % 180);
        }
    }
    return frame;
}

//===================================================================================
//===================================================================================
// Corrects a frame whose rows are all there.
std::vector<uint8_t> correct(CpuLensCorrector& corrector, const std::vector<uint8_t>& frame, int width, int height,
                             int stride, const LensCorrectionParams& lens)
{
    std::vector<uint8_t> result(static_cast<size_t>(width) * 3 * height, 77);
    const bool started = corrector.begin(width, height, stride, lens, [&](int row, const uint8_t* pixels)
    {
        std::memcpy(&result[static_cast<size_t>(row) * width * 3], pixels, static_cast<size_t>(width) * 3);
    });
    CHECK(started);
    corrector.rowsReady(frame.data(), height);
    corrector.finish();
    return result;
}

//===================================================================================
//===================================================================================
// Counts the values that differ from what the display shader shows.
int countWrong(const std::vector<uint8_t>& frame, const std::vector<uint8_t>& result, int width, int height, int stride,
               const LensCorrectionParams& lens, int& black)
{
    const gs::render::DisplayFrameWindow window = gs::render::getDisplayFrameWindow(width, height);
    const float top = std::round(window.v_top * height);
    const float shown = static_cast<float>(window.visible_height);
    int wrong = 0;
    black = 0;
    for (int y = 0; y < height; y++)
    {
        for (int x = 0; x < width; x++)
        {
            const gs::render::Vec2 at = gs::render::calculateLensCorrectedSampleCoord(
                {(x + 0.5f) / width, (y + 0.5f - top) / shown}, static_cast<float>(width) / height, lens);
            const float edge = std::min({at.x, 1.0f - at.x, at.y, 1.0f - at.y});
            if (std::abs(edge) < 0.00001f)
            {
                continue;  // either is right
            }
            const uint8_t* made = &result[(static_cast<size_t>(y) * width + x) * 3];
            if (edge < 0.0f)
            {
                black++;
                wrong += made[0] != 0 || made[1] != 0 || made[2] != 0 ? 1 : 0;
                continue;
            }
            const float sx = std::clamp(at.x * width - 0.5f, 0.0f, width - 1.0f);
            const float sy = std::clamp(at.y * shown + top - 0.5f, 0.0f, height - 1.0f);
            const int x0 = std::min(static_cast<int>(sx), width - 2);
            const int y0 = std::min(static_cast<int>(sy), height - 2);
            if (x0 == width - 2 && y0 == height - 2)
            {
                continue;  // the last corner of the frame shows its neighbour, see buildTable()
            }
            for (int c = 0; c < 3; c++)
            {
                const auto value = [&](int column, int row)
                {
                    return static_cast<float>(frame[static_cast<size_t>(row) * stride + 3 * column + c]);
                };
                const float a = value(x0, y0) + (value(x0 + 1, y0) - value(x0, y0)) * (sx - x0);
                const float b = value(x0, y0 + 1) + (value(x0 + 1, y0 + 1) - value(x0, y0 + 1)) * (sx - x0);
                // The colours jump by up to 180 once a while (blue): the position is only right to 1/128 pixel.
                wrong += std::abs(a + (b - a) * (sy - y0) - made[c]) > 3.5f ? 1 : 0;
            }
        }
    }
    return wrong;
}

}

// Barrel and pincushion distortion, a tilted lens and no camera matrix; a frame with hidden rows (800x456), and one
// whose width is no multiple of 8, with a gap between the rows.
TEST(CpuLensCorrection, ShowsTheSameAsTheShader)
{
    LensCorrectionParams simple;
    simple.enabled = true;
    simple.k1 = -0.05f;
    const LensCorrectionParams lenses[] = {
        makeLens(0.62f, -0.31f, 0.09f), makeLens(0.7f, 0.25f, 0.0f), makeLens(0.6f, -0.2f, 0.03f, 0.01f, -0.02f), simple};
    CpuLensCorrector corrector;
    int total_black = 0;
    for (const auto& size : {std::pair<int, int>{1280, 720}, {800, 456}, {630, 350}})
    {
        const int stride = size.first * 3 + (size.first == 630 ? 6 : 0);
        const std::vector<uint8_t> frame = makeFrame(size.first, size.second, stride);
        for (const LensCorrectionParams& lens : lenses)
        {
            const std::vector<uint8_t> result = correct(corrector, frame, size.first, size.second, stride, lens);
            int black = 0;
            CHECK_EQ(countWrong(frame, result, size.first, size.second, stride, lens, black), 0);
            total_black += black;
        }
    }
    CHECK(total_black > 1000);
}

// Rows that have not arrived hold other values: none of them may get into the picture.
TEST(CpuLensCorrection, WaitsForTheRowsItReads)
{
    constexpr int kWidth = 800;
    constexpr int kHeight = 456;
    constexpr int kStride = kWidth * 3;
    const std::vector<uint8_t> frame = makeFrame(kWidth, kHeight, kStride);
    CpuLensCorrector corrector;
    for (const float k1 : {-0.3f, 0.2f})
    {
        const LensCorrectionParams lens = makeLens(0.62f, k1, 0.0f);
        const std::vector<uint8_t> expected = correct(corrector, frame, kWidth, kHeight, kStride, lens);
        for (int round = 0; round < 20; round++)
        {
            std::vector<uint8_t> arriving(frame.size(), 255);
            std::vector<uint8_t> result(frame.size(), 77);
            std::vector<std::atomic<int>> written(kHeight);
            corrector.begin(kWidth, kHeight, kStride, lens, [&](int row, const uint8_t* pixels)
            {
                written[static_cast<size_t>(row)]++;
                std::memcpy(&result[static_cast<size_t>(row) * kStride], pixels, kStride);
            });
            for (int rows = 0; rows < kHeight;)
            {
                const int next = std::min(kHeight, rows + 1 + std::rand() % 40);
                std::memcpy(&arriving[static_cast<size_t>(rows) * kStride], &frame[static_cast<size_t>(rows) * kStride],
                            static_cast<size_t>(next - rows) * kStride);
                rows = next;
                corrector.rowsReady(arriving.data(), rows);
            }
            corrector.finish();
            CHECK(result == expected);
            CHECK(std::all_of(written.begin(), written.end(), [](const std::atomic<int>& count) { return count == 1; }));
        }
    }
}

// A lost packet ends a frame in the middle. The pixels are gone then, and the next frame is complete again.
TEST(CpuLensCorrection, GivesUpAFrame)
{
    constexpr int kWidth = 640;
    constexpr int kHeight = 360;
    constexpr int kStride = kWidth * 3;
    const std::vector<uint8_t> frame = makeFrame(kWidth, kHeight, kStride);
    const LensCorrectionParams lens = makeLens(0.62f, -0.3f, 0.05f);
    CpuLensCorrector corrector;
    const std::vector<uint8_t> expected = correct(corrector, frame, kWidth, kHeight, kStride, lens);
    for (int round = 0; round < 50; round++)
    {
        std::atomic<bool> given_up{false};
        std::atomic<int> late{0};
        {
            std::vector<uint8_t> pixels = frame;
            corrector.begin(kWidth, kHeight, kStride, lens, [&](int, const uint8_t*) { late += given_up.load() ? 1 : 0; });
            corrector.rowsReady(pixels.data(), 60 + round * 6);
            corrector.cancel();
            given_up = true;
        }
        CHECK(correct(corrector, frame, kWidth, kHeight, kStride, lens) == expected);
        CHECK_EQ(late.load(), 0);
    }
}

// Without a correction the frame goes the normal way.
TEST(CpuLensCorrection, NothingToDo)
{
    CpuLensCorrector corrector;
    LensCorrectionParams lens = makeLens(0.6f, -0.3f, 0.0f);
    lens.enabled = false;
    CHECK(!corrector.begin(640, 360, 1920, lens, {}));
    CHECK(!corrector.begin(640, 360, 1920, makeLens(0.6f, 0.0f, 0.0f), {}));
}

// A 4:3 picture that the display stretches to 16:9 is corrected like the 16:9 picture. A calibrated matrix stays.
TEST(CpuLensCorrection, PixelsThatAreNotSquare)
{
    LensCorrectionParams old_lens = makeLens(0.6f, -0.3f, 0.05f);
    old_lens.has_camera_matrix = false;
    LensCorrectionParams squeezed = old_lens;
    gs::render::setShownAspect(squeezed, 16.0f / 9.0f);
    LensCorrectionParams calibrated = makeLens(0.6f, -0.3f, 0.05f);
    gs::render::setShownAspect(calibrated, 4.0f / 3.0f);
    for (const gs::render::Vec2 point : {gs::render::Vec2{0.1f, 0.2f}, gs::render::Vec2{0.9f, 0.5f}, gs::render::Vec2{0.5f, 0.5f}})
    {
        const gs::render::Vec2 wanted = gs::render::calculateLensCorrectedSampleCoord(point, 16.0f / 9.0f, old_lens);
        const gs::render::Vec2 found = gs::render::calculateLensCorrectedSampleCoord(point, 4.0f / 3.0f, squeezed);
        CHECK(std::abs(wanted.x - found.x) < 0.00001f && std::abs(wanted.y - found.y) < 0.00001f);
    }
    CHECK(gs::render::sameLensCorrection(calibrated, makeLens(0.6f, -0.3f, 0.05f)));
}
