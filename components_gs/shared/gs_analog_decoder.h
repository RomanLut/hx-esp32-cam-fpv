#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace gs::analog
{

//===================================================================================
//===================================================================================
// Decodes NTSC and PAL video from the 5 MS/s two-antenna sample stream of an RTL8822B or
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
// draw them, for processors whose cores are too slow to do both. The pictures are the same.
class AnalogDecoder
{
public:
    // Size of a field with square pixels when each row counts twice: 320 x 240 or 384 x 288.
    static constexpr int kMaxWidth = 384;
    static constexpr int kMaxHeight = 288;
    // Parts of the colour carrier are given in this fraction of white.
    static constexpr int kColourUnit = 4096;

    struct Field
    {
        // width x height, 0 = black.
        const uint8_t* pixels = nullptr;
        // Parts of the colour in the directions of blue (U) and red (V), width / 2 x height, or null
        // when the picture is black and white.
        const int16_t* colour_u = nullptr;
        const int16_t* colour_v = nullptr;
        int width = 0;
        int height = 0;
        bool pal = false;
        // The second field of a frame. The picture is drawn at the same height for both.
        bool second = false;
        uint32_t number = 0;
        // When it was complete: samples since the start of the decoder, with the missing ones.
        uint64_t sample = 0;
        // Share of the lines with a sync pulse where it belongs. Below a fifth in noise alone.
        float good_lines = 0;
    };

    struct Stats
    {
        uint32_t lines = 0;
        uint32_t good_lines = 0;
        uint32_t acquisitions = 0;
        bool locked = false;
        bool pal = false;
        // Signal to noise ratio of the receiver, measured in the sync pulses.
        float snr_db = 0;
        // The same for each antenna alone. Low for an antenna that hears something else than the camera.
        std::array<float, 2> antenna_snr_db = {};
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
    // Rows of a field from "from" to before "to" are ready, while the ones below them still arrive. Number and sample
    // of the field are not known yet. The rows come in their order, but a field that breaks off is followed by row 0
    // of the next one without having been complete.
    using RowsCallback = std::function<void(const Field&, int from, int to)>;

    // With a second thread the callbacks run on that one, otherwise within push(). The field has the same pixels as
    // the rows before it.
    explicit AnalogDecoder(FieldCallback on_field, bool second_thread = false, RowsCallback on_rows = nullptr);
    // Draws what is left first.
    ~AnalogDecoder();
    AnalogDecoder(const AnalogDecoder&) = delete;
    AnalogDecoder& operator=(const AnalogDecoder&) = delete;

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

private:
    // Samples of a line that are worked on, from the start of its sync pulse on.
    static constexpr int kLineSamples = 320;

    struct Line
    {
        // Frequency above black, taken as -1 to 4 MHz: the mean of both antennas.
        std::array<int32_t, kLineSamples> value;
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
        // Phase of the colour carrier at the first sample, in turns.
        float carrier = 0;
        // Direction of the red part, which PAL turns round from line to line: 1 or -1.
        float red = 1;
        // Row in the picture, or negative.
        int row = -1;
        // Whether its sync pulse is where it belongs.
        bool good = false;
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
        // Share of the step and noise of the phases of each antenna that it was made for.
        float split = 0;
        std::array<float, 2> noise = {};
        // What it leaves of the carrier.
        float gain = 1;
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
        // Frequencies in steps of 0.31 MHz from 3 MHz below black on; sixteen of them are 5 MHz.
        static constexpr int kPlaces = 32;
        static constexpr int kLowest = -39322;
        static constexpr int kPlaceShift = 12;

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
        // Value and mean square error at a frequency in units of 5 MHz.
        std::array<float, 2> at(float frequency) const;
        static size_t place(int32_t frequency);
        static float frequency(size_t place);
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
        // Frequency above black, with 5 MHz added where they belong.
        std::array<int32_t, kLineSamples> brightness;
        const Standard* standard = nullptr;
        int row = 0;
        bool good = false;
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

    void appendPhases(const uint64_t* samples, size_t count);
    void drop(size_t count);
    void clearLines();
    void clearPicture();
    static void measureBalance(Balance& balance, const uint64_t* samples, size_t count, bool antenna_b);
    bool acquire();
    // Best place of the line syncs with the line period of a standard. Returns its quality.
    float findLines(const Standard& standard, double& start, float& black, float& depth) const;
    void processLine();
    // Mean of the phase steps of both antennas, for the line whose first sample is given.
    void mixAntennas(int first, Line& line);
    void trackSync(int first, Line& line);
    void trackVertical(const Line& line);
    // Teaches the curve of the echoes the levels that are known in every line, and what the picture shows.
    void learnFromSync(int first, const Line& line);
    void learnFromPicture(const Line& line, const std::array<int32_t, kLineSamples>& brightness);
    void decideLine(const Line& above, const Line& line, const Line& below, Drawing& drawing);
    void designColourFilter();
    void designBurstFilter();
    void trackBurst(int first, const Line& line);
    ColourMean planColour();
    // Square of what the noise of the phases becomes behind the colour filter.
    float colourNoise() const;

    // Room for the next line to draw, and its drawing: at once or by the second thread.
    Drawing& nextDrawing();
    void giveDrawing();
    void waitForDrawing(uint64_t count);
    void wakeSecondThread();
    void runSecondThread();
    // Called by the thread that draws. The members under "Drawn" below belong to it.
    void drawLine(Drawing& drawing);
    void drawColour(Drawing& drawing);
    // These work on the rows from "from" to before "to", once the two rows below them are drawn.
    void finishRows(const Drawing& drawing, int to);
    // The shown picture of the field that a line is of.
    Field shownField(const Drawing& drawing) const;
    void steadyPicture(const Standard& standard, bool second, int from, int to);
    void finishColour(const Standard& standard, bool second, const ColourMean& mean, int from, int to);

    FieldCallback m_on_field;
    RowsCallback m_on_rows;
    std::vector<int16_t> m_phase_a;
    std::vector<int16_t> m_phase_b;
    // Strength of the samples, squared.
    std::vector<float> m_power_a;
    std::vector<float> m_power_b;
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
    // Difference between the two parts of a step, as a share of it: (short - long) / (short + long).
    float m_split = 0;
    EchoCurve m_curve;
    // Mean square by which the phases between the antennas miss the curve beyond their noise, in turns
    // squared.
    float m_misfit = 0;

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
    // Samples that were taken out of the phase buffers so far, and the sample at which the phase of
    // the carrier was last computed.
    int64_t m_dropped = 0;
    int64_t m_carrier_sample = 0;
    // Phase of the carrier in turns and its turns per sample, following the burst.
    double m_carrier = 0;
    double m_carrier_step = 0;
    int m_burst_lines = 0;
    // Size of the burst: its mean, turned so that it lies on the real axis, and in PAL the part that
    // changes its sign with every line, on the imaginary axis. Then the mean square around it.
    float m_burst = 0;
    float m_burst_re = 0;
    float m_burst_im = 0;
    float m_swing = 0;
    float m_burst_noise = 0;
    // What that would be by the noise in the sync pulses.
    float m_burst_expected = 0;
    // Mean square of the noise of a phase of each antenna while colour is decoded, in radians squared.
    std::array<float, 2> m_phase_noise = {};
    // Fields in the mean of the colour.
    int m_colour_fields = 0;

    // The line decided last, with 5 MHz added where they belong.
    std::array<int32_t, kLineSamples> m_last_brightness = {};
    int m_last_row = -2;
    uint32_t m_field_number = 0;
    // How the colour of the field in work is averaged, and which field that is.
    ColourMean m_mean;
    int64_t m_planned_field = -1;
    Stats m_stats;

    // Drawn: only the thread that draws may touch these, others after waitForDrawing().
    //
    // Colour of the field as decoded, the mean over some fields, and what of it is shown.
    std::vector<int16_t> m_raw_u;
    std::vector<int16_t> m_raw_v;
    std::vector<int16_t> m_mean_u;
    std::vector<int16_t> m_mean_v;
    std::vector<int16_t> m_colour_u;
    std::vector<int16_t> m_colour_v;
    // Brightness of the last two fields at the places of the colour, to see what moves.
    std::array<std::vector<uint8_t>, 2> m_before;

    std::vector<uint8_t> m_picture;
    // The last first and the last second field as decoded, and the picture made of them.
    std::array<std::vector<uint8_t>, 2> m_fields;
    std::vector<uint8_t> m_shown;
    // The field in work, the row after the last one drawn, how many rows of the shown picture are finished, and
    // how many good lines the field has.
    int64_t m_drawn_field = -1;
    int m_next_row = 0;
    int m_finished_rows = 0;
    int m_good_rows = 0;

    // Lines to draw, in a ring, and how many were given to the second thread and drawn by it. At the end
    // of a field it is busy for a while with handing the picture over.
    static constexpr size_t kDrawings = 192;
    std::vector<Drawing> m_drawings;
    std::atomic<uint64_t> m_given = {0};
    std::atomic<uint64_t> m_drawn = {0};
    // The count that the first thread waits for.
    std::atomic<uint64_t> m_awaited = {UINT64_MAX};
    // Lines given when each row was drawn last: the hint from the last picture needs that to be over.
    std::array<uint64_t, kMaxHeight> m_row_given = {};
    std::mutex m_mutex;
    std::condition_variable m_more;
    std::condition_variable m_less;
    bool m_stopping = false;
    std::thread m_second_thread;
};

// Turns a field into an RGBA picture of the same size, or only the rows from "from" to before "to" of it.
void drawField(const AnalogDecoder::Field& field, uint8_t* rgba, int from, int to);
inline void drawField(const AnalogDecoder::Field& field, uint8_t* rgba)
{
    drawField(field, rgba, 0, field.height);
}

// Width of a 16:9 picture with square pixels, always even: 426 for 240 rows, 512 for 288.
constexpr int wideWidth(int height)
{
    return height * 16 / 9 / 2 * 2;
}
// Stretches an RGBA picture to wideWidth(height), or only the rows from "from" to before "to" of it. "wide" must not
// overlap "rgba".
void widenPicture(const uint8_t* rgba, int width, int height, uint8_t* wide, int from, int to);
inline void widenPicture(const uint8_t* rgba, int width, int height, uint8_t* wide)
{
    widenPicture(rgba, width, height, wide, 0, height);
}

} // namespace gs::analog
