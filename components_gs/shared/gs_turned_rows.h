#pragma once

#include <cstddef>
#include <cstdint>

#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace gs
{

//===================================================================================
//===================================================================================
// Copies a row of RGB pixels with the last pixel first. With the rows in reverse order too, a picture is turned by
// 180 degrees. The target is written from its start to its end and never read: it may be memory of the display, which
// collects writes in a row and is very slow to read.
inline void copyTurnedRow(const uint8_t* from, uint8_t* to, size_t pixels)
{
    const uint8_t* end = from + 3 * pixels;
#if defined(__aarch64__) || defined(__ARM_NEON)
    for (; pixels >= 16; pixels -= 16, to += 48)
    {
        end -= 48;
        uint8x16x3_t part = vld3q_u8(end);
        for (uint8x16_t& colour : part.val)
        {
            const uint8x16_t swapped = vrev64q_u8(colour);
            colour = vextq_u8(swapped, swapped, 8);
        }
        vst3q_u8(to, part);
    }
#endif
    for (; pixels > 0; pixels--, to += 3)
    {
        end -= 3;
        to[0] = end[0];
        to[1] = end[1];
        to[2] = end[2];
    }
}

} // namespace gs
