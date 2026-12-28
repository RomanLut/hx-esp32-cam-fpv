#pragma once

#include <cstdint>
#include <optional>

#include "../../components/common/Clock.h"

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

//===================================================================================
//===================================================================================
// Notices that no new picture comes. The last one stays on the screen then, in all modes.
class PictureAge
{
public:
    // Once for each drawing: a number that changes with each new picture.
    void update(uint64_t pictures, Clock::time_point now);
    // Not before the first picture.
    bool isOld(Clock::time_point now) const;

private:
    std::optional<uint64_t> m_pictures;
    std::optional<Clock::time_point> m_last;
};

// Whether the picture on the screen needs the red frame: not in a playback, which may be paused, nor in the modes without
// a picture. In the Analog mode the receiver knows it better, as it shows snow for some seconds first.
bool isPictureStalled(const PictureAge& age, Clock::time_point now);

// The red frame that marks a picture as an old one.
void drawStalledPictureFrame(ImDrawList& draw_list, const PictureRect& picture, float zoom, float screen_width, float screen_height);

} // namespace gs::imgui
