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
// Puts the blocks back in order and cuts their video into NAL units. Each block comes more than once, and the repeated
// ones come later than those that follow.
class StreamJoiner
{
public:
    // A whole NAL unit, without start code.
    std::function<void(const uint8_t* data, size_t size)> on_nal;
    // The messages of a block, once for each block and in order.
    std::function<void(const std::vector<uint8_t>& messages)> on_messages;
    // Before the next messages: blocks are missing, and with them maybe messages.
    std::function<void()> on_lost;

    void add(const Block& block);
    // To be called when the VTX starts anew, as it counts from another number then.
    void reset();

    uint64_t received() const { return m_received; }
    uint64_t lost() const { return m_lost; }

private:
    struct Waiting
    {
        std::vector<uint8_t> video;
        std::vector<uint8_t> messages;
    };

    void join(const std::vector<uint8_t>& video);

    // Blocks that are missing something before them, by number; the numbers go on where the 8 bits of the VTX start again.
    std::map<int64_t, Waiting> m_waiting;
    int64_t m_next = -1;
    int64_t m_newest = -1;
    // From the start code of the NAL unit that is not complete yet; empty until one was seen.
    std::vector<uint8_t> m_stream;
    // Where the search for the next start code goes on.
    size_t m_searched = 0;
    uint64_t m_received = 0;
    uint64_t m_lost = 0;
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
    // The VTX tells to which goggles it is bound and its own ID. It does so while it is not connected.
    std::function<void(uint32_t goggles, uint32_t vtx)> on_identity;
    // The VTX changed the size of its picture. It sends the new one only after an answer: this message, given to
    // BeaconContent::command piece by piece, see commandPieces().
    std::function<void(int width, int height, const std::vector<uint8_t>& answer)> on_picture_size;
    // The VTX took a rotation from rotationCommand().
    std::function<void(uint32_t degrees)> on_rotation;

    void read(const std::vector<uint8_t>& messages);

private:
    void readOne(const uint8_t* data, size_t size);
};

// Tells the VTX to turn the picture of its camera: by 0 or 180 degrees, it does not check for others. Each message has
// the next number. The VTX may miss it, and sends it back when it did not.
std::vector<uint8_t> rotationCommand(uint32_t degrees, uint16_t number);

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
