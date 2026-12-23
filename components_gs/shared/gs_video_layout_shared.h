#pragma once

#include "gs_shared_state.h"

namespace gs::render
{
//===================================================================================
//===================================================================================
// Integer rectangle defined by two corner points.
struct RectI
{
    int x1 = 0;
    int y1 = 0;
    int x2 = 0;
    int y2 = 0;
};

//===================================================================================
//===================================================================================
// Describes the position, size, and UV coordinates of a rendered video quad.
struct VideoQuad
{
    float x = 0.0f;
    float y = 0.0f;
    float width = 0.0f;
    float height = 0.0f;
    float u0 = 0.0f;
    float v0 = 1.0f;
    float u1 = 1.0f;
    float v1 = 0.0f;
    // Image Flip: drawn turned by 180 degrees around the quad's centre. The texture
    // coordinates stay those of the unturned picture, because lens correction and
    // stabilization work in camera coordinates.
    bool rotated_180 = false;
};

//===================================================================================
//===================================================================================
// Computed positions and dimensions for the touch navigation pad cells.
struct NavPadLayout
{
    float size = 0.0f;
    float gap = 0.0f;
    float margin = 0.0f;
    float left_x = 0.0f;
    float right_x = 0.0f;
    float center_x = 0.0f;
    float up_y = 0.0f;
    float mid_y = 0.0f;
    float down_y = 0.0f;
};

//===================================================================================
//===================================================================================
// Part of a decoded frame that is shown on screen. The camera rounds 16:9 frame
// heights up to the JPEG 8-row grid (800x450 is sent as 800x456), so those extra
// rows are hidden, split between top and bottom, and the frame is laid out as
// exact 16:9. All other frames are shown whole.
struct DisplayFrameWindow
{
    int visible_height = 0; // frame rows that are shown
    float v_top = 0.0f;     // normalized texture row where the shown part starts
    float v_bottom = 1.0f;  // normalized texture row where the shown part ends
};

DisplayFrameWindow getDisplayFrameWindow(int frame_width, int frame_height);
NavPadLayout buildTouchNavPadLayout(int surface_width, int surface_height);
RectI buildLetterboxedRect(int origin_x,
                           int origin_y,
                           int rect_width,
                           int rect_height,
                           float video_aspect,
                           ScreenAspectRatio screen_aspect_ratio);
VideoQuad buildVideoQuad(float rect_x,
                         float rect_y,
                         float rect_width,
                         float rect_height,
                         int frame_width,
                         int frame_height,
                         int screen_mode);

//===================================================================================
//===================================================================================
// Axis-aligned ROI rectangle in the same screen pixel space as VideoQuad x/y.
struct StabilizationRoiScreenRect
{
    float min_x = 0.0f;
    float min_y = 0.0f;
    float max_x = 0.0f;
    float max_y = 0.0f;
};

bool computeStabilizationRoiScreenRect(float layout_rect_x,
                                       float layout_rect_y,
                                       float layout_rect_w,
                                       float layout_rect_h,
                                       int frame_width,
                                       int frame_height,
                                       int screen_mode,
                                       float screen_zoom,
                                       float roi_divisor,
                                       StabilizationRoiScreenRect& out_rect);

bool computeStabilizationRoiScreenRectLetterboxed(int layout_quad_x,
                                                  int layout_y,
                                                  int layout_width,
                                                  int layout_height,
                                                  float video_aspect,
                                                  ScreenAspectRatio screen_aspect_ratio,
                                                  float screen_zoom,
                                                  int frame_width,
                                                  int frame_height,
                                                  float roi_divisor,
                                                  StabilizationRoiScreenRect& out_rect);
}
