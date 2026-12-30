#include "gs_avatar_settings.h"

#include <algorithm>
#include <mutex>
#include <random>
#include <utility>

namespace gs::avatar
{

namespace
{

std::mutex s_mutex;
Settings s_settings;
bool s_pairing = false;
uint32_t s_binding_id = 0;
std::string s_binding_error;
bool s_unsaved = false;
VtxRequests s_requests;
VtxReport s_vtx_report;

//===================================================================================
//===================================================================================
// Choices that are named after their value.
std::vector<VtxSetting::Choice> numbers(const std::vector<int>& values, const char* before, const char* after)
{
    std::vector<VtxSetting::Choice> choices;
    for (const int value : values)
    {
        choices.push_back({value, value == 0 ? "Auto" : before + std::to_string(value) + after});
    }
    return choices;
}

//===================================================================================
//===================================================================================
// Choices with the values 0, 1, 2 and so on.
std::vector<VtxSetting::Choice> names(const std::vector<std::string>& texts)
{
    std::vector<VtxSetting::Choice> choices;
    for (const std::string& text : texts)
    {
        choices.push_back({static_cast<int>(choices.size()), text});
    }
    return choices;
}

} // namespace

//===================================================================================
//===================================================================================
// A frequency that is not in the list has no number.
std::string channelName(int mhz)
{
    const std::string frequency = std::to_string(mhz) + " MHz";
    const auto found = std::find(kChannelsMhz.begin(), kChannelsMhz.end(), mhz);
    return found != kChannelsMhz.end() ? "CH" + std::to_string(found - kChannelsMhz.begin() + 1) + " " + frequency : frequency;
}

//===================================================================================
//===================================================================================
// The numbers, the values and what is usual were seen in what a VRX tells its VTX. It has them all in one message, whose
// parts are otherwise the same.
//
// The shutter, the ISO, its mode, 2DNR and those of the recording after the file length are for the Moonlight camera
// (https://walksnail.wiki/en/menu). A VRX shows most of them grey with a VTX V2 1S, which confirms them without an effect.
// How it recognises the camera is not known, so they can be changed here with every VTX.
//
// Compared with the firmware of the VTX: 34.40 to 37.42.2 know the numbers 1 to 27 only, 28, 29 and 31 came with 37.42.3. An
// unknown number is confirmed as well.
const std::vector<VtxSetting>& vtxSettings()
{
    using Page = VtxSetting::Page;
    static const std::vector<int> kLevels = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
    static const std::vector<int> kKelvin = {0, 3000, 4000, 5000, 5600, 6500, 7500};
    static const std::vector<int> kShutter = {0,   60,  80,  100, 120,  160,  200,  240,  320,  400,  500, 640,
                                              800, 1000, 1250, 1600, 2000, 2500, 3200, 4000, 5000, 6400, 8000};
    static const std::vector<int> kIso = {0, 100, 200, 400, 800, 1600, 3200, 6400, 8000, 10000, 12800, 16000, 20000, 25600, 51200};
    static const std::vector<VtxSetting> settings = {
        {kFlipSetting, Page::Picture, "avatar_rotation", "Flip Vertically", {{0, "Off"}, {180, "On"}}, 0},
        {1, Page::Picture, "avatar_scene", "Scene", names({"Day", "Race", "Night"}), 0},
        // In tenths.
        {2, Page::Picture, "avatar_exposure", "Exposure", {{-10, "-1 EV"}, {-7, "-0.7 EV"}, {-3, "-0.3 EV"}, {0, "0 EV"}, {3, "+0.3 EV"}, {7, "+0.7 EV"}, {10, "+1 EV"}}, 3},
        {3, Page::Picture, "avatar_saturation", "Saturation", numbers(kLevels, "", ""), 4},
        {4, Page::Picture, "avatar_sharpness", "Sharpness", numbers(kLevels, "", ""), 4},
        {5, Page::Picture, "avatar_white_balance", "White Balance", numbers(kKelvin, "", " K"), 0},
        // Auto is 1, also in the menu of the VRX. Measured with a VTX V2 1S: 0 leaves more than twice the grain of the others,
        // which have a little less with each step.
        {27, Page::Picture, "avatar_noise_3d", "3DNR", names({"Off", "Auto", "Low", "Medium", "High"}), 0},
        {7, Page::Picture, "avatar_aspect", "Aspect", names({"4:3", "16:9", "4:3 Full"}), 1},
        {31, Page::Picture, "avatar_anti_flicker", "Anti-Flicker", names({"Off", "On"}), 0},
        {19, Page::Picture, "avatar_shutter", "Shutter", numbers(kShutter, "1/", " s"), 0},
        {20, Page::Picture, "avatar_iso", "ISO", numbers(kIso, "", ""), 0},
        {29, Page::Picture, "avatar_iso_mode", "ISO Mode", names({"Highest", "Fixed"}), 0},
        {28, Page::Picture, "avatar_noise_2d", "2DNR", names({"Off", "Low", "Medium", "High"}), 0},
        // In dBm, less 4. A small VTX has less than the highest ones.
        {kVtxPowerSetting, Page::Vtx, "avatar_vtx_power", "VTX Power", {{10, "25 mW"}, {19, "200 mW"}, {21, "350 mW"}, {23, "500 mW"}, {24, "700 mW"}}, 0},
        // The VTX has it the other way round.
        {0xe1, Page::Vtx, "avatar_vtx_full_power", "Standby Until Armed", {{1, "Off"}, {0, "On"}}, 0},
        {11, Page::Vtx, "avatar_vtx_overwrite", "Overwrite Old Files", names({"Off", "On"}), 0},
        {22, Page::Vtx, "avatar_vtx_file_length", "File Length", {{5, "5 min"}, {10, "10 min"}, {30, "30 min"}, {255, "One File"}}, 0},
        {21, Page::Vtx, "avatar_vtx_stabilization", "Recorded Stabilization", names({"Off", "On"}), 0},
        {24, Page::Vtx, "avatar_vtx_color", "Recorded Color", names({"Standard", "Log"}), 0},
        {25, Page::Vtx, "avatar_vtx_saturation", "Recorded Saturation", numbers(kLevels, "", ""), 4},
        {26, Page::Vtx, "avatar_vtx_sharpness", "Recorded Sharpness", numbers(kLevels, "", ""), 4},
    };
    return settings;
}

//===================================================================================
//===================================================================================
int Settings::vtxValue(const VtxSetting& setting) const
{
    const auto chosen = vtx_values.find(setting.number);
    return chosen != vtx_values.end() ? chosen->second : setting.choices[static_cast<size_t>(setting.usual)].value;
}

//===================================================================================
//===================================================================================
// A setting without a chosen value has its usual one. The flip stays, it is how the camera is mounted.
void Settings::resetVtxValues(VtxSetting::Page page)
{
    for (const VtxSetting& setting : vtxSettings())
    {
        if (setting.page == page && setting.number != kFlipSetting)
        {
            vtx_values.erase(setting.number);
        }
    }
}

//===================================================================================
//===================================================================================
std::string PictureFormat::name() const
{
    return std::to_string(height) + "p " + std::to_string(rate) + " FPS";
}

//===================================================================================
//===================================================================================
void askVtx(const VtxRequests& requests)
{
    const std::lock_guard<std::mutex> lock(s_mutex);
    s_requests.format = requests.format ? requests.format : s_requests.format;
    s_requests.recording = requests.recording ? requests.recording : s_requests.recording;
    s_requests.format_storage |= requests.format_storage;
}

//===================================================================================
//===================================================================================
VtxRequests waitingRequests()
{
    const std::lock_guard<std::mutex> lock(s_mutex);
    return s_requests;
}

//===================================================================================
//===================================================================================
// Something else may have been chosen already.
void finishRequests(const VtxRequests& requests)
{
    const std::lock_guard<std::mutex> lock(s_mutex);
    if (requests.format && s_requests.format == requests.format)
    {
        s_requests.format.reset();
    }
    if (requests.recording && s_requests.recording == requests.recording)
    {
        s_requests.recording.reset();
    }
    if (requests.format_storage)
    {
        s_requests.format_storage = false;
    }
}

//===================================================================================
//===================================================================================
std::string storageName(uint32_t free_tenths, bool missing)
{
    if (missing)
    {
        return "None";
    }
    return free_tenths == 0 ? "Full" : std::to_string(free_tenths / 10) + "." + std::to_string(free_tenths % 10) + " GB";
}

//===================================================================================
//===================================================================================
// To be called with each report: the menu may put back settings that it read just before.
void learnVtxStorage(uint32_t vtx, uint32_t free_tenths)
{
    const std::lock_guard<std::mutex> lock(s_mutex);
    if (vtx == 0 || free_tenths <= kLeastStorageTenths)
    {
        return;
    }
    uint32_t& most = s_settings.most_free_tenths[vtx];
    if (free_tenths > most)
    {
        most = free_tenths;
        s_unsaved = true;
    }
}

//===================================================================================
//===================================================================================
bool isVtxStorageLow(uint32_t vtx, uint32_t free_tenths, bool missing)
{
    const std::lock_guard<std::mutex> lock(s_mutex);
    const auto known = s_settings.most_free_tenths.find(vtx);
    const uint32_t size = known != s_settings.most_free_tenths.end() ? std::max(known->second, kLeastStorageTenths) : kLeastStorageTenths;
    return !missing && free_tenths * 20 < size;
}

//===================================================================================
//===================================================================================
VtxReport vtxReport()
{
    const std::lock_guard<std::mutex> lock(s_mutex);
    return s_vtx_report;
}

//===================================================================================
//===================================================================================
void setVtxReport(const VtxReport& report)
{
    const std::lock_guard<std::mutex> lock(s_mutex);
    s_vtx_report = report;
    if (!report.connected)
    {
        s_requests.format_storage = false;
    }
}

//===================================================================================
//===================================================================================
// While the VTX has not confirmed the last change, this takes it back.
void toggleVtxRecording()
{
    const std::lock_guard<std::mutex> lock(s_mutex);
    if (s_vtx_report.connected)
    {
        s_requests.recording = !s_requests.recording.value_or(s_vtx_report.recording);
    }
}

//===================================================================================
//===================================================================================
void formatVtxStorage()
{
    const std::lock_guard<std::mutex> lock(s_mutex);
    if (s_vtx_report.connected && s_vtx_report.has_storage)
    {
        s_requests.format_storage = true;
    }
}

//===================================================================================
//===================================================================================
Settings settings()
{
    const std::lock_guard<std::mutex> lock(s_mutex);
    return s_settings;
}

//===================================================================================
//===================================================================================
void setSettings(const Settings& settings)
{
    const std::lock_guard<std::mutex> lock(s_mutex);
    s_settings = settings;
}

//===================================================================================
//===================================================================================
// Generate an Avatar receiver ID independently of any goggles the user has paired before.
void startBinding()
{
    std::random_device random;
    const std::lock_guard<std::mutex> lock(s_mutex);
    uint32_t id = 0x19000000u | (random() & 0x00ffffffu);
    if (id == s_settings.goggles)
    {
        id ^= 1;
    }
    s_binding_id = id;
    s_vtx_report = {};
    s_requests.format_storage = false;
    s_binding_error.clear();
    s_pairing = false;
}

//===================================================================================
//===================================================================================
// Zero selects the ordinary link or passive pairing.
uint32_t bindingId()
{
    const std::lock_guard<std::mutex> lock(s_mutex);
    return s_binding_id;
}

//===================================================================================
//===================================================================================
// Leave the saved link untouched on a failed bind.
void failBinding(uint32_t id, const char* reason)
{
    const std::lock_guard<std::mutex> lock(s_mutex);
    if (id && id == s_binding_id)
    {
        s_binding_id = 0;
        s_binding_error = reason;
    }
}

//===================================================================================
//===================================================================================
// Keep the reason available in Search & Connect until the next pairing action.
std::string bindingError()
{
    const std::lock_guard<std::mutex> lock(s_mutex);
    return s_binding_error;
}

//===================================================================================
//===================================================================================
// The IDs so far stay until others are read.
void startPairing()
{
    const std::lock_guard<std::mutex> lock(s_mutex);
    s_binding_id = 0;
    s_binding_error.clear();
    s_pairing = true;
}

//===================================================================================
//===================================================================================
// Stop either pairing method without changing the saved IDs.
void cancelPairing()
{
    const std::lock_guard<std::mutex> lock(s_mutex);
    s_binding_id = 0;
    s_binding_error.clear();
    s_pairing = false;
}

//===================================================================================
//===================================================================================
// Only passive pairing listens for goggles.
bool pairingWanted()
{
    const std::lock_guard<std::mutex> lock(s_mutex);
    return s_pairing;
}

//===================================================================================
//===================================================================================
// The values of the VTX wait with those of the others until it is paired again.
void unpair()
{
    const std::lock_guard<std::mutex> lock(s_mutex);
    s_binding_id = 0;
    s_binding_error.clear();
    s_pairing = false;
    s_requests = {};
    s_vtx_report = {};
    if (s_settings.vtx != 0)
    {
        s_settings.other_vtx_values[s_settings.vtx] = std::exchange(s_settings.vtx_values, {});
    }
    s_settings.goggles = 0;
    s_settings.vtx = 0;
}

//===================================================================================
//===================================================================================
// Commit the IDs and channel together, ignoring replies from a superseded operation.
void finishPairing(uint32_t goggles, uint32_t vtx, int channel_mhz, bool direct)
{
    const std::lock_guard<std::mutex> lock(s_mutex);
    const bool current_binding = s_binding_id != 0 && goggles == s_binding_id;
    const bool passive = !s_binding_id && (s_pairing || !channel_mhz);
    if (direct ? !current_binding : !passive)
    {
        return;
    }
    s_binding_id = 0;
    s_binding_error.clear();
    if (channel_mhz)
    {
        s_settings.channel_mhz = channel_mhz;
    }
    s_requests = {};
    // Each VTX has its own values: another one may have a better cooling or be mounted the other way round. What was chosen
    // before any was paired is for the first one.
    if (vtx != s_settings.vtx)
    {
        std::map<uint32_t, std::map<uint8_t, int>>& others = s_settings.other_vtx_values;
        const auto known = others.find(vtx);
        std::map<uint8_t, int> values = known != others.end() ? known->second : s_settings.vtx == 0 ? s_settings.vtx_values : std::map<uint8_t, int>();
        if (s_settings.vtx != 0)
        {
            others[s_settings.vtx] = std::move(s_settings.vtx_values);
        }
        others.erase(vtx);
        s_settings.vtx_values = std::move(values);
    }
    s_settings.goggles = goggles;
    s_settings.vtx = vtx;
    s_pairing = false;
    s_unsaved = true;
}

//===================================================================================
//===================================================================================
bool takeUnsaved()
{
    const std::lock_guard<std::mutex> lock(s_mutex);
    return std::exchange(s_unsaved, false);
}

} // namespace gs::avatar
