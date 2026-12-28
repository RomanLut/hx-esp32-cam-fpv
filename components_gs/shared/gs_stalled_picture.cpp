#include "gs_stalled_picture.h"

#include <algorithm>
#include <cmath>

#include "gs_analog_radio.h"
#include "gs_playback_manager.h"
#include "gs_runtime_config.h"
#include "imgui.h"

namespace gs::imgui
{

//===================================================================================
//===================================================================================
void PictureAge::update(uint64_t pictures, Clock::time_point now)
{
    if (m_pictures && *m_pictures != pictures)
    {
        m_last = now;
    }
    m_pictures = pictures;
}

//===================================================================================
//===================================================================================
bool PictureAge::isOld(Clock::time_point now) const
{
    constexpr std::chrono::milliseconds kOld(1000);
    return m_last && now - *m_last > kOld;
}

//===================================================================================
//===================================================================================
bool isPictureStalled(const PictureAge& age, Clock::time_point now)
{
    const gs::core::TransportKind kind = currentTransportKind();
    if (gs::core::isMeasurementTransportKind(kind) || (s_playbackManager != nullptr && s_playbackManager->status().active))
    {
        return false;
    }
    return kind == gs::core::TransportKind::Analog ? gs::analog::pictureStalled() : age.isOld(now);
}

//===================================================================================
//===================================================================================
// Draws a red frame just inside a rectangle that is scaled around its middle by zoom, or at the edge of the screen where
// the rectangle is larger.
void drawStalledPictureFrame(ImDrawList& draw_list, const PictureRect& picture, float zoom, float screen_width, float screen_height)
{
    constexpr float kThickness = 1.0f / 180.0f;               // of the height of the screen
    constexpr ImU32 kColor = IM_COL32(230, 30, 30, 255);
    const float middle_x = picture.x + picture.width / 2;
    const float middle_y = picture.y + picture.height / 2;
    const float left = std::round(std::max(middle_x - picture.width * zoom / 2, 0.0f));
    const float right = std::round(std::min(middle_x + picture.width * zoom / 2, screen_width));
    const float top = std::round(std::max(middle_y - picture.height * zoom / 2, 0.0f));
    const float bottom = std::round(std::min(middle_y + picture.height * zoom / 2, screen_height));
    const float thickness = std::max(std::round(screen_height * kThickness), 2.0f);
    if (right - left <= 2 * thickness || bottom - top <= 2 * thickness)
    {
        return;
    }
    draw_list.AddRectFilled(ImVec2(left, top), ImVec2(right, top + thickness), kColor);
    draw_list.AddRectFilled(ImVec2(left, bottom - thickness), ImVec2(right, bottom), kColor);
    draw_list.AddRectFilled(ImVec2(left, top + thickness), ImVec2(left + thickness, bottom - thickness), kColor);
    draw_list.AddRectFilled(ImVec2(right - thickness, top + thickness), ImVec2(right, bottom - thickness), kColor);
}

} // namespace gs::imgui
