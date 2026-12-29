#include "core/osd_menu_imgui_shared.h"

#include "core/roboto_medium_font.h"
#include "imgui_impl_opengl3.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <string>

namespace gs::menu::imgui
{

namespace
{

// Sizes in pixels of a 720 line surface. Everything scales with the surface height, so
// the menu takes the same part of the screen at every resolution.
constexpr float kWindowWidth = 500.0f;
constexpr float kSideMargin = 8.0f;
constexpr float kRowHeight = 35.0f;
constexpr float kRowGap = 4.0f;
constexpr float kLargeGap = 20.0f;
constexpr float kSmallGap = 8.0f;
// Space between the row edge and its text.
constexpr float kTextInset = 14.0f;
// Room at the right end of every row for the ">" or the tick, so values end at the same x
// with and without a mark.
constexpr float kMarkRoom = 20.0f;
constexpr float kMarkSize = 14.0f;
// Smallest space between the name and the value of a row / of an information line.
constexpr float kValueGap = 18.0f;
constexpr float kInfoValueGap = 16.0f;
// Black field with two arrows around a value that Left/Right change.
constexpr float kFieldWidth = 148.0f;
constexpr float kFieldMargin = 4.0f;
constexpr float kFieldRounding = 4.0f;
constexpr float kArrowWidth = 12.0f;
constexpr float kArrowHeight = 18.0f;
constexpr float kArrowInset = 10.0f;
constexpr float kArrowTextRoom = 26.0f;

// Em size of the menu font: capital letters are 15 pixels high. A caption that does not
// fit is shrunk down to kMinTextSize; a still longer one is cut and ends with "...".
constexpr float kTextSize = 21.1f;
constexpr float kMinTextSize = 18.0f;
// Dear ImGui sizes a font by its ascent + descent, for Roboto 2400 of 2048 em units.
constexpr float kRobotoLineHeight = 2400.0f / 2048.0f;

// Menu palette. The rows are translucent: the pilot still sees the video behind them.
constexpr ImU32 kColorTitle = IM_COL32(0, 0, 0, 224);
constexpr ImU32 kColorTitleText = IM_COL32(255, 200, 58, 255);
constexpr ImU32 kColorValue = IM_COL32(159, 220, 255, 255);
constexpr ImU32 kColorField = IM_COL32(0, 0, 0, 255);
constexpr ImU32 kColorArrow = IM_COL32(255, 200, 58, 255);
constexpr ImU32 kColorInfo = kColorRow;
constexpr ImU32 kColorInfoName = IM_COL32(185, 190, 198, 255);
constexpr ImU32 kColorInfoText = IM_COL32(255, 255, 255, 255);

//===================================================================================
//===================================================================================
// A caption taken apart for drawing: "<>Name: value...##id".
struct CaptionParts
{
    std::string name;
    std::string value;
    // "<>": Left/Right change the value.
    bool adjustable = false;
    // "...": the row opens a page.
    bool opens = false;
};

//===================================================================================
//===================================================================================
// An information line waiting for endMenuWindow().
struct PendingStatus
{
    float y = 0.0f;
    ImU32 color = kColorInfo;
    CaptionParts parts;
};

// The information lines of the page being drawn. They are painted together at the end of
// the page because their values share one column, as wide as the longest name needs.
std::vector<PendingStatus> s_pending_status;

//===================================================================================
//===================================================================================
// Returns the visible caption: without the "##id" part and with single spaces.
std::string visibleCaption(const char* caption)
{
    std::string text = caption != nullptr ? caption : "";
    const size_t id_separator = text.find("##");
    if (id_separator != std::string::npos)
    {
        text.erase(id_separator);
    }
    text.erase(std::unique(text.begin(), text.end(), [](char a, char b) { return a == ' ' && b == ' '; }), text.end());
    return text;
}

//===================================================================================
//===================================================================================
// Splits the visible part of a caption at its first ": " into name and value.
CaptionParts splitCaption(const std::string& text)
{
    CaptionParts parts;
    const size_t separator = text.find(": ");
    parts.name = text.substr(0, separator);
    if (separator != std::string::npos)
    {
        parts.value = text.substr(separator + 2);
    }
    return parts;
}

//===================================================================================
//===================================================================================
// Takes a menu row caption apart, including its "<>" and "..." marks.
CaptionParts parseRowCaption(const char* caption)
{
    std::string text = visibleCaption(caption);
    const bool adjustable = text.compare(0, 2, "<>") == 0;
    if (adjustable)
    {
        text.erase(0, 2);
    }
    const bool opens = text.size() > 3 && text.compare(text.size() - 3, 3, "...") == 0;
    if (opens)
    {
        text.erase(text.size() - 3);
    }
    CaptionParts parts = splitCaption(text);
    parts.adjustable = adjustable;
    parts.opens = opens;
    return parts;
}

//===================================================================================
//===================================================================================
// Width of a text at the given em size, in surface pixels.
float textWidth(const std::string& text, float size)
{
    return menuFont()->CalcTextSizeA(size * kRobotoLineHeight, FLT_MAX, 0.0f, text.c_str()).x;
}

//===================================================================================
//===================================================================================
// Em size at which a text fits the room: the menu text size, shrunk when needed but not
// below the smallest readable size.
float fittedTextSize(float width_at_full_size, float room, const MenuFrameLayout& layout)
{
    const float full = kTextSize * layout.scale;
    if (width_at_full_size <= room)
    {
        return full;
    }
    return std::max(kMinTextSize * layout.scale, full * std::max(0.0f, room) / width_at_full_size);
}

//===================================================================================
//===================================================================================
// Returns the text, cut and ending with "..." when it is wider than the room.
std::string cutText(std::string text, float size, float room)
{
    if (textWidth(text, size) <= room)
    {
        return text;
    }
    while (text.size() > 1 && textWidth(text + "...", size) > room)
    {
        text.pop_back();
    }
    while (!text.empty() && text.back() == ' ')
    {
        text.pop_back();
    }
    return text + "...";
}

//===================================================================================
//===================================================================================
// Draws a text vertically centered in a row; x is its left edge.
void drawRowText(float x, float row_y, const std::string& text, float size, ImU32 color, const MenuFrameLayout& layout)
{
    const float font_size = size * kRobotoLineHeight;
    ImGui::GetWindowDrawList()->AddText(menuFont(),
                                        font_size,
                                        ImVec2(x, row_y + (layout.row_height - font_size) * 0.5f),
                                        color,
                                        text.c_str());
}

//===================================================================================
//===================================================================================
// Left edge of the title, the rows and the information lines.
float rowLeft(const MenuFrameLayout& layout)
{
    return layout.window_x + layout.side_margin;
}

//===================================================================================
//===================================================================================
// Fills a full-width row with a color.
void fillRow(float y, ImU32 color, const MenuFrameLayout& layout)
{
    const float x = rowLeft(layout);
    ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(x, y), ImVec2(x + layout.row_width, y + layout.row_height), color);
}

//===================================================================================
//===================================================================================
// Draws the ">" of a row that opens a page or the tick of the option in use.
void drawMark(MenuItemMark mark, float row_y, ImU32 color, const MenuFrameLayout& layout)
{
    const float s = layout.scale;
    const float x = rowLeft(layout) + layout.row_width - (kTextInset + kMarkSize) * s;
    const float y = row_y + (layout.row_height - kMarkSize * s) * 0.5f;
    ImDrawList* draw_list = ImGui::GetWindowDrawList();
    if (mark == MenuItemMark::Current)
    {
        const ImVec2 points[] = {ImVec2(x + 1.0f * s, y + 7.5f * s),
                                 ImVec2(x + 5.5f * s, y + 12.0f * s),
                                 ImVec2(x + 13.0f * s, y + 2.5f * s)};
        draw_list->AddPolyline(points, 3, color, 0, 2.6f * s);
    }
    else if (mark == MenuItemMark::Opens)
    {
        const ImVec2 points[] = {ImVec2(x + 6.0f * s, y + 1.0f * s),
                                 ImVec2(x + 12.0f * s, y + 7.0f * s),
                                 ImVec2(x + 6.0f * s, y + 13.0f * s)};
        draw_list->AddPolyline(points, 3, color, 0, 2.0f * s);
    }
}

//===================================================================================
//===================================================================================
// Draws the black field with the value and an arrow on each side of it. The field looks
// the same on every row that Left/Right change, selected or not.
void drawAdjustField(const std::string& value, float row_y, const MenuFrameLayout& layout)
{
    const float s = layout.scale;
    const float right = rowLeft(layout) + layout.row_width - kFieldMargin * s;
    const float left = right - kFieldWidth * s;
    const float center_y = row_y + layout.row_height * 0.5f;
    const float half_arrow = kArrowHeight * 0.5f * s;
    ImDrawList* draw_list = ImGui::GetWindowDrawList();
    draw_list->AddRectFilled(ImVec2(left, row_y + kFieldMargin * s),
                             ImVec2(right, row_y + layout.row_height - kFieldMargin * s),
                             kColorField,
                             kFieldRounding * s);

    const float left_arrow = left + kArrowInset * s;
    draw_list->AddTriangleFilled(ImVec2(left_arrow, center_y),
                                 ImVec2(left_arrow + kArrowWidth * s, center_y - half_arrow),
                                 ImVec2(left_arrow + kArrowWidth * s, center_y + half_arrow),
                                 kColorArrow);
    const float right_arrow = right - kArrowInset * s;
    draw_list->AddTriangleFilled(ImVec2(right_arrow, center_y),
                                 ImVec2(right_arrow - kArrowWidth * s, center_y + half_arrow),
                                 ImVec2(right_arrow - kArrowWidth * s, center_y - half_arrow),
                                 kColorArrow);

    const float room = right - left - 2.0f * kArrowTextRoom * s;
    const float size = fittedTextSize(textWidth(value, kTextSize * s), room, layout);
    const std::string text = cutText(value, size, room);
    drawRowText((left + right - textWidth(text, size)) * 0.5f, row_y, text, size, kColorValue, layout);
}

//===================================================================================
//===================================================================================
// Reserves the place of an information line and keeps its text for endMenuWindow().
void addPendingStatus(const char* caption, ImU32 color, const MenuFrameLayout& layout)
{
    PendingStatus status;
    status.y = ImGui::GetCursorScreenPos().y;
    status.color = color;
    status.parts = splitCaption(visibleCaption(caption));
    s_pending_status.push_back(status);
    ImGui::Dummy(ImVec2(layout.row_width, layout.row_height));
}

//===================================================================================
//===================================================================================
// Paints the information lines of the page. The values start at the same x, unless a line
// is too long for that; then each value follows its own name.
void drawPendingStatus(const MenuFrameLayout& layout)
{
    const float s = layout.scale;
    const float full = kTextSize * s;
    const float gap = kInfoValueGap * s;
    const float x = rowLeft(layout) + kTextInset * s;
    const float width = layout.row_width - 2.0f * kTextInset * s;

    float column = 0.0f;
    for (const PendingStatus& status : s_pending_status)
    {
        if (!status.parts.value.empty())
        {
            column = std::max(column, textWidth(status.parts.name, full) + gap);
        }
    }
    const bool aligned = std::all_of(s_pending_status.begin(), s_pending_status.end(), [&](const PendingStatus& status) {
        return status.parts.value.empty() || column + textWidth(status.parts.value, full) <= width;
    });

    for (const PendingStatus& status : s_pending_status)
    {
        fillRow(status.y, status.color, layout);
        const CaptionParts& parts = status.parts;
        if (parts.value.empty())
        {
            const float size = fittedTextSize(textWidth(parts.name, full), width, layout);
            drawRowText(x, status.y, cutText(parts.name, size, width), size, kColorInfoText, layout);
            continue;
        }

        const float room = width - gap;
        const float size = fittedTextSize(textWidth(parts.name, full) + textWidth(parts.value, full), room, layout);
        const float name_width = textWidth(parts.name, size);
        drawRowText(x, status.y, parts.name, size, status.color == kColorError ? kColorInfoText : kColorInfoName, layout);
        drawRowText(x + (aligned ? column : name_width + gap),
                    status.y,
                    cutText(parts.value, size, room - name_width),
                    size,
                    kColorInfoText,
                    layout);
    }
    s_pending_status.clear();
}

//===================================================================================
//===================================================================================
// Roboto's small degree mark looks solid when the video overlay is scaled down.
// Bake a hollow ring into the font and align it with the visible top of the digits.
void buildAtlasWithDegreeSign(ImFontAtlas* atlas, ImFont* font, float scale)
{
    const int diameter = static_cast<int>(std::round(7.25f * scale));
    // At 720p the first row of '5' is transparent, so the visible digit starts at y = 5.
    const ImVec2 offset(std::round(scale), std::ceil(5.0f * scale));
    const int index = atlas->AddCustomRectFontGlyph(font, 0x00B0, diameter, diameter, diameter + 2.0f * offset.x, offset);
    atlas->Build();

    const ImFontAtlasCustomRect* rect = atlas->GetCustomRectByIndex(index);
    if (!rect->IsPacked())
    {
        return;
    }
    const float radius = diameter * 0.5f;
    const float stroke = 1.5f * scale;
    for (int y = 0; y < diameter; ++y)
    {
        unsigned char* row = atlas->TexPixelsAlpha8 + (rect->Y + y) * atlas->TexWidth + rect->X;
        for (int x = 0; x < diameter; ++x)
        {
            const float distance = std::hypot(x + 0.5f - radius, y + 0.5f - radius);
            const float edge = std::min(radius - distance, distance - (radius - stroke));
            row[x] = static_cast<unsigned char>(255.0f * std::clamp(edge + 0.5f, 0.0f, 1.0f));
        }
    }
}

} // namespace

//===================================================================================
//===================================================================================
// Returns the font baked for this surface by prepareFonts().
ImFont* menuFont()
{
    const ImVector<ImFont*>& fonts = ImGui::GetIO().Fonts->Fonts;
    return fonts.Size > 1 ? fonts[1] : ImGui::GetFont();
}

//===================================================================================
//===================================================================================
// Loads Dear ImGui's default font (the other overlays use it) and the menu font. The menu
// font is baked at the size it is drawn with: this Dear ImGui version does not add glyph
// sizes at run time, and scaled glyphs would be blurred. A change of the surface height
// therefore rebuilds the font texture.
void prepareFonts(float surface_height)
{
    ImFontAtlas* atlas = ImGui::GetIO().Fonts;
    const float scale = calcOsdScale(surface_height);
    const float menu_size = kTextSize * kRobotoLineHeight * scale;
    if (atlas->Fonts.Size > 1 && std::fabs(atlas->Fonts[1]->FontSize - menu_size) < 0.01f)
    {
        return;
    }

    const bool texture_exists = atlas->TexID != nullptr;
    atlas->Clear();
    atlas->AddFontDefault();
    ImFont* font = atlas->AddFontFromMemoryCompressedBase85TTF(RobotoMedium_compressed_data_base85, menu_size);
    buildAtlasWithDegreeSign(atlas, font, scale);
    // The first texture is created by ImGui_ImplOpenGL3_NewFrame().
    if (texture_exists)
    {
        ImGui_ImplOpenGL3_DestroyFontsTexture();
        ImGui_ImplOpenGL3_CreateFontsTexture();
    }
}

//===================================================================================
//===================================================================================
// Width of a text in the menu font, in surface pixels.
float menuTextWidth(const std::string& text, float size)
{
    return textWidth(text, size);
}

//===================================================================================
//===================================================================================
// Draws a text in the menu font, vertically centered at middle_y.
void drawMenuText(ImDrawList& draw_list, float x, float middle_y, const std::string& text, float size, ImU32 color)
{
    const float font_size = size * kRobotoLineHeight;
    draw_list.AddText(menuFont(), font_size, ImVec2(x, std::round(middle_y - font_size * 0.5f)), color, text.c_str());
}

//===================================================================================
//===================================================================================
// Computes the menu layout for a surface: horizontally centered, with its top edge at a
// quarter of the surface height.
MenuFrameLayout buildMenuFrameLayout(float surface_width, float surface_height)
{
    MenuFrameLayout layout;
    layout.scale = calcOsdScale(surface_height);
    layout.window_width = kWindowWidth * layout.scale;
    layout.window_x = std::floor((surface_width - layout.window_width) * 0.5f);
    layout.window_y = std::floor(surface_height * 0.25f);
    layout.window_height = std::max(1.0f, surface_height - layout.window_y);
    layout.side_margin = kSideMargin * layout.scale;
    layout.row_width = layout.window_width - 2.0f * layout.side_margin;
    layout.row_height = kRowHeight * layout.scale;
    layout.row_gap = kRowGap * layout.scale;
    layout.large_gap = ((surface_height > 480.0f) ? kLargeGap : 0.0f) * layout.scale;
    layout.small_gap = kSmallGap * layout.scale;
    return layout;
}

//===================================================================================
//===================================================================================
// Begins an ImGui menu window positioned and sized according to the layout,
// with standard OSD flags (no resize, no move, no title bar, no background).
void beginMenuWindow(const char* window_name, const MenuFrameLayout& layout, ImGuiWindowFlags extra_flags)
{
    s_pending_status.clear();
    ImGui::SetNextWindowPos(ImVec2(layout.window_x, layout.window_y), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(layout.window_width, layout.window_height), ImGuiCond_Always);
    ImGui::SetNextWindowFocus();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(layout.side_margin, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, layout.row_gap));
    ImGui::Begin(window_name,
                 nullptr,
                 ImGuiWindowFlags_NoResize |
                     ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoScrollbar |
                     ImGuiWindowFlags_NoCollapse |
                     ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoTitleBar |
                     ImGuiWindowFlags_NoBackground |
                     extra_flags);
}

//===================================================================================
//===================================================================================
// Paints the collected information lines, ends the ImGui menu window and pops the style
// vars pushed by beginMenuWindow.
void endMenuWindow(const MenuFrameLayout& layout)
{
    drawPendingStatus(layout);
    ImGui::End();
    ImGui::PopStyleVar(2);
}

//===================================================================================
//===================================================================================
// Draws the title bar. Of a path ("Menu -> GS Display -> Screen") the last two pages are
// shown, without the main menu: "GS Display / Screen".
void drawMenuTitle(const char* caption, const MenuFrameLayout& layout)
{
    const std::string separator = " -> ";
    std::string text = visibleCaption(caption);
    if (text.compare(0, 4 + separator.size(), "Menu" + separator) == 0)
    {
        text.erase(0, 4 + separator.size());
    }
    const size_t last = text.rfind(separator);
    if (last != std::string::npos)
    {
        const size_t previous = last > 0 ? text.rfind(separator, last - 1) : std::string::npos;
        text.replace(last, separator.size(), " / ");
        if (previous != std::string::npos)
        {
            text.erase(0, previous + separator.size());
        }
    }

    const float y = ImGui::GetCursorScreenPos().y;
    const float inset = kTextInset * layout.scale;
    const float room = layout.row_width - 2.0f * inset;
    const float size = fittedTextSize(textWidth(text, kTextSize * layout.scale), room, layout);
    fillRow(y, kColorTitle, layout);
    drawRowText(rowLeft(layout) + inset, y, cutText(text, size, room), size, kColorTitleText, layout);
    ImGui::Dummy(ImVec2(layout.row_width, layout.row_height));
}

//===================================================================================
//===================================================================================
// Draws a menu row: the name at the left, the value at the right, then the mark. A value
// that Left/Right change is drawn in a field with arrows. Returns true if the row was
// clicked.
bool drawMenuItem(const char* caption, const MenuFrameLayout& layout, bool selected, MenuItemMark mark)
{
    const float y = ImGui::GetCursorScreenPos().y;
    const bool clicked = ImGui::InvisibleButton(caption, ImVec2(layout.row_width, layout.row_height));

    const CaptionParts parts = parseRowCaption(caption);
    const float s = layout.scale;
    const float full = kTextSize * s;
    const float left = rowLeft(layout) + kTextInset * s;
    const float right = rowLeft(layout) + layout.row_width - kTextInset * s;
    const ImU32 name_color = selected ? kColorSelectedText : kColorName;
    const ImU32 value_color = selected ? kColorSelectedText : kColorValue;
    fillRow(y, selected ? kColorSelected : kColorRow, layout);

    if (parts.adjustable)
    {
        const float room = right - left - (kFieldWidth - 6.0f) * s;
        const float size = fittedTextSize(textWidth(parts.name, full), room, layout);
        drawRowText(left, y, cutText(parts.name, size, room), size, name_color, layout);
        drawAdjustField(parts.value, y, layout);
        return clicked;
    }

    if (parts.value.empty())
    {
        const float room = right - left - kMarkRoom * s;
        const float size = fittedTextSize(textWidth(parts.name, full), room, layout);
        drawRowText(left, y, cutText(parts.name, size, room), size, name_color, layout);
    }
    else
    {
        const float room = right - left - (kMarkRoom + kValueGap) * s;
        const float size = fittedTextSize(textWidth(parts.name, full) + textWidth(parts.value, full), room, layout);
        const std::string value = cutText(parts.value, size, room - textWidth(parts.name, size));
        drawRowText(left, y, parts.name, size, name_color, layout);
        drawRowText(right - kMarkRoom * s - textWidth(value, size), y, value, size, value_color, layout);
    }

    if (mark == MenuItemMark::None && parts.opens)
    {
        mark = MenuItemMark::Opens;
    }
    drawMark(mark, y, mark == MenuItemMark::Current ? value_color : name_color, layout);
    return clicked;
}

//===================================================================================
//===================================================================================
// Draws one on-screen keyboard key in the menu row colors; true when clicked. The label is
// shown as it is ('#' is a key).
bool drawMenuKey(const char* caption, float width, const MenuFrameLayout& layout, bool selected)
{
    const ImVec2 position = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton("key", ImVec2(width, layout.row_height));
    ImGui::GetWindowDrawList()->AddRectFilled(position,
                                              ImVec2(position.x + width, position.y + layout.row_height),
                                              selected ? kColorSelected : kColorRow);
    const float size = kTextSize * layout.scale;
    drawRowText(position.x + (width - textWidth(caption, size)) * 0.5f,
                position.y,
                caption,
                size,
                selected ? kColorSelectedText : kColorName,
                layout);
    return clicked;
}

//===================================================================================
//===================================================================================
// Adds an information line: "Name: value" or a plain text.
void drawMenuStatus(const char* caption, const MenuFrameLayout& layout)
{
    addPendingStatus(caption, kColorInfo, layout);
}

//===================================================================================
//===================================================================================
// Adds an information line on a red background.
void drawMenuStatusError(const char* caption, const MenuFrameLayout& layout)
{
    addPendingStatus(caption, kColorError, layout);
}

//===================================================================================
//===================================================================================
// Draws the packets per channel graph: one bar per channel, the scanned channel in the
// selection color with its number below, and the numbers where a channel group starts.
void drawMenuPacketHistogram(const std::vector<int>& channels,
                             const std::vector<float>& packet_rates,
                             int current_channel_index,
                             const MenuFrameLayout& layout)
{
    if (packet_rates.empty() || channels.size() != packet_rates.size())
    {
        return;
    }

    constexpr float kPanelHeight = 164.0f;
    constexpr float kBarsHeight = 106.0f;
    const float s = layout.scale;
    const int count = static_cast<int>(channels.size());
    const float y = ImGui::GetCursorScreenPos().y;
    const float left = rowLeft(layout) + kTextInset * s;
    const float width = layout.row_width - 2.0f * kTextInset * s;
    const float base_y = y + (kTextInset + kBarsHeight) * s;
    const float bar_step = width / static_cast<float>(count);
    // Five percent of headroom keeps the tallest bar away from the edge of the panel.
    const float maximum_rate = std::max(1.0f, *std::max_element(packet_rates.begin(), packet_rates.end()) * 1.05f);

    ImGui::Dummy(ImVec2(layout.row_width, kPanelHeight * s));
    ImDrawList* draw_list = ImGui::GetWindowDrawList();
    draw_list->AddRectFilled(ImVec2(rowLeft(layout), y),
                             ImVec2(rowLeft(layout) + layout.row_width, y + kPanelHeight * s),
                             kColorInfo);
    for (int i = 0; i < count; i++)
    {
        const float bar_left = left + (static_cast<float>(i) + 0.12f) * bar_step;
        draw_list->AddRectFilled(ImVec2(bar_left, base_y - packet_rates[i] / maximum_rate * kBarsHeight * s),
                                 ImVec2(bar_left + 0.76f * bar_step, base_y),
                                 i == current_channel_index ? kColorSelected : kColorInfoText);
    }
    draw_list->AddRectFilled(ImVec2(left, base_y), ImVec2(left + width, base_y + 2.0f * s), kColorInfoText);

    const float size = kTextSize * s;
    const float label_y = base_y + 13.0f * s;
    float current_left = 0.0f;
    float current_right = 0.0f;
    const auto label_x = [&](int index, float label_width) {
        const float center = left + (static_cast<float>(index) + 0.5f) * bar_step;
        return std::clamp(center - label_width * 0.5f, left, left + width - label_width);
    };
    if (current_channel_index >= 0 && current_channel_index < count)
    {
        const float center = left + (static_cast<float>(current_channel_index) + 0.5f) * bar_step;
        draw_list->AddTriangleFilled(ImVec2(center, base_y + 5.0f * s),
                                     ImVec2(center + 8.0f * s, base_y + 15.0f * s),
                                     ImVec2(center - 8.0f * s, base_y + 15.0f * s),
                                     kColorSelected);
        const std::string label = std::to_string(channels[current_channel_index]);
        const float label_width = textWidth(label, size);
        current_left = label_x(current_channel_index, label_width);
        current_right = current_left + label_width;
        drawRowText(current_left, label_y, label, size, kColorSelected, layout);
    }
    for (int i = 0; i < count; i++)
    {
        const bool group_start = i == 0 || channels[i] - channels[i - 1] > 4;
        const std::string label = std::to_string(channels[i]);
        const float label_width = textWidth(label, size);
        const float x = label_x(i, label_width);
        const float space = 8.0f * s;
        if (group_start && (x + label_width + space < current_left || x > current_right + space))
        {
            drawRowText(x, label_y, label, size, kColorInfoText, layout);
        }
    }
}

//===================================================================================
//===================================================================================
// Inserts a large vertical gap between menu sections, if applicable for the surface height.
void drawLargeGap(const MenuFrameLayout& layout)
{
    if (layout.large_gap > 0.0f)
    {
        ImGui::Dummy(ImVec2(0.0f, layout.large_gap));
    }
}

//===================================================================================
//===================================================================================
// Inserts a small vertical gap between closely related menu items.
void drawSmallGap(const MenuFrameLayout& layout)
{
    if (layout.small_gap > 0.0f)
    {
        ImGui::Dummy(ImVec2(0.0f, layout.small_gap));
    }
}

//===================================================================================
//===================================================================================
// Draws the white luma histogram of the video below the seven rows of Image Settings, at
// the same place on that page and on its choice pages.
void drawImageHistogram(const std::array<uint32_t, 256>& bins, const MenuFrameLayout& layout)
{
    constexpr int kRowsAbove = 7;
    constexpr float kHistogramHeight = 80.0f;

    const float s = layout.scale;
    const float width = static_cast<float>(bins.size()) * s;
    const float x = rowLeft(layout) + std::floor((layout.row_width - width) * 0.5f);
    const float title_and_gap = layout.row_height + layout.large_gap + 2.0f * layout.row_gap;
    const float y = layout.window_y + title_and_gap +
                    static_cast<float>(kRowsAbove) * (layout.row_height + layout.row_gap) + layout.large_gap;
    const float bottom = y + kHistogramHeight * s;
    const uint32_t peak = *std::max_element(bins.begin(), bins.end());

    ImDrawList* draw_list = ImGui::GetWindowDrawList();
    draw_list->AddRectFilled(ImVec2(x - 1.0f, y - 1.0f), ImVec2(x + width + 1.0f, bottom + 1.0f), kColorInfo);
    draw_list->AddRect(ImVec2(x - 1.0f, y - 1.0f), ImVec2(x + width + 1.0f, bottom + 1.0f), kColorInfoText);
    if (peak == 0)
    {
        return;
    }

    for (std::size_t bin = 0; bin < bins.size(); ++bin)
    {
        const float bar_height = (kHistogramHeight - 4.0f) * s * static_cast<float>(bins[bin]) / static_cast<float>(peak);
        const float bar_x = x + static_cast<float>(bin) * s;
        draw_list->AddRectFilled(ImVec2(bar_x, bottom - bar_height), ImVec2(bar_x + s, bottom), kColorInfoText);
    }
}

//===================================================================================
//===================================================================================
// Draws the scroll bar at the right of a list that has more rows than are visible.
void drawScrollbar(float y_start, int first_item, int total_items, int visible_items, const MenuFrameLayout& layout)
{
    if (total_items <= visible_items)
    {
        return;
    }

    const float x = rowLeft(layout) + layout.row_width + 4.0f * layout.scale;
    const float width = 5.0f * layout.scale;
    const float height = static_cast<float>(visible_items) * (layout.row_height + layout.row_gap) - layout.row_gap;
    const float thumb_height = height * static_cast<float>(visible_items) / static_cast<float>(total_items);
    const float position = static_cast<float>(first_item) / static_cast<float>(total_items - visible_items);
    const float thumb_y = y_start + (height - thumb_height) * std::clamp(position, 0.0f, 1.0f);

    // The bar is outside the menu window, so it is not drawn into the window's draw list.
    ImDrawList* draw_list = ImGui::GetForegroundDrawList();
    draw_list->AddRectFilled(ImVec2(x, y_start), ImVec2(x + width, y_start + height), kColorRow);
    draw_list->AddRectFilled(ImVec2(x, thumb_y), ImVec2(x + width, thumb_y + thumb_height), kColorSelected);
}

} // namespace gs::menu::imgui
