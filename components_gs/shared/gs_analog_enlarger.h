#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace gs::analog
{

//===================================================================================
//===================================================================================
// The same luma adjustment for native High pixels and for the rows produced by the 2x scaler.
class PictureSharpness
{
public:
    void prepare(float gain, float noise, float contrast);

    template <int Channels>
    void apply(const uint8_t* above, const uint8_t* middle, const uint8_t* below, const uint8_t* row, uint8_t* out, int width) const;

private:
    std::array<uint8_t, 256> m_change = {};
    bool m_soften = false;
};

//===================================================================================
//===================================================================================
// Enlarges a picture to twice its width and height, applying optional sharpness as each enlarged row is emitted.
//
// The display controller of the Radxa ZERO 3 enlarges the result to the size of the screen, which looks like the shader at
// full size. The shader needs several refreshes for a picture there, and with it the GPU has to draw every one.
//
// The rows can come while the picture is still arriving. So there is almost nothing left to do when it is
// complete.
//
// The way along the edges follows Snapdragon Game Super Resolution 1
// (https://github.com/SnapdragonGameStudios/snapdragon-gsr),
// Copyright (c) 2025, Qualcomm Innovation Center, Inc. All rights reserved.
// SPDX-License-Identifier: BSD-3-Clause, see THIRD_PARTY_LICENSES.md.
class PictureEnlarger
{
public:
    struct Detail
    {
        // Enlarge along the edges instead of evenly.
        bool follow_edges = false;
        // Noise of the brightness of a picture that goes from 0 to 1.
        float noise = 0.0f;
        // Contrast that the picture already got: its noise and its edges are larger by it.
        float contrast = 1.0f;
    };

    // Whether this processor is fast enough to do it for every picture of a camera.
#if defined(__aarch64__) || (defined(__arm__) && defined(__ARM_NEON))
    static constexpr bool kFast = true;
#else
    static constexpr bool kFast = false;
#endif

    // Starts a picture. "out" is for 2 * width x 2 * height RGB pixels without gaps between the rows.
    // The optional filter must stay valid through the last add(). Null bypasses all output luma work.
    void begin(int width, int height, const Detail& detail, uint8_t* out, const PictureSharpness* filter = nullptr);
    // Takes the next rows, RGB without gaps. Returns how many rows of "out" are finished: all after the
    // last one, before that the three source rows around each are needed.
    int add(const uint8_t* rgb, int rows);

    // Numbers for the work on the pixels. Brightness is in 1/64 of a step of the picture here.
    struct Numbers
    {
        // Contrast between neighbours from half of which on they are an edge.
        float limit = 0.0f;
        bool follow_edges = false;
        // Most that an edge may change a pixel.
        float most = 0.0f;
        // Least sum of the differences to the mean that counts.
        float least_spread = 0.0f;
    };

    // Four source rows for the pixels between the middle two, from one place before the first pixel on. They go
    // on with the first and last pixel to both sides, so whole vectors can be read.
    struct Rows
    {
        std::array<const int16_t*, 4> brightness;
        std::array<std::array<const uint8_t*, 3>, 2> colours;
    };

    // Pixels in a quarter of the way from the middle of a source pixel to the next one, and their weights:
    // the first index is the pixel, going right and then down, the second the source pixel. The order of these is
    // the four nearest, right and down, two above, two left, two right, two below.
    static constexpr size_t kNear = 12;
    static constexpr std::array<std::array<int, 2>, kNear> kPlaces = {{
        {0, 0}, {1, 0}, {0, 1}, {1, 1}, {0, -1}, {1, -1}, {-1, 0}, {-1, 1}, {2, 0}, {2, 1}, {0, 2}, {1, 2},
    }};
    // Square of the distance between a new pixel and a source pixel.
    static constexpr float square(size_t pixel, size_t place)
    {
        const float x = ((pixel & 1) != 0 ? 0.75f : 0.25f) - static_cast<float>(kPlaces[place][0]);
        const float y = ((pixel & 2) != 0 ? 0.75f : 0.25f) - static_cast<float>(kPlaces[place][1]);
        return x * x + y * y;
    }
    // The weights along an edge can be negative. In rare places all of them add up to almost nothing, and what is
    // divided by them would jump from white to black: so their sum counts as this at least. It is some 60 mostly.
    static constexpr float kLeastWeight = 4.0f;

private:
    // Places before the first and after the last pixel of a row in the memory.
    static constexpr size_t kBefore = 2;
    static constexpr size_t kAfter = 18;

    void keepRow(const uint8_t* rgb);
    void drawBelow(int row);
    void emitFiltered(int row);

    int m_width = 0;
    int m_height = 0;
    Numbers m_numbers;
    uint8_t* m_out = nullptr;
    int m_rows = 0;
    // The last four source rows: brightness and colours.
    std::array<std::vector<int16_t>, 4> m_brightness;
    std::array<std::array<std::vector<uint8_t>, 3>, 4> m_colours;
    // Unfiltered output needs just one pair. Sharpness also keeps the previous pair for vertical neighbours.
    const PictureSharpness* m_filter = nullptr;
    std::array<std::vector<uint8_t>, 4> m_new;
    std::array<std::vector<uint8_t>, 4> m_luma;
};

} // namespace gs::analog
