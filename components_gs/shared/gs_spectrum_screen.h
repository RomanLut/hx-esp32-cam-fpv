#pragma once

struct ImDrawList;

namespace gs::imgui
{
// Needs the GL context current: the waterfall and the picture are textures.
void drawSpectrumScreen(ImDrawList& draw_list, float width, float height, bool dimmed);
// The GL context was replaced: the textures of the old one are gone.
void forgetSpectrumTextures();
// Down shows the next band, left and right choose the signal. Returns false when none of them
// was pressed; up is not taken and opens the menu.
bool handleSpectrumKeysFromImGui();
}
