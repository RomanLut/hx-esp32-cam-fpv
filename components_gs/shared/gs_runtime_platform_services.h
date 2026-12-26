#pragma once

#include <string>
#include <vector>

#include "gs_analog_radio.h"
#include "gs_display_mode.h"
#include "packets.h"

//===================================================================================
//===================================================================================
// Render-side video facts for the OpenIPC Statistics overlay.
struct RuntimeVideoPipelineInfo
{
    // How decoded pictures reach the screen ("fast path" without the GPU, "dma-buf import",
    // "RGB upload"); empty when the platform does not report it.
    std::string gpu_path;
    // Pictures shown in the last second, -1 when the platform does not count them.
    int shown_fps = -1;
    // Longest render-loop frame interval of the last second, 0 when not measured.
    float max_frame_interval_ms = 0.0f;
};

//===================================================================================
//===================================================================================
// Exposes platform-specific runtime services needed by shared UI and menu code.
class IRuntimePlatformServices
{
public:
    virtual ~IRuntimePlatformServices() = default;

    virtual float getCpuTemperatureCelsius() const = 0;
    virtual std::string getSystemIPv4() const = 0;
    // Human-readable current output mode, e.g. "1920x1080 60Hz". Empty when the
    // platform has no meaningful fixed display mode to report.
    virtual std::string getDisplayModeSummary() const { return {}; }
    // True when the platform opens the display in GroundStationConfig::videoModeWidth/Height
    // at start, so the Screen menu offers "Video Mode" (Linux GS).
    virtual bool supportsVideoModeSelection() const { return false; }
    // Modes the display can switch to while the GS runs (Radxa); empty when a new Video Mode
    // needs a restart.
    virtual std::vector<DisplayVideoMode> getVideoModes() const { return {}; }
    virtual DisplayVideoMode getActiveVideoMode() const { return {}; }
    // Switches to one of getVideoModes() before the next frame, with a refresh rate of 0 (Auto) to the
    // rate that suits the camera, also when the camera changes later. When it is no longer pending,
    // getActiveVideoMode() tells whether the display took it.
    virtual void requestVideoMode(const DisplayVideoMode& mode) { (void)mode; }
    virtual bool isVideoModeChangePending() const { return false; }
    // Render-side video facts for the OpenIPC Statistics overlay; {} when unknown.
    virtual RuntimeVideoPipelineInfo getVideoPipelineInfo() const { return {}; }
    virtual bool supportsCustomScreenAspectModes() const = 0;
    virtual bool supportsPipelineModeSelection() const { return false; }
    // True when the video decoder can deblock and dither on the CPU
    // (PostprocessingState::cpu_postprocessing).
    virtual bool supportsCpuPostprocessing() const { return false; }
    // True when "Postprocessing on" should default to the GPU artifact pass even though
    // CPU postprocessing is supported (used when gs.ini has no postprocessing_location).
    virtual bool prefersGpuPostprocessingByDefault() const { return false; }
    // True when "Upscaling" of the Analog mode should default to Sharp
    // (used when gs.ini has no analog_sharp_scaling).
    virtual bool prefersSharpAnalogByDefault() const { return gs::analog::PictureSettings().sharp_scaling; }
    virtual void setVsync(bool enabled) = 0;
    virtual void exitApp() = 0;
    virtual bool supportsGPIOKeys() const { return true; }
    virtual void restartGPIOButtons() = 0;
    virtual void invalidateDisplayedVideoFrame() = 0;
    virtual void applyGroundStationWifiChannel(Ground2Air_Config_Packet& config) = 0;
    virtual void applyGroundStationTxPower(Ground2Air_Config_Packet& config) = 0;
};

extern IRuntimePlatformServices* s_RuntimePlatformServices;
