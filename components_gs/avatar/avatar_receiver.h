#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <vector>

#include "avatar_beacon.h"
#include "avatar_decoder.h"
#include "avatar_link.h"
#include "avatar_stream.h"

// Reception of an Avatar VTX without anything of the adapter: recordings in, video out.
namespace gs::avatar
{

//===================================================================================
//===================================================================================
// Decodes the recordings on several threads, as one takes longer than the time until the next, and puts the results in
// order again. All methods may be called from any thread, but add() always from the same one.
class Receiver
{
public:
    // Called on the decoding threads, but never two at once.
    struct Output
    {
        // A NAL unit of the H.265 stream, without start code.
        std::function<void(const uint8_t* data, size_t size)> nal;
        // The picture has no more slices, see StreamJoiner::on_picture_end.
        std::function<void()> picture_end;
        // What the flight controller sends: MSP frames, cut anywhere.
        std::function<void(const uint8_t* data, size_t size)> flight_controller;
        // Maybe a part of that is missing before the next one.
        std::function<void()> flight_controller_gap;
        // At the start of each thread.
        std::function<void()> prepare_thread;
    };

    Receiver(const LinkSettings& settings, int threads, Output output);
    // Without finishing what waits.
    ~Receiver();
    Receiver(const Receiver&) = delete;
    Receiver& operator=(const Receiver&) = delete;

    // A recording in two halves, which are copied. Left out when too many are waiting.
    void add(const Link::Recording& recording, const uint64_t* first_half, const uint64_t* second_half, size_t half_size, size_t count);
    // The same with a piece of Unfolder::kWords words, for VideoMode::AllBlocks.
    void addPiece(const Link::Recording& recording, const uint64_t* words);
    // Queue an owned piece without copying it. Returns a spare buffer in words, or leaves it on a drop.
    void exchangePiece(const Link::Recording& recording, std::vector<uint64_t>& words);

    // See Link and GainControl. What they say changes with the recordings. There is no new gain with pieces, see PieceGain:
    // that cannot wait until they are decoded.
    std::optional<Link::Steering> steering();
    std::optional<int> newGain();
    std::optional<BeaconMessage> beaconFor(int64_t frame);
    size_t beaconShift() const;
    bool isBinding() const;
    std::vector<BeaconMessage> beacons() const;
    // For tests: this from now on, instead of what VideoRate chooses.
    void askFor(const VideoStep& step);
    const RecordingPlan& plan() const { return m_link.plan(); }

    // What the VTX shall be told: the value for each setting, see settingCommand(). The others stay as they are.
    // It is told each of them until it confirms it, and all but the actions again after each new connection.
    using VtxSettings = std::map<uint8_t, std::vector<uint8_t>>;
    void setVtx(const VtxSettings& settings);

    struct Status
    {
        Binding::Stage binding = Binding::Stage::Idle;
        uint32_t binding_vtx = 0;
        // Counted from the start.
        uint64_t recordings = 0;
        uint64_t left_out = 0;
        // With the signal of a VTX.
        uint64_t with_signal = 0;
        uint64_t blocks = 0;
        uint64_t blocks_lost = 0;
        uint64_t video_bytes = 0;
        // While blocks arrive: recordings without one that could be read.
        uint64_t failed = 0;
        double decoding_ms = 0.0;
        // Pieces that were read with only one of the two antennas, which was enough.
        uint64_t one_antenna = 0;
        int calls = 0;
        // See Link::shift().
        size_t shift = 0;
        // How often VideoRate went to a better or a worse step.
        uint32_t steps_up = 0;
        uint32_t steps_down = 0;
        // Those of the worse ones that were for threads that fell behind.
        uint32_t steps_for_backlog = 0;

        // Blocks arrive.
        bool receiving = false;
        // The recordings are where the blocks are.
        bool in_step = false;
        // Distance of the signal from its noise in dB, over the last recordings; 0 without a signal.
        float quality_db = 0.0f;
        // Of the blocks lately, at each antenna, see GainControl::strengthOf(). Not with VideoMode::AllBlocks: there
        // PieceGain has it.
        std::array<float, 2> strength_db = {};
        int bits_per_carrier = 0;
        // What the VTX is asked for, with VideoMode::AllBlocks.
        VideoStep step = kVideoSteps[VideoRate::kFirst];
        std::optional<double> offset;
        std::optional<VtxStatus> vtx;
        std::optional<PictureSize> picture_size;
        // In the memory of the VTX. Not known at the start of a call.
        std::optional<bool> recording;
        std::optional<VtxStorage> storage;
        // Of setVtx(): what the VTX confirmed, and what it did not since the last call, however often it was told.
        std::set<uint8_t> settings_taken;
        std::set<uint8_t> settings_ignored;
    };
    Status status() const;
    // The lowest quality since the last call, which status() does not show when it was short.
    float takeWorstQuality();
    // The most recordings since the last call that waited for a thread at the same time.
    size_t takeMostWaiting();

private:
    struct Job
    {
        uint64_t number = 0;
        Link::Recording recording = {};
        std::vector<uint64_t> samples;
        // Of a piece it does not matter.
        size_t count = 0;
        Reception reception;
        double decoding_ms = 0.0;
    };
    using JobPointer = std::unique_ptr<Job>;

    JobPointer takeUnused();
    void queue(JobPointer job);
    void work();
    void finish(JobPointer job);
    void deliver(const Job& job);
    void sendMessages(int64_t call_frame);
    void confirm(uint8_t setting);
    void askTheVtxFor(const VideoStep& step);

    const int m_video_offset_mhz;
    const int m_thread_count;
    const bool m_pieces;
    const PieceFormat m_format;
    const Output m_output;

    mutable std::mutex m_link_mutex;
    Link m_link;
    GainControl m_gain;
    std::optional<int> m_new_gain;
    VideoRate m_rate;
    bool m_rate_fixed = false;
    VideoRate::Totals m_totals;
    Status m_status;
    std::optional<float> m_worst_quality;
    // Pieces since the last one that tells how good the signal is.
    int m_without_quality = 0;
    // How long a piece takes with one of two antennas and with both, and the quality with one.
    float m_one_ms = 0.0f;
    float m_both_ms = 0.0f;
    std::optional<float> m_one_antenna_db;

    // Messages for the VTX, also under m_link_mutex.
    VtxSettings m_vtx_settings;
    // For those that the VTX did not confirm yet.
    std::map<uint8_t, int> m_setting_tries;
    uint16_t m_setting_number = 0;
    // For settings that do something each time.
    std::map<uint8_t, uint16_t> m_action_numbers;
    // The message that the link sends is one of them.
    std::optional<uint8_t> m_sending_setting;
    // Waits until that is out.
    std::optional<std::vector<uint8_t>> m_size_answer;
    int64_t m_told_call = 0;

    std::mutex m_jobs_mutex;
    std::condition_variable m_more;
    std::deque<JobPointer> m_waiting;
    // Its size, for those without m_jobs_mutex.
    std::atomic<size_t> m_waiting_count = {0};
    size_t m_most_waiting = 0;
    std::vector<JobPointer> m_unused;
    uint64_t m_next_number = 0;
    bool m_stop = false;

    // The results that wait for an earlier one. Whichever thread brings that hands them all on.
    std::mutex m_results_mutex;
    std::map<uint64_t, JobPointer> m_results;
    uint64_t m_next_result = 0;
    bool m_delivering = false;

    // Only by the thread that delivers.
    StreamJoiner m_joiner;
    MessageReader m_messages;
    int64_t m_call_frame = 0;

    std::vector<std::thread> m_threads;
};

//===================================================================================
//===================================================================================
// The packets for the beacons. One takes about 3 ms on a slow processor and is needed every 7 ms at first, so they are
// made before. They repeat with every call of the VTX, but there are some for each of kCallShiftsHz.
class BeaconPackets
{
public:
    using Packet = std::shared_ptr<const std::vector<uint8_t>>;

    // What the driver wants to have in front of each packet.
    BeaconPackets(double offset_hz, std::vector<uint8_t> header);

    // Makes those that are missing, on several threads, until `wanted` says no. `shift` is a place in kCallShiftsHz.
    void prepare(const std::vector<BeaconMessage>& messages, size_t shift, int threads, const std::function<bool()>& wanted);
    // Makes it when it is not there. `keep` is for those that come again.
    Packet packet(const BeaconMessage& message, size_t shift, bool keep = false);

private:
    Packet find(const BeaconMessage& message, size_t shift) const;
    Packet make(const BeaconMessage& message, size_t shift) const;

    // One for each of kCallShiftsHz. They cannot be moved, which a vector would do.
    std::deque<BeaconPacketMaker> m_makers;
    const std::vector<uint8_t> m_header;
    mutable std::mutex m_mutex;
    std::array<std::map<BeaconMessage, Packet>, kCallShiftsHz.size()> m_packets;
};

//===================================================================================
//===================================================================================
// Makes the packets that cannot be prepared, on a thread of its own and some frames ahead. The thread that sends may not do
// it: the adapter takes a packet only for a small part of each frame, which passed meanwhile. A third of the beacons with
// the new ID was late then on the Oculus Go, and a VTX that missed them kept its old pairing.
class BeaconQueue
{
public:
    using Packet = BeaconPackets::Packet;

    // `make` gets each frame once, in order, but none that has passed. It returns nullptr when there is nothing to send.
    // `on_start` is called first on the thread.
    BeaconQueue(size_t frames, std::function<Packet(int64_t frame)> make, std::function<void()> on_start);
    ~BeaconQueue();
    BeaconQueue(const BeaconQueue&) = delete;
    BeaconQueue& operator=(const BeaconQueue&) = delete;

    // The one for this frame, or nothing when it is not made yet. Forgets those for earlier frames.
    std::optional<Packet> at(int64_t frame);
    // How far ahead from now on. Those that are made stay.
    void setFrames(size_t frames);

private:
    void work();

    size_t m_frames;
    const std::function<Packet(int64_t frame)> m_make;
    const std::function<void()> m_on_start;
    std::mutex m_mutex;
    std::condition_variable m_changed;
    std::deque<std::pair<int64_t, Packet>> m_ready;
    int64_t m_wanted = 0;
    bool m_ended = false;
    // Last, as it uses all others.
    std::thread m_thread;
};

//===================================================================================
//===================================================================================
// The clock of the adapter, as seen from here. What the adapter says arrives late, but never early. In fifths of a
// microsecond from the start of the first recording on.
class AdapterClock
{
public:
    // `sent` is what its clock showed when it sent something that arrived now. Returns that without overflows.
    int64_t add(uint32_t first_start, uint32_t sent, int64_t now);
    // Nothing before the first add().
    std::optional<int64_t> at(int64_t now) const;

private:
    bool m_started = false;
    uint32_t m_last = 0;
    int64_t m_ticks = 0;
    // Its clock minus ours.
    int64_t m_offset = 0;
    int m_ahead = 0;
};

} // namespace gs::avatar
