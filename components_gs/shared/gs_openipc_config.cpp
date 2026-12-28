#include "gs_openipc_config.h"

#include <algorithm>

OpenIpcConfig s_openipcConfig;
IOpenIpcControl* s_openipcControl = nullptr;

namespace
{

constexpr int kOsdCols = 53;
constexpr int kOsdRows = 20;

//===================================================================================
//===================================================================================
// Default layout of one element: label, show flag and position.
struct DefaultElement
{
    const char* name;
    bool show;
    int x;
    int y;
};

// Positions on the 53x20 grid: status top left, battery bottom left, navigation bottom
// right, messages bottom centre.
const DefaultElement kDefaults[static_cast<int>(OpenIpcOsdElement::Count)] = {
    {"Flight Mode", true, 22, 1},
    {"Armed", true, 22, 2},
    {"Voltage", true, 1, 17},
    {"Current", true, 1, 18},
    {"Battery %", true, 9, 17},
    {"Consumed", true, 9, 18},
    {"Satellites", true, 1, 1},
    {"Altitude", true, 43, 9},
    {"Speed", true, 1, 9},
    {"Climb", true, 43, 10},
    {"Heading", true, 24, 3},
    {"Throttle", true, 1, 10},
    {"Home Distance", true, 40, 17},
    {"Position", false, 32, 18},
    {"RC RSSI", true, 1, 2},
    {"Attitude", false, 20, 14},
    {"Message", true, 10, 15},
};

}

//===================================================================================
//===================================================================================
// Builds the default settings.
OpenIpcConfig::OpenIpcConfig()
{
    resetOpenIpcOsdLayout(*this);
}

//===================================================================================
//===================================================================================
// Returns the menu label of an element.
const char* openIpcOsdElementName(OpenIpcOsdElement element)
{
    const int index = static_cast<int>(element);
    if (index < 0 || index >= static_cast<int>(OpenIpcOsdElement::Count))
    {
        return "?";
    }
    return kDefaults[index].name;
}

//===================================================================================
//===================================================================================
// Restores the default MAVLink OSD layout.
void resetOpenIpcOsdLayout(OpenIpcConfig& config)
{
    for (int i = 0; i < static_cast<int>(OpenIpcOsdElement::Count); i++)
    {
        config.osd[i].show = kDefaults[i].show;
        config.osd[i].x = kDefaults[i].x;
        config.osd[i].y = kDefaults[i].y;
    }
}

//===================================================================================
//===================================================================================
// Clamps loaded values to their valid ranges.
void sanitizeOpenIpcConfig(OpenIpcConfig& config)
{
    config.wifi_channel = std::clamp(config.wifi_channel, 1, 177);
    config.bandwidth_mhz = config.bandwidth_mhz >= 40 ? 40 : 20;
    config.tx_power = std::clamp(config.tx_power, 1, 63);
    config.tx_mcs = std::clamp(config.tx_mcs, 0, 7);
    if (config.apfpv_adapter < 0 || config.apfpv_adapter > OpenIpcConfig::kApfpvAdapterCount)
    {
        config.apfpv_adapter = 0;
    }
    config.apfpv_channel = std::clamp(config.apfpv_channel, 1, 177);
    config.apfpv_max_width_mhz = config.apfpv_max_width_mhz >= 80   ? 80
                                 : config.apfpv_max_width_mhz >= 40 ? 40
                                                                    : 20;
    if (config.apfpv_ssid.empty() || config.apfpv_ssid.size() > 32)
    {
        config.apfpv_ssid = "OpenIPC";
    }
    for (OpenIpcOsdElementLayout& element : config.osd)
    {
        element.x = std::clamp(element.x, 0, kOsdCols - 1);
        element.y = std::clamp(element.y, 0, kOsdRows - 1);
    }
}


//===================================================================================
//===================================================================================
// The camera_passwords list split at the commas, empty entries left out.
std::vector<std::string> splitOpenIpcCameraPasswords(const std::string& list)
{
    std::vector<std::string> passwords;
    size_t start = 0;
    while (start <= list.size())
    {
        size_t end = list.find(',', start);
        if (end == std::string::npos)
        {
            end = list.size();
        }
        if (end > start)
        {
            passwords.push_back(list.substr(start, end - start));
        }
        start = end + 1;
    }
    return passwords;
}

//===================================================================================
//===================================================================================
// Menu name of a camera setting.
const char* openIpcCameraSettingName(OpenIpcCameraSetting setting)
{
    switch (setting)
    {
        case OpenIpcCameraSetting::Size: return "Resolution";
        case OpenIpcCameraSetting::Fps: return "FPS";
        case OpenIpcCameraSetting::Bitrate: return "Bitrate";
        case OpenIpcCameraSetting::Codec: return "Codec";
        case OpenIpcCameraSetting::Flip: return "Flip";
        case OpenIpcCameraSetting::Mirror: return "Mirror";
        case OpenIpcCameraSetting::VideoMode: return "Video Mode";
        case OpenIpcCameraSetting::FlipImage: return "Flip Image";
        case OpenIpcCameraSetting::Records: return "Record on Camera";
        case OpenIpcCameraSetting::Stbc: return "STBC";
        case OpenIpcCameraSetting::Ldpc: return "LDPC";
    }
    return "";
}

//===================================================================================
//===================================================================================
// A setting's current value as it is written to the camera.
std::string openIpcCameraSettingValue(OpenIpcCameraSetting setting, const OpenIpcCameraValues& values)
{
    switch (setting)
    {
        case OpenIpcCameraSetting::Size: return values.size;
        case OpenIpcCameraSetting::Fps: return std::to_string(values.fps);
        case OpenIpcCameraSetting::Bitrate: return std::to_string(values.bitrate_kbps);
        case OpenIpcCameraSetting::Codec: return values.codec;
        case OpenIpcCameraSetting::Flip: return values.flip ? "true" : "false";
        case OpenIpcCameraSetting::Mirror: return values.mirror ? "true" : "false";
        case OpenIpcCameraSetting::VideoMode: return values.video_mode;
        case OpenIpcCameraSetting::FlipImage: return values.flip && values.mirror ? "true" : "false";
        case OpenIpcCameraSetting::Records: return values.records ? "true" : "false";
        case OpenIpcCameraSetting::Stbc: return values.stbc ? "true" : "false";
        case OpenIpcCameraSetting::Ldpc: return values.ldpc ? "true" : "false";
    }
    return {};
}

//===================================================================================
//===================================================================================
// Name of a camera settings state for the MCP snapshot and tests.
const char* openIpcCameraSettingsStateName(OpenIpcCameraSettingsState state)
{
    switch (state)
    {
        case OpenIpcCameraSettingsState::Unsupported: return "unsupported";
        case OpenIpcCameraSettingsState::Idle: return "idle";
        case OpenIpcCameraSettingsState::Loading: return "loading";
        case OpenIpcCameraSettingsState::NeedPassword: return "need_password";
        case OpenIpcCameraSettingsState::Ready: return "ready";
        case OpenIpcCameraSettingsState::Saving: return "saving";
        case OpenIpcCameraSettingsState::Unreachable: return "unreachable";
        case OpenIpcCameraSettingsState::Error: return "error";
    }
    return "unknown";
}
