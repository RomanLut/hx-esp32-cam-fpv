#pragma once

#include <array>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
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

    // See Link and GainControl. What they say changes with the recordings. There is no new gain with pieces, see PieceGain:
    // that cannot wait until they are decoded.
    std::optional<Link::Steering> steering();
    std::optional<int> newGain();
    std::optional<BeaconMessage> beaconFor(int64_t frame);
    std::vector<BeaconMessage> beacons() const;
    // For tests: this modulation from now on, instead of the one that VideoRate chooses.
    void askFor(int modulation);
    const RecordingPlan& plan() const { return m_link.plan(); }

    // How the VTX shall turn the picture of its camera, 0 or 180 degrees; nothing leaves it as it is. It is told after
    // each call, as it may have been switched off or set up by others in between.
    void setRotation(std::optional<uint32_t> degrees);

    struct Status
    {
        // Counted from the start.
        uint64_t recordings = 0;
        uint64_t left_out = 0;
        // With the signal of a VTX.
        uint64_t with_signal = 0;
        uint64_t blocks = 0;
        uint64_t blocks_lost = 0;
        uint64_t video_bytes = 0;
        double decoding_ms = 0.0;
        int calls = 0;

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
        int modulation = VideoRate::kFirst;
        std::optional<double> offset;
        std::optional<VtxStatus> vtx;
        int width = 0;
        int height = 0;
        // The rotation that the VTX confirmed since the last call or setRotation(), or that it never did.
        std::optional<uint32_t> rotation;
        bool rotation_failed = false;
    };
    Status status() const;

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

    const int m_video_offset_mhz;
    const int m_thread_count;
    const bool m_pieces;
    const Output m_output;

    mutable std::mutex m_link_mutex;
    Link m_link;
    GainControl m_gain;
    std::optional<int> m_new_gain;
    VideoRate m_rate;
    bool m_rate_fixed = false;
    VideoRate::Totals m_totals;
    Status m_status;

    // Messages for the VTX, also under m_link_mutex.
    std::optional<uint32_t> m_rotation;
    int m_rotation_tries = 0;
    uint16_t m_rotation_number = 0;
    // The message that the link sends is a rotation.
    bool m_sending_rotation = false;
    // Waits until that is out.
    std::optional<std::vector<uint8_t>> m_size_answer;
    int64_t m_told_call = 0;

    std::mutex m_jobs_mutex;
    std::condition_variable m_more;
    std::deque<JobPointer> m_waiting;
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
// The packets for the beacons. One takes about 10 ms on a slow processor and is needed every 7 ms at first, so they are
// made before. They repeat with every call of the VTX.
class BeaconPackets
{
public:
    using Packet = std::shared_ptr<const std::vector<uint8_t>>;

    // What the driver wants to have in front of each packet.
    BeaconPackets(double offset_hz, std::vector<uint8_t> header);

    // Makes those that are missing, on several threads, until `wanted` says no.
    void prepare(const std::vector<BeaconMessage>& messages, int threads, const std::function<bool()>& wanted);
    // Makes it when it is not there.
    Packet packet(const BeaconMessage& message);

private:
    Packet find(const BeaconMessage& message) const;
    Packet make(const BeaconMessage& message) const;

    const BeaconPacketMaker m_maker;
    const std::vector<uint8_t> m_header;
    mutable std::mutex m_mutex;
    std::map<BeaconMessage, Packet> m_packets;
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
