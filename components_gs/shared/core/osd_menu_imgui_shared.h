#pragma once

#include "imgui.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace gs::menu::imgui
{

constexpr float kOsdRefHeight = 720.0f;

// Shared by the menu rows and the top status strip.
constexpr ImU32 kColorRow = IM_COL32(16, 18, 20, 200);
constexpr ImU32 kColorName = IM_COL32(255, 255, 255, 255);
constexpr ImU32 kColorSelected = IM_COL32(255, 200, 58, 255);
constexpr ImU32 kColorSelectedText = IM_COL32(23, 18, 10, 255);
constexpr ImU32 kColorError = IM_COL32(176, 44, 44, 255);

//===================================================================================
//===================================================================================
// Returns the OSD UI scale coefficient for the given surface height.
// Keep the reference size on screens shorter than 720 pixels.
inline float calcOsdScale(float surface_height)
{
    return std::max(1.0f, surface_height / kOsdRefHeight);
}


//===================================================================================
//===================================================================================
// Place and sizes of the menu on the surface, in surface pixels. They depend on the
// surface only, never on the page or its captions: every page has the same width and top.
struct MenuFrameLayout
{
    float scale = 1.0f;
    float window_x = 0.0f;
    float window_y = 0.0f;
    float window_width = 0.0f;
    float window_height = 0.0f;
    // Space between the window edges and the rows.
    float side_margin = 0.0f;
    // Width of the title, the rows and the information lines.
    float row_width = 0.0f;
    float row_height = 0.0f;
    float row_gap = 0.0f;
    float large_gap = 0.0f;
    float small_gap = 0.0f;
};

//===================================================================================
//===================================================================================
// Mark at the right end of a menu row.
enum class MenuItemMark
{
    None,
    // ">": the row opens a page.
    Opens,
    // Tick: the option in use on a page of choices.
    Current,
};

// Builds the default and the menu font for the surface height; does nothing when they are
// already loaded for it. Call before ImGui_ImplOpenGL3_NewFrame() with the GL context
// current.
void prepareFonts(float surface_height);
ImFont* menuFont();

// Text in the menu font for other parts of the screen. size is the em size in surface
// pixels; middle_y is the vertical middle of the text line.
float menuTextWidth(const std::string& text, float size);
void drawMenuText(ImDrawList& draw_list, float x, float middle_y, const std::string& text, float size, ImU32 color);

MenuFrameLayout buildMenuFrameLayout(float surface_width, float surface_height);
void beginMenuWindow(const char* window_name, const MenuFrameLayout& layout, ImGuiWindowFlags extra_flags = 0);
void endMenuWindow(const MenuFrameLayout& layout);
void drawMenuTitle(const char* caption, const MenuFrameLayout& layout);
// Captions: "Name: value"; "<>Name: value" when Left/Right change the value; a trailing
// "..." when the row opens a page (drawn as MenuItemMark::Opens).
bool drawMenuItem(const char* caption, const MenuFrameLayout& layout, bool selected, MenuItemMark mark = MenuItemMark::None);
// One key of the on-screen keyboard: a menu row of the given width.
bool drawMenuKey(const char* caption, float width, const MenuFrameLayout& layout, bool selected);
// Information lines, drawn by endMenuWindow().
void drawMenuStatus(const char* caption, const MenuFrameLayout& layout);
void drawMenuStatusError(const char* caption, const MenuFrameLayout& layout);
void drawMenuPacketHistogram(const std::vector<int>& channels,
                             const std::vector<float>& packet_rates,
                             int current_channel_index,
                             const MenuFrameLayout& layout);
void drawLargeGap(const MenuFrameLayout& layout);
void drawSmallGap(const MenuFrameLayout& layout);
void drawImageHistogram(const std::array<uint32_t, 256>& bins, const MenuFrameLayout& layout);
// Scroll bar at the right of a list whose first row is at y_start.
void drawScrollbar(float y_start, int first_item, int total_items, int visible_items, const MenuFrameLayout& layout);

} // namespace gs::menu::imgui
