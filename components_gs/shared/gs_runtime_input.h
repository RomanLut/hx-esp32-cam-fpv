#pragma once

#include <utility>

#include "core/osd_menu_common.h"
#include "packets.h"
#include "gs_analog_radio.h"
#include "gs_analog_sample_recorder.h"
#include "gs_analog_search.h"
#include "gs_avatar_settings.h"
#include "gs_camera_calibration_shared.h"
#include "gs_playback_manager.h"
#include "gs_recordings_storage.h"
#include "gs_runtime_config.h"
#include "gs_shared_runtime.h"
#include "imgui.h"

namespace gs::runtime
{

//===================================================================================
//===================================================================================
// True while the active transport talks to an esp32 air unit (its config packet,
// resolution and air recording exist); false in the OpenIPC, Analog and Walksnail Avatar modes.
inline bool airUnitControlsApply()
{
    const gs::core::TransportKind kind = currentTransportKind();
    return !gs::core::isOpenIpcTransportKind(kind) && kind != gs::core::TransportKind::Analog &&
           kind != gs::core::TransportKind::Avatar;
}

//===================================================================================
//===================================================================================
// Handles shared ground and air recording keys from the current ImGui frame.
inline bool handleRecordingKeysFromImGui(Ground2Air_Config_Packet& config, const char* gs_record_reason)
{
    if (gs::calibration::isActive())
    {
        return gs::calibration::handleCalibrationKeysFromImGui();
    }

    if (ImGui::IsKeyPressed(ImGuiKey_R, false))
    {
        if (airUnitControlsApply())
        {
            config.misc.air_record_btn++;
        }
        else if (currentTransportKind() == gs::core::TransportKind::Analog)
        {
            // There is no air unit that could record. Only the Oculus Go offers this.
            gs::analog::sampleRecorder().toggle();
        }
        else if (currentTransportKind() == gs::core::TransportKind::Avatar)
        {
            gs::avatar::toggleVtxRecording();
        }
        return true;
    }

    if (ImGui::IsKeyPressed(ImGuiKey_G, false))
    {
        if (s_recordingsStorage != nullptr)
        {
            s_recordingsStorage->toggleRecording(0, 0, gs_record_reason);
        }
        return true;
    }

    return false;
}

//===================================================================================
//===================================================================================
// Any key stops a running search for analog cameras, and does nothing else. To be called once per frame.
inline bool handleAnalogSearchKeysFromImGui()
{
    // The search ends on another thread. A key that comes right after its end was pressed to stop it, as
    // the last picture still showed it running.
    static bool s_running_before = false;
    const bool running = gs::analog::searchWanted();
    const bool was_running = std::exchange(s_running_before, running);
    if (!running && !was_running)
    {
        return false;
    }
    for (int key = ImGuiKey_NamedKey_BEGIN; key < ImGuiKey_NamedKey_END; key++)
    {
        if (ImGui::IsKeyPressed(static_cast<ImGuiKey>(key), false))
        {
            gs::analog::cancelSearch();
            s_running_before = false;
            return true;
        }
    }
    return false;
}

//===================================================================================
//===================================================================================
// Left and right step through the analog channels, in the order of the menu.
inline bool handleAnalogChannelKeysFromImGui()
{
    const int step = (ImGui::IsKeyPressed(ImGuiKey_RightArrow) ? 1 : 0) - (ImGui::IsKeyPressed(ImGuiKey_LeftArrow) ? 1 : 0);
    if (step == 0)
    {
        return false;
    }
    const int count = static_cast<int>(gs::analog::channels().size());
    gs::analog::selectChannel((gs::analog::selectedChannel() + step + count) % count);
    s_settingsStorage.saveGroundStationConfig();
    return true;
}

//===================================================================================
//===================================================================================
// Handles shared left/right resolution cycling from the current ImGui frame.
inline bool handleResolutionCycleKeysFromImGui(Ground2Air_Config_Packet& config)
{
    if (!airUnitControlsApply())
    {
        // OpenIPC: the camera's resolution is set on the camera, not in the esp32 config. Analog:
        // it has none.
        return false;
    }
    bool reset_resolution = false;

    if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow))
    {
        bool found = false;
        for (int i = 0; i < gs::menu::getResolutionCycleSize(); i++)
        {
            if (config.camera.resolution == gs::menu::getResolutionCycleValue(i))
            {
                if (i != 0)
                {
                    config.camera.resolution = gs::menu::getResolutionCycleValue(i - 1);
                    commitGround2AirConfig(config);
                }
                found = true;
                break;
            }
        }
        reset_resolution |= !found;
    }

    if (ImGui::IsKeyPressed(ImGuiKey_RightArrow))
    {
        bool found = false;
        for (int i = 0; i < gs::menu::getResolutionCycleSize(); i++)
        {
            if (config.camera.resolution == gs::menu::getResolutionCycleValue(i))
            {
                if (i != gs::menu::getResolutionCycleSize() - 1)
                {
                    config.camera.resolution = gs::menu::getResolutionCycleValue(i + 1);
                    commitGround2AirConfig(config);
                }
                found = true;
                break;
            }
        }
        reset_resolution |= !found;
    }

    if (reset_resolution)
    {
        config.camera.resolution = gs::menu::getDefaultCyclingResolution();
        commitGround2AirConfig(config);
    }

    return reset_resolution ||
           ImGui::IsKeyPressed(ImGuiKey_LeftArrow) ||
           ImGui::IsKeyPressed(ImGuiKey_RightArrow);
}

//===================================================================================
//===================================================================================
// Handles shared playback controls. Down/Up jump five seconds back/forward in AVI and MP4.
template <typename OpenPlaybackMenu, typename OpenPlaybackDeleteMenu>
bool handlePlaybackKeysFromImGui(PlaybackManager* playback_manager,
                                 OpenPlaybackMenu open_playback_menu,
                                 OpenPlaybackDeleteMenu open_playback_delete_menu)
{
    if (playback_manager == nullptr || !playback_manager->status().active)
    {
        return false;
    }

    if (ImGui::IsKeyPressed(ImGuiKey_R, false))
    {
        open_playback_delete_menu();
        return true;
    }

    if (ImGui::IsKeyPressed(ImGuiKey_G, false))
    {
        return true;
    }

    if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow, false))
    {
        playback_manager->decreaseSpeed();
        return true;
    }

    if (ImGui::IsKeyPressed(ImGuiKey_RightArrow, false))
    {
        playback_manager->increaseSpeed();
        return true;
    }

    if (ImGui::IsKeyPressed(ImGuiKey_Space, false))
    {
        if (playback_manager->status().speed_multiplier != 0)
            playback_manager->togglePaused();
        else
            playback_manager->stepForward();
        return true;
    }

    const bool up = ImGui::IsKeyPressed(ImGuiKey_UpArrow, false);
    const bool down = ImGui::IsKeyPressed(ImGuiKey_DownArrow, false);
    if ((up || down) && playback_manager->seekRelative(up ? 5000 : -5000))
    {
        return true;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Enter, false) ||
        ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false) || up || down)
    {
        playback_manager->stopPlayback();
        open_playback_menu();
        return true;
    }

    return false;
}

} // namespace gs::runtime
