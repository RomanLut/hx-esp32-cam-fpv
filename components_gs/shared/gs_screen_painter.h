#pragma once

#include <algorithm>
#include <cmath>
#include <string>

#include "core/osd_menu_imgui_shared.h"
#include "gs_runtime_menu_ui.h"
#include "imgui.h"

namespace gs::imgui
{

// Look of the full-screen measurement screens (Wi-Fi channel scan, spectrum). Sizes are in
// units of a 720 high screen; the width follows the screen.
constexpr float kDesignHeight = 720.0f;
constexpr float kMargin = 40.0f;
constexpr float kPadding = 16.0f;
constexpr float kTitleY = 32.0f;
constexpr float kTitleHeight = 38.0f;
constexpr float kFooterY = 640.0f;
constexpr float kFooterHeight = 44.0f;

constexpr float kTitleSize = 21.0f;
constexpr float kTextSize = 18.0f;
constexpr float kSmallSize = 16.0f;

constexpr ImU32 kColorTitle = IM_COL32(0, 0, 0, 224);
constexpr ImU32 kColorPanel = IM_COL32(16, 18, 20, 204);
constexpr ImU32 kColorBehindMenu = IM_COL32(10, 12, 14, 235);
constexpr ImU32 kColorText = IM_COL32(255, 255, 255, 255);
constexpr ImU32 kColorDim = IM_COL32(185, 190, 198, 255);
constexpr ImU32 kColorYellow = IM_COL32(255, 200, 58, 255);
constexpr ImU32 kColorYellowColumn = IM_COL32(255, 200, 58, 41);
constexpr ImU32 kColorOnYellow = IM_COL32(23, 18, 10, 255);
constexpr ImU32 kColorGrid = IM_COL32(255, 255, 255, 41);
constexpr ImU32 kColorBase = IM_COL32(255, 255, 255, 153);
constexpr ImU32 kColorPeak = IM_COL32(255, 255, 255, 191);
constexpr ImU32 kColorQuiet = IM_COL32(79, 195, 174, 255);
constexpr ImU32 kColorQuietField = IM_COL32(79, 195, 174, 87);
constexpr ImU32 kColorMedium = IM_COL32(240, 146, 60, 255);
constexpr ImU32 kColorBusy = IM_COL32(232, 80, 79, 255);

//===================================================================================
//===================================================================================
// Horizontal alignment of a text at its x.
enum class Align
{
    Left,
    Center,
    Right,
};

//===================================================================================
//===================================================================================
// Draws rectangles and texts in design units.
class ScreenPainter
{
public:
    ScreenPainter(ImDrawList& draw_list, float width, float height)
        : m_draw_list(draw_list),
          m_scale(height / kDesignHeight),
          m_width(width / m_scale - 2.0f * kMargin)
    {
    }

protected:
    // Edges fall on whole pixels, so equal bars look equal and thin lines stay sharp.
    float pixel(float units) const
    {
        return std::round(units * m_scale);
    }

    void rect(float x, float y, float width, float height, ImU32 color)
    {
        const ImVec2 from(pixel(x), pixel(y));
        const ImVec2 to(std::max(from.x + 1.0f, pixel(x + width)), std::max(from.y + 1.0f, pixel(y + height)));
        m_draw_list.AddRectFilled(from, to, color);
    }

    float textWidth(const std::string& text, float size) const
    {
        return gs::menu::imgui::menuTextWidth(text, size * m_scale) / m_scale;
    }

    // y is the vertical middle of the text.
    void text(const std::string& value, float x, float y, float size, ImU32 color, Align align = Align::Left)
    {
        const float shift = align == Align::Left ? 0.0f : align == Align::Center ? 0.5f : 1.0f;
        gs::menu::imgui::drawMenuText(m_draw_list,
                                      std::round((x - textWidth(value, size) * shift) * m_scale),
                                      y * m_scale,
                                      value,
                                      size * m_scale,
                                      color);
    }

    ImDrawList& m_draw_list;
    const float m_scale;
    // Width of the panels.
    const float m_width;
};

//===================================================================================
//===================================================================================
// Darkens a finished measurement screen under the open menu. bottom is the lower edge of its
// graph.
inline void dimScreenUnderMenu(ImDrawList& draw_list, float width, float height, float bottom)
{
    const int alpha = static_cast<int>((1.0f - kRuntimeMenuImageBrightness) * 255.0f + 0.5f);
    draw_list.AddRectFilled(ImVec2(0.0f, 0.0f), ImVec2(width, height), IM_COL32(0, 0, 0, alpha));
    // Bars and channel numbers showing between and through the menu rows make them hard to
    // read, so the graph is nearly hidden behind the menu. It stays visible at the sides
    // for choosing a channel.
    const gs::menu::imgui::MenuFrameLayout menu = gs::menu::imgui::buildMenuFrameLayout(width, height);
    draw_list.AddRectFilled(ImVec2(menu.window_x, menu.window_y - menu.side_margin),
                            ImVec2(menu.window_x + menu.window_width, bottom * height / kDesignHeight),
                            kColorBehindMenu);
}

} // namespace gs::imgui
