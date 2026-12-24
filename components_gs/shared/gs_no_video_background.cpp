#include "gs_no_video_background.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

#include "core/transport_kind.h"
#include "gs_playback_manager.h"
#include "gs_runtime_config.h"
#include "gs_runtime_menu_ui.h"
#include "gs_spectrum_screen.h"
#include "gs_wifi_scan_screen.h"
#include "imgui.h"

namespace gs::imgui
{
namespace
{

// The picture is laid out 720 units high; the width follows the screen. x is counted from
// the middle of the screen, so a wider screen only shows more of the landscape.
constexpr float kDesignHeight = 720.0f;
constexpr float kHorizonY = 452.0f;
constexpr float kPi = 3.14159265f;

//===================================================================================
//===================================================================================
// A color with 0..255 channels and 0..1 alpha.
struct Color
{
    float r = 0.0f;
    float g = 0.0f;
    float b = 0.0f;
    float a = 1.0f;
};

constexpr std::array<Color, 3> kSky = {{{31, 92, 152}, {74, 139, 192}, {156, 196, 216}}};
constexpr std::array<Color, 3> kGround = {{{127, 154, 76}, {93, 127, 59}, {54, 86, 42}}};
constexpr Color kFarHillsTop = {111, 148, 166};
constexpr Color kFarHillsLow = {143, 176, 181};
constexpr Color kTreesTop = {38, 75, 53};
constexpr Color kTreesLow = {47, 90, 58};
constexpr Color kCropRow = {36, 66, 28, 0.4f};
constexpr Color kSun = {255, 210, 60};
constexpr Color kSunGlow = {255, 226, 120};

//===================================================================================
//===================================================================================
// One cloud: position of the middle of its flat base, size and opacity.
struct Cloud
{
    float x;
    float y;
    float scale;
    float alpha;
};

constexpr std::array<Cloud, 6> kClouds = {{{-430, 178, 1.0f, 0.30f},
                                           {330, 128, 1.25f, 0.26f},
                                           {585, 226, 0.8f, 0.30f},
                                           {-690, 110, 0.9f, 0.24f},
                                           {60, 262, 0.55f, 0.26f},
                                           {-190, 96, 0.6f, 0.20f}}};

//===================================================================================
//===================================================================================
// One round puff of a cloud, centered on the base of the cloud.
struct Puff
{
    float x;
    float radius;
};

constexpr std::array<Puff, 5> kPuffs = {{{-78, 17}, {-44, 30}, {0, 42}, {46, 32}, {82, 18}}};

//===================================================================================
//===================================================================================
// Blends two colors, t = 0..1.
Color mix(const Color& from, const Color& to, float t)
{
    t = std::clamp(t, 0.0f, 1.0f);
    return {from.r + (to.r - from.r) * t,
            from.g + (to.g - from.g) * t,
            from.b + (to.b - from.b) * t,
            from.a + (to.a - from.a) * t};
}

//===================================================================================
//===================================================================================
// Repeatable pseudo-random number 0..1 for a grid point.
double hash(double n)
{
    const double value = std::sin(n * 127.1 + 11.7) * 43758.5453;
    return value - std::floor(value);
}

//===================================================================================
//===================================================================================
// Smooth one-dimensional noise 0..1.
float noise(float x, int seed)
{
    const double cell = std::floor(x);
    const float f = x - static_cast<float>(cell);
    const float a = static_cast<float>(hash(cell + seed * 57));
    const float b = static_cast<float>(hash(cell + 1 + seed * 57));
    return a + (b - a) * f * f * (3.0f - 2.0f * f);
}

//===================================================================================
//===================================================================================
// Outline of the hills behind the trees, 0..1.
float farHills(float x)
{
    return noise(x / 330.0f, 71) * 0.7f + noise(x / 120.0f, 72) * 0.24f + noise(x / 40.0f, 73) * 0.06f;
}

//===================================================================================
//===================================================================================
// Outline of the tree line: groups of different height with round tree tops.
float treeLine(float x)
{
    const float large = std::pow(std::abs(std::sin(x / 23.0f + noise(x / 70.0f, 81) * 6.0f)), 0.6f);
    const float small = std::pow(std::abs(std::sin(x / 9.5f + noise(x / 40.0f, 83) * 4.0f)), 0.6f);
    return 0.25f + noise(x / 170.0f, 80) * 0.35f + large * 0.22f + small * 0.1f;
}

//===================================================================================
//===================================================================================
// Draws the landscape in design units. ImGui smooths the edges of its own shapes only, so
// the outlines built here from single vertices get a one pixel wide transparent rim.
class FieldPainter
{
public:
    FieldPainter(ImDrawList& draw_list, float width, float height, float brightness)
        : m_draw_list(draw_list),
          m_scale(height / kDesignHeight),
          m_width(width / m_scale),
          m_brightness(brightness)
    {
    }

    void draw()
    {
        drawBands(kSky, 0.0f, kHorizonY);
        drawSun();
        for (const Cloud& cloud : kClouds)
        {
            drawCloud(cloud);
        }
        drawRidge(farHills, kHorizonY, 60.0f, 8.0f, kFarHillsTop, kFarHillsLow);
        drawRidge(treeLine, kHorizonY + 2.0f, 62.0f, 4.0f, kTreesTop, kTreesLow);
        drawBands(kGround, kHorizonY, kDesignHeight);
        drawCropRows();
    }

private:
    ImVec2 point(float x, float y) const
    {
        return ImVec2(x * m_scale, y * m_scale);
    }

    ImU32 color(const Color& value, float alpha = 1.0f) const
    {
        return IM_COL32(static_cast<int>(value.r * m_brightness + 0.5f),
                        static_cast<int>(value.g * m_brightness + 0.5f),
                        static_cast<int>(value.b * m_brightness + 0.5f),
                        static_cast<int>(value.a * alpha * 255.0f + 0.5f));
    }

    void vertex(const ImVec2& position, ImU32 vertex_color)
    {
        m_draw_list.PrimWriteVtx(position, ImGui::GetFontTexUvWhitePixel(), vertex_color);
    }

    void triangle(unsigned int a, unsigned int b, unsigned int c)
    {
        m_draw_list.PrimWriteIdx(static_cast<ImDrawIdx>(a));
        m_draw_list.PrimWriteIdx(static_cast<ImDrawIdx>(b));
        m_draw_list.PrimWriteIdx(static_cast<ImDrawIdx>(c));
    }

    // Joins `columns` columns of `rows` vertices each, starting at vertex `first`.
    void joinColumns(unsigned int first, int columns, int rows)
    {
        for (int column = 0; column + 1 < columns; column++)
        {
            for (int row = 0; row + 1 < rows; row++)
            {
                const unsigned int a = first + column * rows + row;
                const unsigned int b = a + rows;
                triangle(a, b, b + 1);
                triangle(a, b + 1, a + 1);
            }
        }
    }

    // Fills the full width between y0 and y1 with a vertical gradient of three colors.
    void drawBands(const std::array<Color, 3>& colors, float y0, float y1)
    {
        const float middle = (y0 + y1) * 0.5f;
        const ImU32 top = color(colors[0]);
        const ImU32 center = color(colors[1]);
        const ImU32 bottom = color(colors[2]);
        m_draw_list.AddRectFilledMultiColor(point(0.0f, y0), point(m_width, middle), top, top, center, center);
        m_draw_list.AddRectFilledMultiColor(point(0.0f, middle), point(m_width, y1), center, center, bottom, bottom);
    }

    // Draws the sun with its glow at the top right; on a narrow screen it moves inwards.
    void drawSun()
    {
        constexpr int kSegments = 64;
        constexpr float kSunRadius = 40.0f;
        constexpr std::array<std::array<float, 2>, 4> kRings = {{{0.0f, 0.70f}, {70.0f, 0.385f}, {154.0f, 0.126f}, {280.0f, 0.0f}}};
        constexpr int kRows = static_cast<int>(kRings.size());
        const float x = std::min(m_width * 0.5f + 532.0f, m_width - 80.0f);
        const float y = 104.0f;

        m_draw_list.PrimReserve(kSegments * (kRows - 1) * 6, (kSegments + 1) * kRows);
        const unsigned int first = m_draw_list._VtxCurrentIdx;
        for (int i = 0; i <= kSegments; i++)
        {
            const float angle = 2.0f * kPi * static_cast<float>(i) / kSegments;
            for (const auto& ring : kRings)
            {
                vertex(point(x + std::cos(angle) * ring[0], y + std::sin(angle) * ring[0]), color(kSunGlow, ring[1]));
            }
        }
        joinColumns(first, kSegments + 1, kRows);
        m_draw_list.AddCircleFilled(point(x, y), kSunRadius * m_scale, color(kSun), kSegments);
    }

    // Draws a cloud with a flat base. Each puff is filled only up to where the next one
    // begins: overlapping translucent puffs would show darker seams.
    void drawCloud(const Cloud& cloud)
    {
        constexpr int kSegments = 12;
        const ImU32 fill = color({255, 255, 255}, cloud.alpha);
        const ImU32 clear = color({255, 255, 255}, 0.0f);
        const auto border = [](const Puff& a, const Puff& b)
        {
            return ((b.x * b.x - b.radius * b.radius) - (a.x * a.x - a.radius * a.radius)) / (2.0f * (b.x - a.x));
        };
        const float base_x = m_width * 0.5f + cloud.x;
        const float rim = 1.0f / m_scale;
        for (size_t i = 0; i < kPuffs.size(); i++)
        {
            const Puff& puff = kPuffs[i];
            const float left = i == 0 ? puff.x - puff.radius : border(kPuffs[i - 1], puff);
            const float right = i + 1 == kPuffs.size() ? puff.x + puff.radius : border(puff, kPuffs[i + 1]);
            const float from = std::acos(std::clamp((left - puff.x) / puff.radius, -1.0f, 1.0f));
            const float to = std::acos(std::clamp((right - puff.x) / puff.radius, -1.0f, 1.0f));
            const float radius = puff.radius * cloud.scale;

            m_draw_list.PrimReserve(kSegments * 12, (kSegments + 1) * 3);
            const unsigned int first = m_draw_list._VtxCurrentIdx;
            for (int segment = 0; segment <= kSegments; segment++)
            {
                const float angle = from + (to - from) * static_cast<float>(segment) / kSegments;
                const float dx = std::cos(angle);
                const float dy = std::sin(angle);
                // Neighbor puffs have to end at exactly the same x, or a hairline shows.
                const float x = segment == 0           ? left
                                : segment == kSegments ? right
                                                       : puff.x + dx * puff.radius;
                const float edge_x = base_x + x * cloud.scale;
                const float edge_y = cloud.y - dy * radius;
                vertex(point(edge_x + dx * rim, edge_y - dy * rim), clear);
                vertex(point(edge_x, edge_y), fill);
                vertex(point(edge_x, cloud.y), fill);
            }
            joinColumns(first, kSegments + 1, 3);
        }
    }

    // Fills the area between an outline (0..1, `height` units above `base`) and its base.
    // The outline is sampled every `step` units.
    void drawRidge(float (*outline)(float), float base, float height, float step, const Color& top, const Color& low)
    {
        const int columns = static_cast<int>(std::ceil(m_width / step)) + 1;
        const float rim = 0.5f / m_scale;
        const auto shade = [&](float y)
        {
            return mix(top, low, (y - (base - height)) / (height * 1.5f));
        };
        const ImU32 base_color = color(shade(base));

        m_draw_list.PrimReserve((columns - 1) * 12, columns * 3);
        const unsigned int first = m_draw_list._VtxCurrentIdx;
        for (int column = 0; column < columns; column++)
        {
            const float x = static_cast<float>(column) * step;
            const float y = base - outline(x - m_width * 0.5f) * height;
            const Color crest = shade(y);
            vertex(point(x, y - rim), color(crest, 0.0f));
            vertex(point(x, y + rim), color(crest));
            vertex(point(x, base), base_color);
        }
        joinColumns(first, columns, 3);
    }

    // Draws the dark gaps between the crop rows, all running to one point on the horizon.
    // Far away they are thinner than a pixel and would shimmer in a pattern, so towards the
    // horizon they fade into an even tint of the same average darkness.
    void drawCropRows()
    {
        constexpr int kRowsPerSide = 40;
        constexpr float kFarSpacing = 9.0f;
        constexpr float kNearSpacing = 150.0f;
        constexpr float kNearHalfWidth = 34.0f;
        constexpr float kFadeEndY = kHorizonY + 90.0f;
        constexpr std::array<float, 3> kLevels = {kHorizonY, kFadeEndY, kDesignHeight};
        const float center = m_width * 0.5f;
        const float rim = 1.0f / m_scale;
        const ImU32 fill = color(kCropRow);
        const ImU32 clear = color(kCropRow, 0.0f);
        const ImU32 tint = color(kCropRow, 2.0f * kNearHalfWidth / kNearSpacing);
        m_draw_list.AddRectFilledMultiColor(point(0.0f, kHorizonY), point(m_width, kFadeEndY), tint, tint, clear, clear);

        for (int i = -kRowsPerSide; i <= kRowsPerSide; i++)
        {
            const float far_x = center + static_cast<float>(i) * kFarSpacing;
            const float near_x = center + static_cast<float>(i) * kNearSpacing;
            m_draw_list.PrimReserve(3 * 2 * 6, 4 * 3);
            const unsigned int first = m_draw_list._VtxCurrentIdx;
            for (int column = 0; column < 4; column++)
            {
                const float side = column < 2 ? -1.0f : 1.0f;
                const bool outer = column == 0 || column == 3;
                const float slope = (near_x + side * kNearHalfWidth - far_x) / (kDesignHeight - kHorizonY);
                // Horizontal distance that makes the smoothed rim one pixel wide across the edge.
                const float shift = outer ? side * rim * std::sqrt(1.0f + slope * slope) : 0.0f;
                for (const float y : kLevels)
                {
                    vertex(point(far_x + slope * (y - kHorizonY) + shift, y), outer || y == kHorizonY ? clear : fill);
                }
            }
            joinColumns(first, 4, 3);
        }
    }

    ImDrawList& m_draw_list;
    const float m_scale;
    const float m_width;
    const float m_brightness;
};

} // namespace

//===================================================================================
//===================================================================================
// Draws a green field under a blue sky with a yellow sun into the given area.
void drawFieldBackground(ImDrawList& draw_list, float width, float height, float brightness)
{
    if (width <= 0.0f || height <= 0.0f)
    {
        return;
    }
    // In VR mode the area is one eye; the glow and the crop rows reach beyond it.
    draw_list.PushClipRect(ImVec2(0.0f, 0.0f), ImVec2(width, height), true);
    FieldPainter(draw_list, width, height, brightness).draw();
    draw_list.PopClipRect();
}

//===================================================================================
//===================================================================================
// Fills the picture area behind all ImGui windows while there is no video to show: after
// start or a mode switch, and in the Wi-Fi channel scan and spectrum modes. These stream a
// plain blue picture as their video, so there the background covers it and carries the graph,
// except while a recording plays. It is dimmed under the menu like the video, and always
// under the graph.
void drawNoVideoBackground(float width, float height, bool have_video, bool menu_visible)
{
    const gs::core::TransportKind kind = currentTransportKind();
    const bool scan = gs::core::isMeasurementTransportKind(kind) &&
                      (s_playbackManager == nullptr || !s_playbackManager->status().active);
    if (have_video && !scan)
    {
        return;
    }
    drawFieldBackground(*ImGui::GetBackgroundDrawList(),
                        width,
                        height,
                        menu_visible || scan ? kRuntimeMenuImageBrightness : 1.0f);
#if defined(GS_ENABLE_SPECTRUM)
    if (scan && kind == gs::core::TransportKind::Spectrum)
    {
        drawSpectrumScreen(*ImGui::GetBackgroundDrawList(), width, height, menu_visible);
        return;
    }
#endif
    if (scan)
    {
        drawWifiScanScreen(*ImGui::GetBackgroundDrawList(), width, height, menu_visible);
    }
}
}
