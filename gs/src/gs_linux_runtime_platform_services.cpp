#include "gs_linux_runtime_platform_services.h"
#include "linux_kms_video_layer.h"
#include "gs_linux_gpu_clock.h"

#include <arpa/inet.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ifaddrs.h>
#include <net/if.h>

#include "imgui.h"
#include "cpu_temp.h"
#include "utils/utils.h"
#include "gpio_buttons.h"
#include "gs_playback_manager.h"
#include "gs_recordings_storage.h"
#include "gs_linux_runtime.h"
#include "gs_runtime_config.h"
#include "gs_runtime_state.h"
#include "gs_linux_runtime_loop.h"
#include "core/transport_manager.h"
#include "gs_linux_transport_manager.h"

namespace
{

//===================================================================================
//===================================================================================
// Owns the Linux runtime platform services instance for explicit shared binding.
LinuxRuntimePlatformServices s_linux_runtime_platform_services;

//===================================================================================
//===================================================================================
// Clears Linux GPIO menu key state after uinput is recreated.
void releaseLinuxGPIOMenuKeys()
{
    ImGuiIO& io = ImGui::GetIO();
    const ImGuiKey keys[] =
    {
        ImGuiKey_Enter,
        ImGuiKey_KeypadEnter,
        ImGuiKey_LeftArrow,
        ImGuiKey_RightArrow,
        ImGuiKey_UpArrow,
        ImGuiKey_DownArrow,
        ImGuiKey_R,
        ImGuiKey_G
    };

    for (ImGuiKey key : keys)
    {
        io.AddKeyEvent(key, false);
    }
}

} // namespace

//===================================================================================
//===================================================================================
// Returns the shared Linux runtime platform services instance for explicit binding.
IRuntimePlatformServices& getLinuxRuntimePlatformServices()
{
    return s_linux_runtime_platform_services;
}

//===================================================================================
//===================================================================================
// Returns the current Linux CPU temperature in Celsius.
float LinuxRuntimePlatformServices::getCpuTemperatureCelsius() const
{
    return g_CPUTemp.getTemperature();
}

//===================================================================================
//===================================================================================
// Returns the current Linux IPv4 address of the active non-loopback interface.
std::string LinuxRuntimePlatformServices::getSystemIPv4() const
{
    struct ifaddrs* ifaddr = nullptr;
    if (getifaddrs(&ifaddr) != 0 || ifaddr == nullptr)
    {
        return "0.0.0.0";
    }

    std::string result = "0.0.0.0";
    for (struct ifaddrs* ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next)
    {
        if (ifa->ifa_addr == nullptr || ifa->ifa_addr->sa_family != AF_INET)
        {
            continue;
        }
        if ((ifa->ifa_flags & IFF_UP) == 0 || (ifa->ifa_flags & IFF_LOOPBACK) != 0)
        {
            continue;
        }

        char host[INET_ADDRSTRLEN] = {0};
        const auto* addr = reinterpret_cast<const sockaddr_in*>(ifa->ifa_addr);
        if (inet_ntop(AF_INET, &addr->sin_addr, host, sizeof(host)) != nullptr)
        {
            result = host;
            break;
        }
    }

    freeifaddrs(ifaddr);
    return result;
}

//===================================================================================
//===================================================================================
// Render-side video facts for the OpenIPC Statistics overlay: how the decoder's pictures
// reach the GPU, pictures shown in the last second and the longest frame interval.
// Called from the transport's process(), which runs on the render thread.
RuntimeVideoPipelineInfo LinuxRuntimePlatformServices::getVideoPipelineInfo() const
{
    RuntimeVideoPipelineInfo info;
    info.gpu_path = gs::kms::videoLayer().active() ? "fast path"
                  : s_decoder.isVideoTextureExternal() ? "dma-buf import"
                  : "RGB upload";
    info.shown_fps = static_cast<int>(video_fps);
    info.max_frame_interval_ms = linuxMaxFrameIntervalMs();
    return info;
}

//===================================================================================
//===================================================================================
// Returns the current output resolution and refresh rate, e.g. "1920x1080 60Hz", and whether
// the video takes the fast path (the KMS video layer), in every GS mode.
std::string LinuxRuntimePlatformServices::getDisplayModeSummary() const
{
    if (s_hal == nullptr)
    {
        return {};
    }

    const ImVec2 size = s_hal->get_display_size();
    const int refresh_rate = s_hal->get_refresh_rate();

    char buf[64];
    if (refresh_rate > 0)
    {
        std::snprintf(buf, sizeof(buf), "%dx%d %dHz",
                      static_cast<int>(size.x), static_cast<int>(size.y), refresh_rate);
    }
    else
    {
        std::snprintf(buf, sizeof(buf), "%dx%d",
                      static_cast<int>(size.x), static_cast<int>(size.y));
    }
    // Which path shows the video now: some settings need the GPU even with the layer on.
    return gs::kms::videoLayer().active() ? std::string(buf) + ", fast path" : std::string(buf);
}

//===================================================================================
//===================================================================================
// Modes the display can switch to while the GS runs; empty without the KMS video layer.
std::vector<DisplayVideoMode> LinuxRuntimePlatformServices::getVideoModes() const
{
    return s_hal->get_video_modes();
}

//===================================================================================
//===================================================================================
// Returns the output mode in use.
DisplayVideoMode LinuxRuntimePlatformServices::getActiveVideoMode() const
{
    const ImVec2 size = s_hal->get_display_size();
    return {static_cast<int>(size.x), static_cast<int>(size.y), s_hal->get_refresh_rate()};
}

//===================================================================================
//===================================================================================
// The menu asks from inside an ImGui frame, so the HAL switches before it starts the next one.
void LinuxRuntimePlatformServices::requestVideoMode(const DisplayVideoMode& mode)
{
    s_hal->request_video_mode(mode);
}

//===================================================================================
//===================================================================================
// True until the HAL has carried out the last requestVideoMode().
bool LinuxRuntimePlatformServices::isVideoModeChangePending() const
{
    return s_hal->is_video_mode_change_pending();
}

//===================================================================================
//===================================================================================
// Reports that Linux supports the extended screen-aspect menu variants.
bool LinuxRuntimePlatformServices::supportsCustomScreenAspectModes() const
{
    return true;
}

//===================================================================================
//===================================================================================
// Raspberry Pi boards (VideoCore GPU) default to GPU postprocessing. On the Pi Zero 2W the
// Cortex-A53 CPU deblock/dither threads could not keep up with 800x456@50 (only ~25 of 50
// fps displayed, glass-to-glass median 126 ms vs 81 ms with the GPU pass).
// Not the Raspberry Pi 4: its CPU keeps up with 1280x720 at 30 fps, while there copying a frame
// to a GPU texture (29 ms) and the GPU pass (28 ms) together take longer than a frame period.
bool LinuxRuntimePlatformServices::prefersGpuPostprocessingByDefault() const
{
    FILE* model_file = std::fopen("/proc/device-tree/model", "r");
    if (model_file == nullptr)
    {
        return false;
    }
    char model[128] = {};
    std::fread(model, 1, sizeof(model) - 1, model_file);
    std::fclose(model_file);
    return std::strstr(model, "Raspberry Pi") != nullptr && !isRaspberryPi4();
}

//===================================================================================
//===================================================================================
// The Radxa ZERO 3 enlarges all pictures on its processor without more latency, for a quarter of a core. Other boards
// were not tried.
bool LinuxRuntimePlatformServices::prefersSharpAnalogByDefault() const
{
    return isRadxaZero3();
}

//===================================================================================
//===================================================================================
// Applies Linux VSync immediately through the HAL backend.
void LinuxRuntimePlatformServices::setVsync(bool enabled)
{
    s_hal->set_vsync(enabled, true);
}

//===================================================================================
//===================================================================================
// Exits the Linux application: stops recording and playback, powers the radios down, then leaves.
// A hardware decoder must have ended its stream before the process is gone (LinuxH264Decoder).
// Runs on the main thread only (signals are turned into a request the main loop
// serves), because stopping Devourer takes locks and joins threads.
// Uses _Exit so "Exit to shell" and signal shutdown do not raise SIGABRT or dump core;
// the parent launch.sh / boot_selection.sh chain can return to a normal login shell.
// _Exit runs no destructors, so the transport manager is shut down explicitly first.
void LinuxRuntimePlatformServices::exitApp()
{
    if (s_recordingsStorage->isRecording())
    {
        s_recordingsStorage->toggleRecording(0, 0, "exit_app");
    }
    if (s_playbackManager != nullptr)
    {
        s_playbackManager->stopPlayback();
    }
    getLinuxTransportManager().shutdown();
    gs::linux_gpu_clock::restore();
    std::_Exit(0);
}

//===================================================================================
//===================================================================================
// Restarts Linux GPIO buttons using the existing platform controls.
void LinuxRuntimePlatformServices::restartGPIOButtons()
{
    gpio_buttons_stop();
    gpio_buttons_start();
    // SDL does not always deliver key-up events from a uinput device that was
    // destroyed while a GPIO key was held, so clear the menu keys explicitly.
    releaseLinuxGPIOMenuKeys();
}

//===================================================================================
//===================================================================================
// Invalidates the currently displayed Linux video frame and drops stale decoded output.
void LinuxRuntimePlatformServices::invalidateDisplayedVideoFrame()
{
    s_decoder.invalidate_displayed_frame();
    s_decoder.forgetKeptPicture();
}

//===================================================================================
//===================================================================================
// Applies the selected GS Wi-Fi channel by committing the new config immediately and
// deferring only the local raw-broadcast monitor retune when needed.
void LinuxRuntimePlatformServices::applyGroundStationWifiChannel(Ground2Air_Config_Packet& config)
{
    applyWifiChannelToSession(config);

    if (s_transportManager != nullptr &&
        s_transportManager->activeKind() == gs::core::TransportKind::RawBroadcast)
    {
        s_change_channel = Clock::now() + std::chrono::milliseconds(3000);
    }
}

//===================================================================================
//===================================================================================
// Applies the selected GS TX power to the active Linux transport.
void LinuxRuntimePlatformServices::applyGroundStationTxPower(Ground2Air_Config_Packet& /* config */)
{
    applyGSTxPowerToTransport(*s_transport);
}
