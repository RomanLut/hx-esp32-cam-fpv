#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <vector>

#include "avatar_decoder.h"

// What the blocks of an Avatar VTX carry: the H.265 stream and messages.
namespace gs::avatar
{

//===================================================================================
//===================================================================================
// Puts the blocks back in order and cuts their video into NAL units. The VTX may send each block more than once, and the
// repeated ones come later than those that follow.
class StreamJoiner
{
public:
    // A whole NAL unit, without start code.
    std::function<void(const uint8_t* data, size_t size)> on_nal;
    // The picture has no more slices. A NAL unit is only known to be whole when the next one begins, but the VTX sends a
    // small one after the last slice of each picture (suffix SEI), mostly in the same block, and its beginning is enough.
    // Without that, a picture waited until the first slice of the next one was there: 3 to 4 ms, at times 20.
    std::function<void()> on_picture_end;
    // The messages of a block, once for each block and in order.
    std::function<void(const std::vector<uint8_t>& messages)> on_messages;
    // Before the next messages: blocks are missing, and with them maybe messages.
    std::function<void()> on_lost;

    void add(const Block& block);
    // Whether the VTX sends each block more than once; at first it does. If not, a missing one is lost at once. In
    // recordings of 45 s, 1 of 1200 missing blocks came later then, and waiting for them held the video up for 21 ms.
    void setRepeated(bool repeated) { m_repeated = repeated; }
    // To be called when the VTX starts anew, as it counts from another number then.
    void reset();

    uint64_t received() const { return m_received; }
    uint64_t lost() const { return m_lost; }
    // Of those received, each counted once however often it came.
    uint64_t videoBytes() const { return m_video_bytes; }

private:
    struct Waiting
    {
        std::vector<uint8_t> video;
        std::vector<uint8_t> messages;
    };

    void join(const std::vector<uint8_t>& video);
    void lookForPictureEnd(size_t begin);

    // Blocks that are missing something before them, by number; the numbers go on where the 8 bits of the VTX start again.
    std::map<int64_t, Waiting> m_waiting;
    int64_t m_next = -1;
    int64_t m_newest = -1;
    bool m_repeated = true;
    // From the start code of the NAL unit that is not complete yet; empty until one was seen.
    std::vector<uint8_t> m_stream;
    // Where the search for the next start code goes on.
    size_t m_searched = 0;
    // on_picture_end was called for the unit that is not complete yet.
    bool m_end_told = false;
    uint64_t m_received = 0;
    uint64_t m_lost = 0;
    uint64_t m_video_bytes = 0;
};

//===================================================================================
//===================================================================================
// How the VTX is doing.
struct VtxStatus
{
    float volts = 0.0f;
    float celsius = 0.0f;
    // How well it receives the beacons.
    float snr_db = 0.0f;
};

//===================================================================================
//===================================================================================
struct PictureSize
{
    int width = 0;
    int height = 0;
    // Pictures per second.
    int rate = 0;

    bool operator==(const PictureSize& other) const = default;
};

//===================================================================================
//===================================================================================
// The memory of the VTX for its own recordings.
struct VtxStorage
{
    bool recording = false;
    // No memory, or it cannot be written.
    bool missing = false;
    // Tenths of a GB that it can still record. 0 when it is full: it keeps some space free.
    uint32_t free_tenths = 0;

    bool operator==(const VtxStorage& other) const { return recording == other.recording && missing == other.missing && free_tenths == other.free_tenths; }
};

//===================================================================================
//===================================================================================
// Reads the messages.
class MessageReader
{
public:
    std::function<void(const VtxStatus& status)> on_status;
    // A piece of what the flight controller sends: MSP frames, cut anywhere.
    std::function<void(const uint8_t* data, size_t size)> on_flight_controller;
    // The block has room for a message, but there are only zeros: something is missing here, maybe of the flight
    // controller. The VTX itself does that, in the second of the four blocks that follow repeated ones, and then in every
    // copy of it. It makes no difference whether it was asked to repeat or heard nothing. Goggles hardly ever need a
    // repetition, but here all blocks are repeated, see kRecordingSlots, so it is every fourth block.
    std::function<void()> on_empty;
    // Device information names the receiver (0xffffffff in bind mode) and the VTX.
    std::function<void(uint32_t goggles, uint32_t vtx)> on_identity;
    // The VTX tells the size of its picture when it starts, and when that changes. It sends the new one only after an
    // answer: this message, given to BeaconContent::command piece by piece, see commandPieces().
    std::function<void(const PictureSize& size, const std::vector<uint8_t>& answer)> on_picture_size;
    // The VTX took a setting from settingCommand(). The value is empty for one with kSystemSetting.
    std::function<void(uint8_t setting, const std::vector<uint8_t>& value)> on_setting;
    // The VTX tells it every 5 seconds, and at once when it begins or ends a recording.
    std::function<void(const VtxStorage& storage)> on_storage;

    void read(const std::vector<uint8_t>& messages, size_t at = 4);

private:
    void readOne(const uint8_t* data, size_t size);
};

// Settings of the VTX. Most have the number that the VTX knows for its camera.
//
// A VRX never asks what the VTX is set to. As soon as they are connected, it tells its own values for all of them in one
// message, setting 16, until the VTX confirms it. 62 bytes: exposure, scene, saturation, sharpness, two bytes of white
// balance, rotation, aspect, the sizes of the picture that is sent and of the one that is recorded, 3 unknown bytes, the time
// in ms (8 bytes), then the others, each with its length, a number of its own and the value. The VTX sends its own list back
// then, message 0x2f, until setting 18 ends that. The settings one by one do the same, but the VTX sends no list.
//
// Turns the picture, in degrees.
inline constexpr uint8_t kRotationSetting = 6;
// The size of the picture. The video stops for 5 to 15 seconds while the VTX changes it.
inline constexpr uint8_t kPictureSizeSetting = 8;
// Begin and end a recording in the memory of the VTX. Their value is always 0.
inline constexpr uint8_t kStartRecordingSetting = 9;
inline constexpr uint8_t kStopRecordingSetting = 10;
// Formats that memory, also with value 0. The VTX ends a recording for it and begins another one then.
inline constexpr uint8_t kFormatStorageSetting = 12;
// With this bit, it is one of the VTX itself, which are sent in another way: the other bits are the first byte of the value.
// The VTX confirms them without telling the value.
inline constexpr uint8_t kSystemSetting = 0x80;
// The strength of its signal in dBm, less 4.
inline constexpr uint8_t kPowerSetting = kSystemSetting | 0x35;
// 0: it sends with little power until the flight controller is armed. 1: always with all of it.
inline constexpr uint8_t kFullPowerAtOnceSetting = kSystemSetting | 0x61;

// Tells the VTX one setting. It does not check whether there is such a value. `number` tells one message from the next. The
// VTX may miss it, and sends it back when it did not. The project AVATAR-OPENRF says that the VTX keeps all of them, but a
// VTX V2 1S starts without kFlipSetting after it was switched off.
std::vector<uint8_t> settingCommand(uint8_t setting, const std::vector<uint8_t>& value, uint16_t number);
// The value of kPictureSizeSetting, and of all others.
std::vector<uint8_t> settingValue(const PictureSize& size);
std::vector<uint8_t> settingValue(int value);

// Cuts a message for the VTX into pieces that fit into beacons.
std::vector<std::vector<uint8_t>> commandPieces(const std::vector<uint8_t>& message);

//===================================================================================
//===================================================================================
// The time of each picture for a recording. The stream has none, and the pictures come in groups, as the VTX sends new
// blocks only with every third frame. So this is a steady clock that follows the arrival slowly.
class PictureClock
{
public:
    // For a picture that arrived at that time in seconds: its time in the 90 kHz units of video.
    uint32_t next(double arrival);

private:
    bool m_started = false;
    double m_time = 0.0;
    double m_interval = 0.0;
};

} // namespace gs::avatar
