#include "gs_yuv_picture.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#define GS_YUV_NEON 1
#endif

namespace gs
{

namespace
{

//===================================================================================
//===================================================================================
// A change in whole numbers: the multiple in 1/8192 and what is added in 1/16.
struct Shares
{
    int16_t factor = 0;
    int16_t rest = 0;
    // Taken from a value before it is multiplied.
    uint8_t middle = 0;
};

//===================================================================================
//===================================================================================
Shares lumaShares(const YuvChange& change)
{
    return {static_cast<int16_t>(std::lround(8192.0f * change.luma)), static_cast<int16_t>(std::lround(16.0f * change.luma_rest)), 0};
}

//===================================================================================
//===================================================================================
Shares chromaShares(const YuvChange& change)
{
    return {static_cast<int16_t>(std::lround(8192.0f * change.chroma)), 16 * 128, 128};
}

//===================================================================================
//===================================================================================
// NEON gives exactly the same numbers.
uint8_t changed(uint8_t value, const Shares& shares)
{
    const int product = (64 * (value - shares.middle) * shares.factor + (1 << 14)) >> 15;
    return static_cast<uint8_t>(std::clamp((product + shares.rest + 8) >> 4, 0, 255));
}

#ifdef GS_YUV_NEON
//===================================================================================
//===================================================================================
// changed() for eight values.
inline uint8x8_t changed(uint8x8_t values, const Shares& shares)
{
    const int16x8_t wide = vshlq_n_s16(vreinterpretq_s16_u16(vsubl_u8(values, vdup_n_u8(shares.middle))), 6);
    return vqrshrun_n_s16(vaddq_s16(vqrdmulhq_n_s16(wide, shares.factor), vdupq_n_s16(shares.rest)), 4);
}
#endif

//===================================================================================
//===================================================================================
// Changes all values of a row.
void changeRow(const uint8_t* from, uint8_t* to, int count, const Shares& shares)
{
    int n = 0;
#ifdef GS_YUV_NEON
    for (; n + 16 <= count; n += 16)
    {
        const uint8x16_t values = vld1q_u8(from + n);
        vst1q_u8(to + n, vcombine_u8(changed(vget_low_u8(values), shares), changed(vget_high_u8(values), shares)));
    }
#endif
    for (; n < count; n++)
    {
        to[n] = changed(from[n], shares);
    }
}

//===================================================================================
//===================================================================================
// Makes pairs of the values of two planes. "count" is that of the pairs.
void pairRow(const uint8_t* u, const uint8_t* v, uint8_t* to, int count, const Shares& shares, bool change)
{
    int n = 0;
#ifdef GS_YUV_NEON
    for (; n + 8 <= count; n += 8)
    {
        uint8x8x2_t pair = {{vld1_u8(u + n), vld1_u8(v + n)}};
        if (change)
        {
            pair.val[0] = changed(pair.val[0], shares);
            pair.val[1] = changed(pair.val[1], shares);
        }
        vst2_u8(to + 2 * n, pair);
    }
#endif
    for (; n < count; n++)
    {
        to[2 * n] = change ? changed(u[n], shares) : u[n];
        to[2 * n + 1] = change ? changed(v[n], shares) : v[n];
    }
}

//===================================================================================
//===================================================================================
// Copies a row of luma, "row" counted in pixels.
void copyLuma(const YuvPicture& picture, int row, const YuvChange& change, const Shares& shares, uint8_t* to)
{
    const uint8_t* from = picture.luma + static_cast<size_t>(row) * picture.luma_stride;
    if (change.luma == 1.0f && change.luma_rest == 0.0f)
    {
        std::memcpy(to, from, static_cast<size_t>(picture.width));
        return;
    }
    changeRow(from, to, picture.width, shares);
}

//===================================================================================
//===================================================================================
// Copies a row of pairs of colours, "row" counted in those.
void copyChroma(const YuvPicture& picture, int row, const YuvChange& change, const Shares& shares, uint8_t* to)
{
    const uint8_t* from = picture.chroma + static_cast<size_t>(row) * picture.chroma_stride;
    const bool changes = change.chroma != 1.0f;
    if (picture.chroma_v != nullptr)
    {
        pairRow(from, picture.chroma_v + static_cast<size_t>(row) * picture.chroma_stride, to, picture.width / 2, shares, changes);
    }
    else if (changes)
    {
        changeRow(from, to, picture.width, shares);
    }
    else
    {
        std::memcpy(to, from, static_cast<size_t>(picture.width));
    }
}

}

//===================================================================================
//===================================================================================
// Bytes of a picture that the ground station draws.
size_t planesSize(int width, int height)
{
    return static_cast<size_t>(width) * static_cast<size_t>(height) * 3 / 2;
}

//===================================================================================
//===================================================================================
// Describes one, and keeps it.
YuvPicture planesPicture(std::shared_ptr<const std::vector<uint8_t>> planes, int width, int height)
{
    YuvPicture picture;
    picture.width = width;
    picture.height = height;
    picture.luma = planes->data();
    picture.luma_stride = static_cast<size_t>(width);
    picture.chroma = planes->data() + static_cast<size_t>(width) * static_cast<size_t>(height);
    picture.chroma_stride = static_cast<size_t>(width);
    picture.full_range = true;
    picture.owner = std::move(planes);
    return picture;
}

//===================================================================================
//===================================================================================
// The colours of two rows follow them, so that both come from the same part of the cache.
void copyYuvRows(const YuvPicture& picture, int from, int to, const YuvChange& change, uint8_t* luma, uint8_t* chroma, size_t stride)
{
    const Shares luma_shares = lumaShares(change);
    const Shares chroma_shares = chromaShares(change);
    for (int row = from; row < to; row++)
    {
        copyLuma(picture, row, change, luma_shares, luma + static_cast<size_t>(row) * stride);
        if (row % 2 == 0)
        {
            copyChroma(picture, row / 2, change, chroma_shares, chroma + static_cast<size_t>(row / 2) * stride);
        }
    }
}

//===================================================================================
//===================================================================================
// Row by row through copies of them, which have the change and the pairs that convertNv12Row() takes.
void convertYuvRows(const YuvPicture& picture, int from, int to, const YuvChange& change, bool alpha, uint8_t* output)
{
    const size_t width = static_cast<size_t>(picture.width);
    const Shares luma_shares = lumaShares(change);
    const Shares chroma_shares = chromaShares(change);
    std::vector<uint8_t> luma(width);
    std::vector<uint8_t> chroma(width);
    std::vector<uint8_t> rgb(alpha ? 3 * width : 0);
    for (int row = from; row < to; row++)
    {
        copyLuma(picture, row, change, luma_shares, luma.data());
        if (row == from || row % 2 == 0)
        {
            copyChroma(picture, row / 2, change, chroma_shares, chroma.data());
        }
        if (!alpha)
        {
            convertNv12Row(luma.data(), chroma.data(), picture.width, picture.matrix, picture.full_range, output);
            output += 3 * width;
            continue;
        }
        convertNv12Row(luma.data(), chroma.data(), picture.width, picture.matrix, picture.full_range, rgb.data());
        for (size_t x = 0; x < width; x++)
        {
            output[4 * x] = rgb[3 * x];
            output[4 * x + 1] = rgb[3 * x + 1];
            output[4 * x + 2] = rgb[3 * x + 2];
            output[4 * x + 3] = 255;
        }
        output += 4 * width;
    }
}

}
