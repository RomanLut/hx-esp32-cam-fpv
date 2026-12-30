#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <limits>
#include <map>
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

// How far beside their usual place the calls go out, in Hz: the next one after each call without an answer.
// A VTX hears a call only up to 109 kHz beside its own frequency (measured: from -61 to +156 kHz beside an adapter that it
// answers), and it says nothing about others. The oscillators of an adapter and of a VTX may differ by more than that: 40 ppm
// are 230 kHz. That of a TP-Link T3U Plus got 2.5 ppm slower within minutes, while it warmed up from the calls themselves. So
// it linked right after a start, and later no VTX that was switched on then ever answered.
constexpr std::array<double, 3> kCallShiftsHz = {0.0, 150e3, -150e3};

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
// When the adapter records: four times in each round, which begins with a beacon that asks for new blocks. All times are
// in ticks.
struct RecordingPlan
{
    int frames_per_round;
    // Start of each recording after the first burst of the round.
    std::array<int, 4> starts;
    // Which of them start exactly then, so that the place of the burst in them tells when it began.
    std::array<bool, 4> exact;
    // The first opening of the transmitter comes so long after the start of the first recording.
    int first_beacon;
    // A recording is right when it starts up to so much too early or too late, and the next one can only be so much
    // earlier than planned.
    double good_enough;
    int earliest;
    // After the schedule was moved, so many recordings are not looked at.
    int settling;

    // From each recording to the next one, then again from the first one on.
    std::array<uint32_t, 4> intervals() const;
    // Start of the very first recording, from the number and the start of one that was made before the schedule was moved.
    uint32_t firstStart(uint32_t number, uint32_t start) const;
};

// Which block of which burst of a round a recording is for: burst 0 follows the beacon directly.
struct RecordingSlot
{
    int frame;
    int block;
};

// Four recordings in three frames, as many as a schedule for any adapter leaves USB 2 the time for. After each beacon that
// asks for new blocks the VTX sends four of them, and repeats them in another order until the next one. These places have
// four different ones. A round that starts a frame later gets only two or three of the four, and all of them are received
// without a fault, so it looks like a bad connection in which nothing is wrong with the signal.
constexpr std::array<RecordingSlot, 4> kRecordingSlots = {{{0, 0}, {0, 3}, {1, 3}, {2, 2}}};
const RecordingPlan& roundPlan();

// The four blocks of every burst, as pieces of the converters' samples, see Unfolder.
// Each piece is recorded over the one before the last, which has to be sent by then. So the third and the fourth start four
// symbols late in their blocks. With the third at the start of its block, 47 us were left on average, and 1 of 50 blocks of
// a real VTX got lost.
constexpr std::array<int, 4> kPieceStarts = {0, 6171, 14400, 20571};
constexpr int kPieceTicks = 4096;
// End of the first piece, start of the second one, its end, and so on, after the start of the first one. The adapter
// stops about 1 us late. The first piece of two ends right with that: what it recorded too much would be at the start of the
// next one, and miss there at the end. The second one is followed by a new start and may be longer. The last one must be:
// 15 words were missing at its end.
constexpr std::array<uint32_t, 7> kPieceEvents = {kPieceTicks - 5,  6171, 6171 + kPieceTicks, 14400, 14400 + kPieceTicks - 5, 20571, 20571 + kPieceTicks + 10};
const RecordingPlan& piecePlan();
// Whether the recorder already wrote over a piece while USB sent it. `sent` is when the adapter had sent all of it, and
// `frame_start` the start of the frame, both on its clock.
bool isPieceDamaged(uint32_t number, uint32_t frame_start, uint32_t sent);

//===================================================================================
//===================================================================================
// How the video is received.
enum class VideoMode
{
    // By rounds. The VTX sends each block several times.
    Rounds,
    // All blocks are recorded, so the VTX has to send each one only once: many times as much video. See kVideoSteps.
    AllBlocks,
};

//===================================================================================
//===================================================================================
// What the VTX is asked for with VideoMode::AllBlocks.
struct VideoStep
{
    // See BeaconContent. With 0, 1, 5 and 6 a VTX sent no video that could be read.
    int modulation;
    // A beacon asks for new blocks in every so many frames. In the others the VTX sends the same blocks once more, so that one
    // that was missed the first time comes again. The last of them has a request for that, see kAllBlocks.
    int frames;
    // Quality of the signal that it needs, as Receiver shows it, with something to spare.
    float needed_db;
};

// From the one that gets through best to the one with the best picture: 2.6, 8, 16 and 23 Mbit/s of room. There is none with
// each block twice: with a new beacon and a request in turns a VTX went on making 8 Mbit/s, and only half of its pictures
// came.
constexpr std::array<VideoStep, 4> kVideoSteps = {{{2, 3, 0.0f}, {2, 1, 8.0f}, {3, 1, 14.5f}, {4, 1, 20.5f}}};

//===================================================================================
//===================================================================================
// Direct binding uses a new receiver identity and requires the physical bind button on the VTX.
class Binding
{
public:
    enum class Stage
    {
        Idle,
        Searching,
        Assigning,
        Reconnecting,
        Verifying,
        Bound,
        Multiple,
        Failed,
    };

    // Its beacons are asked for so many frames ahead. They depend on the replies, so none can be prepared before, and on the
    // Oculus Go one takes up to 30 ms while the replies are decoded.
    static constexpr int kFramesAhead = 12;

    // `shift` is the place in kCallShiftsHz to begin with.
    explicit Binding(uint32_t goggles, size_t shift = 0);
    Stage stage() const { return m_stage; }
    // Where the beacons have to go. It changes while no VTX is found.
    size_t shift() const { return m_shift; }
    uint32_t vtx() const { return m_target; }
    void received(const Reception& reception);
    std::optional<BeaconMessage> beacon(int64_t frame, int channel_mhz);

private:
    void enter(Stage stage);
    void searchElsewhere();

    const uint32_t m_goggles;
    size_t m_shift;
    // When the beacons there began or begin, and whether nothing had answered at the one before. Since then: when a VTX
    // without video was last heard, and since when, or since when one of m_candidates.
    int64_t m_shifted = 0;
    bool m_left_unanswered = false;
    std::optional<int64_t> m_last_answer;
    std::optional<int64_t> m_answered_since;
    uint32_t m_target = 0;
    Stage m_stage = Stage::Searching;
    std::map<uint32_t, int> m_candidates;
    int64_t m_now = 0;
    int64_t m_since = 0;
    int64_t m_first_reply = -1;
    int64_t m_last_signal = 0;
    int64_t m_video_start = 0;
    int m_replies = 0;
    // Those of m_target that name no receiver yet.
    int m_unassigned = 0;
};

//===================================================================================
//===================================================================================
// Radio settings for one session, including an optional direct bind.
struct LinkSettings
{
    int channel_mhz = 5735;
    // The receiver ID (copied or generated) and the VTX ID. Binding discovers its own target.
    uint32_t goggles = 0;
    uint32_t vtx = 0;
    VideoMode video = VideoMode::Rounds;
    // With VideoMode::AllBlocks.
    PieceFormat pieces = PieceFormat::BothAntennas;
    bool bind = false;
    // The place in kCallShiftsHz to begin with: the one that a VTX answered last.
    size_t shift = 0;
};

//===================================================================================
//===================================================================================
// Decides about the link. All calls have to come one after the other.
//
// Frames are counted by the beacons: frame n is from the n-th opening of the transmitter on until the next one.
class Link
{
public:
    explicit Link(const LinkSettings& settings);
    const RecordingPlan& plan() const { return m_plan; }

    // Until a new VTX is bound. Then this becomes an ordinary link with it, without a pause.
    bool isBinding() const { return m_binding && m_binding->stage() != Binding::Stage::Bound; }
    Binding::Stage bindingStage() const { return m_binding ? m_binding->stage() : Binding::Stage::Idle; }
    uint32_t boundVtx() const { return m_binding ? m_binding->vtx() : 0; }

    // Ordinary link beacons can be prepared in advance. Binding depends on live replies.
    std::vector<BeaconMessage> beacons() const;
    // What to send in a frame, nothing in most. To be asked for each frame once, in order.
    std::optional<BeaconMessage> beaconFor(int64_t frame);
    // Where the last one of beaconFor() has to go, a place in kCallShiftsHz.
    size_t shift() const { return isBinding() ? m_binding->shift() : m_shift; }
    // A message for the VTX, sent twice when the link stands. Nothing when another one is under way.
    void send(const std::vector<uint8_t>& message);
    bool isSending() const { return !m_command.empty(); }
    // All pieces of the last message went out at least once.
    bool wasSent() const { return m_command.empty() || m_command_tries > 1 || (m_command_tries == 1 && !m_command_piece); }
    // What the VTX shall send from now on. Only for VideoMode::AllBlocks.
    void askFor(const VideoStep& step) { m_step = step; }

    // Where and when a recording was made: its number, counted by the program in the adapter, its own start on the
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
    static constexpr int kEveryFrame = 220;     // until this one, a beacon in each frame asks for new blocks; then rounds begin
    static constexpr int kLoop = 256;           // from here on 32 beacons repeat
    static constexpr int kLoopLength = 32;

    BeaconMessage message(int number, int modulation, const std::vector<uint8_t>& command = {}) const;
    BeaconMessage repeatRequest(int number, int modulation) const;
    VideoStep stepOf(int64_t number) const;
    void callAgain(int64_t frame);
    void goOnAfterBinding();
    void followSignal(double start);
    void followOffset(const Reception& reception);

    LinkSettings m_settings;
    std::optional<Binding> m_binding;
    const RecordingPlan& m_plan;

    // Beacons.
    int64_t m_call = 0;
    int m_calls = 1;
    size_t m_shift;
    // Something of a VTX was received since the start of this call.
    bool m_answered = false;
    VideoStep m_step;
    std::vector<std::vector<uint8_t>> m_command;
    int m_command_tries = 0;
    // The next of its pieces; nothing while it does not go out.
    std::optional<size_t> m_command_piece;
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
    int m_settling = 0;
    uint8_t m_steering = 1;
    int32_t m_correction = 0;

    std::optional<double> m_offset;
    int m_without_block = 0;
};

//===================================================================================
//===================================================================================
// Decides when the beacon of each frame goes to the adapter, which lets one out at each opening of its transmitter. All
// times in fifths of a microsecond from the start of the first recording on.
class BeaconSchedule
{
public:
    // A beacon has left the adapter so long after its opening.
    static constexpr int kGone = 5200;
    // The transmitter is closed again so long after an opening, with some room. A packet that comes before would leave at once.
    static constexpr int kClosed = 1500;
    // No upload starts between these two times after an opening. USB sends the first two pieces of a frame then, and has no
    // time to spare: the recorder soon writes over them. With uploads at any time, 20 to 40 ms of each second were damaged on the
    // Oculus Go, where no thread of an app is always on time. The third and the fourth piece may be sent a little later.
    // Measured there with uploads at random times: of the second pieces 0.3 % were too late with a start until 6000, 2 to 4 %
    // until 9500, 86 % at 11000 and all of them from 12000 to 20000.
    static constexpr int kBusyFrom = 5000;
    static constexpr int kBusyUntil = 27700;
    // This late when no other beacon waits in the adapter: after kBusyUntil it could miss its own opening.
    static constexpr int kBusyFromAlone = 9500;

    // `first_beacon` is the opening of frame 0. With `ahead`, which is for pieces, a beacon goes to the adapter while the one
    // before still waits there, a whole frame earlier. Otherwise at least `earliest` after the opening before its own.
    BeaconSchedule(int64_t first_beacon, int earliest, bool ahead) : m_first_beacon(first_beacon), m_earliest(earliest), m_ahead(ahead) {}

    struct Next
    {
        // So long there is nothing to do; 0: now.
        int64_t wait = 0;
        // So long until the number of beacons in the adapter is known, which needs no time on USB. It is good to look before
        // the upload may start: a register took more than a millisecond at times.
        int64_t wait_to_check = 0;
        // It would not be there in time any more.
        bool late = false;
        // So many should still be waiting in the adapter now.
        int waiting = 0;
    };
    Next next(int64_t now) const;
    int64_t frame() const { return m_frame; }
    // The beacon of this frame is in the adapter, or there will be none. Goes on to the next frame.
    void done(bool sent);

private:
    const int64_t m_first_beacon;
    const int m_earliest;
    const bool m_ahead;
    int64_t m_frame = 0;
    // That of the frame before is in the adapter. Without it this one would leave a frame early.
    bool m_sent = false;
};

//===================================================================================
//===================================================================================
// Sets the gain of the receiver by the level of the recordings of a round.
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
    // How strong a signal of this level is, whatever the gain: the index that would give it the level wanted, in dB.
    float strengthOf(float level) const;

private:
    int m_index = kFirst;
    std::vector<float> m_levels;
    // Recordings still made with the gain before.
    int m_old = 0;
};

//===================================================================================
//===================================================================================
// Sets the gain of one antenna for the pieces, which are taken in front of the filters that would hide a level that is too
// high. Once in each frame: when the third piece has come, there may be time to change it before the next frame begins. With
// a VTX that was moved, the signal changed by 5 dB from one frame to the next and by 10 dB within ten.
// On a busy Oculus Go a new gain came 3 to 5 frames after the piece that asked for it. So each piece counts with the gain it
// was recorded with. When the last one ordered was taken for that, the same change was ordered again and again: the gain ran
// from one end to the other, and a second of video was lost each time.
class PieceGain
{
public:
    // The adapter has no more gain below this one, and still sends its own packets with it, see stop_due in
    // realtek_pieces.S. With 0x28 a weak signal was too small for the converters: their own noise covered it, which cost 4 dB.
    static constexpr int kLeast = 0x1c;

    explicit PieceGain(PieceFormat format = PieceFormat::BothAntennas) : m_wanted_level(format == PieceFormat::OneAntenna ? 50.0f : 42.0f) {}

    // Level of a piece in units of the converters, and the start of the piece on any clock in fifths of a microsecond.
    // Returns the new index when it should change; the caller then calls changed().
    std::optional<int> add(uint32_t number, int64_t start, float level) { return addAt(number, indexAt(start), level); }
    // The same for a piece whose index the adapter has told, without changed().
    std::optional<int> addAt(uint32_t number, std::optional<int> recorded_with, float level);
    // The adapter took the new index at some time between these two, on the same clock.
    void changed(int64_t from, int64_t to);
    int index() const { return m_index; }
    // How strong the signal was in the last frame: the index that would give it the level wanted, in steps of 1 dB.
    float strength() const { return m_before; }

private:
    struct Change
    {
        int index;
        int64_t from;
        int64_t to;
    };
    // Nothing if it changed during the piece.
    std::optional<int> indexAt(int64_t start) const;

    // With the 10 bits of the RTL8822E and 4 bits for each carrier, made pieces came out right with 45 to 65. Below that the
    // noise of the converters is too strong, and above it its wrong values cannot be told from the right ones any more, see
    // Unfolder.
    const float m_wanted_level;
    int m_index = kLeast;
    // The newest last. The first one holds from the beginning.
    std::vector<Change> m_changes = {{kLeast, std::numeric_limits<int64_t>::min(), std::numeric_limits<int64_t>::min()}};
    uint32_t m_frame = 0;
    // The index that would be right for the loudest piece of this frame so far, and for the frame before.
    std::optional<float> m_wanted;
    float m_before = 0.0f;
};

//===================================================================================
//===================================================================================
// For an adapter that records only one antenna at a time and gives a short look at the other one in each frame: sets the gain of
// both and takes the stronger one. The adapter tells with each piece what it was recorded with.
class AntennaChoice
{
public:
    struct Change
    {
        std::array<std::optional<int>, 2> gains;
        std::optional<int> antenna;
    };
    // A piece of `antenna`, recorded with these indices of the gain, and the level of the other antenna if there was a look at it,
    // which comes with the third piece of a frame. Returns what should change.
    Change add(uint32_t number, int antenna, const std::array<int, 2>& gains, float level, std::optional<float> other_level);
    int antenna() const { return m_antenna; }
    const PieceGain& gain(size_t antenna) const { return m_gains[antenna]; }

private:
    std::array<PieceGain, 2> m_gains = {PieceGain(PieceFormat::OneAntenna), PieceGain(PieceFormat::OneAntenna)};
    // The one that was asked for last.
    int m_antenna = 0;
    // By how many dB the other one was stronger lately.
    float m_lead = 0.0f;
};

//===================================================================================
//===================================================================================
// Chooses the highest video step the signal and processor can sustain. Loss and backlog
// trigger quick reductions. At the top step we also check decoder load over three seconds.
class VideoRate
{
public:
    // Places in kVideoSteps.
    static constexpr int kLeast = 0;
    static constexpr int kMost = static_cast<int>(kVideoSteps.size()) - 1;
    static constexpr int kFirst = 1;

    // Counted from the start.
    struct Totals
    {
        uint64_t pieces = 0;
        uint64_t decoded = 0;
        uint64_t complete = 0;
        // Blocks that did not come in any of their copies.
        uint64_t blocks_lost = 0;
        // Of all threads together.
        double decoding_ms = 0.0;
        // Not counted: pieces that wait for a thread now.
        size_t waiting = 0;
        // Not counted either, for pieces that are read with one of two antennas where that is enough: the quality with one, and
        // how many times as long a piece takes with both.
        std::optional<float> one_antenna_db;
        float both_take = 1.0f;
    };
    // So many of them, 43 ms, that do not become fewer for kSlotsBehind slots mean that the threads do not keep up. A single
    // hold-up does not: on the Oculus Go Android sometimes takes all cores for up to 0.2 s, and the threads catch up
    // afterwards. Less video would change nothing then, but it would be coarse for 6 to 13 s.
    static constexpr size_t kBacklog = 24;
    static constexpr int kSlotsBehind = 4;
    // The part of their time that the threads may be at work with the best step. They need all cores for it, as the video
    // decoder and the display do. A Raspberry Pi 4 left no piece out with 85 %, but showed only 49 to 56 of 60 pictures, and
    // all 60 with the next step. An Oculus Go shows all of them with 46 %, and showed as few as the other one above 70 %.
    static constexpr double kMostLoad = 0.7;
    // At 24 Mbit/s the ZERO 3 with Rockchip MPP kept showing 59-60 FPS with three-second
    // loads up to 85.6%. At 70% it stepped down even when the decoder queue was empty.
    static constexpr double kRadxaZero3Load = 0.87;
    // What is expected before it is tried: the threads disturb each other, so it gets more than that.
    static constexpr double kMostExpectedLoad = 0.55;
    // The same when failed attempts have shown how much more it gets, so that is in the expected load already.
    static constexpr double kMostKnownLoad = 0.65;
    // The same for the others, which only have to keep up: a slower one saves little time.
    static constexpr double kMostExpectedOfOthers = 0.8;
    explicit VideoRate(double most_load = kMostLoad) : m_most_load(most_load)
    {
    }

    // To be called for each piece while blocks arrive. Returns the new step when it should change.
    std::optional<int> add(const Totals& totals, float quality_db, int threads);
    // No blocks arrive. It begins with kFirst again then.
    void pause();
    int step() const { return m_step; }
    // Never chooses a better step than this one.
    void limitTo(int step) { m_most = step; }
    // Whether the threads were the reason for the last worse step, as they fell behind or had too much to do, and not lost
    // pieces.
    bool fellBehind() const { return m_fell_behind; }

private:
    // So many pieces are looked at together, 72 ms.
    static constexpr uint64_t kSlot = 40;
    static constexpr size_t kSlotsPerSecond = 14;
    static constexpr int kUsualWait = 3 * kSlotsPerSecond;
    // A step that fails before that was wrong from the beginning.
    static constexpr int kSoon = 20 * kSlotsPerSecond;
    static constexpr int kLongestWait = 120 * kSlotsPerSecond;

    struct Slot
    {
        uint64_t failed = 0;
        // Pieces whose content is missing in the picture.
        uint64_t holes = 0;
        double decoding_ms = 0.0;
        float quality_db = 0.0f;
        std::optional<float> one_antenna_db;
        float both_take = 1.0f;
    };
    struct Choice
    {
        int step = 0;
        double expected_load = 0.0;
    };
    // Sum over the newest ones.
    uint64_t holes(size_t slots) const;
    // The part of the time that the threads were at work, over the newest ones.
    double load(size_t slots, int threads) const;
    Choice bestStep(size_t slots, int threads) const;
    bool isKnownTooMuch(double expected_load) const;
    void learnLoad(int threads);
    void wentWrong();
    std::optional<int> change(int step);

    const double m_most_load;
    int m_step = kFirst;
    int m_most = kMost;
    // At the end of the last slot.
    std::optional<Totals> m_before;
    // Since the last change, the newest last.
    std::deque<Slot> m_slots;
    // The first slots after a change still have pieces from before it.
    int m_settling = kSettling;
    // Nothing is known about this signal yet.
    bool m_starting = true;
    // Slots that ended with a backlog that was not getting smaller, since the last one without.
    int m_behind = 0;
    // Slots since the last change, and how many of them a better step needs. Each failed attempt is seen in the picture, so the
    // next one waits twice as long, unless the signal is better than it was then.
    int m_passed = 0;
    int m_wait = kUsualWait;
    bool m_went_up = false;
    bool m_fell_behind = false;
    float m_tried_db = 0.0f;
    // About the attempts with the best step that were too much for the processor, one after the other: how many there were, how
    // many times the expected load they got at least, and the slots since the last one.
    int m_too_much = 0;
    double m_times_expected = 1.0;
    int m_since_too_much = 0;
    // For the current step.
    double m_expected_load = 0.0;

    static constexpr int kSettling = 2;
};

} // namespace gs::avatar
