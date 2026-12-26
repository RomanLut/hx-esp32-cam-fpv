#pragma once

// 64 bit ARM has vector instructions that 32 bit ARM lacks. Here they are made of those it has, with the same names, so
// that gs_analog_neon.h needs no second version for a 32 bit Raspberry Pi OS. The results are the same, but for the last
// bit of a sum of products of floats: these round the product as well.

#if defined(__arm__) && defined(__ARM_NEON)

#include <arm_neon.h>

#include <cstdint>

// A multiplication with a single place of a vector exists only without the fused rounding, and to copy that place into a
// vector first would take a register and an instruction more.
#define vfmaq_f32(sum, a, b) vmlaq_f32(sum, a, b)
#define vfmsq_f32(sum, a, b) vmlsq_f32(sum, a, b)
#define vfmaq_n_f32(sum, a, b) vmlaq_n_f32(sum, a, b)
#define vfmsq_n_f32(sum, a, b) vmlsq_n_f32(sum, a, b)
#define vfmaq_laneq_f32(sum, a, b, place) vmlaq_lane_f32(sum, a, (place) < 2 ? vget_low_f32(b) : vget_high_f32(b), (place) & 1)
#define vqrdmulhq_laneq_s16(a, b, place) vqrdmulhq_lane_s16(a, (place) < 4 ? vget_low_s16(b) : vget_high_s16(b), (place) & 3)
#define vcltzq_f32(x) vcltq_f32(x, vdupq_n_f32(0.0f))

// Every second place of two vectors, and the places of two vectors side by side.
#define vuzp1q_u32(a, b) vuzpq_u32(a, b).val[0]
#define vuzp2q_u32(a, b) vuzpq_u32(a, b).val[1]
#define vuzp1q_s16(a, b) vuzpq_s16(a, b).val[0]
#define vuzp2q_s16(a, b) vuzpq_s16(a, b).val[1]
#define vuzp1q_u16(a, b) vuzpq_u16(a, b).val[0]
#define vuzp2q_u16(a, b) vuzpq_u16(a, b).val[1]
#define vzip1q_s16(a, b) vzipq_s16(a, b).val[0]
#define vzip2q_s16(a, b) vzipq_s16(a, b).val[1]

// From the upper half of a vector, and into it.
#define vmovl_high_s16(x) vmovl_s16(vget_high_s16(x))
#define vmovl_high_u16(x) vmovl_u16(vget_high_u16(x))
#define vaddl_high_s16(a, b) vaddl_s16(vget_high_s16(a), vget_high_s16(b))
#define vaddw_high_s16(a, b) vaddw_s16(a, vget_high_s16(b))
#define vsubw_high_s16(a, b) vsubw_s16(a, vget_high_s16(b))
#define vsubl_high_u8(a, b) vsubl_u8(vget_high_u8(a), vget_high_u8(b))
#define vmull_high_u8(a, b) vmull_u8(vget_high_u8(a), vget_high_u8(b))
#define vmull_high_s16(a, b) vmull_s16(vget_high_s16(a), vget_high_s16(b))
#define vmull_high_u16(a, b) vmull_u16(vget_high_u16(a), vget_high_u16(b))
#define vmlal_high_u8(sum, a, b) vmlal_u8(sum, vget_high_u8(a), vget_high_u8(b))
#define vmlal_high_s16(sum, a, b) vmlal_s16(sum, vget_high_s16(a), vget_high_s16(b))
#define vmlal_high_u16(sum, a, b) vmlal_u16(sum, vget_high_u16(a), vget_high_u16(b))
#define vshll_high_n_u8(x, shift) vshll_n_u8(vget_high_u8(x), shift)
#define vshll_high_n_s16(x, shift) vshll_n_s16(vget_high_s16(x), shift)
#define vshll_high_n_u16(x, shift) vshll_n_u16(vget_high_u16(x), shift)
#define vmovn_high_s32(low, high) vcombine_s16(low, vmovn_s32(high))
#define vshrn_high_n_s32(low, high, shift) vcombine_s16(low, vshrn_n_s32(high, shift))
#define vrshrn_high_n_u16(low, high, shift) vcombine_u8(low, vrshrn_n_u16(high, shift))
#define vrshrn_high_n_u32(low, high, shift) vcombine_u16(low, vrshrn_n_u32(high, shift))
#define vqrshrun_high_n_s16(low, high, shift) vcombine_u8(low, vqrshrun_n_s16(high, shift))

// Newer compilers may bring functions with these names, so they are in a namespace.
namespace gs::neon32
{

#ifndef vld1q_s8_x2
//===================================================================================
//===================================================================================
// Reads the 32 bytes of a table.
inline int8x16x2_t vld1q_s8_x2(const int8_t* from)
{
    return {{vld1q_s8(from), vld1q_s8(from + 16)}};
}
#endif

//===================================================================================
//===================================================================================
// Looks up places in a table of 32 bytes. A place outside of it gives 0.
inline int8x8_t vqtbl2_s8(const int8x16x2_t& table, uint8x8_t place)
{
    const int8x8x4_t parts = {{vget_low_s8(table.val[0]), vget_high_s8(table.val[0]), vget_low_s8(table.val[1]), vget_high_s8(table.val[1])}};
    return vtbl4_s8(parts, vreinterpret_s8_u8(place));
}

//===================================================================================
//===================================================================================
// Looks up places in a table of 16 bytes. A place outside of it gives 0.
inline uint8x8_t vqtbl1_u8(uint8x16_t table, uint8x8_t place)
{
    const uint8x8x2_t parts = {{vget_low_u8(table), vget_high_u8(table)}};
    return vtbl2_u8(parts, place);
}

//===================================================================================
//===================================================================================
// The same for sixteen places.
inline uint8x16_t vqtbl1q_u8(uint8x16_t table, uint8x16_t place)
{
    const uint8x8x2_t parts = {{vget_low_u8(table), vget_high_u8(table)}};
    return vcombine_u8(vtbl2_u8(parts, vget_low_u8(place)), vtbl2_u8(parts, vget_high_u8(place)));
}

//===================================================================================
//===================================================================================
// The same for sixteen places in a table of 32 bytes.
inline uint8x16_t vqtbl2q_u8(const uint8x16x2_t& table, uint8x16_t place)
{
    const uint8x8x4_t parts = {{vget_low_u8(table.val[0]), vget_high_u8(table.val[0]), vget_low_u8(table.val[1]), vget_high_u8(table.val[1])}};
    return vcombine_u8(vtbl4_u8(parts, vget_low_u8(place)), vtbl4_u8(parts, vget_high_u8(place)));
}

//===================================================================================
//===================================================================================
// Sums of the pairs in the first vector, then of those in the second.
inline int32x4_t vpaddq_s32(int32x4_t a, int32x4_t b)
{
    return vcombine_s32(vpadd_s32(vget_low_s32(a), vget_high_s32(a)), vpadd_s32(vget_low_s32(b), vget_high_s32(b)));
}

//===================================================================================
//===================================================================================
// The largest number of a vector.
inline int16_t vmaxvq_s16(int16x8_t x)
{
    int16x4_t most = vmax_s16(vget_low_s16(x), vget_high_s16(x));
    most = vpmax_s16(most, most);
    return vget_lane_s16(vpmax_s16(most, most), 0);
}

} // namespace gs::neon32

#endif
