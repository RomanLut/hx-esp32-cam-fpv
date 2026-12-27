#pragma once

struct ImDrawList;

namespace gs::imgui
{

//===================================================================================
//===================================================================================
// Where the picture is on the screen, in pixels, before the screen zoom.
struct PictureRect
{
    float x = 0.0f;
    float y = 0.0f;
    float width = 0.0f;
    float height = 0.0f;
};

// The red frame that marks a picture as an old one.
void drawStalledPictureFrame(ImDrawList& draw_list, const PictureRect& picture, float zoom, float screen_width, float screen_height);

} // namespace gs::imgui
