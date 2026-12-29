#pragma once

struct ImDrawData;

constexpr float kRuntimeMenuImageBrightness = 0.60f;

struct RuntimeMenuUiState
{
    bool visible = false;
    bool vr_mode = false;
    bool touch_nav_enabled = false;
    float surface_width = 0.0f;
    float surface_height = 0.0f;
    bool gs_recording = false;
    bool air_recording = false;
};

void drawRuntimeMenuOverlay(const RuntimeMenuUiState& state);
void drawRuntimeMenuTouchNav(const RuntimeMenuUiState& state);
// True while playback or its file browser owns the screen. Skip the live OSD in that case.
bool drawPlaybackOverlay(float overlay_width, float surface_height);
// OSD Flip: turns finished draw data by 180 degrees within the surface.
void rotateDrawData180(ImDrawData* draw_data, float surface_width, float surface_height);
