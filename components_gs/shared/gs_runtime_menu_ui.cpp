#include "gs_runtime_menu_ui.h"

#include "core/osd_menu_imgui_shared.h"
#include "gs_playback_manager.h"
#include "gs_runtime_config.h"
#include "gs_video_layout_shared.h"
#include "imgui.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <unordered_map>

namespace
{

ImVec4 toImGuiColor(float r, float g, float b, float a)
{
    return ImVec4(r, g, b, a);
}

struct TouchKeyRepeatState
{
    double next_repeat_time = 0.0;
};

void emitMenuKey(ImGuiKey key)
{
    ImGuiIO& io = ImGui::GetIO();
    io.AddKeyEvent(key, true);
    io.AddKeyEvent(key, false);
}

void handleTouchKeyRepeat(ImGuiKey key)
{
    static std::unordered_map<ImGuiID, TouchKeyRepeatState> repeat_states;

    const ImGuiID item_id = ImGui::GetItemID();
    TouchKeyRepeatState& repeat_state = repeat_states[item_id];
    const ImGuiIO& io = ImGui::GetIO();
    const double now = ImGui::GetTime();

    if (ImGui::IsItemActivated())
    {
        emitMenuKey(key);
        repeat_state.next_repeat_time = now + io.KeyRepeatDelay;
        return;
    }

    if (ImGui::IsItemActive())
    {
        if (now >= repeat_state.next_repeat_time)
        {
            emitMenuKey(key);
            repeat_state.next_repeat_time = now + io.KeyRepeatRate;
        }
        return;
    }

    repeat_state.next_repeat_time = 0.0;
}

} // namespace

//===================================================================================
//===================================================================================
// Select the playback overlay for every transport and platform. The file browser
// also pauses reception, but has no active timeline until a recording is selected.
bool drawPlaybackOverlay(float overlay_width, float surface_height)
{
    if (s_playbackManager == nullptr)
    {
        return false;
    }

    const PlaybackStatus status = s_playbackManager->status();
    if (!status.active || overlay_width <= 0.0f || surface_height <= 0.0f)
    {
        return status.active || isReceptionPaused();
    }

    namespace ui = gs::menu::imgui;
    // The overlay can be a single eye in VR. Reserve space for both clocks even
    // when the surface height would otherwise choose a larger font.
    float available_width = overlay_width;
    float center = overlay_width * 0.5f;
#if defined(__ANDROID__) && !defined(GS_HEADSET)
    // On touchscreens the bottom corners contain the recording and navigation buttons.
    const auto nav = gs::render::buildTouchNavPadLayout(static_cast<int>(overlay_width), static_cast<int>(surface_height));
    const float from = nav.margin + nav.size + nav.gap;
    const float to = nav.center_x - nav.gap;
    if (to > from)
    {
        available_width = to - from;
        center = (from + to) * 0.5f;
    }
#endif
    const float osd_scale = ui::calcOsdScale(surface_height);
    const float scale = std::min({osd_scale, available_width / 480.0f, surface_height / 540.0f});
    const float width = std::min({available_width, 920.0f * scale, std::max(440.0f * scale, overlay_width * 0.78f)});
    const float height = std::round(38.0f * scale);
    const float left = std::round(center - width * 0.5f);
    const float right = std::round(center + width * 0.5f);
    const float bottom = std::round(surface_height - 28.0f * scale);
    const float top = bottom - height;
    const float middle = top + height * 0.5f;
    ImDrawList* draw = ImGui::GetWindowDrawList();
    ImFont* font = ui::menuFont();
    const float size = font->FontSize * scale / osd_scale;
    const auto textWidth = [&](const std::string& text)
    {
        return font->CalcTextSizeA(size, FLT_MAX, 0.0f, text.c_str()).x;
    };
    const auto label = [&](float x, const std::string& text, ImU32 color)
    {
        const ImVec2 pos(std::round(x), std::round(middle - size * 0.5f));
        draw->AddText(font, size, pos, color, text.c_str());
    };
    draw->AddRectFilled(ImVec2(left, top), ImVec2(right, bottom), status.broken ? ui::kColorError : ui::kColorRow);
    if (status.broken)
    {
        const std::string error = "Broken Video Sequence";
        label(center - textWidth(error) * 0.5f, error, ui::kColorName);
        return true;
    }

    const float badge = std::round(90.0f * scale);
    const std::string state = status.at_end ? "End" : status.speed_multiplier == 0 ? "Paused" :
                              std::to_string(status.speed_multiplier) + "x";
    draw->AddRectFilled(ImVec2(left, top), ImVec2(left + badge, bottom), ui::kColorSelected);
    label(left + (badge - textWidth(state)) * 0.5f, state, ui::kColorSelectedText);

    const float gap = std::round(14.0f * scale);
    const uint32_t elapsed = status.at_end && status.total_ms ? status.total_ms : status.current_ms;
    const std::string current = PlaybackManager::formatPlaybackTime(elapsed);
    const std::string total = status.total_ms ? PlaybackManager::formatPlaybackTime(status.total_ms) : "--:--:--";
    const float current_x = left + badge + gap;
    const float total_x = right - gap - textWidth(total);
    label(current_x, current, ui::kColorName);
    label(total_x, total, ui::kColorName);

    const float start = std::round(current_x + textWidth(current) + gap);
    const float end = std::round(total_x - gap);
    const float radius = 3.0f * scale;
    const float position = start + (end - start) * status.progress();
    draw->AddRectFilled(ImVec2(start, middle - radius), ImVec2(end, middle + radius), IM_COL32(110, 117, 125, 255), radius);
    if (status.total_frames || status.total_ms || status.at_end)
    {
        draw->AddRectFilled(ImVec2(start, middle - radius), ImVec2(position, middle + radius), ui::kColorSelected, radius);
        draw->AddCircleFilled(ImVec2(position, middle), 6.0f * scale, ui::kColorSelected);
    }
    return true;
}

//===================================================================================
//===================================================================================
// Maintains the transparent fullscreen menu input surface for touch platforms.
// Video dimming is folded into the final image shader to avoid a fullscreen blend pass.
void drawRuntimeMenuOverlay(const RuntimeMenuUiState& state)
{
    if (!state.visible)
    {
        return;
    }

    const float surface_width = state.surface_width > 0.0f ? state.surface_width : ImGui::GetIO().DisplaySize.x;
    const float surface_height = state.surface_height > 0.0f ? state.surface_height : ImGui::GetIO().DisplaySize.y;

    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(surface_width, surface_height), ImGuiCond_Always);
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration |
                             ImGuiWindowFlags_NoMove |
                             ImGuiWindowFlags_NoSavedSettings |
                             ImGuiWindowFlags_NoBackground |
                             ImGuiWindowFlags_NoBringToFrontOnFocus;
    if (!state.touch_nav_enabled)
    {
        flags |= ImGuiWindowFlags_NoInputs;
    }

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 0.0f);
    ImGui::Begin("RUNTIME_MENU_OVERLAY", nullptr, flags);

    ImGui::End();
    ImGui::PopStyleVar(2);
}

//===================================================================================
//===================================================================================
// Draws the runtime touch navigation pad above the menu when touch input is enabled.
void drawRuntimeMenuTouchNav(const RuntimeMenuUiState& state)
{
#ifdef GS_HEADSET
    // Headsets have no touch screen; the touch navigation pad is never drawn.
    (void)state;
    return;
#else
    if (!state.visible || !state.touch_nav_enabled)
    {
        return;
    }

    const float surface_width = state.surface_width > 0.0f ? state.surface_width : ImGui::GetIO().DisplaySize.x;
    const float surface_height = state.surface_height > 0.0f ? state.surface_height : ImGui::GetIO().DisplaySize.y;
    const float layout_width = state.vr_mode ? (surface_width * 0.5f) : surface_width;
    const gs::render::NavPadLayout nav = gs::render::buildTouchNavPadLayout(static_cast<int>(layout_width),
                                                                            static_cast<int>(surface_height));
    const ImVec2 nav_size(nav.size, nav.size);
    const ImVec4 active_bg = toImGuiColor(0.16f, 0.20f, 0.26f, 0.92f);
    const ImVec4 back_bg = toImGuiColor(0.22f, 0.18f, 0.18f, 0.92f);
    const ImVec4 right_bg = toImGuiColor(0.18f, 0.27f, 0.18f, 0.92f);

    auto draw_nav_pad_window = [&](const char* window_name, float origin_x, bool interactive)
    {
        ImGui::SetNextWindowPos(ImVec2(origin_x, 0.0f), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(layout_width, surface_height), ImGuiCond_Always);
        ImGui::SetNextWindowFocus();
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 0.0f);
        ImGui::Begin(window_name,
                     nullptr,
                     ImGuiWindowFlags_NoDecoration |
                         ImGuiWindowFlags_NoMove |
                         ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoBackground);

        auto draw_button = [&](const char* label, float x, float y, const ImVec4& bg, ImGuiKey key)
        {
            ImGui::SetCursorPos(ImVec2(x, y));
            ImGui::PushStyleColor(ImGuiCol_Button, bg);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, bg);
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, bg);
            ImGui::Button(label, nav_size);
            if (interactive)
            {
                // Touch nav buttons synthesize short key pulses. They are not
                // held as real ImGui keys, so repeat must be generated while
                // the drawn button remains active.
                handleTouchKeyRepeat(key);
            }
            ImGui::PopStyleColor(3);
        };

        draw_button("UP", nav.center_x, nav.up_y, active_bg, ImGuiKey_UpArrow);
        draw_button("LEFT", nav.left_x, nav.mid_y, back_bg, ImGuiKey_LeftArrow);
        draw_button("RIGHT", nav.right_x, nav.mid_y, right_bg, ImGuiKey_RightArrow);
        draw_button("DOWN", nav.center_x, nav.down_y, active_bg, ImGuiKey_DownArrow);

        // The center cell stays visually empty while still emitting the same Enter key as the renderer tap dispatch.
        ImGui::SetCursorPos(ImVec2(nav.center_x, nav.mid_y));
        ImGui::InvisibleButton("CENTER_ENTER", nav_size);
        if (interactive)
        {
            handleTouchKeyRepeat(ImGuiKey_Enter);
        }

        ImGui::End();
        ImGui::PopStyleVar(2);
    };

    draw_nav_pad_window("RUNTIME_MENU_NAV_PAD", 0.0f, true);

    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(layout_width, surface_height), ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 0.0f);
    ImGui::Begin("RUNTIME_MENU_REC_BUTTONS",
                 nullptr,
                 ImGuiWindowFlags_NoDecoration |
                     ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoBackground);

    {
        const ImVec4 rec_active_bg = toImGuiColor(0.55f, 0.10f, 0.10f, 0.92f);
        const ImVec4 rec_idle_bg   = toImGuiColor(0.20f, 0.20f, 0.20f, 0.92f);

        auto draw_rec_button = [&](const char* label, float x, float y, bool recording, ImGuiKey key)
        {
            const ImVec4& bg = recording ? rec_active_bg : rec_idle_bg;
            ImGui::SetCursorPos(ImVec2(x, y));
            ImGui::PushStyleColor(ImGuiCol_Button, bg);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, bg);
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, bg);
            ImGui::Button(label, nav_size);
            if (ImGui::IsItemActivated())
            {
                emitMenuKey(key);
            }
            ImGui::PopStyleColor(3);
        };

        draw_rec_button("AIR\nREC", nav.margin, nav.mid_y,  state.air_recording, ImGuiKey_R);
        draw_rec_button("GS\nREC",  nav.margin, nav.down_y, state.gs_recording, ImGuiKey_G);
    }

    ImGui::End();
    ImGui::PopStyleVar(2);
#endif
}

//===================================================================================
//===================================================================================
// Turns finished ImGui draw data by 180 degrees within the surface (OSD Flip). Taps have to
// be turned the same way before they are matched with what was drawn.
void rotateDrawData180(ImDrawData* draw_data, float surface_width, float surface_height)
{
    if (draw_data == nullptr)
    {
        return;
    }

    for (int n = 0; n < draw_data->CmdListsCount; n++)
    {
        ImDrawList* cmd_list = draw_data->CmdLists[n];
        for (ImDrawVert& vertex : cmd_list->VtxBuffer)
        {
            vertex.pos.x = surface_width - vertex.pos.x;
            vertex.pos.y = surface_height - vertex.pos.y;
        }

        for (ImDrawCmd& cmd : cmd_list->CmdBuffer)
        {
            const ImVec4 clip = cmd.ClipRect;
            cmd.ClipRect = ImVec4(surface_width - clip.z,
                                  surface_height - clip.w,
                                  surface_width - clip.x,
                                  surface_height - clip.y);
        }
    }
}
