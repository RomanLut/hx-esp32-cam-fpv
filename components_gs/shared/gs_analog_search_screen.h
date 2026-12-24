#pragma once

struct ImDrawList;

namespace gs::imgui
{
// Draws the scale of the running or just ended search for analog cameras over the picture; nothing
// without a search.
void drawAnalogSearch(ImDrawList& draw_list, float width, float height);
}
