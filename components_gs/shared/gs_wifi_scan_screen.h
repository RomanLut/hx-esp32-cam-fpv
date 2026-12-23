#pragma once

struct ImDrawList;

namespace gs::imgui
{
// Draws the channel graph of the Wi-Fi scan mode; dimmed: the menu is open above it.
void drawWifiScanScreen(ImDrawList& draw_list, float width, float height, bool dimmed);
}
