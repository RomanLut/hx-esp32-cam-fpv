#pragma once

struct ImDrawList;

namespace gs::imgui
{
void drawFieldBackground(ImDrawList& draw_list, float width, float height, float brightness);
void drawNoVideoBackground(float width, float height, bool have_video, bool menu_visible);
}
