#include "gs_vr_canvas.h"

#include <algorithm>
#include <cmath>

namespace gs::render
{

//===================================================================================
//===================================================================================
// The nearest even number.
static int roundToEven(float value)
{
    return 2 * static_cast<int>(std::lround(value * 0.5f));
}

//===================================================================================
//===================================================================================
// The two eyes mirror each other: what is cut from the left of the one is cut from the right of the other.
VrCanvas buildVrCanvas(int screen_width,
                       int screen_height,
                       ScreenAspectRatio screen_aspect,
                       float zoom,
                       float separation,
                       int frame_width,
                       int frame_height,
                       float video_aspect)
{
    VrCanvas canvas;
    const int half = screen_width / 2;
    if (half <= 0 || screen_height <= 0 || frame_width < 2 || frame_height <= 0 || zoom <= 0.0f)
    {
        return canvas;
    }
    const int offset = static_cast<int>(std::lround(separation * static_cast<float>(half)));
    const RectI rect = buildLetterboxedRect(offset, 0, half, screen_height, video_aspect, screen_aspect);
    const float width = static_cast<float>(rect.x2 - rect.x1) * zoom;
    const float height = static_cast<float>(rect.y2 - rect.y1) * zoom;
    const float left = static_cast<float>(rect.x1 + rect.x2) * 0.5f - width * 0.5f;
    const int first = std::max(0, static_cast<int>(std::lround(left)));
    const int end = std::min(half, static_cast<int>(std::lround(left + width)));
    if (end <= first || height <= 0.0f)
    {
        return canvas;
    }

    // Pixels of the picture for one of the screen.
    const float scale = static_cast<float>(frame_width) / width;
    const int most = frame_width / 2 * 2;
    canvas.eye_width = std::clamp(roundToEven(static_cast<float>(end - first) * scale), 2, most);
    canvas.frame_x[0] = std::clamp(roundToEven((static_cast<float>(first) - left) * scale), 0, most - canvas.eye_width);
    canvas.frame_x[1] = most - canvas.eye_width - canvas.frame_x[0];
    canvas.screen_x = first;
    canvas.screen_width = screen_width - 2 * first;
    canvas.width = 2 * canvas.eye_width;
    if (end < half)
    {
        // Pictures that are cut in the middle of the screen touch each other: no black line from rounding there.
        canvas.width = std::max(canvas.width, roundToEven(static_cast<float>(canvas.screen_width) * scale));
    }
    canvas.eye_x[1] = canvas.width - canvas.eye_width;
    canvas.top = static_cast<float>(rect.y1 + rect.y2) * 0.5f - height * 0.5f;
    canvas.height = height;
    canvas.frame_width = frame_width;
    canvas.frame_height = frame_height;
    return canvas;
}

}
