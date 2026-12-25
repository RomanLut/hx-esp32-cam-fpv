#include "gs_jpeg_cpu_deblock.h"

#include <algorithm>
#include <cmath>
#include <cstring>

// AArch64 and 32-bit ARM with NEON (Raspberry Pi OS, 32-bit) share the filter code; only the
// table lookups and the edge gather / scatter differ. Other CPUs use the scalar path, which
// computes the same integer results but is several times slower: on a Raspberry Pi 4 it
// could not keep up with 1280x720 at 30 fps.
#if defined(__aarch64__) || (defined(__arm__) && defined(__ARM_NEON))
#include <arm_neon.h>
#define GS_CPU_DEBLOCK_NEON 1
#else
#define GS_CPU_DEBLOCK_NEON 0
#endif

namespace gs::jpeg
{
namespace
{

// Integer luma 38 R + 75 G + 15 B (weights / 128 = 0.297, 0.586, 0.117 vs the shader's
// 0.299, 0.587, 0.114); the luma only decides the blend weight.
constexpr int kLumaR = 38;
constexpr int kLumaG = 75;
constexpr int kLumaB = 15;
constexpr float kLumaToUnit = 1.0f / (128.0f * 255.0f);
// The filter target mix(across, (p1 + p0 + q0 + q1) / 4, 0.35) is exactly
// (59 * across + 7 * (p1 + self + q1)) / 80; targets are kept as 80x integers.
constexpr int kAcross80 = 59;
constexpr int kOther80 = 7;
// Blend weight as w * 65536 / 80, so self + (target80 - 80 * self) * w80 / 65536 is the
// shader's mix(self, target, w).
constexpr float kWeightTo80 = 65536.0f / 80.0f;

//===================================================================================
//===================================================================================
// Integer luma of an RGB pixel, 0 .. 128 * 255.
inline int lumaOf(const uint8_t* p)
{
    return kLumaR * p[0] + kLumaG * p[1] + kLumaB * p[2];
}

//===================================================================================
//===================================================================================
// smoothstep(edge0, edge0 + 1 / inv_range, x).
inline float smoothstepFast(float edge0, float inv_range, float x)
{
    const float t = std::clamp((x - edge0) * inv_range, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

//===================================================================================
//===================================================================================
// mix(self, target80 / 80, w80 * 80 / 65536) with the NEON path's rounding.
inline uint8_t blendTo(int self, int target80, int w80)
{
    const int delta = target80 - 80 * self;
    const int value = self + ((delta * w80 + 32768) >> 16);
    return static_cast<uint8_t>(std::clamp(value, 0, 255));
}

#if GS_CPU_DEBLOCK_NEON
//===================================================================================
//===================================================================================
// Weight and 80x targets of 8 edges at once (lanes = edges); w80 is 0 in lanes that are
// not filtered.
struct Edge8
{
    uint16x8_t w80;
    uint16x8_t target_p[3];
    uint16x8_t target_q[3];
};

//===================================================================================
//===================================================================================
// One frame's filter weights broadcast into NEON registers.
struct NeonWeights
{
    float32x4_t scale;
    float32x4_t alpha_edge0;
    float32x4_t alpha_inv_range;
    float32x4_t beta_edge0;
    float32x4_t beta_inv_range;
    float32x4_t strength;
    float32x4_t max_weight;
    uint16x8_t alpha_limit;
    uint16x8_t beta_limit;
};

//===================================================================================
//===================================================================================
// Broadcasts the frame's filter weights.
inline NeonWeights makeNeonWeights(const CpuDeblocker::EdgeWeights& w)
{
    NeonWeights nw;
    nw.scale = vdupq_n_f32(kLumaToUnit);
    nw.alpha_edge0 = vdupq_n_f32(w.alpha_edge0);
    nw.alpha_inv_range = vdupq_n_f32(w.alpha_inv_range);
    nw.beta_edge0 = vdupq_n_f32(w.beta_edge0);
    nw.beta_inv_range = vdupq_n_f32(w.beta_inv_range);
    nw.strength = vdupq_n_f32(w.strength);
    nw.max_weight = vdupq_n_f32(w.max_weight);
    nw.alpha_limit = vdupq_n_u16(static_cast<uint16_t>(std::min(w.alpha_limit, 65535)));
    nw.beta_limit = vdupq_n_u16(static_cast<uint16_t>(std::min(w.beta_limit, 65535)));
    return nw;
}

//===================================================================================
//===================================================================================
// Integer luma of 8 RGB pixels.
inline uint16x8_t luma8(const uint8x8x3_t& p)
{
    uint16x8_t l = vmull_u8(p.val[0], vdup_n_u8(kLumaR));
    l = vmlal_u8(l, p.val[1], vdup_n_u8(kLumaG));
    return vmlal_u8(l, p.val[2], vdup_n_u8(kLumaB));
}

//===================================================================================
//===================================================================================
// smoothstep of 4 lanes (see smoothstepFast).
inline float32x4_t smooth4(float32x4_t value, float32x4_t edge0, float32x4_t inv_range)
{
    float32x4_t t = vmulq_f32(vsubq_f32(value, edge0), inv_range);
    t = vminq_f32(vmaxq_f32(t, vdupq_n_f32(0.0f)), vdupq_n_f32(1.0f));
    return vmulq_f32(vmulq_f32(t, t), vsubq_f32(vdupq_n_f32(3.0f), vmulq_f32(vdupq_n_f32(2.0f), t)));
}

//===================================================================================
//===================================================================================
// w80 of 4 lanes (see CpuDeblocker::weight80).
inline uint16x4_t weight4(const NeonWeights& nw, uint16x4_t edge, uint16x4_t flat)
{
    const float32x4_t e = vmulq_f32(vcvtq_f32_u32(vmovl_u16(edge)), nw.scale);
    const float32x4_t f = vmulq_f32(vcvtq_f32_u32(vmovl_u16(flat)), nw.scale);
    float32x4_t w = vmulq_f32(nw.strength, vsubq_f32(vdupq_n_f32(1.0f), smooth4(e, nw.alpha_edge0, nw.alpha_inv_range)));
    w = vmulq_f32(w, vsubq_f32(vdupq_n_f32(1.0f), smooth4(f, nw.beta_edge0, nw.beta_inv_range)));
    w = vminq_f32(vmaxq_f32(w, vdupq_n_f32(0.0f)), nw.max_weight);
    const float32x4_t scaled = vaddq_f32(vmulq_f32(w, vdupq_n_f32(kWeightTo80)), vdupq_n_f32(0.5f));
    return vmovn_u32(vcvtq_u32_f32(scaled));
}

//===================================================================================
//===================================================================================
// Whether any lane of a comparison result (0 or 0xffff per lane) is set.
inline bool anyLane(uint16x8_t mask)
{
#if defined(__aarch64__)
    return vmaxvq_u16(mask) != 0;
#else
    return vget_lane_u64(vreinterpret_u64_u8(vmovn_u16(mask)), 0) != 0;
#endif
}

//===================================================================================
//===================================================================================
// Evaluates 8 edges across p1 p0 | q0 q1; returns false when none of them is filtered.
inline bool evaluate8(const NeonWeights& nw,
                      const uint8x8x3_t& p1,
                      const uint8x8x3_t& p0,
                      const uint8x8x3_t& q0,
                      const uint8x8x3_t& q1,
                      Edge8& out)
{
    const uint16x8_t lp1 = luma8(p1);
    const uint16x8_t lp0 = luma8(p0);
    const uint16x8_t lq0 = luma8(q0);
    const uint16x8_t lq1 = luma8(q1);
    const uint16x8_t edge = vabdq_u16(lq0, lp0);
    const uint16x8_t flat = vmaxq_u16(vabdq_u16(lp0, lp1), vabdq_u16(lq1, lq0));
    const uint16x8_t active = vandq_u16(vcltq_u16(edge, nw.alpha_limit), vcltq_u16(flat, nw.beta_limit));
    if (!anyLane(active))
    {
        return false;
    }
    const uint16x8_t w = vcombine_u16(weight4(nw, vget_low_u16(edge), vget_low_u16(flat)),
                                      weight4(nw, vget_high_u16(edge), vget_high_u16(flat)));
    out.w80 = vandq_u16(w, active);
    for (int c = 0; c < 3; c++)
    {
        const uint16x8_t outer = vaddl_u8(p1.val[c], q1.val[c]);
        const uint16x8_t sum_p = vaddw_u8(outer, p0.val[c]);
        const uint16x8_t sum_q = vaddw_u8(outer, q0.val[c]);
        out.target_p[c] = vmlal_u8(vmulq_n_u16(sum_p, kOther80), q0.val[c], vdup_n_u8(kAcross80));
        out.target_q[c] = vmlal_u8(vmulq_n_u16(sum_q, kOther80), p0.val[c], vdup_n_u8(kAcross80));
    }
    return true;
}

//===================================================================================
//===================================================================================
// mix(self, target80 / 80, w80) for 8 lanes of one channel (see blendTo).
inline uint8x8_t blend8(uint8x8_t self, uint16x8_t target80, uint16x8_t w80)
{
    const int16x8_t self16 = vreinterpretq_s16_u16(vmovl_u8(self));
    const int16x8_t delta = vsubq_s16(vreinterpretq_s16_u16(target80), vmulq_n_s16(self16, 80));
    const int16x8_t w = vreinterpretq_s16_u16(w80);
    const int32x4_t lo = vmull_s16(vget_low_s16(delta), vget_low_s16(w));
    const int32x4_t hi = vmull_s16(vget_high_s16(delta), vget_high_s16(w));
    const int16x8_t change = vcombine_s16(vrshrn_n_s32(lo, 16), vrshrn_n_s32(hi, 16));
    return vqmovun_s16(vaddq_s16(self16, change));
}

//===================================================================================
//===================================================================================
// Blends 8 RGB pixels toward 80x targets.
inline uint8x8x3_t blendPixels8(const uint8x8x3_t& self, const uint16x8_t* target80, uint16x8_t w80)
{
    uint8x8x3_t out;
    for (int c = 0; c < 3; c++)
    {
        out.val[c] = blend8(self.val[c], target80[c], w80);
    }
    return out;
}

#if defined(__aarch64__)
//===================================================================================
//===================================================================================
// 64 RGB pixels of one row, deinterleaved into three 64-byte planes.
struct Chunk64
{
    uint8x16x4_t plane[3];
};

//===================================================================================
//===================================================================================
// Loads 64 RGB pixels.
inline void loadChunk(const uint8_t* src, Chunk64& chunk)
{
    for (int part = 0; part < 4; part++)
    {
        const uint8x16x3_t rgb = vld3q_u8(src + part * 48);
        chunk.plane[0].val[part] = rgb.val[0];
        chunk.plane[1].val[part] = rgb.val[1];
        chunk.plane[2].val[part] = rgb.val[2];
    }
}

//===================================================================================
//===================================================================================
// Stores 64 RGB pixels.
inline void storeChunk(uint8_t* dst, const Chunk64& chunk)
{
    for (int part = 0; part < 4; part++)
    {
        uint8x16x3_t rgb;
        rgb.val[0] = chunk.plane[0].val[part];
        rgb.val[1] = chunk.plane[1].val[part];
        rgb.val[2] = chunk.plane[2].val[part];
        vst3q_u8(dst + part * 48, rgb);
    }
}

//===================================================================================
//===================================================================================
// Pixel `tap` (0..3) of each of the 8 edges of a chunk that starts at the p1 pixel of its
// first edge: lane j = chunk pixel 8 j + tap.
inline uint8x8x3_t gatherTap(const Chunk64& chunk, int tap)
{
    static const uint8_t kTapIndex[4][8] = {
        {0, 8, 16, 24, 32, 40, 48, 56},
        {1, 9, 17, 25, 33, 41, 49, 57},
        {2, 10, 18, 26, 34, 42, 50, 58},
        {3, 11, 19, 27, 35, 43, 51, 59},
    };
    const uint8x8_t index = vld1_u8(kTapIndex[tap]);
    uint8x8x3_t out;
    for (int c = 0; c < 3; c++)
    {
        out.val[c] = vqtbl4_u8(chunk.plane[c], index);
    }
    return out;
}

//===================================================================================
//===================================================================================
// Writes new p0 (tap 1) and q0 (tap 2) pixels of the 8 edges back into a chunk.
inline void scatterP0Q0(Chunk64& chunk, const uint8x8x3_t& new_p0, const uint8x8x3_t& new_q0)
{
    // Chunk byte g: g % 8 == 1 -> new_p0 lane g / 8 (table index g / 8), g % 8 == 2 ->
    // new_q0 lane g / 8 (table index 8 + g / 8); 255 keeps the byte (vqtbx).
    static const uint8_t kScatterIndex[4][16] = {
        {255, 0, 8, 255, 255, 255, 255, 255, 255, 1, 9, 255, 255, 255, 255, 255},
        {255, 2, 10, 255, 255, 255, 255, 255, 255, 3, 11, 255, 255, 255, 255, 255},
        {255, 4, 12, 255, 255, 255, 255, 255, 255, 5, 13, 255, 255, 255, 255, 255},
        {255, 6, 14, 255, 255, 255, 255, 255, 255, 7, 15, 255, 255, 255, 255, 255},
    };
    for (int c = 0; c < 3; c++)
    {
        const uint8x16_t table = vcombine_u8(new_p0.val[c], new_q0.val[c]);
        for (int part = 0; part < 4; part++)
        {
            chunk.plane[c].val[part] = vqtbx1q_u8(chunk.plane[c].val[part], table, vld1q_u8(kScatterIndex[part]));
        }
    }
}
#else
//===================================================================================
//===================================================================================
// 32-bit ARM has no 64-byte table lookup. Instead of whole pixel rows, only the four pixels
// p1 p0 q0 q1 of each of the 8 edges are loaded and transposed: tap[t].val[c] holds channel c
// of pixel t, lane j = edge j. The functions below match the AArch64 ones.
struct Chunk64
{
    uint8x8x3_t tap[4];
};

// Distance between two edges in RGB888 bytes.
constexpr int kEdgeStride = 8 * 3;

//===================================================================================
//===================================================================================
// Loads the pixels of 8 edges; src is the p1 pixel of the first one. Reads 16 bytes per edge,
// which stays inside the 64 pixels the caller has checked.
inline void loadChunk(const uint8_t* src, Chunk64& chunk)
{
    uint8x16x2_t a[4];
    for (int i = 0; i < 4; i++)
    {
        a[i] = vtrnq_u8(vld1q_u8(src + 2 * i * kEdgeStride), vld1q_u8(src + (2 * i + 1) * kEdgeStride));
    }
    // b[half][parity]: edges 0..3 / 4..7, even / odd bytes.
    uint16x8x2_t b[2][2];
    for (int half = 0; half < 2; half++)
    {
        for (int parity = 0; parity < 2; parity++)
        {
            b[half][parity] = vtrnq_u16(vreinterpretq_u16_u8(a[2 * half].val[parity]),
                                        vreinterpretq_u16_u8(a[2 * half + 1].val[parity]));
        }
    }
    // column[i] holds byte i of every edge in its low half and byte i + 8 in its high half.
    uint8x16_t column[8];
    for (int i = 0; i < 4; i++)
    {
        const uint32x4x2_t c = vtrnq_u32(vreinterpretq_u32_u16(b[0][i & 1].val[i >> 1]),
                                         vreinterpretq_u32_u16(b[1][i & 1].val[i >> 1]));
        column[i] = vreinterpretq_u8_u32(c.val[0]);
        column[i + 4] = vreinterpretq_u8_u32(c.val[1]);
    }
    for (int i = 0; i < 12; i++)
    {
        chunk.tap[i / 3].val[i % 3] = i < 8 ? vget_low_u8(column[i]) : vget_high_u8(column[i - 8]);
    }
}

//===================================================================================
//===================================================================================
// Stores p0 and q0 of the 8 edges. A store is 8 bytes, so the first two bytes of q1 are
// written back unchanged.
inline void storeChunk(uint8_t* dst, const Chunk64& chunk)
{
    uint8x8x2_t a[4];
    for (int i = 0; i < 4; i++)
    {
        const int even = 3 + 2 * i;
        const int odd = even + 1;
        a[i] = vtrn_u8(chunk.tap[even / 3].val[even % 3], chunk.tap[odd / 3].val[odd % 3]);
    }
    uint16x4x2_t b[2][2];
    for (int half = 0; half < 2; half++)
    {
        for (int parity = 0; parity < 2; parity++)
        {
            b[half][parity] = vtrn_u16(vreinterpret_u16_u8(a[2 * half].val[parity]),
                                       vreinterpret_u16_u8(a[2 * half + 1].val[parity]));
        }
    }
    for (int i = 0; i < 4; i++)
    {
        const uint32x2x2_t c = vtrn_u32(vreinterpret_u32_u16(b[0][i & 1].val[i >> 1]),
                                        vreinterpret_u32_u16(b[1][i & 1].val[i >> 1]));
        vst1_u8(dst + i * kEdgeStride + 3, vreinterpret_u8_u32(c.val[0]));
        vst1_u8(dst + (i + 4) * kEdgeStride + 3, vreinterpret_u8_u32(c.val[1]));
    }
}

//===================================================================================
//===================================================================================
// Pixel `tap` (0..3) of each of the 8 edges.
inline const uint8x8x3_t& gatherTap(const Chunk64& chunk, int tap)
{
    return chunk.tap[tap];
}

//===================================================================================
//===================================================================================
// Replaces p0 and q0 of the 8 edges.
inline void scatterP0Q0(Chunk64& chunk, const uint8x8x3_t& new_p0, const uint8x8x3_t& new_q0)
{
    chunk.tap[1] = new_p0;
    chunk.tap[2] = new_q0;
}
#endif

//===================================================================================
//===================================================================================
// One row of the 64-column dither noise table in registers.
struct NoiseRow
{
#if defined(__aarch64__)
    uint8x16x4_t values;
#else
    uint8x8x4_t low;
    uint8x8x4_t high;
#endif
};

//===================================================================================
//===================================================================================
// Loads a row of the noise table.
inline NoiseRow loadNoiseRow(const int8_t* values)
{
    const uint8_t* bytes = reinterpret_cast<const uint8_t*>(values);
    NoiseRow row;
#if defined(__aarch64__)
    row.values = vld1q_u8_x4(bytes);
#else
    for (int i = 0; i < 4; i++)
    {
        row.low.val[i] = vld1_u8(bytes + 8 * i);
        row.high.val[i] = vld1_u8(bytes + 32 + 8 * i);
    }
#endif
    return row;
}

//===================================================================================
//===================================================================================
// Noise of 8 columns (0..63).
inline int8x8_t lookupNoise(const NoiseRow& row, uint8x8_t column)
{
#if defined(__aarch64__)
    return vreinterpret_s8_u8(vqtbl4_u8(row.values, column));
#else
    // An index past the 32-byte table gives 0 in vtbl and keeps the lane in vtbx.
    const uint8x8_t low = vtbl4_u8(row.low, column);
    return vreinterpret_s8_u8(vtbx4_u8(low, row.high, vsub_u8(column, vdup_n_u8(32))));
#endif
}
#endif

} // namespace

//===================================================================================
//===================================================================================
// Starts filtering a frame. The weights follow the shader: smoothstep from 0.35x to 1x of
// the alpha (edge step) and beta (flatness) thresholds, scaled by strength, capped at tc.
void CpuDeblocker::begin(uint8_t* pixels,
                         int width,
                         int height,
                         int stride,
                         int bytes_per_pixel,
                         const gs::render::VideoPostprocessingParams& params)
{
    m_pixels = pixels;
    m_width = width;
    m_height = height;
    m_stride = stride;
    m_bpp = bytes_per_pixel;
    m_next_row = 0;
    m_weights.strength = params.deblocking_strength;
    m_weights.alpha_edge0 = params.deblocking_alpha * 0.35f;
    m_weights.alpha_inv_range = 1.0f / std::max(params.deblocking_alpha * 0.65f, 1e-6f);
    m_weights.beta_edge0 = params.deblocking_beta * 0.35f;
    m_weights.beta_inv_range = 1.0f / std::max(params.deblocking_beta * 0.65f, 1e-6f);
    m_weights.max_weight = params.deblocking_tc;
    // Integer limits: an edge whose step or flatness reaches these has weight 0.
    m_weights.alpha_limit = static_cast<int>(std::ceil(params.deblocking_alpha / kLumaToUnit)) + 1;
    m_weights.beta_limit = static_cast<int>(std::ceil(params.deblocking_beta / kLumaToUnit)) + 1;
    const size_t max_fixups = static_cast<size_t>(width / 8 + 1) * 2;
    if (m_fixups.size() < max_fixups)
    {
        m_fixups.resize(max_fixups);
    }
}

//===================================================================================
//===================================================================================
// Blend weight of one edge (as w80) from integer luma step and flatness; 0 once the step
// reaches alpha or the flatness reaches beta.
int CpuDeblocker::weight80(int edge, int flatness) const
{
    if (edge >= m_weights.alpha_limit || flatness >= m_weights.beta_limit)
    {
        return 0;
    }
    float w = m_weights.strength *
              (1.0f - smoothstepFast(m_weights.alpha_edge0, m_weights.alpha_inv_range, edge * kLumaToUnit));
    w = w * (1.0f - smoothstepFast(m_weights.beta_edge0, m_weights.beta_inv_range, flatness * kLumaToUnit));
    w = std::clamp(w, 0.0f, m_weights.max_weight);
    return static_cast<int>(w * kWeightTo80 + 0.5f);
}

//===================================================================================
//===================================================================================
// Scalar filter of one edge across p1 p0 | q0 q1: returns w80 and the 80x targets of p0
// and q0 (0 when the edge is not filtered).
int CpuDeblocker::evaluateEdge(const uint8_t* p1,
                               const uint8_t* p0,
                               const uint8_t* q0,
                               const uint8_t* q1,
                               int* target_p,
                               int* target_q) const
{
    const int lp1 = lumaOf(p1);
    const int lp0 = lumaOf(p0);
    const int lq0 = lumaOf(q0);
    const int lq1 = lumaOf(q1);
    const int w80 = weight80(std::abs(lq0 - lp0), std::max(std::abs(lp0 - lp1), std::abs(lq1 - lq0)));
    if (w80 == 0)
    {
        return 0;
    }
    for (int c = 0; c < 3; c++)
    {
        const int outer = p1[c] + q1[c];
        target_p[c] = kAcross80 * q0[c] + kOther80 * (outer + p0[c]);
        target_q[c] = kAcross80 * p0[c] + kOther80 * (outer + q0[c]);
    }
    return w80;
}

//===================================================================================
//===================================================================================
// Finalizes rows in order as far as the decoded rows allow (see the class comment).
void CpuDeblocker::process(int rows_available)
{
    rows_available = std::min(rows_available, m_height);
    while (m_next_row < m_height)
    {
        const int row = m_next_row;
        const int in_block = row % 8;
        if (in_block >= 2 && in_block <= 5)
        {
            if (row >= rows_available)
            {
                return;
            }
            filterRowX(row);
            m_next_row = row + 1;
            continue;
        }

        // Rows 6, 7 of a block and 0, 1 of the next: the group around the edge at edge_row.
        const int edge_row = in_block == 6 ? row + 2 : row;
        const int last_row = std::min(edge_row + 1, m_height - 1);
        if (last_row >= rows_available)
        {
            return;
        }
        if (edge_row - 2 >= 0 && edge_row + 1 <= m_height - 1)
        {
            filterHorizontalEdgeGroup(edge_row);
        }
        else
        {
            // Frame top or bottom: p1 or q1 would lie outside the frame, x filter only.
            for (int r = row; r <= last_row; r++)
            {
                filterRowX(r);
            }
        }
        m_next_row = last_row + 1;
    }
}

//===================================================================================
//===================================================================================
// Applies the x filter to one row in place. Each vertical edge (x = 8m) rewrites only its
// own p0 / q0 from that edge's source pixels, so edges do not interact. NEON handles 8 edges
// per 64-pixel chunk (starting at the p1 pixel of the first edge); the rest is scalar.
void CpuDeblocker::filterRowX(int row)
{
    uint8_t* line = m_pixels + static_cast<size_t>(row) * m_stride;
    int edge_x = 8;
#if GS_CPU_DEBLOCK_NEON
    if (m_bpp == 3)
    {
        const NeonWeights nw = makeNeonWeights(m_weights);
        for (; edge_x + 61 <= m_width - 1; edge_x += 64)
        {
            uint8_t* chunk_start = line + (edge_x - 2) * 3;
            Chunk64 chunk;
            loadChunk(chunk_start, chunk);
            const uint8x8x3_t p1 = gatherTap(chunk, 0);
            const uint8x8x3_t p0 = gatherTap(chunk, 1);
            const uint8x8x3_t q0 = gatherTap(chunk, 2);
            const uint8x8x3_t q1 = gatherTap(chunk, 3);
            Edge8 edges;
            if (!evaluate8(nw, p1, p0, q0, q1, edges))
            {
                continue;
            }
            scatterP0Q0(chunk,
                        blendPixels8(p0, edges.target_p, edges.w80),
                        blendPixels8(q0, edges.target_q, edges.w80));
            storeChunk(chunk_start, chunk);
        }
    }
#endif
    int target_p[3];
    int target_q[3];
    for (; edge_x + 1 <= m_width - 1; edge_x += 8)
    {
        uint8_t* p0 = line + (edge_x - 1) * m_bpp;
        uint8_t* q0 = line + edge_x * m_bpp;
        const int w80 = evaluateEdge(p0 - m_bpp, p0, q0, q0 + m_bpp, target_p, target_q);
        if (w80 == 0)
        {
            continue;
        }
        uint8_t new_p0[3];
        uint8_t new_q0[3];
        for (int c = 0; c < 3; c++)
        {
            new_p0[c] = blendTo(p0[c], target_p[c], w80);
            new_q0[c] = blendTo(q0[c], target_q[c], w80);
        }
        std::memcpy(p0, new_p0, 3);
        std::memcpy(q0, new_q0, 3);
    }
}

//===================================================================================
//===================================================================================
// y filter of all columns of the two edge rows (edge_row-1, edge_row) in place; each
// column reads only its own column of the four source rows.
void CpuDeblocker::filterRowsY(int edge_row)
{
    uint8_t* row_p1 = m_pixels + static_cast<size_t>(edge_row - 2) * m_stride;
    uint8_t* row_p0 = row_p1 + m_stride;
    uint8_t* row_q0 = row_p0 + m_stride;
    uint8_t* row_q1 = row_q0 + m_stride;
    int x = 0;
#if GS_CPU_DEBLOCK_NEON
    if (m_bpp == 3)
    {
        const NeonWeights nw = makeNeonWeights(m_weights);
        for (; x + 8 <= m_width; x += 8)
        {
            const uint8x8x3_t p1 = vld3_u8(row_p1 + x * 3);
            const uint8x8x3_t p0 = vld3_u8(row_p0 + x * 3);
            const uint8x8x3_t q0 = vld3_u8(row_q0 + x * 3);
            const uint8x8x3_t q1 = vld3_u8(row_q1 + x * 3);
            Edge8 e;
            if (!evaluate8(nw, p1, p0, q0, q1, e))
            {
                continue;
            }
            vst3_u8(row_p0 + x * 3, blendPixels8(p0, e.target_p, e.w80));
            vst3_u8(row_q0 + x * 3, blendPixels8(q0, e.target_q, e.w80));
        }
    }
#endif
    int t_p[3];
    int t_q[3];
    for (; x < m_width; x++)
    {
        uint8_t* p0 = row_p0 + x * m_bpp;
        uint8_t* q0 = row_q0 + x * m_bpp;
        const int w80 = evaluateEdge(row_p1 + x * m_bpp, p0, q0, row_q1 + x * m_bpp, t_p, t_q);
        if (w80 == 0)
        {
            continue;
        }
        for (int c = 0; c < 3; c++)
        {
            const uint8_t new_p = blendTo(p0[c], t_p[c], w80);
            q0[c] = blendTo(q0[c], t_q[c], w80);
            p0[c] = new_p;
        }
    }
}

//===================================================================================
//===================================================================================
// Finalizes the four rows around the horizontal edge at edge_row (rows edge_row-2 ..
// edge_row+1). Every filter decision reads source pixels, as in the shader:
// 1. pixels on both a vertical and this horizontal edge get the combined result (x filter
//    of their row, then the y filter blended from that x result); kept aside;
// 2. the y filter of all columns of the two edge rows, in place;
// 3. the kept combined pixels are written over step 2;
// 4. the outer two rows get the x filter in place.
void CpuDeblocker::filterHorizontalEdgeGroup(int edge_row)
{
    uint8_t* row_p1 = m_pixels + static_cast<size_t>(edge_row - 2) * m_stride;
    uint8_t* row_p0 = row_p1 + m_stride;
    uint8_t* row_q0 = row_p0 + m_stride;
    uint8_t* row_q1 = row_q0 + m_stride;
    size_t fixup_count = 0;

    int edge_x = 8;
#if GS_CPU_DEBLOCK_NEON
    if (m_bpp == 3)
    {
        const NeonWeights nw = makeNeonWeights(m_weights);
        for (; edge_x + 61 <= m_width - 1; edge_x += 64)
        {
            const size_t offset = static_cast<size_t>(edge_x - 2) * 3;
            Chunk64 c_p1;
            Chunk64 c_p0;
            Chunk64 c_q0;
            Chunk64 c_q1;
            loadChunk(row_p1 + offset, c_p1);
            loadChunk(row_p0 + offset, c_p0);
            loadChunk(row_q0 + offset, c_q0);
            loadChunk(row_q1 + offset, c_q1);
            // x filter of the p-row and q-row at the 8 vertical edges ("left" = column
            // edge_x - 1, "right" = column edge_x).
            const uint8x8x3_t pr_p1 = gatherTap(c_p0, 0);
            const uint8x8x3_t pr_p0 = gatherTap(c_p0, 1);
            const uint8x8x3_t pr_q0 = gatherTap(c_p0, 2);
            const uint8x8x3_t pr_q1 = gatherTap(c_p0, 3);
            const uint8x8x3_t qr_p1 = gatherTap(c_q0, 0);
            const uint8x8x3_t qr_p0 = gatherTap(c_q0, 1);
            const uint8x8x3_t qr_q0 = gatherTap(c_q0, 2);
            const uint8x8x3_t qr_q1 = gatherTap(c_q0, 3);
            uint8x8x3_t pr_left = pr_p0;
            uint8x8x3_t pr_right = pr_q0;
            uint8x8x3_t qr_left = qr_p0;
            uint8x8x3_t qr_right = qr_q0;
            Edge8 e;
            if (evaluate8(nw, pr_p1, pr_p0, pr_q0, pr_q1, e))
            {
                pr_left = blendPixels8(pr_p0, e.target_p, e.w80);
                pr_right = blendPixels8(pr_q0, e.target_q, e.w80);
            }
            if (evaluate8(nw, qr_p1, qr_p0, qr_q0, qr_q1, e))
            {
                qr_left = blendPixels8(qr_p0, e.target_p, e.w80);
                qr_right = blendPixels8(qr_q0, e.target_q, e.w80);
            }
            // y filter of the left and right columns from the source rows, blended from
            // the x results.
            uint8x8x3_t final_pr_left = pr_left;
            uint8x8x3_t final_qr_left = qr_left;
            uint8x8x3_t final_pr_right = pr_right;
            uint8x8x3_t final_qr_right = qr_right;
            if (evaluate8(nw, gatherTap(c_p1, 1), pr_p0, qr_p0, gatherTap(c_q1, 1), e))
            {
                final_pr_left = blendPixels8(pr_left, e.target_p, e.w80);
                final_qr_left = blendPixels8(qr_left, e.target_q, e.w80);
            }
            if (evaluate8(nw, gatherTap(c_p1, 2), pr_q0, qr_q0, gatherTap(c_q1, 2), e))
            {
                final_pr_right = blendPixels8(pr_right, e.target_p, e.w80);
                final_qr_right = blendPixels8(qr_right, e.target_q, e.w80);
            }
            uint8_t lanes[12][8];
            for (int c = 0; c < 3; c++)
            {
                vst1_u8(lanes[c], final_pr_left.val[c]);
                vst1_u8(lanes[3 + c], final_qr_left.val[c]);
                vst1_u8(lanes[6 + c], final_pr_right.val[c]);
                vst1_u8(lanes[9 + c], final_qr_right.val[c]);
            }
            for (int j = 0; j < 8; j++)
            {
                Fixup& left = m_fixups[fixup_count++];
                Fixup& right = m_fixups[fixup_count++];
                left.x = edge_x + 8 * j - 1;
                right.x = edge_x + 8 * j;
                for (int c = 0; c < 3; c++)
                {
                    left.p[c] = lanes[c][j];
                    left.q[c] = lanes[3 + c][j];
                    right.p[c] = lanes[6 + c][j];
                    right.q[c] = lanes[9 + c][j];
                }
            }
        }
    }
#endif
    int t_p[3];
    int t_q[3];
    for (; edge_x + 1 <= m_width - 1; edge_x += 8)
    {
        // x filter of the p-row and the q-row at this vertical edge.
        uint8_t x_res[2][2][3];  // [row p/q][column left/right][channel]
        uint8_t* rows[2] = {row_p0, row_q0};
        for (int r = 0; r < 2; r++)
        {
            uint8_t* a = rows[r] + (edge_x - 1) * m_bpp;
            uint8_t* b = rows[r] + edge_x * m_bpp;
            std::memcpy(x_res[r][0], a, 3);
            std::memcpy(x_res[r][1], b, 3);
            const int w80 = evaluateEdge(a - m_bpp, a, b, b + m_bpp, t_p, t_q);
            if (w80 > 0)
            {
                for (int c = 0; c < 3; c++)
                {
                    x_res[r][0][c] = blendTo(a[c], t_p[c], w80);
                    x_res[r][1][c] = blendTo(b[c], t_q[c], w80);
                }
            }
        }
        // y filter of each of the two columns from the source rows, from the x results.
        for (int side = 0; side < 2; side++)
        {
            const int x = edge_x - 1 + side;
            Fixup& fixup = m_fixups[fixup_count++];
            fixup.x = x;
            std::memcpy(fixup.p, x_res[0][side], 3);
            std::memcpy(fixup.q, x_res[1][side], 3);
            const int w80 = evaluateEdge(row_p1 + x * m_bpp, row_p0 + x * m_bpp, row_q0 + x * m_bpp,
                                         row_q1 + x * m_bpp, t_p, t_q);
            if (w80 > 0)
            {
                for (int c = 0; c < 3; c++)
                {
                    fixup.p[c] = blendTo(x_res[0][side][c], t_p[c], w80);
                    fixup.q[c] = blendTo(x_res[1][side][c], t_q[c], w80);
                }
            }
        }
    }

    filterRowsY(edge_row);

    for (size_t i = 0; i < fixup_count; i++)
    {
        const Fixup& fixup = m_fixups[i];
        std::memcpy(row_p0 + fixup.x * m_bpp, fixup.p, 3);
        std::memcpy(row_q0 + fixup.x * m_bpp, fixup.q, 3);
    }

    filterRowX(edge_row - 2);
    filterRowX(edge_row + 1);
}

namespace
{

//===================================================================================
//===================================================================================
// 64x64 signed noise table, uniform in [-128, 127] (value / 256 = noise in [-0.5, 0.5)),
// from a fixed LCG so every frame and platform uses the same table.
struct NoiseTable
{
    int8_t values[64][64];

    NoiseTable()
    {
        uint32_t state = 0x2545f491u;
        for (auto& row : values)
        {
            for (int8_t& value : row)
            {
                state = state * 1664525u + 1013904223u;
                value = static_cast<int8_t>(static_cast<int>(state >> 24) - 128);
            }
        }
    }
};

const NoiseTable g_noise;

//===================================================================================
//===================================================================================
// Dither offset in LSB from noise (-128..127), flat-area weight (Q7) and amplitude (Q4),
// with the NEON path's rounding (vrshr 4, then vqrdmulh).
inline int ditherOffset(int noise, int flat, int amplitude)
{
    const int weighted = (noise * flat + 8) >> 4;
    return (2 * weighted * amplitude + 32768) >> 16;
}

//===================================================================================
//===================================================================================
// Flat-area weight 1 - smoothstep (Q7, 0..128) of an integer luma gradient.
inline int flatWeight(int gradient, int e0, int range, int slope)
{
    const int d = std::min(std::max(gradient - e0, 0), range);
    const int t = std::min((d * slope + 128) >> 8, 128);
    const int t2 = (t * t + 64) >> 7;
    const int t3 = (t2 * t + 64) >> 7;
    return 128 - (3 * t2 - 2 * t3);
}

} // namespace

//===================================================================================
//===================================================================================
// Starts dithering a frame: thresholds in integer luma units (see CpuDitherer).
void CpuDitherer::begin(uint8_t* pixels,
                        int width,
                        int height,
                        int stride,
                        int bytes_per_pixel,
                        const gs::render::VideoPostprocessingParams& params)
{
    m_pixels = pixels;
    m_width = width;
    m_height = height;
    m_stride = stride;
    m_bpp = bytes_per_pixel;
    m_next_row = 0;
    m_luma_row = -1;
    // Shader: flat_area = 1 - smoothstep(threshold * 0.5, threshold, gradient).
    const float threshold = params.dithering_flat_threshold / kLumaToUnit;
    m_e0 = static_cast<int>(std::lround(threshold * 0.5f));
    m_range = std::max(1, static_cast<int>(std::lround(threshold * 0.5f)));
    m_slope = static_cast<int>(std::lround(128.0f * 256.0f / static_cast<float>(m_range)));
    m_amplitude = static_cast<int>(std::lround(params.dithering_strength * 255.0f * 16.0f));
    m_luma.assign(static_cast<size_t>(width) + 8, 0);
    m_luma_below.assign(static_cast<size_t>(width) + 8, 0);
}

//===================================================================================
//===================================================================================
// Integer lumas of one row, plus copies of the last pixel's luma after it.
void CpuDitherer::computeLuma(int row, uint16_t* out) const
{
    const uint8_t* line = m_pixels + static_cast<size_t>(row) * m_stride;
    int x = 0;
#if GS_CPU_DEBLOCK_NEON
    if (m_bpp == 3)
    {
        for (; x + 8 <= m_width; x += 8)
        {
            vst1q_u16(out + x, luma8(vld3_u8(line + x * 3)));
        }
    }
#endif
    for (; x < m_width; x++)
    {
        out[x] = static_cast<uint16_t>(lumaOf(line + x * m_bpp));
    }
    for (int i = m_width; i < m_width + 8; i++)
    {
        out[i] = out[m_width - 1];
    }
}

//===================================================================================
//===================================================================================
// Dithers one row in place from its lumas and the lumas of the row below.
void CpuDitherer::ditherRow(int row, const uint16_t* luma, const uint16_t* luma_below)
{
    uint8_t* line = m_pixels + static_cast<size_t>(row) * m_stride;
    const int8_t* noise_row = g_noise.values[row & 63];
    int x = 0;
#if GS_CPU_DEBLOCK_NEON
    if (m_bpp == 3)
    {
        const NoiseRow noise_table = loadNoiseRow(noise_row);
        const uint16x8_t e0 = vdupq_n_u16(static_cast<uint16_t>(m_e0));
        const uint16x8_t range = vdupq_n_u16(static_cast<uint16_t>(m_range));
        const uint16x8_t slope = vdupq_n_u16(static_cast<uint16_t>(m_slope));
        const uint16x8_t t_max = vdupq_n_u16(128);
        const int16x8_t amplitude = vdupq_n_s16(static_cast<int16_t>(m_amplitude));
        static const uint8_t kLaneOffsets[8] = {0, 1, 2, 3, 4, 5, 6, 7};
        const uint8x8_t lane_offsets = vld1_u8(kLaneOffsets);
        for (; x + 8 <= m_width; x += 8)
        {
            const uint16x8_t l = vld1q_u16(luma + x);
            const uint16x8_t l_right = vld1q_u16(luma + x + 1);
            const uint16x8_t l_below = vld1q_u16(luma_below + x);
            const uint16x8_t gradient = vmaxq_u16(vabdq_u16(l_right, l), vabdq_u16(l_below, l));
            const uint16x8_t d = vminq_u16(vqsubq_u16(gradient, e0), range);
            const uint16x8_t t = vminq_u16(vrshrq_n_u16(vmulq_u16(d, slope), 8), t_max);
            const uint16x8_t t2 = vrshrq_n_u16(vmulq_u16(t, t), 7);
            const uint16x8_t t3 = vrshrq_n_u16(vmulq_u16(t2, t), 7);
            const uint16x8_t smooth = vsubq_u16(vmulq_n_u16(t2, 3), vshlq_n_u16(t3, 1));
            const int16x8_t flat = vreinterpretq_s16_u16(vsubq_u16(t_max, smooth));
            // Noise column (x + lane + (luma >> 9) * 13) & 63.
            const uint8x8_t luma_part = vmul_u8(vmovn_u16(vshrq_n_u16(l, 9)), vdup_n_u8(13));
            const uint8x8_t column = vand_u8(vadd_u8(vadd_u8(vdup_n_u8(static_cast<uint8_t>(x)), lane_offsets), luma_part),
                                             vdup_n_u8(63));
            const int16x8_t noise = vmovl_s8(lookupNoise(noise_table, column));
            const int16x8_t weighted = vrshrq_n_s16(vmulq_s16(noise, flat), 4);
            const int16x8_t offset = vqrdmulhq_s16(weighted, amplitude);
            uint8x8x3_t rgb = vld3_u8(line + x * 3);
            for (int c = 0; c < 3; c++)
            {
                const int16x8_t value = vaddq_s16(vreinterpretq_s16_u16(vmovl_u8(rgb.val[c])), offset);
                rgb.val[c] = vqmovun_s16(value);
            }
            vst3_u8(line + x * 3, rgb);
        }
    }
#endif
    for (; x < m_width; x++)
    {
        const int l = luma[x];
        const int gradient = std::max(std::abs(luma[x + 1] - l), std::abs(luma_below[x] - l));
        const int flat = flatWeight(gradient, m_e0, m_range, m_slope);
        const int column = (x + ((l >> 9) * 13 & 255)) & 63;
        const int offset = ditherOffset(noise_row[column], flat, m_amplitude);
        uint8_t* p = line + x * m_bpp;
        for (int c = 0; c < 3; c++)
        {
            p[c] = static_cast<uint8_t>(std::clamp(p[c] + offset, 0, 255));
        }
    }
}

//===================================================================================
//===================================================================================
// Dithers rows in order; a row waits for the row below unless it is the last row.
void CpuDitherer::process(int rows_final)
{
    rows_final = std::min(rows_final, m_height);
    const int limit = rows_final == m_height ? m_height : rows_final - 1;
    while (m_next_row < limit)
    {
        const int row = m_next_row;
        if (m_luma_row != row)
        {
            computeLuma(row, m_luma.data());
        }
        const bool has_below = row + 1 < m_height;
        if (has_below)
        {
            computeLuma(row + 1, m_luma_below.data());
        }
        ditherRow(row, m_luma.data(), has_below ? m_luma_below.data() : m_luma.data());
        // The row below was measured before it is dithered; reuse its lumas next time.
        std::swap(m_luma, m_luma_below);
        m_luma_row = has_below ? row + 1 : -1;
        m_next_row = row + 1;
    }
}

//===================================================================================
//===================================================================================
// Stops both threads.
CpuPostprocessThreads::~CpuPostprocessThreads()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_exit = true;
    }
    m_cv.notify_all();
    if (m_deblock_thread.joinable())
    {
        m_deblock_thread.join();
    }
    if (m_dither_thread.joinable())
    {
        m_dither_thread.join();
    }
}

//===================================================================================
//===================================================================================
// Starts a frame; the threads are created with the first frame.
void CpuPostprocessThreads::begin(uint8_t* pixels,
                                  int width,
                                  int height,
                                  int stride,
                                  int bytes_per_pixel,
                                  const gs::render::VideoPostprocessingParams& params,
                                  std::function<void(int)> rows_final)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_rows_final = std::move(rows_final);
        if (!m_deblock_thread.joinable())
        {
            m_deblock_thread = std::thread(&CpuPostprocessThreads::deblockThreadProc, this);
            m_dither_thread = std::thread(&CpuPostprocessThreads::ditherThreadProc, this);
        }
        m_deblock_enabled = params.deblocking_strength > 0.0f && height > 0;
        m_dither_enabled = params.dithering_strength > 0.0f && height > 0;
        if (m_deblock_enabled)
        {
            m_deblocker.begin(pixels, width, height, stride, bytes_per_pixel, params);
        }
        if (m_dither_enabled)
        {
            m_ditherer.begin(pixels, width, height, stride, bytes_per_pixel, params);
        }
        m_height = height;
        m_rows_decoded = 0;
        m_deblock_input = 0;
        m_rows_deblocked = 0;
        m_rows_dithered = 0;
        m_cancel = false;
        m_deblock_active = m_deblock_enabled;
        m_dither_active = m_dither_enabled;
    }
    m_cv.notify_all();
}

//===================================================================================
//===================================================================================
// Rows the dither stage may read: the deblocked rows, or the decoded rows without deblocking.
int CpuPostprocessThreads::ditherSourceRowsLocked() const
{
    return m_deblock_enabled ? m_rows_deblocked : m_rows_decoded;
}

//===================================================================================
//===================================================================================
// Publishes decoder progress.
void CpuPostprocessThreads::rowsDecoded(int rows)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (rows <= m_rows_decoded)
        {
            return;
        }
        m_rows_decoded = rows;
    }
    m_cv.notify_all();
}

//===================================================================================
//===================================================================================
// Publishes the last rows and waits until both stages are done.
void CpuPostprocessThreads::finish()
{
    std::unique_lock<std::mutex> lock(m_mutex);
    m_rows_decoded = m_height;
    m_cv.notify_all();
    m_cv.wait(lock, [this] { return !m_deblock_active && !m_dither_active; });
}

//===================================================================================
//===================================================================================
// Abandons the frame and waits until both threads have stopped working on it.
void CpuPostprocessThreads::cancel()
{
    std::unique_lock<std::mutex> lock(m_mutex);
    if (!m_deblock_active && !m_dither_active)
    {
        return;
    }
    m_cancel = true;
    m_cv.notify_all();
    m_cv.wait(lock, [this] { return !m_deblock_active && !m_dither_active; });
    m_cancel = false;
}

//===================================================================================
//===================================================================================
// Deblocks decoded rows and publishes the finalized ones. Finalized rows can stay behind the
// decoded rows (the rows around a horizontal edge wait for the rows below it), so the thread
// waits for new decoded rows, not for finalized rows to catch up.
void CpuPostprocessThreads::deblockThreadProc()
{
    std::unique_lock<std::mutex> lock(m_mutex);
    while (true)
    {
        m_cv.wait(lock, [this]
        {
            return m_exit || (m_deblock_active && (m_cancel || m_rows_decoded > m_deblock_input));
        });
        if (m_exit)
        {
            return;
        }
        if (m_cancel)
        {
            m_deblock_active = false;
            m_cv.notify_all();
            continue;
        }
        const int target = m_rows_decoded;
        lock.unlock();
        m_deblocker.process(target);
        const int finalized = m_deblocker.finalizedRows();
        // m_dither_enabled only changes in begin(), which waits for this stage to be idle.
        if (!m_dither_enabled && m_rows_final)
        {
            m_rows_final(finalized);
        }
        lock.lock();
        m_deblock_input = target;
        m_rows_deblocked = finalized;
        if (finalized >= m_height)
        {
            m_deblock_active = false;
        }
        m_cv.notify_all();
    }
}

//===================================================================================
//===================================================================================
// Dithers final rows one row behind them.
void CpuPostprocessThreads::ditherThreadProc()
{
    std::unique_lock<std::mutex> lock(m_mutex);
    while (true)
    {
        m_cv.wait(lock, [this]
        {
            if (m_exit || (m_dither_active && m_cancel))
            {
                return true;
            }
            if (!m_dither_active)
            {
                return false;
            }
            const int source = ditherSourceRowsLocked();
            const int limit = source == m_height ? m_height : source - 1;
            return limit > m_rows_dithered;
        });
        if (m_exit)
        {
            return;
        }
        if (m_cancel)
        {
            m_dither_active = false;
            m_cv.notify_all();
            continue;
        }
        const int source = ditherSourceRowsLocked();
        lock.unlock();
        m_ditherer.process(source);
        if (m_rows_final)
        {
            m_rows_final(source == m_height ? m_height : source - 1);
        }
        lock.lock();
        m_rows_dithered = source == m_height ? m_height : source - 1;
        if (m_rows_dithered >= m_height)
        {
            m_dither_active = false;
        }
        m_cv.notify_all();
    }
}

}
