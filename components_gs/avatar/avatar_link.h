#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

#include "avatar_beacon.h"
#include "avatar_decoder.h"
#include "avatar_signal.h"

// The link with an Avatar VTX without anything of the adapter: what to send in which frame, and when to record.
namespace gs::avatar
{

//===================================================================================
//===================================================================================
// A channel of the goggles, and the WiFi channel of 40 MHz that the adapter is tuned to for it. The video is 8 to 10 MHz
// above its centre and the beacon 2.5 MHz above that.
struct Channel
{
    int mhz;
    int wifi_mhz;

    int videoOffsetMhz() const { return mhz - wifi_mhz; }
    double beaconOffsetHz() const { return videoOffsetMhz() * 1e6 + kBeaconAboveChannelHz + kBeaconFineHz; }
    // The lower one of its two channels of 20 MHz, which the driver wants to know.
    int wifiChannel() const { return (wifi_mhz - 5000) / 5 - 2; }

    // The goggles' own error: a VTX that is used to them finds the beacon where they had it.
    static constexpr double kBeaconFineHz = 1046.0;
};

const std::vector<Channel>& channels();
const Channel* findChannel(int mhz);

// Times on the clock of the adapter, in fifths of a microsecond like those of its program.
constexpr int kTicksPerUs = 5;
// Length of a frame. The VTX follows the beacons, so this is exact.
constexpr int kFrameTicks = 35815;
constexpr double kSymbolTicks = kSymbolUs * kTicksPerUs;
constexpr int kRecordingTicks = 4096;

//===================================================================================
//===================================================================================
// When to record: four recordings in three frames, as fast as USB 2 takes them. After each beacon that asks for new blocks,
// which later comes in every third frame, the VTX sends four of them, and repeats them in another order until the next one.
// These places have four different ones. A round that starts a frame later gets only two or three of the four, and all of them are
// received without a fault, so it looks like a bad connection in which nothing is wrong with the signal.
struct RecordingSlot
{
    // Counted from the frame with the beacon: 0 is the burst that follows it directly.
    int frame;
    int block;

    double ticks() const { return frame * static_cast<double>(kFrameTicks) + (kHeaderSymbols + block * kBlockSymbols) * kSymbolTicks; }
};
constexpr int kFramesPerRound = 3;
constexpr std::array<RecordingSlot, 4> kRecordingSlots = {{{0, 0}, {0, 3}, {1, 3}, {2, 2}}};
std::array<uint32_t, 4> recordingIntervals();
// Start of the very first recording, from the number and the start of one that was made before the schedule was moved.
uint32_t firstRecordingStart(uint32_t number, uint32_t start);

//===================================================================================
//===================================================================================
struct LinkSettings
{
    int channel_mhz = 5735;
    // The IDs of the goggles that the VTX was bound with, and its own.
    uint32_t goggles = 0;
    uint32_t vtx = 0;
    // Asks for a higher rate of the video, for good reception.
    bool more_video = false;
};

//===================================================================================
//===================================================================================
// Decides about the link. All calls have to come one after the other.
//
// Frames are counted by the beacons: frame n is from the n-th opening of the transmitter on until the next one.
class Link
{
public:
    // The first opening comes so long after the start of the first recording.
    static constexpr int kFirstBeaconTicks = 20000;

    explicit Link(const LinkSettings& settings);

    // Every beacon that will be needed but for commands, to prepare them.
    std::vector<BeaconMessage> beacons() const;
    // What to send in a frame, nothing in most. To be asked for each frame once, in order.
    std::optional<BeaconMessage> beaconFor(int64_t frame);
    // A message for the VTX, sent twice when the link stands. Nothing when another one is under way.
    void send(const std::vector<uint8_t>& message);
    bool isSending() const { return !m_command.empty(); }

    // Where and when a recording was made: its number, counted by the program in the adapter, its start on the
    // adapter's clock, and the number of the last change of the schedule before it.
    struct Recording
    {
        uint32_t number;
        uint32_t start;
        uint8_t steering;
    };
    // What was found in it. In the order of the recordings, but some may be missing.
    void received(const Recording& recording, const Reception& reception);
    // By how much to move the schedule from now on, and the number of that change. Once after each received().
    struct Steering
    {
        uint8_t number;
        int32_t ticks;
    };
    std::optional<Steering> steering();

    // What RecordingDecoder::decode() needs to find the signal faster, if it was received lately.
    std::optional<double> offset() const { return m_offset; }

    // The first beacon went out in this frame; the VTX is called anew then, and starts anew.
    int64_t callFrame() const { return m_call; }
    // Frames since the last block, and whether the recordings are where they should be.
    bool isReceiving() const;
    bool isInStep() const { return m_in_step > 8; }
    int calls() const { return m_calls; }

private:
    static constexpr int kSearching = 150;      // beacons before the VTX counts as connected
    static constexpr int kEveryFrame = 220;     // until this one, there is a beacon in each frame that asks for new blocks
    static constexpr int kLoop = 256;           // from here on 32 beacons repeat
    static constexpr int kLoopLength = 32;

    BeaconMessage message(int number, int modulation, const std::vector<uint8_t>& command = {}) const;
    BeaconMessage repeatRequest(int number) const;
    void callAgain(int64_t frame);
    void followSignal(double start);
    void followOffset(const Reception& reception);

    const LinkSettings m_settings;

    // Beacons.
    int64_t m_call = 0;
    int m_calls = 1;
    uint32_t m_asked = 0;
    std::vector<std::vector<uint8_t>> m_command;
    int m_command_tries = 0;
    int64_t m_command_start = -1;
    // Recordings with the simple modulation of a VTX that sends no video, and with others, lately.
    int m_answers = 0;
    int m_videos = 0;

    // The adapter's clock without its overflows, from the start of the first recording on.
    int64_t m_clock = 0;
    uint32_t m_last_start = 0;
    bool m_started = false;
    int64_t m_frame = 0;
    int64_t m_last_block = -1000000;

    // Start of the VTX's bursts after the opening of the transmitter, if known.
    std::optional<double> m_phase;
    int m_strange = 0;
    int m_in_step = 0;
    uint8_t m_steering = 1;
    int32_t m_correction = 0;

    std::optional<double> m_offset;
    int m_without_block = 0;
};

//===================================================================================
//===================================================================================
// Sets the gain of the receiver by the level of the recordings.
class GainControl
{
public:
    // Index of the gain, a lower one is a higher gain. Below the least one the adapter keeps its own packets back, because
    // it takes noise for others.
    static constexpr int kLeast = 0x38;
    static constexpr int kMost = 0x54;
    static constexpr int kFirst = 0x3c;

    // Level of a recording at the stronger antenna. Returns the new index when it should change.
    std::optional<int> add(float level);
    int index() const { return m_index; }

private:
    int m_index = kFirst;
    std::vector<float> m_levels;
    // Recordings still made with the gain before.
    int m_old = 0;
};

} // namespace gs::avatar
