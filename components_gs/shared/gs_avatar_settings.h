#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

// Settings of the Walksnail Avatar mode.
namespace gs::avatar
{

// The channels of the goggles that the mode can receive, in the order of the menu.
inline constexpr std::array<int, 4> kChannelsMhz = {5735, 5770, 5805, 5839};
// "CH1 5735 MHz", for the menu and the status line. The number is the place in kChannelsMhz.
std::string channelName(int mhz);

//===================================================================================
//===================================================================================
// A setting of the VTX, as in the menu of the goggles. Goggles do not ask the VTX what it is set to: they have a list of
// their own, show that, and tell the VTX all of it each time it connects. So does the ground station.
struct VtxSetting
{
    struct Choice
    {
        int value = 0;
        std::string name;
    };

    // Where it is in the menu.
    enum class Page
    {
        Picture,
        Vtx,
    };

    // For the VTX, see settingCommand().
    uint8_t number = 0;
    Page page = Page::Picture;
    // In the settings file.
    const char* key = "";
    // In the menu.
    const char* name = "";
    std::vector<Choice> choices;
    // The choice that a VTX is told until another one is made, mostly that of new goggles.
    int usual = 0;
};

// All but those of VtxRequests, in the order of the menu.
const std::vector<VtxSetting>& vtxSettings();
// Turns the picture by 180 degrees.
inline constexpr uint8_t kFlipSetting = 6;
// How strongly the VTX sends.
inline constexpr uint8_t kVtxPowerSetting = 0xb5;

//===================================================================================
//===================================================================================
struct PictureFormat
{
    int width = 0;
    int height = 0;
    // Pictures per second.
    int rate = 0;

    std::string name() const;
    bool operator==(const PictureFormat& other) const { return width == other.width && height == other.height && rate == other.rate; }
};

// Those that the VTX can send, in the order of the menu.
inline constexpr std::array<PictureFormat, 4> kPictureFormats = {{{1280, 720, 60}, {1280, 720, 100}, {1920, 1080, 60}, {1920, 1080, 100}}};

//===================================================================================
//===================================================================================
struct Settings
{
    // The channel as the goggles show it.
    int channel_mhz = 5735;
    // The receiver ID (copied from goggles or generated here) and the VTX ID. Zero means unknown.
    uint32_t goggles = 0;
    uint32_t vtx = 0;
    // The value for each of vtxSettings() that was changed here for this VTX, by its number.
    std::map<uint8_t, int> vtx_values;
    // The same of the other ones that were paired before, by their ID: they get theirs back when they are paired again.
    std::map<uint32_t, std::map<uint8_t, int>> other_vtx_values;
    // The most that was ever free in the memory of a VTX, in tenths of a GB, by its ID, see learnVtxStorage().
    std::map<uint32_t, uint32_t> most_free_tenths;

    // What the VTX is told each time it connects.
    int vtxValue(const VtxSetting& setting) const;
    // Gives those of a page their usual values, for this VTX. Not kFlipSetting: that is how the camera is mounted.
    void resetVtxValues(VtxSetting::Page page);
    bool isPaired() const { return goggles != 0 && vtx != 0; }
    bool operator==(const Settings& other) const
    {
        return channel_mhz == other.channel_mhz && goggles == other.goggles && vtx == other.vtx && vtx_values == other.vtx_values;
    }
    bool operator!=(const Settings& other) const { return !(*this == other); }
};

// The menu changes them on the render thread, the receiver looks at them on its own.
Settings settings();
void setSettings(const Settings& settings);

//===================================================================================
//===================================================================================
// What the VTX is told only once, when it is chosen in the menu.
struct VtxRequests
{
    // Another size of the picture. The video stops for some seconds while the VTX changes it.
    std::optional<PictureFormat> format;
    // Begin or end a recording in its own memory, see toggleVtxRecording().
    std::optional<bool> recording;
    // Delete all recordings in its memory, see formatVtxStorage().
    bool format_storage = false;
};
// Adds to those that are still waiting.
void askVtx(const VtxRequests& requests);
VtxRequests waitingRequests();
// By the receiver: the VTX took these, or never confirmed them.
void finishRequests(const VtxRequests& requests);

//===================================================================================
//===================================================================================
// What the VTX made of its settings, for the menu.
struct VtxReport
{
    enum class Progress
    {
        // Nothing to do, or the VTX took everything.
        Done,
        Waiting,
        // The VTX did not confirm all of them, however often it was told.
        Ignored,
    };
    Progress progress = Progress::Done;
    // What the VTX sends now.
    std::optional<PictureFormat> format;
    bool connected = false;
    // In its own memory.
    bool recording = false;
    // How much of that memory is free, as "0.7 GB free", "Full" or "None". Empty while it is not known.
    std::string storage;
    // Little or nothing can be recorded any more.
    bool storage_low = false;
    // It has one, so it can be formatted.
    bool has_storage = false;
};
// For VtxReport::storage. The VTX tells it in tenths of a GB, 0 when it is full.
std::string storageName(uint32_t free_tenths, bool missing);
// The VTX does not tell the size of its memory, but the most that was ever free is close to it, at the latest after it was
// formatted. Until more was seen, it counts as the smallest one, 8 GB.
inline constexpr uint32_t kLeastStorageTenths = 80;
void learnVtxStorage(uint32_t vtx, uint32_t free_tenths);
// The same limit as for the other storages: less than 5% of it is free.
bool isVtxStorageLow(uint32_t vtx, uint32_t free_tenths, bool missing);
VtxReport vtxReport();
void setVtxReport(const VtxReport& report);
// Begins or ends a recording in the memory of the VTX. Only while it is connected: otherwise it would do that at some later
// time, when nobody expects it.
void toggleVtxRecording();
// The same for formatting that memory. When the VTX is gone before it confirmed that, it is not told again: there may be new
// recordings when it comes back, or it is another VTX.
void formatVtxStorage();

// Both ways to a VTX begin only when the user asks for them: goggles nearby would undo unpair() otherwise.
// The temporary receiver ID also identifies the request, so cancelled sessions cannot save late results.
void startBinding();
uint32_t bindingId();
void failBinding(uint32_t id, const char* reason);
std::string bindingError();
void startPairing();
void cancelPairing();
bool pairingWanted();
// Forgets the VTX, but not what was set for it. The VTX itself keeps the receiver ID until it is bound again.
void unpair();
// Save a passive discovery or a confirmed direct binding, including the channel, in one update.
void finishPairing(uint32_t goggles, uint32_t vtx, int channel_mhz = 0, bool direct = false);
// Whether a VTX was paired or learnVtxStorage() found something new since the last call: the settings have to be saved then.
bool takeUnsaved();

} // namespace gs::avatar
