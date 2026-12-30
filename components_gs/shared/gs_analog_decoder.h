#pragma once

#include <array>
#include <atomic>
#include <cmath>
#include <complex>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include "gs_analog_pairs.h"

namespace gs::analog
{

//===================================================================================
//===================================================================================
// Decodes NTSC and PAL video from the 5 or 10 MS/s two-antenna sample stream of an RTL8822B or
// RTL8822E (realtek_iq_stream.h) in real time. Finds out itself which of the two it is. The picture is black
// and white, or in colour if wanted and if the signal is good enough for it.
//
// Phases are 16 bit numbers, 65536 for a full turn, so differences wrap by themselves. The phase
// step over one 200 ns sample is a frequency modulo 5 MHz in the same unit: 65536 for 5 MHz.
// Black to white is up to 7 MHz, so every sample of the picture may be 5 MHz higher than it looks.
// Antenna B is sampled about 175 ns later in the signal than antenna A; how the phase step splits
// over the two unequal parts tells which one it is.
//
// The colour carrier, 3.58 MHz in NTSC and 4.43 MHz in PAL, is above half the sample rate: each
// antenna alone sees it at 1.42 or 0.57 MHz, mixed with the fine detail of the brightness. The two of them together, at uneven times, tell both
// apart: a filter over the samples of both passes the carrier and nothing of the brightness.
//
// The work of a line has two parts. What it teaches about the signal the next line needs at once, so this
// is done in order. Its colour and its pixels nothing waits for before the next field: a second thread can
// draw them, for processors whose cores are too slow to do both. What makes the shown picture of the drawn rows
// can go to a third one. The pictures are the same.
//
// With 10 MS/s, which need USB 3, there is a sample more between each two of the others. Those of before still do all the
// work above, as they do without them. The steps over 100 ns tell on their own whether a frequency is 5 MHz higher than it
// looks, and they show the brightness up to 5 MHz instead of 2.5: the picture has twice as many columns.
//
// Over USB 2 the adapters can send pairs of their converters instead of the filtered samples, still 5 MS/s. gs_analog_pairs.h
// makes the phases of both kinds of samples of 10 MS/s out of them. They are noisier, so the adapter changes between the two
// with the signal, at any sample; the lines that have none are drawn from the normal brightness.
//
// When the signal gets lost, the lines go on for three seconds where the next ones of the camera are expected, as snow,
// like in an analog receiver. Meanwhile the lines are searched for: a signal that comes back is in its place at once.
class AnalogDecoder
{
public:
    // Size of a field with square pixels when each row counts twice: 320 x 240 or 384 x 288.
    static constexpr int kMaxWidth = 384;
    static constexpr int kMaxHeight = 288;
    // The samples that it takes: 5 or 10 MS/s, or 5 MS/s of which any part may be pairs. The fine one makes pictures of 640 x 480
    // or 768 x 576, and so does the paired one of fields that begin with pairs. Its other pictures are those of the normal one.
    enum class Rate
    {
        Normal,
        Fine,
        Paired,
    };
    // Parts of the colour carrier are given in this fraction of white.
    static constexpr int kColourUnit = 4096;

    struct Field
    {
        // width x lines, 0 = black.
        const uint8_t* pixels = nullptr;
        // Parts of the colour in the directions of blue (U) and red (V), colour_width x lines, or null
        // when the picture is black and white.
        const int16_t* colour_u = nullptr;
        const int16_t* colour_v = nullptr;
        // Size of the picture that drawField() makes. Its pixels are square.
        int width = 0;
        int height = 0;
        // Rows of the numbers above: as many as the picture has, or half as many with the fine rate.
        int lines = 0;
        int colour_width = 0;
        bool pal = false;
        // The second field of a frame. The picture is drawn at the same height for both.
        bool second = false;
        uint32_t number = 0;
        // When it was complete: time since the start of the decoder in 1/5 us, with the missing samples.
        uint64_t sample = 0;
        // Share of the lines with a sync pulse where it belongs. Below a fifth in noise alone.
        float good_lines = 0;
        // Whether it was drawn mostly without a signal: snow.
        bool snow = false;
    };

    struct Stats
    {
        uint32_t lines = 0;
        uint32_t good_lines = 0;
        uint32_t acquisitions = 0;
        bool locked = false;
        // The signal is lost, and only snow is drawn.
        bool snow = false;
        bool pal = false;
        // Signal to noise ratio of the receiver, measured in the sync pulses.
        float snr_db = 0;
        // The same for each antenna alone. Low for an antenna that hears something else than the camera.
        std::array<float, 2> antenna_snr_db = {};
        // They are of pairs. With a weak signal those have more noise than normal samples.
        bool pairs = false;
        // What that noise is in the brightness, root mean square, as a share of white.
        float picture_noise = 0;
        float period_us = 0;
        float sync_depth_mhz = 0;
        float skew_ns = 0;
        // Size of the colour burst in MHz, how much stronger than the noise it is in a single line,
        // and how much of the colour is shown, 0 to 1. Zero without colour.
        float burst_mhz = 0;
        float burst_snr = 0;
        float colour = 0;
    };

    using FieldCallback = std::function<void(const Field&)>;
    // Rows of the picture of a field from "from" to before "to" are ready, while the ones below them still arrive. Number and sample
    // of the field are not known yet. The rows come in their order, but a field that breaks off is followed by row 0
    // of the next one without having been complete.
    using RowsCallback = std::function<void(const Field&, int from, int to)>;

    // How many threads share the work, the one of push() included. A second one draws the lines. A third one makes the shown
    // picture of them, which is about a third of that work: on a Raspberry Pi 4 the lines of the fine rate in PAL leave
    // a single thread no time for it. The callbacks run on the last one. The pictures are the same in all cases.
    static constexpr int kMostThreads = 3;

    // The field has the same pixels as the rows before it.
    explicit AnalogDecoder(FieldCallback on_field, int threads = 1, RowsCallback on_rows = nullptr, Rate rate = Rate::Normal);
    // Draws what is left first.
    ~AnalogDecoder();
    AnalogDecoder(const AnalogDecoder&) = delete;
    AnalogDecoder& operator=(const AnalogDecoder&) = delete;

    // With pairs in some fields only, all following ones get the large size too: a recording needs a constant one. On any
    // thread.
    void keepLarge(bool keep) { m_keep_large = keep; }

    // Takes samples as the adapter sends them: antenna A in bits 0-23, B in bits 24-47.
    void push(const uint64_t* samples, size_t count);
    // Says that samples are missing before the next ones. The lines go on in the picture where
    // they belong, so a gap costs only the lines in it.
    void skip(uint64_t count);
    // Forgets the signal, for another channel.
    void reset();
    // Whether to decode the colour, off at the start.
    void setColour(bool wanted);
    // Waits until all lines so far are drawn and the callback has returned from their fields.
    void finish();

    Stats stats() const;
    // The other threads that share the work, for their processor time.
    std::vector<std::thread::native_handle_type> threads();

private:
    // Samples of a line that are worked on, from the start of its sync pulse on.
    static constexpr int kLineSamples = 320;
    // The same with the fine rate.
    static constexpr int kFineSamples = 2 * kLineSamples;

    struct Line
    {
        // Frequency above black, taken as -1 to 4 MHz: the mean of both antennas. Unlike in a phase step 5 MHz are
        // 16384 here, so that 5 MHz more fit into 16 bits too.
        std::array<int16_t, kLineSamples> value;
        // What the mean is above the frequency of antenna A alone.
        std::array<int16_t, kLineSamples> added;
        // How much more likely the frequency is as it is than 5 MHz higher.
        std::array<int16_t, kLineSamples> evidence;
        // The same for 5 MHz lower, where only the sync pulses are: positive when it is lower.
        std::array<int16_t, kLineSamples> lower;
        // Time from the start of the sync pulse to the first sample, in samples.
        float offset = 0;
        // Share of antenna B in the mean, and how much earlier than those of A its steps are.
        float share_b = 0;
        float early = 0;
        // How sure "evidence" is: 1 on a signal of 14 dB from both antennas.
        float certainty = 1;
        // Mean square that the noise alone gives to the phase between the antennas, in turns squared.
        float noise = 0;
        // Phase between the antennas less the one that the frequency as it is has without echoes.
        std::array<int16_t, kLineSamples> turn;
        // Phase step of the last part of each sample, from antenna B to the next A, above black. It is
        // so short that it is never 5 MHz off.
        std::array<int16_t, kLineSamples> short_step;
        // With the fine rate: frequency above black over each 100 ns, the mean of both antennas, in the unit of "value".
        // Two of them are a step of the others.
        std::array<int16_t, kFineSamples> fine;
        // Phase of the colour carrier at the first sample, in turns.
        float carrier = 0;
        // Direction of the red part, which PAL turns round from line to line: 1 or -1.
        float red = 1;
        // Row in the picture, or negative.
        int row = -1;
        // Whether its sync pulse is where it belongs.
        bool good = false;
        // Whether it has the fine steps: with the paired rate only a line of pairs.
        bool has_fine = false;
    };

    // The lines that the search finds in some samples: how clearly, the start of one of them in the phase buffers, and
    // the levels.
    struct FoundLines
    {
        float quality = 0;
        double start = 0;
        float black = 0;
        float depth = 0;
    };

    // Where the lines of the camera are, from all of them in the last seconds: the straight line with the least square
    // error through their starts. So exact that after three seconds without a signal the place is still known to
    // about a sample.
    struct LineClock
    {
        // Lines between two measurements.
        static constexpr uint64_t kEvery = 64;
        // Measurements after which it counts, 0.2 s, and the most that it looks back, 8 s.
        static constexpr int kSure = 50;
        static constexpr int kLongest = 2000;

        int count = 0;
        // Start of a line in samples since the start of the decoder, and the number of that line in half lines.
        double start = 0;
        int64_t half_line = 0;
        double period = 0;

        void learn(double line_start, int64_t line, double line_period);
        // Whether a line starts where it should.
        bool expects(double line_start, int64_t line) const { return count > 0 && std::fabs(line_start - predict(line)) <= 4.0; }
        double predict(int64_t line) const { return start + 0.5 * static_cast<double>(line - half_line) * period; }
        bool sure() const { return count >= kSure; }
    };

    // What the receiver of an antenna adds to its samples: an offset, and Q a little larger than I or
    // not quite at a right angle to it.
    struct Balance
    {
        float offset_i = 0;
        float offset_q = 0;
        // The corrected Q is gain * Q + skew * I.
        float gain = 1;
        float skew = 0;
        // Strength of the signal.
        float level = 0;
        int updates = 0;
    };

    // The colour filter: samples it reaches to each side, and the places in a line where it is
    // computed, every second sample.
    static constexpr int kReach = 5;
    static constexpr int kTaps = 2 * kReach + 1;
    static constexpr int kColourFrom = 44;
    static constexpr int kColourPlaces = 136;
    static constexpr int kColourWidth = kMaxWidth / 2;

    // Weights of the steps around a sample, for the real and the imaginary part.
    struct ColourFilter
    {
        // Share of the step, noise of the phases of each antenna, and carrier that antenna B receives for that of
        // antenna A, which it was made for.
        float split = 0;
        std::array<float, 2> noise = {};
        std::complex<float> ratio = 1.0f;
        // What it leaves of the carrier in each antenna.
        std::array<std::complex<float>, 2> gain = {0.5f, 0.5f};
        std::array<float, kTaps> step_re = {};
        std::array<float, kTaps> step_im = {};
        std::array<float, kTaps> short_re = {};
        std::array<float, kTaps> short_im = {};
        // Sum of the squares of its weights for the phases of each antenna: what it makes of their noise.
        std::array<float, 2> energy = {};
    };

    // Samples of the burst, and the weights that give its real and imaginary part from the phases there.
    // "energy" is the sum of their squares.
    static constexpr int kBurstFrom = 28;
    static constexpr int kBurstLength = 11;
    struct BurstFilter
    {
        std::array<float, kBurstLength> re = {};
        std::array<float, kBurstLength> im = {};
        float energy = 0;
    };

    // What echoes add to the phase between the antennas, over the frequency: a curve with a constant, a
    // linear and a square part. A Kalman filter learns it while receiving, and knows how sure it is at
    // each frequency.
    struct EchoCurve
    {
        static constexpr size_t kParts = 3;
        // Frequencies in steps of 0.31 MHz from 3 MHz below black on; sixteen of them are 5 MHz. In the unit of the
        // values of a line.
        static constexpr int kPlaces = 32;
        static constexpr int kLowest = -9830;
        static constexpr int kPlaceShift = 10;

        std::array<float, kParts> parts;
        std::array<std::array<float, kParts>, kParts> variance;

        // The curve at the frequencies, in 1/256 of a turn. For the frequency as it looks, for 5 MHz more
        // and for 5 MHz less, and the share of the evidence that counts, in 1/128.
        std::array<int8_t, kPlaces> as_it_is;
        std::array<int8_t, kPlaces> higher;
        std::array<int8_t, kPlaces> lower;
        std::array<int8_t, kPlaces> share;

        void reset();
        // Forgets a little of what it knows, for the time of some lines.
        void age(float lines);
        // Learns a phase in turns, with its mean square error, at a frequency in units of 5 MHz.
        void learn(float frequency, float phase, float error);
        // Computes the values above. "error" is the mean square of a single phase.
        void draw(float error);
        static size_t place(int32_t frequency);
        static float frequency(size_t place);
    };

    // What the search in decideLine() weighs the samples of a line with. Shares are in 1/32768, frequencies in the unit of
    // the values of a line.
    struct Votes
    {
        static constexpr int16_t kTurn = 16384;                                  // 5 MHz
        // Frequencies closer than this are the same, and a difference larger than "far" tells no more.
        static constexpr int16_t kSame = kTurn / 10;
        static constexpr int16_t kFar = kTurn * 3 / 5;
        // Above this a frequency cannot be 5 MHz higher still.
        static constexpr int16_t kHighest = kTurn / 2;
        static constexpr int16_t kLargestJump = kTurn * 6 / 5;
        // Darker than the one as it is, or brighter than the other one 5 MHz higher, is unlikely. The price for
        // that is five times the frequency beyond, which counts up to half a MHz.
        static constexpr int16_t kDarkest = -kTurn * 7 / 100;
        static constexpr int16_t kUnlikely = 1600;
        // Share of the hint of the last picture.
        static constexpr int16_t kHintBefore = 832;

        // Shares of the evidence of the line and of its neighbours, and of the hint of the line above.
        int16_t weight = 0;
        int16_t weight_above = 0;
        int16_t weight_below = 0;
        int16_t hint_above = 0;
        int16_t brightest = 0;
        // Frequency for a pixel value, in 1/256.
        int16_t from_pixel = 0;
    };

    // How finishColour() averages, in 1/32768.
    struct RowMean
    {
        // Sum of the change of five pixel values that is noise only, how much more is surely a movement, and what
        // a step of it adds to the share of the new field.
        static constexpr uint16_t kNoise = 20;
        static constexpr uint16_t kMoving = 74;
        static constexpr int16_t kPerStep = 437;

        int16_t still = 0;
        // The fading may be more than 1: it is 2^fading_shift times as much.
        int16_t fading = 0;
        int16_t fading_shift = 0;
        // Shares of a place itself, of the mean of the two beside it and of the mean of the two after those.
        int16_t own = 0;
        int16_t near = 0;
        int16_t far = 0;
        // Of the mean over the rows.
        int16_t colour = 0;
    };

    // What differs between NTSC and PAL.
    struct Standard
    {
        bool pal;
        double period;
        int half_lines_per_field;
        // From the start of the vertical sync to the first visible line, in half lines.
        int first_row;
        int width;
        int height;
        // Brightness from black to white, as a multiple of the depth of the sync pulse.
        float white;
        // Visible part of a line.
        float first_pixel_us;
        float last_pixel_us;
        // Turns of the colour carrier in a line.
        double carrier_turns;
    };

    static const Standard kNtsc;
    static const Standard kPal;

    // How the colour of a field is averaged, see finishColour().
    struct ColourMean
    {
        // How much of the colour is shown.
        float colour = 0;
        // Share of the new field where nothing moves.
        float still = 0;
        // How much coarser the colour gets, 0 to 1.
        float coarse = 0;
        // How much paler it gets where something moves.
        float fading = 0;
        // Colour whose square is not larger than this is mostly noise.
        float doubtful = 0;
    };

    // A line whose samples are decided, with all that drawing it needs.
    struct Drawing
    {
        // Frequency above black, with 5 MHz added where they belong, in the unit of the values of a line.
        std::array<int16_t, kLineSamples> brightness;
        // The same with the fine rate, and the mean square of the noise in its finest detail.
        std::array<int16_t, kFineSamples> fine;
        float fine_noise = 0;
        bool has_fine = false;
        // The field is drawn at the fine size.
        bool large = false;
        const Standard* standard = nullptr;
        int row = 0;
        bool good = false;
        // Drawn without a signal.
        bool snow = false;
        // Place of the first pixel and from one to the next, in samples, and pixel value for a frequency.
        float first_place = 0;
        float step = 0;
        float scale = 0;

        // The rest is for the colour. These are the ones of the line.
        bool in_colour = false;
        std::array<int16_t, kLineSamples> added;
        std::array<int16_t, kLineSamples> short_step;
        float offset = 0;
        float share_b = 0;
        float carrier = 0;
        float red = 1;
        // And these those of the decoder at this line.
        ColourFilter filter;
        // What the filter leaves of the carrier, see carrierGain().
        std::complex<float> gain = 1.0f;
        double carrier_step = 0;
        float split = 0;
        float depth = 0;
        float burst = 0;
        float swing = 0;
        float colour_noise = 0;
        float colour = 0;

        // The field that the line is of.
        int64_t field = 0;
        bool second = false;
        ColourMean mean;

        // Set in the last line of a field.
        bool ends_field = false;
        uint32_t number = 0;
        uint64_t sample = 0;
    };

    // Rows of the shown picture to make, with what is known of their field.
    struct Finishing
    {
        const Standard* standard = nullptr;
        bool large = false;
        int from = 0;
        int to = 0;
        bool second = false;
        bool in_colour = false;
        ColourMean mean;
        // Set for the last rows of a field, together with the rest.
        bool ends_field = false;
        uint32_t number = 0;
        uint64_t sample = 0;
        float good_lines = 0;
        bool snow = false;
    };

    // A thread that does jobs in the order in which one other thread gives them, and what the two know of each other. The jobs
    // themselves lie in a ring outside: here they are only counted. Without its thread, a job is done by the one that gives it.
    class Helper
    {
    public:
        ~Helper() { stop(); }
        // "work" gets the number of each job.
        void start(std::function<void(uint64_t)> work);
        // Ends the thread after the last job.
        void stop();
        bool runs() const { return m_thread.joinable(); }
        std::thread& thread() { return m_thread; }
        uint64_t given() const { return m_given.load(std::memory_order_relaxed); }
        // Waking a thread costs about as much as drawing a line, so not every job has to do it.
        void give(bool wake);
        // Waits until so many jobs are done.
        void waitFor(uint64_t count);

    private:
        void run(const std::function<void(uint64_t)>& work);
        void wake();

        std::atomic<uint64_t> m_given = {0};
        std::atomic<uint64_t> m_done = {0};
        // The count that the other thread waits for.
        std::atomic<uint64_t> m_awaited = {UINT64_MAX};
        std::mutex m_mutex;
        std::condition_variable m_more;
        std::condition_variable m_less;
        bool m_stopping = false;
        std::thread m_thread;
    };

    // A line of the fine rate that waits for the ones after it, see separateFine().
    struct FineLine
    {
        // The samples with what lies around the frequency of the colour carrier. The first pixel of NTSC is drawn from the
        // samples 93 on.
        static constexpr size_t kFrom = 88;
        static constexpr size_t kCount = 544;

        std::array<int16_t, kFineSamples> fine = {};
        // What lies there, as a complex number that turns with it. Nothing outside of the samples above.
        std::array<int16_t, kFineSamples> re = {};
        std::array<int16_t, kFineSamples> im = {};
        // Mean square of the noise in that, and in the finest detail of the line.
        float carrier_noise = 0;
        float fine_noise = 0;
        // Made of the brightness of the normal rate, which has no finer detail.
        bool plain = false;
        // As much of the carrier is taken out, and whether it can be compared with that of other lines.
        float share = 0;
        bool comparable = false;
        const Standard* standard = nullptr;
        int64_t field = -1;
        int row = -1;
        // As in a Drawing.
        float first_place = 0;
        float step = 0;
        float scale = 0;
        // Phase of the carrier at the first sample of the line, in turns, and its turns in a sample of 5 MS/s.
        double carrier = 0;
        double carrier_step = 0;
    };

    // Adds samples of 5 MS/s to the phase buffers, and those between them if there are any.
    void appendPhases(const uint64_t* samples, const uint64_t* between, size_t count);
    void takePhases(const uint64_t* samples, size_t count, int16_t* out_a, int16_t* out_b, int16_t* strength_a, int16_t* strength_b) const;
    // Parts samples of 10 MS/s into those.
    void appendFine(const uint64_t* samples, size_t count);
    void appendPaired(const uint64_t* samples, size_t count);
    // Whether all samples of a line that starts there are pairs.
    bool isPaired(int first) const;
    // The same as trackFineBlack() and readFine() for pairs, and the fine steps of a decided line of them.
    void trackPairs(int first, const Line& line);
    void readPairs(int first, Line& line);
    void finePairs(const Line& line, const std::array<int16_t, kLineSamples>& brightness, std::array<int16_t, kFineSamples>& fine);
    // Goes on with the noise of the samples of a line.
    void changeNoise(bool of_pairs);
    void drop(size_t count);
    void clearLines();
    void clearPicture();
    static void measureBalance(Balance& balance, const uint64_t* samples, size_t count, bool antenna_b, size_t step = 32);
    bool acquire();
    // Best place of the line syncs with the line period of a standard, in the kAcquireSamples samples from "from" on. For
    // a place where a line is expected, "near" gets the best one around it.
    FoundLines findLines(const Standard& standard, size_t from, double expected = 0, FoundLines* near = nullptr) const;
    // Starts with lines that were found.
    void begin(const Standard& standard, const FoundLines& found);
    void processLine();
    // For the time without a signal: keeps what is known while there is one, goes on without it, looks for it.
    struct Kept;
    void keepLevels();
    void keepLevels(Kept& kept, double line_start, int64_t line) const;
    int64_t nearestLine(double line_start) const;
    void hold();
    void searchWhileHeld();
    bool isSnow() const;
    // Mean of the phase steps of both antennas, for the line whose first sample is given.
    void mixAntennas(int first, Line& line);
    void trackSync(int first, Line& line);
    bool findLevel(int first, bool seen);
    void trackVertical(const Line& line);
    // Teaches the curve of the echoes the levels that are known in every line, and what the picture shows.
    void learnFromSync(int first, const Line& line);
    void learnFromPicture(const Line& line, const std::array<int16_t, kLineSamples>& brightness);
    // For the fine rate: its black level, and its frequencies with what they tell about those of the others.
    void trackFineBlack(int first, const Line& line);
    void readFine(int first, Line& line);
    void decideLine(const Line& above, const Line& line, const Line& below, Drawing& drawing);
    void designColourFilter();
    void designBurstFilter();
    void trackBurst(int first, const Line& line);
    // What the colour filter leaves of a carrier that is as strong as the measured burst.
    std::complex<float> carrierGain() const;
    // Carrier that antenna B receives for that of antenna A, as the bursts show it.
    std::complex<float> carrierRatio() const;
    ColourMean planColour();
    // Square of what the noise of the phases becomes behind the colour filter.
    float colourNoise() const;

    // Room for the next line to draw, and its drawing: at once or by the second thread.
    Drawing& nextDrawing();
    void giveDrawing();
    // Called by the thread that draws. The members under "Drawn" below belong to it.
    void drawLine(Drawing& drawing);
    void drawColour(Drawing& drawing);
    // For the fine rate: keeps a line, draws the ones up to a row that wait, takes the colour out of the brightness of one, and
    // draws its row.
    void keepFine(const Drawing& drawing);
    void drawFineUpTo(int row);
    void separateFine(FineLine& line) const;
    void drawFine(const FineLine& line);
    // Has the rows up to before "to" finished, at once or by the third thread. "to" is the height after the last line of the field.
    void giveFinishing(const Drawing& drawing, int to);
    // Called by the thread that finishes. The members under "Finished" below belong to it. These work on the rows from "from" to
    // before "to", once the two rows below them are drawn.
    void finishRows(const Finishing& rows);
    // The shown picture of the field that the rows are of.
    Field shownField(const Finishing& rows) const;
    void enlargeLastField(const Standard& standard);
    void steadyPicture(const Standard& standard, bool large, bool second, int from, int to);
    void finishColour(const Standard& standard, bool second, const ColourMean& mean, int from, int to);

    FieldCallback m_on_field;
    RowsCallback m_on_rows;
    // The samples that are not used up yet, and their number: the vectors have room for more.
    size_t m_samples = 0;
    std::vector<int16_t> m_phase_a;
    std::vector<int16_t> m_phase_b;
    // Strength of the samples: nearly their length, in 1/8 of a step of the receiver.
    std::vector<int16_t> m_strength_a;
    std::vector<int16_t> m_strength_b;
    // With the fine rate: the phases 100 ns after those, the samples of a push() parted, and a sample that still waits for the
    // one after it.
    const bool m_fine;
    // Whether the samples are normal ones or pairs, in any order.
    const bool m_paired;
    std::vector<int16_t> m_between_a;
    std::vector<int16_t> m_between_b;
    std::array<std::vector<uint64_t>, 2> m_parted;
    std::optional<uint64_t> m_waiting;
    // The pairs: what makes the phases of them, their balance, every so many of them for that, and from which sample on since
    // the start of the decoder they came or came no more. The noise belongs to a kind of samples too, so that of the other one is kept.
    struct Kind
    {
        int64_t from;
        bool pairs;
    };
    std::atomic<bool> m_keep_large = {false};
    // Whether the field in work gets the fine size.
    bool m_large_field = false;
    PairPhases m_pairs;
    PairPhases::Detail m_pair_detail;
    // Of the momentary frequencies: how much higher they are on black than the steps say, which gives the multiple of 5 MHz,
    // their mean square of the noise, and the lines that this was seen in.
    float m_pair_black = 0;
    float m_pair_noise = 0;
    int m_pair_lines = 0;
    std::array<Balance, 2> m_pair_balance;
    std::vector<uint64_t> m_some_pairs;
    std::vector<Kind> m_kinds;
    struct Noise
    {
        std::array<float, 2> noise = {};
        std::array<float, 2> antenna_noise = {};
        std::array<int, 2> lines = {};
        float step_noise = 0;
    };
    Noise m_other_noise;
    bool m_noise_of_pairs = false;
    // Whether the next sample belongs to one that was lost.
    bool m_without_first = false;
    // Black level of the fine steps, 65536 for 10 MHz, how surely it is not 5 MHz off, from 1 to -1, and the lines that
    // this is from.
    float m_fine_black = 0;
    float m_fine_sure = 0;
    int m_fine_lines = 0;
    // Mean square of the noise in their finest detail.
    float m_fine_noise = 0;
    // Of the antennas A and B.
    std::array<Balance, 2> m_balance;

    const Standard* m_standard = &kNtsc;
    bool m_locked = false;
    // Start of the next line's sync pulse in the phase buffers, and the time between two.
    double m_start = 0;
    double m_period = 0;
    float m_quality = 0;
    // Noise power of the antennas: mean square of the noise of a phase step in turns, times the power
    // of the signal. It does not change when the signal fades.
    std::array<float, 2> m_noise = {};
    // The noise of a phase step of each antenna, in turns squared.
    std::array<float, 2> m_antenna_noise = {};
    std::array<int, 2> m_noise_lines = {};
    // Mean square of the noise of a phase step of the mean, in turns squared.
    float m_step_noise = 0;
    // Phase steps of the line in work, the mean of both antennas, from kLeading samples before it on.
    static constexpr int kLeading = 16;
    std::array<int16_t, kLeading + kLineSamples> m_steps;
    // Levels, tracked from line to line. Phases of the black level: of the whole step and of its
    // part from antenna A to antenna B.
    float m_black = 0;
    float m_black_ab = 0;
    float m_depth = 0;
    // The black levels of the last lines by their own sync pulses, while the level above is not theirs, and how many of
    // them agree.
    float m_own_black = 0;
    int m_own_lines = 0;
    // Difference between the two parts of a step, as a share of it: (short - long) / (short + long).
    float m_split = 0;
    EchoCurve m_curve;
    // Mean square by which the phases between the antennas miss the curve beyond their noise, in turns
    // squared.
    float m_misfit = 0;

    // The colour carrier, followed by the burst.
    struct BurstState
    {
        // The sample at which its phase was last computed.
        int64_t carrier_sample = 0;
        // Phase of the carrier in turns and its turns per sample.
        double carrier = 0;
        double carrier_step = 0;
        int lines = 0;
        // Size of the burst: its mean, turned so that it lies on the real axis, and in PAL the part that
        // changes its sign with every line, on the imaginary axis. Then the mean square around it.
        float size = 0;
        float re = 0;
        float im = 0;
        float swing = 0;
        // The burst that each antenna receives, turned in the same way: real where nothing is different between them.
        std::array<std::complex<float>, 2> of = {};
        float noise = 0;
        // What that would be by the noise in the sync pulses.
        float expected = 0;
        // Mean square of the noise of a phase of each antenna while colour is decoded, in radians squared.
        std::array<float, 2> phase_noise = {};
    };

    // What is followed from line to line, as it was when the signal was last as good as usual. While it gets lost, some
    // hundred lines of noise go by until this is noticed, and all of the above has followed them.
    struct Levels
    {
        std::array<float, 2> noise = {};
        std::array<float, 2> antenna_noise = {};
        float step_noise = 0;
        float black = 0;
        float black_ab = 0;
        float depth = 0;
        float split = 0;
        EchoCurve curve;
        float misfit = 0;
        BurstState burst_state;
        float usual_quality = 0;
        bool noise_of_pairs = false;
    };
    // All that the lines need to go on without a signal: their clock, the levels, and the start of a field.
    struct Kept
    {
        LineClock clock;
        Levels levels;
        int64_t field_start = 0;
    };
    // What the lines go on with, and what is being learned while they are at another place than that expects. An echo, or
    // a signal that is there for a moment only, moves them too. So the new place counts only once it is as sure.
    Kept m_kept;
    Kept m_moved;
    // Mean of the quality over about 2000 lines.
    float m_usual_quality = 0;
    // The same over about 30 lines.
    float m_last_quality = 0;
    // Whether the lines go on by the clock, because there is no signal or only one that is too weak to follow single
    // lines. Until which sample there was a signal, and the start of the samples in the phase buffers that were not
    // searched yet.
    bool m_held = false;
    int64_t m_last_signal = 0;
    int64_t m_search_from = 0;
    uint32_t m_searches = 0;

    std::array<Line, 3> m_lines;
    uint64_t m_line_number = 0;

    // Vertical sync, counted in half lines.
    int64_t m_half_line = 0;
    // Low half lines so far, and the sum of what speaks for the sync level in them: 1 for each at most, or
    // -1 for a grey.
    int m_broad_run = 0;
    float m_broad_lower = 0;
    int64_t m_field_start = -1;
    int m_missed_fields = 0;

    bool m_colour = false;
    ColourFilter m_filter;
    BurstFilter m_burst_filter;
    // Samples that were taken out of the phase buffers so far.
    int64_t m_dropped = 0;
    BurstState m_burst_state;
    // Fields in the mean of the colour.
    int m_colour_fields = 0;

    // The line decided last, with 5 MHz added where they belong.
    std::array<int16_t, kLineSamples> m_last_brightness = {};
    int m_last_row = -2;
    uint32_t m_field_number = 0;
    // How the colour of the field in work is averaged, and which field that is.
    ColourMean m_mean;
    int64_t m_planned_field = -1;
    // Snow gets no colour, and the mean over the fields stays as it is meanwhile.
    bool m_field_in_colour = false;
    Stats m_stats;

    // Drawn: only the thread that draws may touch these, others after finish(). The first five are also read by the thread that
    // finishes, so a row of them may only change when m_row_read says so.
    //
    // Colour of the field as decoded.
    std::vector<int16_t> m_raw_u;
    std::vector<int16_t> m_raw_v;
    std::vector<uint8_t> m_picture;
    // The same with the fine rate, or empty.
    std::vector<uint8_t> m_fine_picture;
    // Which rows of the picture are snow.
    std::array<bool, kMaxHeight> m_row_snow = {};
    // The last lines of the fine rate, each at its row modulo their number: as many as separateFine() looks at in PAL. And the
    // first row that is not drawn yet.
    std::array<FineLine, 5> m_waiting_lines;
    int m_next_fine_row = 0;
    // The field in work, the row after the last one drawn, the row up to which the shown picture was given to be finished, and
    // how many good lines the field has.
    int64_t m_drawn_field = -1;
    // Whether m_fine_picture holds the last field.
    bool m_drawn_large = false;
    int m_next_row = 0;
    int m_given_rows = 0;
    int m_good_rows = 0;
    int m_snow_rows = 0;

    // Finished: only the thread that finishes may touch these, others after finish().
    //
    // Mean of the colour over some fields, and what of it is shown.
    std::vector<int16_t> m_mean_u;
    std::vector<int16_t> m_mean_v;
    // What neighbouring rows of the mean differ by, which real colour hardly does.
    std::vector<int16_t> m_leak_u;
    std::vector<int16_t> m_leak_v;
    // The square of that for the places finishColour() decides by, a mean over the last rows.
    float m_leak_level = 0;
    std::vector<int16_t> m_colour_u;
    std::vector<int16_t> m_colour_v;
    // Brightness of the last two fields at the places of the colour, to see what moves.
    std::array<std::vector<uint8_t>, 2> m_before;
    // The last first and the last second field as decoded, and the picture made of them.
    std::array<std::vector<uint8_t>, 2> m_fields;
    std::vector<uint8_t> m_shown;
    // Which rows of these are drawn at the fine size.
    std::array<std::array<bool, kMaxHeight>, 2> m_field_large = {};
    // Which rows of the last two fields are snow.
    std::array<std::array<bool, kMaxHeight>, 2> m_field_snow = {};

    // Lines to draw, in a ring. At the end of a field the thread that draws may be busy for a while with handing the picture over.
    static constexpr size_t kDrawings = 192;
    std::vector<Drawing> m_drawings;
    // Lines given when each row was drawn last: the hint from the last picture needs that to be over.
    std::array<uint64_t, kMaxHeight> m_row_given = {};
    // Rows to finish, in a ring, and how many of these jobs were given when each row was read last. A row of the next field is
    // only drawn over it when that is over.
    static constexpr size_t kFinishings = 64;
    std::vector<Finishing> m_finishings;
    std::array<uint64_t, kMaxHeight> m_row_read = {};
    // The one that finishes ends last, as the other one gives it work.
    Helper m_finisher;
    Helper m_drawer;
};

// Turns a field of the decoder into an RGBA picture, or only the rows from "from" to before "to" of it, which are those that
// a RowsCallback gets. The width has to be a multiple of 16, and of 32 with the fine rate.
void drawField(const AnalogDecoder::Field& field, uint8_t* rgba, int from, int to);
inline void drawField(const AnalogDecoder::Field& field, uint8_t* rgba)
{
    drawField(field, rgba, 0, field.height);
}

// Whether drawPlanes() can draw the field: only with the fine rate a picture has as many colours as two rows share.
inline bool hasPlanes(const AnalogDecoder::Field& field)
{
    return field.height == 2 * field.lines;
}
// The same picture as drawField() makes, as planes for a display or an encoder that take those, see planesPicture() in
// gs_yuv_picture.h. "from" is even.
void drawPlanes(const AnalogDecoder::Field& field, uint8_t* planes, int from, int to);

// Width of a 16:9 picture with square pixels, always even: 426 for 240 rows, 512 for 288, 852 for 480, 1024 for 576.
constexpr int wideWidth(int height)
{
    return height * 16 / 9 / 2 * 2;
}
// Width with which a picture is laid out on the screen: a 4:3 one for 16:9 has fewer pixels than that.
constexpr int shownWidth(int width, int height, bool wide)
{
    return wide && width < wideWidth(height) ? wideWidth(height) : width;
}
// Stretches an RGBA picture to wideWidth(height), or only the rows from "from" to before "to" of it. "wide" must not
// overlap "rgba". Only for the sizes that the decoder gives: 320 x 240, 384 x 288, and twice as much both ways.
void widenPicture(const uint8_t* rgba, int width, int height, uint8_t* wide, int from, int to);
inline void widenPicture(const uint8_t* rgba, int width, int height, uint8_t* wide)
{
    widenPicture(rgba, width, height, wide, 0, height);
}

} // namespace gs::analog
