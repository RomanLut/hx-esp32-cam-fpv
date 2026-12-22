#pragma once

#include <string>

#include "packets.h"

//===================================================================================
//===================================================================================
// Render-side video facts for the OpenIPC Statistics overlay.
struct RuntimeVideoPipelineInfo
{
    // How decoded pictures reach the GPU ("dma-buf import", "RGB upload"); empty when
    // the platform does not report it.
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
    // True when the display controller can show the video without the GPU
    // (GroundStationConfig::videoLayer), so the Screen menu offers "Video Layer".
    virtual bool supportsVideoLayer() const { return false; }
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
    virtual void setVsync(bool enabled) = 0;
    virtual void exitApp() = 0;
    virtual bool supportsGPIOKeys() const { return true; }
    virtual void restartGPIOButtons() = 0;
    virtual void invalidateDisplayedVideoFrame() = 0;
    virtual void applyGroundStationWifiChannel(Ground2Air_Config_Packet& config) = 0;
    virtual void applyGroundStationTxPower(Ground2Air_Config_Packet& config) = 0;
};

extern IRuntimePlatformServices* s_RuntimePlatformServices;
