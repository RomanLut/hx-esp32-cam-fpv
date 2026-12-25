#include "gs_analog_enlarger.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "gs_analog_neon.h"

namespace gs::analog
{
namespace
{

//===================================================================================
//===================================================================================
// Computes the four new pixels between each source pixel and the next one, for "count" source pixels, into two
// rows. See adjustedPicture() in gs_video_shader_renderer.cpp: this is the same for a picture of twice the size.
[[maybe_unused]] void enlargeRow(const PictureEnlarger::Rows& rows, const PictureEnlarger::Numbers& numbers,
                                 std::array<uint8_t*, 2> out, size_t count)
{
    constexpr size_t kNear = PictureEnlarger::kNear;
    for (size_t x = 0; x < count; x++)
    {
        std::array<float, kNear> value;
        for (size_t n = 0; n < kNear; n++)
        {
            const auto [right, down] = PictureEnlarger::kPlaces[n];
            value[n] = rows.brightness[static_cast<size_t>(down + 1)][static_cast<ptrdiff_t>(x) + right];
        }
        const float lowest = std::min({value[0], value[1], value[2], value[3]});
        const float highest = std::max({value[0], value[1], value[2], value[3]});
        const float mean = 0.25f * (value[0] + value[1] + value[2] + value[3]);
        const float edge = numbers.follow_edges ? std::clamp((highest - lowest) / numbers.limit - 0.5f, 0.0f, 1.0f) : 0.0f;
        const bool plain = edge == 0.0f && !numbers.sharpen;
        float spread = 0.0f;
        for (float& v : value)
        {
            v -= mean;
            spread += std::fabs(v);
        }
        const float inv_spread = 2.181818f / std::max(spread, numbers.least_spread);
        for (size_t pixel = 0; pixel < 4; pixel++)
        {
            const size_t right = pixel & 1;
            const size_t down = pixel >> 1;
            const std::array<int, 2> across = {right != 0 ? 1 : 3, right != 0 ? 3 : 1};
            const std::array<int, 2> along = {down != 0 ? 1 : 3, down != 0 ? 3 : 1};
            float change = 0.0f;
            if (!plain)
            {
                float weights = 0.0f;
                float sum = 0.0f;
                float even = 0.0f;
                for (size_t n = 0; n < kNear; n++)
                {
                    const float place = 0.55f * PictureEnlarger::square(pixel, n) + std::min(std::fabs(value[n]) * inv_spread, 1.0f);
                    const float far = place - 4.0f;
                    const float weight = (place - 1.0f) * far * far * far;
                    weights += weight;
                    sum += weight * value[n];
                    even += PictureEnlarger::evenShare(PictureEnlarger::square(pixel, n)) * value[n];
                }
                const float between = (static_cast<float>(along[0]) * (static_cast<float>(across[0]) * value[0] + static_cast<float>(across[1]) * value[1]) +
                                       static_cast<float>(along[1]) * (static_cast<float>(across[0]) * value[2] + static_cast<float>(across[1]) * value[3])) / 16.0f;
                const float sharp = std::clamp(2.0f * sum / std::max(weights, PictureEnlarger::kLeastWeight), lowest - mean, highest - mean);
                change = edge * std::clamp(sharp - between, -numbers.most, numbers.most);
                if (numbers.sharpen)
                {
                    float detail = between + change - even;
                    if (numbers.sharpness > 0.0f)
                    {
                        detail *= detail * detail / (detail * detail + numbers.doubtful);
                    }
                    change += numbers.sharpness * detail;
                }
            }
            for (size_t c = 0; c < 3; c++)
            {
                const uint8_t* above = rows.colours[0][c] + x;
                const uint8_t* below = rows.colours[1][c] + x;
                const int colour = along[0] * (across[0] * above[0] + across[1] * above[1]) + along[1] * (across[0] * below[0] + across[1] * below[1]);
                out[down][3 * (2 * x + right) + c] = static_cast<uint8_t>(std::clamp((static_cast<float>(colour) + 0.25f * change) / 16.0f + 0.5f, 0.0f, 255.0f));
            }
        }
    }
}

} // namespace

//===================================================================================
//===================================================================================
// Computes the numbers that are the same for the whole picture. The constants are those of the shader, for a
// picture from 0 to 1.
void PictureEnlarger::begin(int width, int height, const Detail& detail, uint8_t* out)
{
    const float unit = 64.0f * 255.0f * detail.contrast;
    m_width = width;
    m_height = height;
    m_out = out;
    m_rows = 0;
    m_numbers.follow_edges = detail.follow_edges;
    m_numbers.limit = unit * (0.03f + 2.0f * detail.noise);
    m_numbers.most = unit * 0.09f;
    m_numbers.least_spread = unit * 0.024f;
    m_numbers.sharpness = detail.sharpness;
    m_numbers.sharpen = detail.sharpness != 0.0f;
    m_numbers.doubtful = unit * unit * (2.25f * detail.noise * detail.noise + 0.0001f);
    const size_t places = kBefore + static_cast<size_t>(width) + kAfter;
    for (size_t n = 0; n < m_brightness.size(); n++)
    {
        m_brightness[n].resize(places);
        for (std::vector<uint8_t>& colour : m_colours[n])
        {
            colour.resize(places);
        }
    }
    for (std::vector<uint8_t>& row : m_new)
    {
        row.resize(6 * places);
    }
}

//===================================================================================
//===================================================================================
// Draws what the new rows make possible: the pixels between two source rows need the row below them too.
int PictureEnlarger::add(const uint8_t* rgb, int rows)
{
    rows = std::min(rows, m_height - m_rows);
    for (int n = 0; n < rows; n++)
    {
        keepRow(rgb + static_cast<size_t>(3 * n) * static_cast<size_t>(m_width));
        m_rows++;
        if (m_rows == 2)
        {
            drawBelow(-1);
        }
        if (m_rows > 2)
        {
            drawBelow(m_rows - 3);
        }
    }
    if (m_rows < m_height)
    {
        return std::max(2 * m_rows - 3, 0);
    }
    if (rows > 0)
    {
        drawBelow(m_height - 2);
        drawBelow(m_height - 1);
    }
    return 2 * m_height;
}

//===================================================================================
//===================================================================================
// Splits a row into its colours, computes its brightness and goes on with its ends to both sides.
void PictureEnlarger::keepRow(const uint8_t* rgb)
{
    const size_t slot = static_cast<size_t>(m_rows) % m_brightness.size();
    const size_t width = static_cast<size_t>(m_width);
    int16_t* brightness = m_brightness[slot].data() + kBefore;
    const std::array<uint8_t*, 3> colours = {m_colours[slot][0].data() + kBefore, m_colours[slot][1].data() + kBefore,
                                             m_colours[slot][2].data() + kBefore};
    size_t x = 0;
#if GS_ANALOG_NEON
    x = neon::splitRow(rgb, colours, brightness, width);
#endif
    for (; x < width; x++)
    {
        const int r = colours[0][x] = rgb[3 * x];
        const int g = colours[1][x] = rgb[3 * x + 1];
        const int b = colours[2][x] = rgb[3 * x + 2];
        brightness[x] = static_cast<int16_t>((77 * r + 150 * g + 29 * b) >> 2);
    }
    const auto extend = [width](auto* row)
    {
        std::fill(row - kBefore, row, row[0]);
        std::fill(row + width, row + width + kAfter, row[width - 1]);
    };
    extend(brightness);
    for (uint8_t* colour : colours)
    {
        extend(colour);
    }
}

//===================================================================================
//===================================================================================
// Draws the two new rows between a source row and the next one. Before the first and after the last row there
// is one of them each.
void PictureEnlarger::drawBelow(int row)
{
    const auto slot = [this](int wanted)
    {
        return static_cast<size_t>(std::clamp(wanted, 0, m_height - 1)) % m_brightness.size();
    };
    Rows rows;
    for (int n = 0; n < 4; n++)
    {
        rows.brightness[static_cast<size_t>(n)] = m_brightness[slot(row - 1 + n)].data() + kBefore - 1;
    }
    for (int n = 0; n < 2; n++)
    {
        for (size_t c = 0; c < 3; c++)
        {
            rows.colours[static_cast<size_t>(n)][c] = m_colours[slot(row + n)][c].data() + kBefore - 1;
        }
    }
    const size_t count = static_cast<size_t>(m_width) + 1;
#if GS_ANALOG_NEON
    neon::enlargeRow<PictureEnlarger>(rows, m_numbers, {m_new[0].data(), m_new[1].data()}, count);
#else
    enlargeRow(rows, m_numbers, {m_new[0].data(), m_new[1].data()}, count);
#endif
    const size_t row_size = 6 * static_cast<size_t>(m_width);
    for (int n = 0; n < 2; n++)
    {
        const int to = 2 * row + 1 + n;
        if (to >= 0 && to < 2 * m_height)
        {
            std::memcpy(m_out + static_cast<size_t>(to) * row_size, m_new[static_cast<size_t>(n)].data() + 3, row_size);
        }
    }
}

} // namespace gs::analog
