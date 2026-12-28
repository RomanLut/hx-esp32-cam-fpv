#pragma once

#include "gs_video_layout_shared.h"

// The picture of the VR mode for a display controller: both eyes side by side in one buffer that is scaled to the screen
// as a whole. The controller of the Raspberry Pi takes only one change of a plane per refresh, so a plane for each eye would
// halve the rate, and drawing with the GPU needs a copy of the picture into a texture, which takes most of the time there.
namespace gs::render
{

//===================================================================================
//===================================================================================
// Where the parts of the picture go. Both eyes show the same rows. All positions in the buffer and in the picture are even,
// as pictures with one pair of colours for 2x2 pixels need it.
struct VrCanvas
{
    // The picture that is copied into it.
    int frame_width = 0;
    int frame_height = 0;
    // Of the buffer, which has the rows of the picture. 0: there is none.
    int width = 0;
    // For the left and the right eye: the first column of the picture that is visible, and where it goes in the buffer.
    int frame_x[2] = {};
    int eye_x[2] = {};
    int eye_width = 0;
    // The columns of the screen that the buffer covers.
    int screen_x = 0;
    int screen_width = 0;
    // The rows of the screen, which may lie outside of it.
    float top = 0.0f;
    float height = 0.0f;

    bool operator==(const VrCanvas& other) const
    {
        return frame_width == other.frame_width && frame_height == other.frame_height && width == other.width &&
               frame_x[0] == other.frame_x[0] && eye_x[1] == other.eye_x[1] && eye_width == other.eye_width &&
               screen_x == other.screen_x && screen_width == other.screen_width && top == other.top && height == other.height;
    }
};

// The same places as those of the GPU path (drawVideoInViewport): each eye has half of the screen, the picture is fitted
// into it, zoomed, moved by "separation" halves towards the middle and cut at the edges of its half. "width" is 0 when
// nothing is visible.
VrCanvas buildVrCanvas(int screen_width,
                       int screen_height,
                       ScreenAspectRatio screen_aspect,
                       float zoom,
                       float separation,
                       int frame_width,
                       int frame_height,
                       float video_aspect);

}
