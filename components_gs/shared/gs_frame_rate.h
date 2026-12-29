#pragma once

#include <cstdint>

namespace gs
{

//===================================================================================
//===================================================================================
// Frames per second as a fraction, because NTSC has 60000 / 1001 of them: with 60 an hour of it would be 3.6 seconds
// shorter in a file. A rate of 0 is unknown.
struct FrameRate
{
    uint32_t rate = 0;
    uint32_t scale = 1;

    constexpr FrameRate() = default;
    // Whole numbers need no fraction.
    constexpr FrameRate(int frames) : rate(static_cast<uint32_t>(frames)) {}
    constexpr FrameRate(uint32_t rate_value, uint32_t scale_value) : rate(rate_value), scale(scale_value) {}

    constexpr bool known() const { return rate != 0 && scale != 0; }
    constexpr double perSecond() const { return static_cast<double>(rate) / scale; }
    constexpr int rounded() const { return static_cast<int>((rate + scale / 2) / scale); }

    constexpr bool operator==(const FrameRate& other) const { return rate == other.rate && scale == other.scale; }
    constexpr bool operator!=(const FrameRate& other) const { return !(*this == other); }
};

constexpr FrameRate kPalFields{50};
constexpr FrameRate kNtscFields{60000, 1001};

}
