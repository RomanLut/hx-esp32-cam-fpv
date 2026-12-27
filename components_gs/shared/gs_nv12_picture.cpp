#include "gs_nv12_picture.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#define GS_NV12_NEON 1
#endif

namespace gs
{

namespace
{

constexpr int kFractionBits = 5;
constexpr int kFractionOne = 1 << kFractionBits;
constexpr uint32_t kFractionMask = kFractionOne - 1;
constexpr int kOffsetShift = 2 * kFractionBits;
constexpr size_t kMaxOffset = size_t{1} << (32 - kOffsetShift);
// Rows below the picture: one that is read with a weight of 0 for the last row, and two black ones.
constexpr int kSpareRows = 3;
// How many output pixels ahead the table is fetched. It has as many spare entries at its end.
constexpr int kFetchAhead = 64;

//===================================================================================
//===================================================================================
// Factors of the conversion to RGB, in 1/32768 of what a pixel shifted by 6 (luma) or 7 bits (chroma) takes to
// become 32 times the colour.
struct RgbFactors
{
    int offset = 0;
    int16_t luma = 0;
    int16_t red_v = 0;
    int16_t green_u = 0;
    int16_t green_v = 0;
    int16_t blue_u = 0;
};

//===================================================================================
//===================================================================================
// Calculates the factors from the two numbers that define a matrix.
RgbFactors makeRgbFactors(YuvMatrix matrix, bool full_range)
{
    double kr = 0.2126;
    double kb = 0.0722;
    if (matrix == YuvMatrix::Bt601)
    {
        kr = 0.299;
        kb = 0.114;
    }
    else if (matrix == YuvMatrix::Bt2020)
    {
        kr = 0.2627;
        kb = 0.0593;
    }
    const double kg = 1.0 - kr - kb;
    const double luma = full_range ? 1.0 : 255.0 / 219.0;
    const double chroma = full_range ? 1.0 : 255.0 / 224.0;
    const auto chromaFactor = [chroma](double factor)
    {
        return static_cast<int16_t>(std::lround(factor * chroma / 4.0 * 32768.0));
    };
    RgbFactors factors;
    factors.offset = full_range ? 0 : 16;
    factors.luma = static_cast<int16_t>(std::lround(luma / 2.0 * 32768.0));
    factors.red_v = chromaFactor(2.0 * (1.0 - kr));
    factors.green_u = chromaFactor(-2.0 * kb * (1.0 - kb) / kg);
    factors.green_v = chromaFactor(-2.0 * kr * (1.0 - kr) / kg);
    factors.blue_u = chromaFactor(2.0 * (1.0 - kb));
    return factors;
}

//===================================================================================
//===================================================================================
// The product the vector instruction vqrdmulh gives.
int multiplyRounded(int value, int factor)
{
    return (value * factor * 2 + (1 << 15)) >> 16;
}

//===================================================================================
//===================================================================================
// A colour from 32 times its value.
uint8_t toColour(int value)
{
    return static_cast<uint8_t>(std::clamp((value + 16) >> 5, 0, 255));
}

//===================================================================================
//===================================================================================
// Mixes 2x2 bytes. The sums are rounded after each direction, as the vector code does it.
uint8_t mix(const uint8_t* top, const uint8_t* bottom, int next, int x, int y)
{
    constexpr int kHalf = kFractionOne / 2;
    const int above = (top[0] * (kFractionOne - x) + top[next] * x + kHalf) >> kFractionBits;
    const int below = (bottom[0] * (kFractionOne - x) + bottom[next] * x + kHalf) >> kFractionBits;
    return static_cast<uint8_t>((above * (kFractionOne - y) + below * y + kHalf) >> kFractionBits);
}

#ifdef GS_NV12_NEON
// Reads without alignment; the attribute keeps the compiler from assuming one.
typedef uint16_t __attribute__((aligned(1), may_alias)) Unaligned16;
typedef uint32_t __attribute__((aligned(1), may_alias)) Unaligned32;

//===================================================================================
//===================================================================================
// mix() for 8 bytes.
inline uint8x8_t mix(uint8x8_t top_left, uint8x8_t top_right, uint8x8_t bottom_left, uint8x8_t bottom_right, uint8x8_t x, uint8x8_t y)
{
    const uint8x8_t one = vdup_n_u8(kFractionOne);
    const uint8x8_t left = vsub_u8(one, x);
    const uint8x8_t above = vrshrn_n_u16(vmlal_u8(vmull_u8(top_left, left), top_right, x), kFractionBits);
    const uint8x8_t below = vrshrn_n_u16(vmlal_u8(vmull_u8(bottom_left, left), bottom_right, x), kFractionBits);
    return vrshrn_n_u16(vmlal_u8(vmull_u8(above, vsub_u8(one, y)), below, y), kFractionBits);
}
#endif

//===================================================================================
//===================================================================================
// Makes a row of luma. The vector code and the scalar code give the same values.
void sampleLumaRow(const uint8_t* pixels, size_t stride, const uint32_t* points, int width, uint8_t* output)
{
    int column = 0;
#ifdef GS_NV12_NEON
    for (; column + 8 <= width; column += 8, points += 8, output += 8)
    {
        __builtin_prefetch(points + kFetchAhead);
        uint16x8_t top = vdupq_n_u16(0);
        uint16x8_t bottom = top;
#define GS_TAKE(n) \
        { \
            const uint8_t* source = pixels + (points[n] >> kOffsetShift); \
            top = vld1q_lane_u16(reinterpret_cast<const Unaligned16*>(source), top, n); \
            bottom = vld1q_lane_u16(reinterpret_cast<const Unaligned16*>(source + stride), bottom, n); \
        }
        GS_TAKE(0) GS_TAKE(1) GS_TAKE(2) GS_TAKE(3) GS_TAKE(4) GS_TAKE(5) GS_TAKE(6) GS_TAKE(7)
#undef GS_TAKE
        const uint16x8_t fractions = vcombine_u16(vmovn_u32(vld1q_u32(points)), vmovn_u32(vld1q_u32(points + 4)));
        const uint8x8_t mask = vdup_n_u8(kFractionMask);
        const uint8x8_t x = vand_u8(vmovn_u16(fractions), mask);
        const uint8x8_t y = vand_u8(vshrn_n_u16(fractions, kFractionBits), mask);
        const uint8x8x2_t above = vuzp_u8(vreinterpret_u8_u16(vget_low_u16(top)), vreinterpret_u8_u16(vget_high_u16(top)));
        const uint8x8x2_t below = vuzp_u8(vreinterpret_u8_u16(vget_low_u16(bottom)), vreinterpret_u8_u16(vget_high_u16(bottom)));
        vst1_u8(output, mix(above.val[0], above.val[1], below.val[0], below.val[1], x, y));
    }
#endif
    for (; column < width; column++, points++, output++)
    {
        const uint8_t* source = pixels + (*points >> kOffsetShift);
        *output = mix(source, source + stride, 1, *points & kFractionMask, (*points >> kFractionBits) & kFractionMask);
    }
}

//===================================================================================
//===================================================================================
// Makes a row of chroma: "width" pairs.
void sampleChromaRow(const uint8_t* pixels, size_t stride, const uint32_t* points, int width, uint8_t* output)
{
    int column = 0;
#ifdef GS_NV12_NEON
    for (; column + 4 <= width; column += 4, points += 4, output += 8)
    {
        __builtin_prefetch(points + kFetchAhead);
        uint32x4_t top = vdupq_n_u32(0);
        uint32x4_t bottom = top;
#define GS_TAKE(n) \
        { \
            const uint8_t* source = pixels + (points[n] >> kOffsetShift); \
            top = vld1q_lane_u32(reinterpret_cast<const Unaligned32*>(source), top, n); \
            bottom = vld1q_lane_u32(reinterpret_cast<const Unaligned32*>(source + stride), bottom, n); \
        }
        GS_TAKE(0) GS_TAKE(1) GS_TAKE(2) GS_TAKE(3)
#undef GS_TAKE
        const uint16x4_t fractions = vmovn_u32(vld1q_u32(points));
        const uint16x4_t mask = vdup_n_u16(kFractionMask);
        // The same fraction for both values of a pair.
        const uint8x8_t x = vreinterpret_u8_u16(vmul_n_u16(vand_u16(fractions, mask), 0x0101));
        const uint8x8_t y = vreinterpret_u8_u16(vmul_n_u16(vand_u16(vshr_n_u16(fractions, kFractionBits), mask), 0x0101));
        const uint16x4x2_t above = vuzp_u16(vreinterpret_u16_u32(vget_low_u32(top)), vreinterpret_u16_u32(vget_high_u32(top)));
        const uint16x4x2_t below = vuzp_u16(vreinterpret_u16_u32(vget_low_u32(bottom)), vreinterpret_u16_u32(vget_high_u32(bottom)));
        vst1_u8(output, mix(vreinterpret_u8_u16(above.val[0]), vreinterpret_u8_u16(above.val[1]),
                            vreinterpret_u8_u16(below.val[0]), vreinterpret_u8_u16(below.val[1]), x, y));
    }
#endif
    for (; column < width; column++, points++, output += 2)
    {
        const uint8_t* source = pixels + (*points >> kOffsetShift);
        const int x = *points & kFractionMask;
        const int y = (*points >> kFractionBits) & kFractionMask;
        output[0] = mix(source, source + stride, 2, x, y);
        output[1] = mix(source + 1, source + stride + 1, 2, x, y);
    }
}

}

//===================================================================================
//===================================================================================
// Starts the threads.
RowWorkers::RowWorkers(int threads)
{
    for (int n = 0; n < threads; n++)
    {
        m_threads.emplace_back(&RowWorkers::threadProc, this);
    }
}

//===================================================================================
//===================================================================================
// Stops the threads.
RowWorkers::~RowWorkers()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_exit = true;
    }
    m_work_cv.notify_all();
    for (std::thread& thread : m_threads)
    {
        thread.join();
    }
}

//===================================================================================
//===================================================================================
// Shares the parts out, takes some itself and waits for the rest.
void RowWorkers::run(int parts, const std::function<void(int part)>& work)
{
    std::unique_lock<std::mutex> lock(m_mutex);
    m_work = &work;
    m_next_part = 0;
    m_parts = parts;
    m_work_cv.notify_all();
    workLocked(lock);
    m_done_cv.wait(lock, [this] { return m_working == 0; });
    m_work = nullptr;
}

//===================================================================================
//===================================================================================
// Takes parts until there are none left, without the lock while working.
void RowWorkers::workLocked(std::unique_lock<std::mutex>& lock)
{
    m_working++;
    while (m_next_part < m_parts)
    {
        const int part = m_next_part++;
        const std::function<void(int part)>& work = *m_work;
        lock.unlock();
        work(part);
        lock.lock();
    }
    m_working--;
    if (m_working == 0)
    {
        m_done_cv.notify_all();
    }
}

//===================================================================================
//===================================================================================
// Works whenever there are parts.
void RowWorkers::threadProc()
{
    std::unique_lock<std::mutex> lock(m_mutex);
    while (true)
    {
        m_work_cv.wait(lock, [this] { return m_exit || m_next_part < m_parts; });
        if (m_exit)
        {
            return;
        }
        workLocked(lock);
    }
}

//===================================================================================
//===================================================================================
// Column by column: in memory the rows of a column follow each other.
void copyColumnRows(const uint8_t* plane, size_t column_step, int width, int first_row, int rows, uint8_t* output, size_t stride)
{
    constexpr int kWidth = Nv12Columns::kColumnWidth;
    for (int left = 0; left < width; left += kWidth)
    {
        const uint8_t* from = plane + static_cast<size_t>(left / kWidth) * column_step + static_cast<size_t>(first_row) * kWidth;
        uint8_t* to = output + left;
        const size_t bytes = static_cast<size_t>(std::min(kWidth, width - left));
        for (int row = 0; row < rows; row++, from += kWidth, to += stride)
        {
            if (bytes == kWidth)
            {
                // The compiler makes a few vector instructions of it, without a call.
                std::memcpy(to, from, kWidth);
            }
            else
            {
                std::memcpy(to, from, bytes);
            }
        }
    }
}

//===================================================================================
//===================================================================================
// The vector code and the scalar code give the same values.
void convertNv12Row(const uint8_t* luma, const uint8_t* chroma, int width, YuvMatrix matrix, bool full_range, uint8_t* rgb)
{
    const RgbFactors factors = makeRgbFactors(matrix, full_range);
    int column = 0;
#ifdef GS_NV12_NEON
    for (; column + 16 <= width; column += 16, luma += 16, chroma += 16, rgb += 48)
    {
        const uint8x8x2_t pairs = vld2_u8(chroma);
        const int16x8_t u = vshlq_n_s16(vreinterpretq_s16_u16(vsubl_u8(pairs.val[0], vdup_n_u8(128))), 7);
        const int16x8_t v = vshlq_n_s16(vreinterpretq_s16_u16(vsubl_u8(pairs.val[1], vdup_n_u8(128))), 7);
        const int16x8_t red = vqrdmulhq_n_s16(v, factors.red_v);
        const int16x8_t green = vaddq_s16(vqrdmulhq_n_s16(u, factors.green_u), vqrdmulhq_n_s16(v, factors.green_v));
        const int16x8_t blue = vqrdmulhq_n_s16(u, factors.blue_u);
        const uint8x8_t offset = vdup_n_u8(static_cast<uint8_t>(factors.offset));
        const uint8x16_t light = vld1q_u8(luma);
        const int16x8_t left = vqrdmulhq_n_s16(vshlq_n_s16(vreinterpretq_s16_u16(vsubl_u8(vget_low_u8(light), offset)), 6), factors.luma);
        const int16x8_t right = vqrdmulhq_n_s16(vshlq_n_s16(vreinterpretq_s16_u16(vsubl_u8(vget_high_u8(light), offset)), 6), factors.luma);
        const auto colour = [&left, &right](int16x8_t difference)
        {
            const int16x8x2_t both = vzipq_s16(difference, difference);
            return vcombine_u8(vqrshrun_n_s16(vaddq_s16(left, both.val[0]), 5), vqrshrun_n_s16(vaddq_s16(right, both.val[1]), 5));
        };
        uint8x16x3_t colours;
        colours.val[0] = colour(red);
        colours.val[1] = colour(green);
        colours.val[2] = colour(blue);
        vst3q_u8(rgb, colours);
    }
#endif
    for (; column < width; column += 2, luma += 2, chroma += 2, rgb += 6)
    {
        const int u = (chroma[0] - 128) * 128;
        const int v = (chroma[1] - 128) * 128;
        const int red = multiplyRounded(v, factors.red_v);
        const int green = multiplyRounded(u, factors.green_u) + multiplyRounded(v, factors.green_v);
        const int blue = multiplyRounded(u, factors.blue_u);
        for (int n = 0; n < 2; n++)
        {
            const int light = multiplyRounded((luma[n] - factors.offset) * 64, factors.luma);
            rgb[n * 3] = toColour(light + red);
            rgb[n * 3 + 1] = toColour(light + green);
            rgb[n * 3 + 2] = toColour(light + blue);
        }
    }
}

//===================================================================================
//===================================================================================
// A few rows at a time go through the cache as whole rows.
void convertToRgb(const Nv12Columns& picture, YuvMatrix matrix, bool full_range, RowWorkers& workers, std::vector<uint8_t>& rgb)
{
    constexpr int kRows = 16;
    const size_t width = static_cast<size_t>(picture.width);
    rgb.resize(width * static_cast<size_t>(picture.height) * 3);
    workers.run((picture.height + kRows - 1) / kRows, [&](int part)
    {
        const int first = part * kRows;
        const int rows = std::min(kRows, picture.height - first);
        std::vector<uint8_t> luma(width * kRows);
        std::vector<uint8_t> chroma(width * kRows / 2);
        copyColumnRows(picture.luma, picture.column_step, picture.width, first, rows, luma.data(), width);
        copyColumnRows(picture.chroma, picture.column_step, picture.width, first / 2, (rows + 1) / 2, chroma.data(), width);
        for (int row = 0; row < rows; row++)
        {
            convertNv12Row(luma.data() + static_cast<size_t>(row) * width, chroma.data() + static_cast<size_t>(row / 2) * width,
                           picture.width, matrix, full_range, rgb.data() + static_cast<size_t>(first + row) * width * 3);
        }
    });
}

//===================================================================================
//===================================================================================
// Two rows at a time, because they share their colour values, and in one pass: most of the time goes into reading the
// picture. The factors are those of BT.601 in 1/256. NEON gives exactly the numbers of the plain code, which also does
// the rest of a row.
void convertRgbaToNv12(const uint8_t* rgba, int width, int height, uint8_t* luma, uint8_t* chroma, size_t stride)
{
    const size_t row_bytes = static_cast<size_t>(width) * 4;
    for (int y = 0; y < height; y += 2)
    {
        const uint8_t* rows[2] = {rgba + static_cast<size_t>(y) * row_bytes, rgba + static_cast<size_t>(y + 1) * row_bytes};
        uint8_t* luma_rows[2] = {luma + static_cast<size_t>(y) * stride, luma + static_cast<size_t>(y + 1) * stride};
        uint8_t* chroma_row = chroma + static_cast<size_t>(y / 2) * stride;
        int x = 0;
#ifdef GS_NV12_NEON
        for (; x + 16 <= width; x += 16)
        {
            const uint8x16x4_t pixels[2] = {vld4q_u8(rows[0] + x * 4), vld4q_u8(rows[1] + x * 4)};
            for (int i = 0; i < 2; i++)
            {
                const auto toLuma = [](uint8x8_t red, uint8x8_t green, uint8x8_t blue)
                {
                    uint16x8_t sum = vmull_u8(red, vdup_n_u8(66));
                    sum = vmlal_u8(sum, green, vdup_n_u8(129));
                    sum = vmlal_u8(sum, blue, vdup_n_u8(25));
                    return vrshrn_n_u16(sum, 8);
                };
                const uint8x16x4_t& row = pixels[i];
                const uint8x16_t value = vcombine_u8(toLuma(vget_low_u8(row.val[0]), vget_low_u8(row.val[1]), vget_low_u8(row.val[2])),
                                                     toLuma(vget_high_u8(row.val[0]), vget_high_u8(row.val[1]), vget_high_u8(row.val[2])));
                vst1q_u8(luma_rows[i] + x, vaddq_u8(value, vdupq_n_u8(16)));
            }
            // Mean of 2x2 pixels.
            const auto mean = [&pixels](int color)
            {
                const uint16x8_t sum = vpadalq_u8(vpaddlq_u8(pixels[0].val[color]), pixels[1].val[color]);
                return vreinterpretq_s16_u16(vrshrq_n_u16(sum, 2));
            };
            const int16x8_t red = mean(0);
            const int16x8_t green = mean(1);
            const int16x8_t blue = mean(2);
            const int16x8_t u = vmlsq_n_s16(vmlsq_n_s16(vmulq_n_s16(blue, 112), green, 74), red, 38);
            const int16x8_t v = vmlsq_n_s16(vmlsq_n_s16(vmulq_n_s16(red, 112), green, 94), blue, 18);
            uint8x8x2_t pair;
            pair.val[0] = vqmovun_s16(vaddq_s16(vrshrq_n_s16(u, 8), vdupq_n_s16(128)));
            pair.val[1] = vqmovun_s16(vaddq_s16(vrshrq_n_s16(v, 8), vdupq_n_s16(128)));
            vst2_u8(chroma_row + x, pair);
        }
#endif
        for (; x < width; x += 2)
        {
            int sum[3] = {2, 2, 2};
            for (int i = 0; i < 4; i++)
            {
                const uint8_t* pixel = rows[i / 2] + (x + i % 2) * 4;
                luma_rows[i / 2][x + i % 2] = static_cast<uint8_t>(((66 * pixel[0] + 129 * pixel[1] + 25 * pixel[2] + 128) >> 8) + 16);
                sum[0] += pixel[0];
                sum[1] += pixel[1];
                sum[2] += pixel[2];
            }
            const int red = sum[0] >> 2;
            const int green = sum[1] >> 2;
            const int blue = sum[2] >> 2;
            chroma_row[x] = static_cast<uint8_t>(((112 * blue - 74 * green - 38 * red + 128) >> 8) + 128);
            chroma_row[x + 1] = static_cast<uint8_t>(((112 * red - 94 * green - 18 * blue + 128) >> 8) + 128);
        }
    }
}

//===================================================================================
//===================================================================================
// Builds the tables when the size or the lens changed.
bool Nv12LensCorrector::prepare(int width, int height, int output_width, int output_height, const render::LensCorrectionParams& params, RowWorkers& workers)
{
    // A spare pixel right of each row, which the last one is mixed with at a weight of 0.
    const size_t stride = (static_cast<size_t>(width) + 2 + 63) / 64 * 64;
    if (!render::isLensCorrectionEnabled(params) || width < 2 || height < 2 || output_width < 2 || output_height < 2 ||
        stride * static_cast<size_t>(height + kSpareRows) > kMaxOffset)
    {
        return false;
    }
    if (width == m_width && height == m_height && output_width == m_luma.output_width && output_height == m_luma.output_height &&
        render::sameLensCorrection(params, m_params))
    {
        return true;
    }
    m_width = width;
    m_height = height;
    m_params = params;
    for (const int channels : {1, 2})
    {
        Plane& plane = channels == 1 ? m_luma : m_chroma;
        plane.channels = channels;
        plane.width = width / channels;
        plane.height = height / channels;
        plane.output_width = output_width / channels;
        plane.output_height = output_height / channels;
        plane.stride = stride;
        plane.pixels.assign(stride * static_cast<size_t>(plane.height + kSpareRows), 128);
        plane.points.assign(static_cast<size_t>(plane.output_width) * static_cast<size_t>(plane.output_height) + kFetchAhead, 0);
        workers.run(plane.output_height, [this, &plane](int row)
        {
            buildRow(plane, row);
        });
    }
    return true;
}

//===================================================================================
//===================================================================================
// Calculates the source of the pixels of an output row.
void Nv12LensCorrector::buildRow(Plane& plane, int row) const
{
    const size_t width = static_cast<size_t>(plane.output_width);
    std::vector<float> sample_x(width);
    std::vector<float> sample_y(width);
    render::calculateLensCorrectedRow((static_cast<float>(row) + 0.5f) / static_cast<float>(plane.output_height),
                                      static_cast<float>(m_width) / static_cast<float>(m_height),
                                      m_params, plane.output_width, sample_x.data(), sample_y.data());
    const SamplePoint outside = static_cast<SamplePoint>((static_cast<size_t>(plane.height) + 1) * plane.stride) << kOffsetShift;
    SamplePoint* points = plane.points.data() + static_cast<size_t>(row) * width;
    for (size_t column = 0; column < width; column++)
    {
        const float u = sample_x[column];
        const float v = sample_y[column];
        if (!(u >= 0.0f && u <= 1.0f && v >= 0.0f && v <= 1.0f))
        {
            points[column] = outside;
            continue;
        }
        const float x = std::clamp(u * static_cast<float>(plane.width) - 0.5f, 0.0f, static_cast<float>(plane.width - 1));
        const float y = std::clamp(v * static_cast<float>(plane.height) - 0.5f, 0.0f, static_cast<float>(plane.height - 1));
        const uint32_t fine_x = static_cast<uint32_t>(x * kFractionOne + 0.5f);
        const uint32_t fine_y = static_cast<uint32_t>(y * kFractionOne + 0.5f);
        const uint32_t offset = (fine_y >> kFractionBits) * static_cast<uint32_t>(plane.stride) +
            (fine_x >> kFractionBits) * static_cast<uint32_t>(plane.channels);
        points[column] = offset << kOffsetShift | (fine_y & kFractionMask) << kFractionBits | (fine_x & kFractionMask);
    }
}

//===================================================================================
//===================================================================================
// First the planes are copied with whole rows: a pixel and its right neighbour can be in different columns.
void Nv12LensCorrector::correct(const Nv12Columns& picture, bool full_range, uint8_t* luma, uint8_t* chroma, size_t output_stride, RowWorkers& workers)
{
    std::memset(m_luma.pixels.data() + static_cast<size_t>(m_luma.height + 1) * m_luma.stride, full_range ? 0 : 16, 2 * m_luma.stride);
    workers.run((picture.height + kPartRows - 1) / kPartRows, [&](int part)
    {
        const int first = part * kPartRows;
        const int rows = std::min(kPartRows, picture.height - first);
        copyColumnRows(picture.luma, picture.column_step, picture.width, first, rows,
                       m_luma.pixels.data() + static_cast<size_t>(first) * m_luma.stride, m_luma.stride);
        copyColumnRows(picture.chroma, picture.column_step, picture.width, first / 2, rows / 2,
                       m_chroma.pixels.data() + static_cast<size_t>(first / 2) * m_chroma.stride, m_chroma.stride);
    });
    workers.run((m_luma.output_height + kPartRows - 1) / kPartRows, [&](int part)
    {
        const int first = part * kPartRows;
        const int end = std::min(first + kPartRows, m_luma.output_height);
        for (int row = first; row < end; row++)
        {
            sampleLumaRow(m_luma.pixels.data(), m_luma.stride, m_luma.points.data() + static_cast<size_t>(row) * static_cast<size_t>(m_luma.output_width),
                          m_luma.output_width, luma + static_cast<size_t>(row) * output_stride);
        }
        for (int row = first / 2; row < end / 2; row++)
        {
            sampleChromaRow(m_chroma.pixels.data(), m_chroma.stride, m_chroma.points.data() + static_cast<size_t>(row) * static_cast<size_t>(m_chroma.output_width),
                            m_chroma.output_width, chroma + static_cast<size_t>(row) * output_stride);
        }
    });
}

}
