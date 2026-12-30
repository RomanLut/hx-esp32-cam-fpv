#include "gs_analog_decoder.h"

#include "gs_analog_neon.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdlib>
#include <cstring>
#include <tuple>

namespace gs::analog
{
namespace
{

constexpr float kRate = 5.0f;                         // samples per microsecond
constexpr float kMhz = 65536.0f / kRate;              // one MHz in phase steps
// Black is taken to be 1 MHz above the lower end of the frequencies a sample can have.
constexpr int kMiddle = static_cast<int>(1.5f * kMhz);
// 5 MHz in the values of a line: a quarter of what they are in a phase step.
constexpr int kFiveMhz = 16384;
constexpr float kLineMhz = static_cast<float>(kFiveMhz) / kRate;
constexpr int kAcquireLines = 120;
// Samples the search for the lines needs, with the longer lines of PAL.
constexpr size_t kAcquireSamples = static_cast<size_t>((kAcquireLines + 4) * 64 * kRate);
// Quality from which on they are found, and found again where they are expected, up to so many samples beside.
constexpr float kFound = 1.1f;
// In noise alone the latter stays below 0.07; a signal of -8 dB has 0.2.
constexpr float kFoundAgain = 0.2f;
constexpr double kNear = 6.0;
// Share of good lines below which a single line tells too little to follow it, and the one to begin with that again.
constexpr float kLinesLost = 0.4f;
constexpr float kLinesBack = 0.5f;
// Share of the usual one that the last lines have to have. Noise alone, with 0.15, is noticed after some 35 lines.
constexpr float kLinesFewer = 0.45f;
// Samples for which the lines go on without a signal: 3 seconds.
constexpr int64_t kHeldSamples = static_cast<int64_t>(3e6f * kRate);
// Room around a line that its processing reads.
constexpr int kBefore = 18;
constexpr int kAfter = 352;
// Largest and smallest share of a new field in the averaged colour where nothing moves.
constexpr float kNewColour = 0.2f;
constexpr float kLeastNewColour = 0.03f;
// Part of the noise is the same in many fields and does not get less in a longer mean than that of this share.
constexpr float kLeastDoubt = 0.06f;
// Noise of the colour, as a part of white, that the largest share is good for, and the most that is shown
// where something moves and there is no average.
constexpr float kCalmColour = 0.07f;
constexpr float kMovingColour = 0.1f;
// Most noise of a phase between the antennas that is counted, in turns squared: one that points anywhere has
// 1/12.
constexpr float kMostNoise = 0.1f;
// Lines after which the carrier is followed exactly.
constexpr int kSettled = 800;
// Lines after which the burst is known well enough to compare the antennas and the noise by it.
constexpr int kBurstKnown = 50;
// How many times what neighbouring rows differ by the colour has to exceed, see finishColour().
constexpr float kLeaked = 3.0f;
// Weight of a row in the mean of that.
constexpr float kLeakWeight = 1.0f / 32.0f;
// Weight of a line in the size and the noise of the colour burst: a mean over about a field. Over a third of a field
// the ratio of the two came out anywhere from half to twice its value with a weak signal.
constexpr float kBurstWeight = 0.003f;
// Power of the burst, as a multiple of its noise in a line, from which on colour is shown, and shown fully. Noise alone
// stays below 0.05. In a recording at 8 dB it was 0.16, and the mean over the fields still made right colours of that.
constexpr float kWeakestBurst = 0.08f;
constexpr float kSureBurst = 0.2f;
// Unit of a phase, squared, for one radian squared.
constexpr float kPhaseUnits = 65536.0f * 65536.0f / 39.4784f;
// Least noise of a phase that the colour filter is made for, in radians squared.
constexpr float kLeastPhaseNoise = 0.0003f;
// Difference between the two parts of a step that the receive filters give, as a share of it: 177 ns.
constexpr float kFilterSplit = -0.77f;

// Lines and blocks are counted up to here, for means that are fast at first. More would overflow after
// some hours.
constexpr int kCounted = 1000;
// The noise of an antenna is at least that of rounding its samples to whole numbers. Without this,
// an antenna that gives only zeros would be the best one.
constexpr float kLeastNoise = 0.004f;

// Mean power of samples from the squares of their strength. That is nearly the length, in 1/8: the longer part and 3/8 of
// the shorter one, which is between 0.97 and 1.07 of it. The mean of its square over all directions is 1.0826 of the power.
constexpr float kPowerOfStrength = 1.0f / (64.0f * 1.0826f);

// 10 MHz in the phase steps of the fine rate are a full turn, and twice kFiveMhz in the values of a line. The frequencies that
// such a step can have lie 5 MHz to both sides of this one above black: from -3.25 to 6.75 MHz.
constexpr float kFineMhz = 6553.6f;
constexpr int kFineMiddle = static_cast<int>(1.75f * kFineMhz);
// How far the two fine steps may miss the decided frequency before they count as wrong.
constexpr int kFineOff = static_cast<int>(0.8f * kLineMhz);
// Of the finest detail that much is always shown: then the picture is as sharp as that of the normal rate.
constexpr float kLeastDetail = 0.4f;
// And at most that much. The mean over 100 ns and the curve through the samples take from the fine stripes of a picture, a
// quarter at 2.5 MHz and half at 3.5 MHz. With this 1.5 to 2.5 MHz come out about as they were sent, and nothing stronger.
constexpr float kMostDetail = 1.5f;
// It is shown fully where it is much stronger than so many times its noise.
constexpr float kDetailNoise = 2.5f;

// Where the phase between the antennas lies if a frequency is 5 MHz higher than it looks.
constexpr int32_t kHigher = static_cast<int32_t>((1.0f + kFilterSplit) * 65536.0f);
// How large the parts of the curve of the echoes are at most times: mean squares in turns, for a frequency
// in units of 5 MHz.
constexpr std::array<float, 3> kEchoVariance = {0.0025f, 0.0144f, 0.0064f};

//===================================================================================
//===================================================================================
// Position of a time after the start of a line, in whole samples.
constexpr int at(float us)
{
    return static_cast<int>(us * kRate + 0.5f);
}

//===================================================================================
//===================================================================================
// Direction of a vector, 65536 for a full turn. Written without branches for the vectorizer;
// the error stays below 0.02 degrees.
inline int32_t direction(float x, float y)
{
    const float ax = std::fabs(x);
    const float ay = std::fabs(y);
    const float low = ax < ay ? ax : ay;
    const float high = ax < ay ? ay : ax;
    const float t = low / (high + 1e-9f);
    const float s = t * t;
    float r = t * (10429.0f + s * (-3459.0f + s * (1919.0f + s * (-895.0f + s * 199.0f))));
    r = ay > ax ? 16384.0f - r : r;
    r = x < 0 ? 32768.0f - r : r;
    r = y < 0 ? -r : r;
    return static_cast<int32_t>(r);
}

//===================================================================================
//===================================================================================
// The 12 bit signed numbers of a sample, moved to the top of the word and back for their sign.
inline std::array<float, 4> unpack(uint64_t sample)
{
    const uint32_t low = static_cast<uint32_t>(sample);
    const uint32_t high = static_cast<uint32_t>(sample >> 32);
    return {static_cast<float>(static_cast<int32_t>(low << 20) >> 20), static_cast<float>(static_cast<int32_t>(low << 8) >> 20),
            static_cast<float>(static_cast<int32_t>((low >> 24 | high << 8) << 20) >> 20), static_cast<float>(static_cast<int32_t>(high << 16) >> 20)};
}

//===================================================================================
//===================================================================================
// Difference of two phases, the short way round.
inline int16_t wrap(int32_t phase)
{
    return static_cast<int16_t>(static_cast<uint16_t>(phase));
}

//===================================================================================
//===================================================================================
// A number that ends at the largest ones of 16 bits.
[[maybe_unused]] inline int16_t limited(int32_t value)
{
    return static_cast<int16_t>(value < -32768 ? -32768 : value > 32767 ? 32767 : value);
}

//===================================================================================
//===================================================================================
// A number times a share in 1/32768, rounded. All shares below are like this, as this is the one multiplication that ARM
// does for eight numbers at once.
inline int32_t part(int32_t value, int32_t share)
{
    return (value * share + 16384) >> 15;
}

//===================================================================================
//===================================================================================
// A share for part(). Some 60 are made for each line, and on 32 bit ARM std::lrint() is a call into the library.
inline int16_t shareOf(float share)
{
    const float number = std::clamp(share * 32768.0f, -32768.0f, 32767.0f);
    return static_cast<int16_t>(static_cast<int32_t>(number + (number < 0.0f ? -0.5f : 0.5f)));
}

//===================================================================================
//===================================================================================
// Mean of phases that lie around a known one.
template <typename Phase>
float meanPhase(int from, int to, float around, Phase phase)
{
    const int32_t centre = static_cast<int32_t>(std::lrint(around));
    int32_t sum = 0;
    for (int n = from; n < to; n++)
    {
        sum += wrap(phase(n) - centre);
    }
    return static_cast<float>(centre) + static_cast<float>(sum) / static_cast<float>(to - from);
}

//===================================================================================
//===================================================================================
// Cosine and sine of 256 directions.
const std::array<std::array<float, 2>, 256>& circle()
{
    static const auto s_table = []
    {
        std::array<std::array<float, 2>, 256> table = {};
        for (int n = 0; n < 256; n++)
        {
            const float angle = (static_cast<float>(n) + 0.5f) * 0.02454369f;
            table[static_cast<size_t>(n)] = {std::cos(angle), std::sin(angle)};
        }
        return table;
    }();
    return s_table;
}

//===================================================================================
//===================================================================================
// Sine of a phase, with two parabolas and a correction, at most 0.001 off. For loops that the compiler
// does for many samples at once, where a table would be slow.
inline float sine(int16_t phase)
{
    const float x = static_cast<float>(phase) * (1.0f / 32768.0f);
    const float y = 4.0f * x * (1.0f - std::fabs(x));
    return y + 0.225f * (y * std::fabs(y) - y);
}

//===================================================================================
//===================================================================================
// The way back through four samples in decideLine(), for the answer at the last of them (1 is "higher") times 256 plus where
// each sample came from. The highest bit of each byte is the answer of a sample, the first one in the lowest byte; the lowest
// bit of all is the answer of the sample before them.
const std::array<uint32_t, 512>& wayBack()
{
    static const auto s_table = []
    {
        std::array<uint32_t, 512> table = {};
        for (uint32_t n = 0; n < table.size(); n++)
        {
            uint32_t state = n >> 8;
            for (int k = 3; k >= 0; k--)
            {
                table[n] |= state << (8 * k + 7);
                state = (n >> (2 * k + static_cast<int>(state))) & 1;
            }
            table[n] |= state;
        }
        return table;
    }();
    return s_table;
}

//===================================================================================
//===================================================================================
// Product of two complex numbers. The operator of the library looks for infinities, which takes many
// times as long.
template <typename Number>
std::complex<Number> times(const std::complex<Number>& a, const std::complex<Number>& b)
{
    return {a.real() * b.real() - a.imag() * b.imag(), a.real() * b.imag() + a.imag() * b.real()};
}

//===================================================================================
//===================================================================================
// The unit vector in a direction given in turns, to nine digits. Several are needed for each line, and those of the library
// take several times as long.
inline std::complex<double> unitVector(double turns)
{
    // The next quarter of a turn, and what is left to it in radians: at most an eighth of a turn.
    const double quarters = std::floor(4.0 * turns + 0.5);
    const double x = (4.0 * turns - quarters) * 1.5707963267948966;
    const double s = x * x;
    const double sine = x * (1.0 + s * (-1.0 / 6 + s * (1.0 / 120 + s * (-1.0 / 5040 + s * (1.0 / 362880)))));
    const double cosine = 1.0 + s * (-0.5 + s * (1.0 / 24 + s * (-1.0 / 720 + s * (1.0 / 40320 - s * (1.0 / 3628800)))));
    switch (static_cast<int64_t>(quarters) & 3)
    {
    case 0:
        return {cosine, sine};
    case 1:
        return {-sine, cosine};
    case 2:
        return {-cosine, -sine};
    default:
        return {sine, -cosine};
    }
}

//===================================================================================
//===================================================================================
// How many lines further the colour carrier is opposite: in the next line of the field in NTSC, in the second next in PAL.
constexpr int linesToOpposite(bool pal)
{
    return pal ? 2 : 1;
}

//===================================================================================
//===================================================================================
// Draws the pixels between samples, with a cubic curve through the four nearest. The levels are in 1/16 of a pixel value, the
// place of the first pixel and the way from one to the next, less than 1, in 1/65536 of a sample. "count" is a multiple of
// eight.
void drawPixels(const int16_t* levels, uint32_t place, uint32_t step, uint8_t* out, int count)
{
#if GS_ANALOG_NEON
    neon::pixels(levels, place, step, out, count);
#else
    for (int x = 0; x < count; x++)
    {
        const int16_t* p = levels + (place >> 16);
        const int32_t t = static_cast<int32_t>((place & 65535) >> 1);
        const int32_t t2 = part(t, t);
        const int32_t d = t2 - part(t2, t);
        const int32_t e = t - t2;
        // The weights of the sample before, the next one and the one after that; of the nearest one it is what they leave.
        const int32_t sum = part(p[1] - p[0], t2 + d + ((d + e) >> 1)) + part(p[-1] - p[0], (d - e) >> 1) - part(p[2] - p[0], d >> 1);
        out[x] = static_cast<uint8_t>(std::clamp(limited(sum + p[0]) >> 4, 0, 255));
        place += step;
    }
#endif
}

} // namespace

const AnalogDecoder::Standard AnalogDecoder::kNtsc = {false, 63.5556 * kRate, 525, 2 * 17, 320, 240, 2.5f, 9.6f, 62.0f, 227.5};
// The rows of PAL are the lines 23 to 310 and 336 to 623, as in digital video.
const AnalogDecoder::Standard AnalogDecoder::kPal = {true, 64.0 * kRate, 625, 2 * 22, 384, 288, 2.33f, 10.4f, 62.4f, 283.7516};

//===================================================================================
//===================================================================================
// Starts without a lock.
AnalogDecoder::AnalogDecoder(FieldCallback on_field, int threads, RowsCallback on_rows, Rate rate)
    : m_on_field(std::move(on_field)), m_on_rows(std::move(on_rows)), m_fine(rate != Rate::Normal), m_paired(rate == Rate::Paired), m_picture(static_cast<size_t>(kMaxWidth) * kMaxHeight),
      m_fine_picture(m_fine ? 2 * m_picture.size() : 0), m_shown(m_fine ? m_fine_picture.size() : m_picture.size()), m_drawings(threads > 1 ? kDrawings : 1),
      m_finishings(threads > 2 ? kFinishings : 1)
{
    m_fields.fill(m_shown);
    m_field_large[0].fill(m_fine && !m_paired);
    m_field_large[1] = m_field_large[0];
    if (threads > 2)
    {
        m_finisher.start([this](uint64_t number) { finishRows(m_finishings[number % m_finishings.size()]); });
    }
    if (threads > 1)
    {
        m_drawer.start([this](uint64_t number) { drawLine(m_drawings[number % m_drawings.size()]); });
    }
}

//===================================================================================
//===================================================================================
// Ends the other threads after the last line.
AnalogDecoder::~AnalogDecoder()
{
    m_drawer.stop();
    m_finisher.stop();
}

//===================================================================================
//===================================================================================
// Begins to work.
void AnalogDecoder::Helper::start(std::function<void(uint64_t)> work)
{
    m_thread = std::thread([this, work = std::move(work)] { run(work); });
}

//===================================================================================
//===================================================================================
// Waits for the end of the last job.
void AnalogDecoder::Helper::stop()
{
    if (!m_thread.joinable())
    {
        return;
    }
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_stopping = true;
    }
    m_more.notify_one();
    m_thread.join();
}

//===================================================================================
//===================================================================================
// Does the jobs in the order in which they were given.
void AnalogDecoder::Helper::run(const std::function<void(uint64_t)>& work)
{
    uint64_t done = 0;
    while (true)
    {
        if (done == m_given.load(std::memory_order_acquire))
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_more.wait(lock, [this, done] { return m_stopping || done != m_given; });
            if (done == m_given)
            {
                return;
            }
        }
        work(done);
        done++;
        // Either this sees that the other thread waits, or that one sees the new count before it does:
        // both are in the one order of all such accesses.
        m_done = done;
        if (done >= m_awaited)
        {
            {
                const std::lock_guard<std::mutex> lock(m_mutex);
            }
            m_less.notify_one();
        }
    }
}

//===================================================================================
//===================================================================================
// Counts one more job, which has to be complete in its ring.
void AnalogDecoder::Helper::give(bool wake_up)
{
    m_given = m_given.load(std::memory_order_relaxed) + 1;
    if (wake_up)
    {
        wake();
    }
}

//===================================================================================
//===================================================================================
// Lets the thread go on if it sleeps.
void AnalogDecoder::Helper::wake()
{
    {
        // It may be between its look at the count and its sleep.
        const std::lock_guard<std::mutex> lock(m_mutex);
    }
    m_more.notify_one();
}

//===================================================================================
//===================================================================================
// Without a thread there is nothing to wait for.
void AnalogDecoder::Helper::waitFor(uint64_t count)
{
    if (!runs() || m_done.load(std::memory_order_acquire) >= count)
    {
        return;
    }
    wake();
    std::unique_lock<std::mutex> lock(m_mutex);
    m_awaited = count;
    m_less.wait(lock, [this, count] { return m_done >= count; });
    m_awaited = UINT64_MAX;
}

//===================================================================================
//===================================================================================
// First the lines, as they give the other thread its work. That count is only read when no line is being drawn any more.
void AnalogDecoder::finish()
{
    m_drawer.waitFor(m_drawer.given());
    m_finisher.waitFor(m_finisher.given());
}

//===================================================================================
//===================================================================================
// None with a single thread.
std::vector<std::thread::native_handle_type> AnalogDecoder::threads()
{
    std::vector<std::thread::native_handle_type> handles;
    for (Helper* helper : {&m_drawer, &m_finisher})
    {
        if (helper->runs())
        {
            handles.push_back(helper->thread().native_handle());
        }
    }
    return handles;
}

//===================================================================================
//===================================================================================
// The place in the ring that is filled next. When the second thread is a whole ring behind, this waits
// for it, so that no line gets lost.
AnalogDecoder::Drawing& AnalogDecoder::nextDrawing()
{
    const uint64_t given = m_drawer.given();
    if (given >= m_drawings.size())
    {
        m_drawer.waitFor(given + 1 - m_drawings.size());
    }
    return m_drawings[given % m_drawings.size()];
}

//===================================================================================
//===================================================================================
// Has the line drawn that nextDrawing() gave the place for.
void AnalogDecoder::giveDrawing()
{
    const uint64_t given = m_drawer.given();
    Drawing& drawing = m_drawings[given % m_drawings.size()];
    if (!m_drawer.runs())
    {
        drawLine(drawing);
        return;
    }
    m_row_given[static_cast<size_t>(drawing.row)] = given + 1;
    m_drawer.give(drawing.ends_field || (given + 1) % 8 == 0);
}

//===================================================================================
//===================================================================================
// Starts again, keeping the counters.
void AnalogDecoder::reset()
{
    m_locked = false;
    m_held = false;
    m_kept = {};
    drop(m_samples);
    m_waiting.reset();
    m_without_first = false;
    m_pairs.restart();
    clearPicture();
}

//===================================================================================
//===================================================================================
// Forgets the pictures, which the next ones would take hints and colours from.
void AnalogDecoder::clearPicture()
{
    finish();
    m_drawn_field = -1;
    for (FineLine& line : m_waiting_lines)
    {
        line.field = -1;
    }
    std::fill(m_picture.begin(), m_picture.end(), static_cast<uint8_t>(0));
    std::fill(m_fine_picture.begin(), m_fine_picture.end(), static_cast<uint8_t>(0));
    for (std::vector<uint8_t>& field : m_fields)
    {
        std::fill(field.begin(), field.end(), static_cast<uint8_t>(0));
    }
    for (std::vector<int16_t>* plane : {&m_raw_u, &m_raw_v, &m_mean_u, &m_mean_v, &m_leak_u, &m_leak_v, &m_colour_u, &m_colour_v})
    {
        std::fill(plane->begin(), plane->end(), static_cast<int16_t>(0));
    }
    for (std::vector<uint8_t>& before : m_before)
    {
        std::fill(before.begin(), before.end(), static_cast<uint8_t>(0));
    }
    m_row_snow = {};
    m_field_snow = {};
    m_field_large[0].fill(m_fine && !m_paired);
    m_field_large[1] = m_field_large[0];
}

//===================================================================================
//===================================================================================
// Forgets the lines worked on so far: the next ones do not follow them.
void AnalogDecoder::clearLines()
{
    for (Line& line : m_lines)
    {
        line.row = -1;
        line.certainty = 0;
    }
    m_last_row = -2;
    m_broad_run = 0;
    m_broad_lower = 0;
}

//===================================================================================
//===================================================================================
// Takes samples off the start of the buffers.
void AnalogDecoder::drop(size_t count)
{
    m_samples -= count;
    for (std::vector<int16_t>* buffer : {&m_phase_a, &m_phase_b, &m_strength_a, &m_strength_b, &m_between_a, &m_between_b})
    {
        if (m_samples > 0 && !buffer->empty())
        {
            std::memmove(buffer->data(), buffer->data() + count, m_samples * sizeof(int16_t));
        }
    }
    m_start -= static_cast<double>(count);
    m_search_from -= static_cast<int64_t>(count);
    m_dropped += static_cast<int64_t>(count);
}

//===================================================================================
//===================================================================================
// The memory for the colour is taken when it is first wanted.
void AnalogDecoder::setColour(bool wanted)
{
    if (wanted == m_colour)
    {
        return;
    }
    finish();
    m_colour = wanted;
    m_stats.colour = 0;
    m_stats.burst_snr = 0;
    m_burst_state.lines = 0;
    m_colour_fields = 0;
    m_leak_level = 0;
    m_planned_field = -1;
    m_burst_state.carrier_step = 0;
    const size_t size = wanted ? static_cast<size_t>(kColourWidth) * kMaxHeight : 0;
    for (std::vector<int16_t>* plane : {&m_raw_u, &m_raw_v, &m_mean_u, &m_mean_v, &m_leak_u, &m_leak_v, &m_colour_u, &m_colour_v})
    {
        plane->assign(size, 0);
    }
    for (std::vector<uint8_t>& before : m_before)
    {
        before.assign(size, 0);
    }
    // The lines worked on so far were not prepared for the colour.
    clearLines();
}

//===================================================================================
//===================================================================================
// Goes on with the first line that begins after the gap. The clocks of both sides are crystals:
// even after a second without samples its place is known to a few microseconds.
void AnalogDecoder::skip(uint64_t count)
{
    m_pairs.restart();
    if (m_fine && !m_paired)
    {
        // The one that waits is lost too, and a gap that ends between two that belong together takes both.
        count += m_waiting ? 1 : 0;
        count += m_without_first ? 1 : 0;
        m_waiting.reset();
        m_without_first = count % 2 != 0;
        count = (count + 1) / 2;
    }
    if (m_locked)
    {
        const double next = static_cast<double>(m_samples) + static_cast<double>(count) + kBefore;
        const auto lines = static_cast<int64_t>(std::ceil(std::max(next - m_start, 0.0) / m_period));
        // drop() takes the samples in the buffer off again.
        m_start += static_cast<double>(lines) * m_period - static_cast<double>(count);
        m_half_line += 2 * lines;
        m_curve.age(static_cast<float>(lines));
        clearLines();
    }
    drop(m_samples);
    m_dropped += static_cast<int64_t>(count);
    m_search_from = 0;
}

//===================================================================================
//===================================================================================
// Decodes all lines that are complete with the new samples.
void AnalogDecoder::push(const uint64_t* samples, size_t count)
{
    if (m_paired)
    {
        appendPaired(samples, count);
    }
    else if (m_fine)
    {
        appendFine(samples, count);
    }
    else
    {
        appendPhases(samples, nullptr, count);
    }
    while (true)
    {
        if (!m_locked)
        {
            if (m_samples < kAcquireSamples || !acquire())
            {
                break;
            }
        }
        if (m_start + kAfter >= static_cast<double>(m_samples))
        {
            break;
        }
        processLine();
        if (!m_locked)
        {
            // The search goes on after the samples that led to nothing, or it would find the same again.
            drop(static_cast<size_t>(m_start));
        }
        else if (m_held)
        {
            searchWhileHeld();
        }
    }
    if (!m_locked)
    {
        // Nothing found: the next try takes new samples only, or noise would cost more processor
        // time than a picture.
        if (m_samples >= kAcquireSamples)
        {
            drop(m_samples);
        }
        return;
    }
    // Keep what the next line needs. After a gap it may begin beyond the samples that are here.
    // Samples that are still to be searched stay until then.
    const double keep_from = m_held ? std::min(m_start - kBefore, static_cast<double>(m_search_from)) : m_start - kBefore;
    if (keep_from >= 1)
    {
        drop(std::min(static_cast<size_t>(keep_from), m_samples));
    }
}

//===================================================================================
//===================================================================================
// Measures the balance from some of the samples.
//
// The signal is frequency modulated: its strength does not depend on its phase. With an offset it is
// stronger in one direction, and with unequal I and Q in two opposite ones. Without the correction
// the offset of antenna B, a tenth of the signal, turns the phase by 6 degrees back and forth. Where
// the brightness is even, that is a tone, and at some levels of the brightness it falls on the colour
// carrier: coloured rings, larger than the colours of a weak camera.
void AnalogDecoder::measureBalance(Balance& balance, const uint64_t* samples, size_t count, bool antenna_b, size_t every)
{
    // An RTL8822B has offsets of about 14, antenna B of an RTL8822E of 60 to 110.
    constexpr float kLargestOffset = 192.0f;
    // The samples end at 2047. Overloaded ones lie on a square instead of a circle, whose middle they do not
    // tell.
    constexpr float kNearTheEnd = 2000.0f;
    constexpr float kFewOverloaded = 0.02f;
    const size_t first = antenna_b ? 2 : 0;
    // Four sums side by side, which the compiler computes at once.
    constexpr size_t kSums = 4;
    using Four = std::array<float, kSums>;
    Four levels = {};
    // Sums of the directions of the samples, and of the same times their strength.
    std::array<Four, 4> direction_sums = {};
    std::array<Four, 4> part_sums = {};
    Four powers = {};
    Four too_strong = {};
    float used = 0;
    for (size_t n = 0; n + kSums * every <= count; n += kSums * every)
    {
        Four sample_i;
        Four sample_q;
        for (size_t k = 0; k < kSums; k++)
        {
            __builtin_prefetch(samples + n + (k + 12) * every);
            const std::array<float, 4> sample = unpack(samples[n + k * every]);
            sample_i[k] = sample[first];
            sample_q[k] = sample[first + 1];
        }
        for (size_t k = 0; k < kSums; k++)
        {
            powers[k] += sample_i[k] * sample_i[k] + sample_q[k] * sample_q[k];
            too_strong[k] += (std::fabs(sample_i[k]) >= kNearTheEnd ? 1.0f : 0.0f) + (std::fabs(sample_q[k]) >= kNearTheEnd ? 1.0f : 0.0f);
            const float i = sample_i[k] - balance.offset_i;
            const float q = (sample_q[k] - balance.offset_q) * balance.gain + i * balance.skew;
            const float size = std::sqrt(i * i + q * q) + 1e-3f;
            const float shorter = 1.0f / size;
            const float c = i * shorter;
            const float s = q * shorter;
            const float c2 = c * c - s * s;
            const float s2 = 2.0f * c * s;
            levels[k] += size;
            direction_sums[0][k] += c;
            direction_sums[1][k] += s;
            direction_sums[2][k] += c2;
            direction_sums[3][k] += s2;
            part_sums[0][k] += i;
            part_sums[1][k] += q;
            part_sums[2][k] += size * c2;
            part_sums[3][k] += size * s2;
        }
        used += static_cast<float>(kSums);
    }
    const auto sum = [](const Four& of) { return of[0] + of[1] + of[2] + of[3]; };
    float level = sum(levels);
    const float power = sum(powers);
    const float overloaded = sum(too_strong);
    std::array<float, 4> directions;
    std::array<float, 4> parts;
    for (size_t part = 0; part < 4; part++)
    {
        directions[part] = sum(direction_sums[part]);
        parts[part] = sum(part_sums[part]);
    }
    if (used < 16 || overloaded > kFewOverloaded * used)
    {
        return;
    }
    // Fast at first, then over 0.2 s.
    const float share = std::max(0.01f, 1.0f / static_cast<float>(balance.updates + 1));
    level /= used;
    for (size_t part = 0; part < 4; part++)
    {
        // What counts is how much stronger a sample is than the others of now. The level so far may be from
        // before a change of the gain.
        parts[part] -= level * directions[part];
    }
    balance.level += share * (level - balance.level);
    if (balance.updates > 0)
    {
        const float step = 2.0f * share / used;
        balance.offset_i += step * parts[0];
        balance.offset_q += step * parts[1];
        // Seen from outside the circle of the samples, its middle looks right too, and the picture would never
        // come back: the offset has to be smaller than the signal. "power" is that of both.
        const float largest = std::min(0.7f * std::sqrt(power / used), kLargestOffset);
        const float shorter = std::min(1.0f, largest / std::max(std::hypot(balance.offset_i, balance.offset_q), 1e-3f));
        balance.offset_i *= shorter;
        balance.offset_q *= shorter;
        const float relative = 2.0f * step / std::max(balance.level, 1.0f);
        balance.gain = std::clamp(balance.gain + relative * parts[2], 0.9f, 1.1f);
        balance.skew = std::clamp(balance.skew - relative * parts[3], -0.1f, 0.1f);
    }
    balance.updates = std::min(balance.updates + 1, kCounted);
}

//===================================================================================
//===================================================================================
// Every second sample goes to the ones that all is done with, those after them beside. The one that lies before its partner
// waits for it, as a push() may end anywhere.
void AnalogDecoder::appendFine(const uint64_t* samples, size_t count)
{
    if (m_without_first && count > 0)
    {
        m_without_first = false;
        samples++;
        count--;
    }
    const size_t pairs = (count + (m_waiting ? 1 : 0)) / 2;
    for (std::vector<uint64_t>& part : m_parted)
    {
        part.resize(std::max(part.size(), pairs));
    }
    uint64_t* __restrict first = m_parted[0].data();
    uint64_t* __restrict second = m_parted[1].data();
    size_t done = 0;
    if (m_waiting && count > 0)
    {
        first[0] = *m_waiting;
        second[0] = samples[0];
        m_waiting.reset();
        samples++;
        count--;
        done = 1;
    }
    size_t from = 0;
#if GS_ANALOG_NEON
    from = count / 2 & ~static_cast<size_t>(1);
    neon::splitPairs(samples, first + done, second + done, from);
#endif
    for (size_t n = from; n < count / 2; n++)
    {
        first[done + n] = samples[2 * n];
        second[done + n] = samples[2 * n + 1];
    }
    if (count % 2 != 0)
    {
        m_waiting = samples[count - 1];
    }
    if (pairs > 0)
    {
        appendPhases(first, second, pairs);
    }
}

//===================================================================================
//===================================================================================
// Takes samples of which any part may be pairs. The first word of the other kind is where the adapter has changed: it does so
// from one sample to the next.
void AnalogDecoder::appendPaired(const uint64_t* samples, size_t count)
{
    constexpr size_t kTogether = 16;
    const auto pairsAt = [samples, count](size_t from, size_t length)
    {
        size_t pairs = 0;
        const size_t to = std::min(from + length, count);
        for (size_t n = from; n < to; n++)
        {
            pairs += PairPhases::isPair(samples[n]) ? 1 : 0;
        }
        return 2 * pairs > to - from;
    };
    // What is before the samples in the buffers needs no kind any more.
    while (m_kinds.size() > 1 && m_kinds[1].from <= m_dropped)
    {
        m_kinds.erase(m_kinds.begin());
    }
    if (count > 0 && m_kinds.empty())
    {
        m_kinds.push_back({m_dropped + static_cast<int64_t>(m_samples), pairsAt(0, 4 * kTogether)});
    }
    size_t from = 0;
    while (from < count)
    {
        const bool pairs = m_kinds.back().pairs;
        size_t to = from;
        while (to < count && pairsAt(to, kTogether) == pairs)
        {
            to += kTogether;
        }
        to = std::min(to, count);
        if (to < count)
        {
            // Up to half of the words before may be of the other kind already.
            to = std::max(from, to - std::min(to, kTogether / 2));
            while (to < count && PairPhases::isPair(samples[to]) == pairs)
            {
                to++;
            }
        }
        const size_t length = to - from;
        if (length > 0 && !pairs)
        {
            appendPhases(samples + from, nullptr, length);
        }
        else if (length > 0)
        {
            constexpr size_t kEvery = 32;
            m_some_pairs.resize(length / kEvery);
            for (size_t n = 0; n < m_some_pairs.size(); n++)
            {
                m_some_pairs[n] = PairPhases::earlier(samples[from + n * kEvery]);
            }
            measureBalance(m_pair_balance[0], m_some_pairs.data(), m_some_pairs.size(), false, 1);
            if (PairPhases::ofOneAntenna(samples + from, length))
            {
                m_pair_balance[1] = m_pair_balance[0];
            }
            else
            {
                measureBalance(m_pair_balance[1], m_some_pairs.data(), m_some_pairs.size(), true, 1);
            }
            const size_t old = m_samples;
            m_samples += length;
            for (std::vector<int16_t>* buffer : {&m_phase_a, &m_phase_b, &m_strength_a, &m_strength_b, &m_between_a})
            {
                buffer->resize(std::max(buffer->size(), m_samples));
            }
            const std::array<float, 2>& noise = m_noise_of_pairs ? m_noise : m_other_noise.noise;
            const bool known = noise[0] > 0.0f && noise[1] > 0.0f;
            m_pairs.take(samples + from, length, m_pair_balance, known ? noise : std::array<float, 2>{1.0f, 1.0f},
                         {m_phase_a.data() + old, m_phase_b.data() + old, m_strength_a.data() + old, m_strength_b.data() + old, m_between_a.data() + old});
        }
        from = to;
        if (from < count)
        {
            m_kinds.push_back({m_dropped + static_cast<int64_t>(m_samples), !pairs});
            m_pairs.restart();
        }
    }
}

//===================================================================================
//===================================================================================
// A line in which the kind of the samples changes counts as one without pairs: its phases are right, only those between them
// are missing in a part of it.
bool AnalogDecoder::isPaired(int first) const
{
    const int64_t from = m_dropped + first - 2;
    const int64_t to = m_dropped + first + kLineSamples + 2;
    bool pairs = !m_kinds.empty();
    for (size_t n = 0; n < m_kinds.size(); n++)
    {
        const bool ends_before = n + 1 < m_kinds.size() && m_kinds[n + 1].from <= from;
        if (!ends_before && m_kinds[n].from < to)
        {
            pairs = pairs && m_kinds[n].pairs;
        }
    }
    return pairs;
}

//===================================================================================
//===================================================================================
// The converters have more noise than the filtered samples, and the noise is followed over some hundred lines. So each kind of
// samples has its own.
void AnalogDecoder::changeNoise(bool of_pairs)
{
    if (of_pairs == m_noise_of_pairs)
    {
        return;
    }
    m_noise_of_pairs = of_pairs;
    std::swap(m_noise, m_other_noise.noise);
    std::swap(m_antenna_noise, m_other_noise.antenna_noise);
    std::swap(m_noise_lines, m_other_noise.lines);
    std::swap(m_step_noise, m_other_noise.step_noise);
}

//===================================================================================
//===================================================================================
// Turns the samples into phases at the end of the buffers.
void AnalogDecoder::appendPhases(const uint64_t* samples, const uint64_t* between, size_t count)
{
    const size_t old = m_samples;
    m_samples += count;
    if (m_samples > m_phase_a.size())
    {
        for (std::vector<int16_t>* buffer : {&m_phase_a, &m_phase_b, &m_strength_a, &m_strength_b})
        {
            buffer->resize(m_samples);
        }
        if (m_paired)
        {
            // Pairs may have been here before or come next, and drop() moves all buffers alike. While the video is searched they
            // grow far beyond what the lines need.
            m_between_a.resize(m_samples);
        }
    }
    measureBalance(m_balance[0], samples, count, false);
    measureBalance(m_balance[1], samples, count, true);
    takePhases(samples, count, m_phase_a.data() + old, m_phase_b.data() + old, m_strength_a.data() + old, m_strength_b.data() + old);
    if (between != nullptr)
    {
        m_between_a.resize(m_phase_a.size());
        m_between_b.resize(m_phase_a.size());
        takePhases(between, count, m_between_a.data() + old, m_between_b.data() + old, nullptr, nullptr);
    }
}

//===================================================================================
//===================================================================================
// Unpacks the samples and turns them into phases, and into strengths unless those are null.
void AnalogDecoder::takePhases(const uint64_t* samples, size_t count, int16_t* __restrict out_a, int16_t* __restrict out_b, int16_t* __restrict strength_a,
                               int16_t* __restrict strength_b) const
{
    const Balance a = m_balance[0];
    const Balance b = m_balance[1];
    size_t first = 0;
#if GS_ANALOG_NEON
    first = count & ~static_cast<size_t>(7);
    if (strength_a != nullptr)
    {
        neon::phases<true>(samples, first, a, b, out_a, out_b, strength_a, strength_b);
    }
    else
    {
        neon::phases<false>(samples, first, a, b, out_a, out_b, strength_a, strength_b);
    }
#endif
    const auto strength = [](float x, float y)
    {
        x = std::fabs(x);
        y = std::fabs(y);
        return static_cast<int16_t>(8.0f * (std::max(x, y) + 0.375f * std::min(x, y)));
    };
    for (size_t n = first; n < count; n++)
    {
        const uint32_t low = static_cast<uint32_t>(samples[n]);
        const uint32_t high = static_cast<uint32_t>(samples[n] >> 32);
        // The same as unpack(), written out for the vectorizer.
        const float a_i = static_cast<float>(static_cast<int32_t>(low << 20) >> 20) - a.offset_i;
        const float a_q = static_cast<float>(static_cast<int32_t>(low << 8) >> 20) - a.offset_q;
        const float b_i = static_cast<float>(static_cast<int32_t>((low >> 24 | high << 8) << 20) >> 20) - b.offset_i;
        const float b_q = static_cast<float>(static_cast<int32_t>(high << 16) >> 20) - b.offset_q;
        const float a_y = a_q * a.gain + a_i * a.skew;
        const float b_y = b_q * b.gain + b_i * b.skew;
        out_a[n] = static_cast<int16_t>(direction(a_i, a_y));
        out_b[n] = static_cast<int16_t>(direction(b_i, b_y));
    }
    for (size_t n = first; n < (strength_a != nullptr ? count : 0); n++)
    {
        const std::array<float, 4> sample = unpack(samples[n]);
        const float a_i = sample[0] - a.offset_i;
        const float b_i = sample[2] - b.offset_i;
        strength_a[n] = strength(a_i, (sample[1] - a.offset_q) * a.gain + a_i * a.skew);
        strength_b[n] = strength(b_i, (sample[3] - b.offset_q) * b.gain + b_i * b.skew);
    }
}

//===================================================================================
//===================================================================================
// Averages many lines on top of each other as unit vectors, in which a place that is the same in
// every line stands out, and looks for the shape of the blanking there. With the line period of the
// other standard nothing stands out: over all lines it is off by most of a line. The antenna whose
// lines agree more counts more, but only by what changes along the line: the lines of a dead antenna, or
// of one that hears a plain carrier, agree perfectly.
//
// It has to take much less time than the samples it uses last: without a signal it runs all the time, and
// samples that wait here are late when the signal comes.
AnalogDecoder::FoundLines AnalogDecoder::findLines(const Standard& standard, size_t from, double expected, FoundLines* near) const
{
    const size_t bins = static_cast<size_t>(std::lrint(standard.period));
    std::array<std::vector<std::array<float, 2>>, 2> folds;
    std::array<float, 2> agreement = {};
    for (size_t antenna = 0; antenna < 2; antenna++)
    {
        std::vector<std::array<float, 2>>& fold = folds[antenna];
        fold.resize(bins);
        // The steps of B begin most of a sample later than those of A, or a little earlier than the
        // next ones.
        const int16_t* phase = antenna == 0 ? m_phase_a.data() + from + 1 : m_phase_b.data() + from;
#if GS_ANALOG_NEON
        // A few places more than a line has, which are not used.
        using Sum = int32_t;
        constexpr float kOne = 32768.0f;
        const size_t places = (bins + 7) & ~static_cast<size_t>(7);
#else
        using Sum = float;
        constexpr float kOne = 1.0f;
        const size_t places = bins;
#endif
        std::array<std::vector<Sum>, 2> sums = {std::vector<Sum>(places), std::vector<Sum>(places)};
        Sum* __restrict sum_x = sums[0].data();
        Sum* __restrict sum_y = sums[1].data();
        for (int line = 0; line < kAcquireLines; line++)
        {
            const size_t first = static_cast<size_t>((line + 1) * standard.period + 0.5);
            const int16_t* __restrict now = phase + first;
#if GS_ANALOG_NEON
            neon::addDirections(now, sum_x, sum_y, places);
#else
            const int16_t* __restrict last = now - 1;
            for (size_t n = 0; n < places; n++)
            {
                const int32_t step = now[n] - last[n];
                sum_x[n] += sine(static_cast<int16_t>(step + 16384));
                sum_y[n] += sine(static_cast<int16_t>(step));
            }
#endif
        }
        std::array<float, 2> constant = {};
        for (size_t n = 0; n < bins; n++)
        {
            fold[n] = {static_cast<float>(sum_x[n]) / (kAcquireLines * kOne), static_cast<float>(sum_y[n]) / (kAcquireLines * kOne)};
            agreement[antenna] += fold[n][0] * fold[n][0] + fold[n][1] * fold[n][1];
            constant[0] += fold[n][0];
            constant[1] += fold[n][1];
        }
        agreement[antenna] -= (constant[0] * constant[0] + constant[1] * constant[1]) / static_cast<float>(bins);
        agreement[antenna] = std::max(agreement[antenna], 0.0f);
    }
    const float share_b = (agreement[1] + 1e-6f) / (agreement[0] + agreement[1] + 2e-6f);
    std::vector<std::array<float, 2>> fold(bins);
    for (size_t n = 0; n < bins; n++)
    {
        for (size_t part = 0; part < 2; part++)
        {
            fold[n][part] = (1.0f - share_b) * folds[0][n][part] + share_b * folds[1][n][part];
        }
    }
    // Three copies one after another, so that a window may begin anywhere.
    std::vector<std::array<float, 2>> sum(3 * bins + 1);
    for (size_t n = 0; n < 3 * bins; n++)
    {
        sum[n + 1] = {sum[n][0] + fold[n % bins][0], sum[n][1] + fold[n % bins][1]};
    }
    struct Vector
    {
        float x;
        float y;
    };
    const auto mean = [&sum](size_t place, float from_us, float to_us) -> Vector
    {
        const size_t from = place + static_cast<size_t>(std::lrint(from_us * kRate));
        const size_t to = place + static_cast<size_t>(std::lrint(to_us * kRate));
        const float count = static_cast<float>(to - from);
        return {(sum[to][0] - sum[from][0]) / count, (sum[to][1] - sum[from][1]) / count};
    };
    FoundLines best;
    for (size_t place = bins; place < 2 * bins; place++)
    {
        const Vector tip = mean(place, 0.4f, 4.4f);
        const Vector front = mean(place, -1.2f, -0.2f);
        const Vector back = mean(place, 5.0f, 9.0f);
        const float step = std::atan2(back.y * tip.x - back.x * tip.y, back.x * tip.x + back.y * tip.y) * 0.1591549f * kRate;
        if (step < 0.9f || step > 2.4f)
        {
            continue;
        }
        const float back_size = std::hypot(back.x, back.y);
        const float quality = std::hypot(tip.x, tip.y) + back_size * 0.5f + (front.x * back.x + front.y * back.y) / std::max(back_size, 1e-6f) * 0.5f;
        const double start = static_cast<double>(from + place - bins) + standard.period;
        const auto keep = [&](FoundLines& found)
        {
            if (quality > found.quality)
            {
                found = {quality, start, std::atan2(back.y, back.x) * 10430.378f, step * kMhz};
            }
        };
        keep(best);
        if (near != nullptr && std::fabs(std::remainder(start - expected, standard.period)) <= kNear)
        {
            keep(*near);
        }
    }
    return best;
}

//===================================================================================
//===================================================================================
// Finds the lines and the standard.
bool AnalogDecoder::acquire()
{
    const FoundLines ntsc = findLines(kNtsc, 0);
    const FoundLines pal = findLines(kPal, 0);
    const bool is_pal = pal.quality > ntsc.quality;
    const FoundLines& best = is_pal ? pal : ntsc;
    if (best.quality < kFound)
    {
        return false;
    }
    begin(is_pal ? kPal : kNtsc, best);
    return true;
}

//===================================================================================
//===================================================================================
// Starts with lines that were found, of a signal that nothing else is known of.
void AnalogDecoder::begin(const Standard& standard, const FoundLines& found)
{
    m_stats.acquisitions++;
    const bool same_standard = m_standard == &standard;
    if (!same_standard)
    {
        // Its rows have another length.
        m_standard = &standard;
        clearPicture();
    }
    m_start = found.start;
    m_black = found.black;
    m_depth = found.depth;
    // The phase from antenna A to B at the black level.
    const int16_t* a = m_phase_a.data();
    const int16_t* b = m_phase_b.data();
    float x = 0;
    float y = 0;
    m_period = m_standard->period;
    for (int line = 0; line < 30; line++)
    {
        const int first = static_cast<int>(m_start + line * m_period);
        for (int n = at(7.9f); n < at(9.2f); n++)
        {
            const auto& unit = circle()[static_cast<uint16_t>(b[first + n] - a[first + n]) >> 8];
            x += unit[0];
            y += unit[1];
        }
    }
    m_black_ab = std::atan2(y, x) * 10430.378f;
    m_split = kFilterSplit;
    m_curve.reset();
    m_misfit = 0;
    m_quality = 1.0f;
    m_usual_quality = 1.0f;
    m_last_quality = 1.0f;
    // The clock of the lines that went on until now stays, until the new ones are as sure: they may be gone again in a
    // moment. Both count the lines alike. After the end of the snow it stays when the lines are where it expects them:
    // it is the same camera. While its signal keeps breaking off, a new clock never got sure, and every short loss
    // stopped the picture.
    m_moved = {};
    bool same_lines = false;
    if (same_standard && m_kept.clock.sure())
    {
        const double line_start = static_cast<double>(m_dropped) + m_start;
        const int64_t line = nearestLine(line_start);
        same_lines = m_held || std::fabs(line_start - m_kept.clock.predict(line)) <= kNear;
        m_half_line = same_lines ? line : m_half_line;
    }
    if (!same_lines)
    {
        m_kept = {};
    }
    m_held = false;
    m_noise = {};
    m_antenna_noise = {};
    m_noise_lines = {};
    m_other_noise = {};
    clearLines();
    m_locked = true;
    m_field_start = -1;
    m_missed_fields = 0;
    m_fine_lines = 0;
    m_pair_lines = 0;
    m_burst_state.lines = 0;
    m_colour_fields = 0;
    // The last lines may still be drawn, and their colour changes it.
    finish();
    m_leak_level = 0;
    m_planned_field = -1;
    m_burst_state.carrier_step = 0;
    m_filter.split = 0;
    m_stats.colour = 0;
    m_stats.burst_snr = 0;
}

//===================================================================================
//===================================================================================
// Learns the start of a line. The first ones count equally, and in the end each as in a mean over some seconds: these are
// the weights that give the straight line with the least square error.
void AnalogDecoder::LineClock::learn(double line_start, int64_t line, double line_period)
{
    // Not the line that it expects: another signal, or the clock was wrong.
    if (!expects(line_start, line))
    {
        *this = {1, line_start, line, line_period};
        return;
    }
    const double lines = 0.5 * static_cast<double>(line - half_line);
    const double error = line_start - predict(line);
    count = std::min(count + 1, kLongest);
    const double k = count;
    start = predict(line) + 2.0 * (2.0 * k - 1.0) / (k * (k + 1.0)) * error;
    period += 6.0 / (k * (k + 1.0)) * error / lines;
    half_line = line;
}

//===================================================================================
//===================================================================================
// Remembers the place of the line that was just followed, and all levels, as long as the signal is not getting worse.
//
// A strong echo moves the lines by some samples for a moment. A clock that had learned for seconds must not be given up
// for that: without one the next bad moment stops the picture instead of going on as snow, and it takes several fields
// until there is one again.
void AnalogDecoder::keepLevels()
{
    m_usual_quality += (m_quality - m_usual_quality) * 0.0005f;
    if (m_line_number % LineClock::kEvery != 0 || m_quality < m_usual_quality || m_field_start < 0)
    {
        return;
    }
    // trackVertical() has counted this line already.
    const int64_t line = m_half_line - 2;
    const double line_start = static_cast<double>(m_dropped) + m_start;
    if (!m_kept.clock.sure() || m_kept.clock.expects(line_start, line))
    {
        keepLevels(m_kept, line_start, line);
        m_moved.clock = {};
        return;
    }
    keepLevels(m_moved, line_start, line);
    if (m_moved.clock.sure())
    {
        m_kept = m_moved;
        m_moved.clock = {};
    }
}

//===================================================================================
//===================================================================================
// Adds the line that was just followed to what is remembered.
void AnalogDecoder::keepLevels(Kept& kept, double line_start, int64_t line) const
{
    kept.clock.learn(line_start, line, m_period);
    kept.field_start = m_field_start;
    const Levels before = kept.levels;
    kept.levels = {m_noise, m_antenna_noise, m_step_noise, m_black, m_black_ab, m_depth, m_split, m_curve, m_misfit, m_burst_state, m_usual_quality, m_noise_of_pairs};
    if (kept.clock.count > 1)
    {
        // With much noise the levels of a single line are up to a MHz off.
        const auto mean = [](float last, float now)
        {
            return static_cast<float>(wrap(static_cast<int32_t>(std::lrint(last + 0.1f * static_cast<float>(wrap(static_cast<int32_t>(now - last)))))));
        };
        kept.levels.black = mean(before.black, m_black);
        kept.levels.black_ab = mean(before.black_ab, m_black_ab);
        kept.levels.depth = before.depth + 0.1f * (m_depth - before.depth);
    }
}

//===================================================================================
//===================================================================================
// The number, in half lines, of the line that the clock expects nearest to a place.
int64_t AnalogDecoder::nearestLine(double line_start) const
{
    const LineClock& clock = m_kept.clock;
    return clock.half_line + 2 * static_cast<int64_t>(std::llround((line_start - clock.start) / clock.period));
}

//===================================================================================
//===================================================================================
// The signal is lost: the lines go on where the clock expects them, with the levels from before.
void AnalogDecoder::hold()
{
    m_held = true;
    // The lines followed last may have been others, at most half a line beside these.
    m_half_line = nearestLine(static_cast<double>(m_dropped) + m_start);
    m_start = m_kept.clock.predict(m_half_line) - static_cast<double>(m_dropped);
    m_period = m_kept.clock.period;
    // Then the fields go on where these had them.
    const int64_t field_length = m_standard->half_lines_per_field;
    m_field_start = m_kept.field_start + (m_half_line - m_kept.field_start - 9) / field_length * field_length;
    m_moved.clock = {};
    const Levels& levels = m_kept.levels;
    changeNoise(levels.noise_of_pairs);
    m_noise = levels.noise;
    m_antenna_noise = levels.antenna_noise;
    m_step_noise = levels.step_noise;
    m_black = levels.black;
    m_black_ab = levels.black_ab;
    m_depth = levels.depth;
    m_split = levels.split;
    m_curve = levels.curve;
    m_misfit = levels.misfit;
    m_burst_state = levels.burst_state;
    m_usual_quality = levels.usual_quality;
    m_last_signal = m_dropped + static_cast<int64_t>(m_start);
    m_search_from = std::max<int64_t>(static_cast<int64_t>(m_start) - kBefore, 0);
    m_searches = 0;
}

//===================================================================================
//===================================================================================
// A signal is found in every search while there is one, so two searches without it are enough.
bool AnalogDecoder::isSnow() const
{
    return m_held && m_dropped + static_cast<int64_t>(m_start) - m_last_signal > 3 * static_cast<int64_t>(kAcquireSamples);
}

//===================================================================================
//===================================================================================
// Looks for the lines in the samples since the last search. Where they are expected they may be much weaker than anywhere
// else: noise looks like lines somewhere, but seldom just there.
void AnalogDecoder::searchWhileHeld()
{
    while (m_held && static_cast<int64_t>(m_samples) - m_search_from >= static_cast<int64_t>(kAcquireSamples))
    {
        const size_t from = static_cast<size_t>(m_search_from);
        FoundLines near;
        const FoundLines found = findLines(*m_standard, from, m_start, &near);
        // When the lines have moved, an edge in the picture may lie where they were. It looks like lines too, with up to
        // 1.6 where the real ones have 2, and the snow went on beside a good signal. So of clear lines the best count.
        const bool elsewhere = found.quality >= kFound && found.quality > near.quality;
        // While the frequency of the transmitter moves, the mean of many lines shows nothing, but each of them is good.
        const bool good_lines = m_last_quality >= std::max(kLinesBack, 0.6f * m_usual_quality);
        if (!elsewhere && (near.quality >= kFoundAgain || good_lines))
        {
            m_last_signal = m_dropped + m_search_from + static_cast<int64_t>(kAcquireSamples);
            if (good_lines)
            {
                // Their levels are newer than the mean.
                m_held = false;
                m_quality = std::max(m_quality, m_last_quality);
                return;
            }
            // Rounded to samples, so the clock knows it better unless it is far off.
            const double off = std::remainder(near.start - m_start, m_standard->period);
            m_start += std::fabs(off) > 2.5 ? off : 0.1 * off;
            // The level is the more exact the clearer the lines are.
            const float black_off = static_cast<float>(wrap(static_cast<int32_t>(near.black - m_black)));
            m_black = static_cast<float>(wrap(static_cast<int32_t>(std::lrint(m_black + std::clamp(near.quality, 0.25f, 1.0f) * black_off))));
        }
        else if (found.quality >= kFound)
        {
            begin(*m_standard, found);
            return;
        }
        else if (m_searches++ % 4 == 3)
        {
            const Standard& other = m_standard == &kPal ? kNtsc : kPal;
            const FoundLines changed = findLines(other, from);
            if (changed.quality >= kFound)
            {
                begin(other, changed);
                return;
            }
        }
        m_search_from += static_cast<int64_t>(kAcquireSamples);
    }
}

//===================================================================================
//===================================================================================
// Takes the mean of the phase steps of both antennas, weighted by their signal to noise ratio.
//
// Where many paths of the signal cancel each other, an antenna can be without a signal within a
// millisecond, while the other one has a good one. The strength of the samples tells it at once, line by
// line. The noise power, which it is compared to, changes slowly.
void AnalogDecoder::mixAntennas(int first, Line& line)
{
    const int16_t* __restrict a = m_phase_a.data() + first;
    const int16_t* __restrict b = m_phase_b.data() + first;
    const auto power = [first](const std::vector<int16_t>& strength)
    {
        const int16_t* __restrict here = strength.data() + first;
#if GS_ANALOG_NEON
        const int64_t sum = neon::sumOfSquares(here, kLineSamples);
#else
        int64_t sum = 0;
        for (int n = 0; n < kLineSamples; n++)
        {
            sum += here[n] * here[n];
        }
#endif
        return static_cast<float>(sum) * kPowerOfStrength;
    };
    const float sum_a = power(m_strength_a);
    const float sum_b = power(m_strength_b);
    // Mean squares of the noise of a step of each antenna. A noise that is not known yet counts as
    // equal for both.
    const bool known = m_noise_lines[0] > 0 && m_noise_lines[1] > 0;
    // Least power of a line: 1/40 for a sample.
    constexpr float kLeastPower = kLineSamples / 40.0f;
    const float noise_a = std::max((known ? std::max(m_noise[0], kLeastNoise) : 1.0f) * kLineSamples / std::max(sum_a, kLeastPower), 1e-6f);
    const float noise_b = std::max((known ? std::max(m_noise[1], kLeastNoise) : 1.0f) * kLineSamples / std::max(sum_b, kLeastPower), 1e-6f);
    line.share_b = noise_a / (noise_a + noise_b);
    line.early = line.share_b * 0.5f * (1.0f + m_split);
    line.noise = known ? noise_a + noise_b : 0.002f;
    line.certainty = std::min(0.002f / (line.noise + m_misfit), 4.0f);

    const int32_t share = static_cast<int32_t>(line.share_b * 32767.0f);
    int16_t* __restrict steps = m_steps.data() + kLeading;
    int16_t* __restrict added = line.added.data();
    // What is added before the line itself is not needed.
    std::array<int16_t, kLeading> added_before;
    const auto mix = [&](int from, int count, int16_t* out)
    {
#if GS_ANALOG_NEON
        neon::mix(a + from, b + from, static_cast<int16_t>(share), steps + from, out, count);
#else
        for (int n = 0; n < count; n++)
        {
            const int32_t step = a[from + n + 1] - a[from + n];
            out[n] = static_cast<int16_t>((static_cast<int16_t>(b[from + n] - b[from + n - 1] - step) * share) >> 15);
            steps[from + n] = static_cast<int16_t>(step + out[n]);
        }
#endif
    };
    mix(-kLeading, kLeading, added_before.data());
    mix(0, kLineSamples, added);
}

//===================================================================================
//===================================================================================
// Takes the black level from the sync pulse of a line itself, for a line whose pulse is not at the expected level, or, if
// it was seen there, while the lines go on by the clock: then nothing else follows it. Returns whether the level is new.
//
// Whoever covers the antenna of the transmitter pulls its frequency away by some MHz, within a few lines. The lines are
// still where they were, and the picture is sharp, but with the old level white and black were all over it, and the
// lines counted as lost. Noise has no even level, and picture has not just this step at this place, in lines that agree.
bool AnalogDecoder::findLevel(int first, bool seen)
{
    constexpr int kAgreeing = 3;
    constexpr float kEven = 0.8f;
    struct Level
    {
        float phase;
        // 1 where all samples agree.
        float even;
    };
    const auto level = [](int from, int to, auto phase) -> Level
    {
        float x = 0;
        float y = 0;
        for (int n = from; n < to; n++)
        {
            const auto& unit = circle()[static_cast<uint16_t>(phase(n)) >> 8];
            x += unit[0];
            y += unit[1];
        }
        return {std::atan2(y, x) * 10430.378f, std::hypot(x, y) / static_cast<float>(to - from)};
    };
    const int16_t* steps = m_steps.data() + kLeading;
    const auto step = [steps](int n) { return static_cast<int32_t>(steps[n]); };
    const Level tip = level(at(1.0f), at(4.0f), step);
    const Level black = level(at(7.9f), at(9.2f), step);
    const auto apart = [](float one, float other) { return static_cast<float>(wrap(static_cast<int32_t>(one - other))); };
    if (tip.even < kEven || black.even < kEven || std::fabs(apart(black.phase, tip.phase) - m_depth) > 0.35f * kMhz)
    {
        m_own_lines = 0;
        return false;
    }
    const int16_t* a = m_phase_a.data() + first;
    const int16_t* b = m_phase_b.data() + first;
    // The part of the step between the antennas moves too, and tells white from black.
    const auto black_ab = [&level, a, b] { return level(at(7.9f), at(9.2f), [a, b](int n) { return static_cast<int32_t>(b[n] - a[n]); }).phase; };
    if (seen)
    {
        // As slowly as with a good signal.
        m_own_lines = 0;
        m_black = static_cast<float>(wrap(static_cast<int32_t>(std::lrint(m_black + 0.15f * apart(black.phase, m_black)))));
        m_black_ab = static_cast<float>(wrap(static_cast<int32_t>(std::lrint(m_black_ab + 0.15f * apart(black_ab(), m_black_ab)))));
        return true;
    }
    m_own_lines = m_own_lines > 0 && std::fabs(apart(black.phase, m_own_black)) < 0.4f * kMhz ? m_own_lines + 1 : 1;
    m_own_black = black.phase;
    if (m_own_lines < kAgreeing)
    {
        return false;
    }
    m_black = black.phase;
    m_black_ab = black_ab();
    m_own_lines = 0;
    return true;
}

//===================================================================================
//===================================================================================
// Follows the start of the lines and the levels with the line whose first sample is given.
void AnalogDecoder::trackSync(int first, Line& line)
{
    const int16_t* a = m_phase_a.data() + first;
    const int16_t* b = m_phase_b.data() + first;
    const int16_t* steps = m_steps.data() + kLeading;
    const auto step = [steps](int n) { return static_cast<int32_t>(steps[n]); };

    float tip = meanPhase(at(1.0f), at(2.0f), m_black - m_depth, step);
    bool tip_seen = std::fabs(m_black - m_depth - tip) < 0.5f * kMhz;
    if (tip_seen && !m_held)
    {
        m_own_lines = 0;
    }
    else if (findLevel(first, tip_seen))
    {
        tip = meanPhase(at(1.0f), at(2.0f), m_black - m_depth, step);
        tip_seen = std::fabs(m_black - m_depth - tip) < 0.5f * kMhz;
    }

    // The pulse begins in the middle of this window and lasts beyond its end, also the short
    // ones of the vertical interval: the time at the low level tells where. It is counted from inside the pulse
    // to its edge and no further: the OSD of a camera may write its last letter into the gap before the pulse,
    // where white looks like a low level too, and that moved the rows with such a letter by 3 pixels.
    // The camera lets black and the depth of the pulse drift by a tenth over a field. So the pulse is measured
    // by its own level, and what is almost low or almost black counts fully, or many small errors would add up.
    constexpr int kFrom = -7;
    constexpr int kTo = 11;
    constexpr float kFlat = 0.12f;
    const int black = static_cast<int>(std::lrint(m_black));
    const float scale = 1.0f / (tip_seen ? m_black - tip : m_depth);
    float low = 0;
    for (int n = kTo - 1; n >= kFrom; n--)
    {
        // Around -1 MHz, so that a noisy pulse does not wrap to white.
        const float value = static_cast<float>(wrap(step(n) - black + static_cast<int>(kMhz))) - kMhz;
        const float here = -value * scale;
        if (here < kFlat)
        {
            break;
        }
        low += here > 1.0f - kFlat ? 1.0f : here;
    }
    const double error = first + kTo - static_cast<double>(low + line.early) - m_start;
    const bool plausible = std::fabs(error) < 4.0;

    // Slow enough to go on through a short fade: the line period hardly changes meanwhile, and
    // finding the lines anew takes 8 ms.
    line.good = plausible && tip_seen;
    m_quality += ((line.good ? 1.0f : 0.0f) - m_quality) * 0.004f;
    m_last_quality += ((line.good ? 1.0f : 0.0f) - m_last_quality) * 0.03f;
    m_stats.good_lines += line.good ? 1 : 0;
    if (m_held)
    {
        // By chance some noise looks like a pulse. Nothing may follow it.
        return;
    }
    if (line.good)
    {
        m_start += 0.15 * error;
        m_period = std::clamp(m_period + 0.002 * error, m_standard->period * 0.999, m_standard->period * 1.001);
    }

    if (plausible)
    {
        // The level is constant in the pulse, so what changes there is noise.
        const auto square = [](int32_t centre, auto phase)
        {
            float sum = 0;
            for (int n = at(1.0f); n < at(2.0f); n++)
            {
                const float off = static_cast<float>(wrap(phase(n) - centre)) / 65536.0f;
                sum += off * off;
            }
            // The mean is that of the same five samples, hence four.
            return sum / static_cast<float>(at(2.0f) - at(1.0f) - 1);
        };
        for (size_t antenna = 0; antenna < 2; antenna++)
        {
            const int16_t* phase = antenna == 0 ? a + 1 : b;
            const int16_t* strength = (antenna == 0 ? m_strength_a : m_strength_b).data() + first;
            const auto own_step = [phase](int n) { return phase[n] - phase[n - 1]; };
            float mean_power = 0;
            for (const int n : {at(1.1f), at(1.3f), at(1.6f), at(1.8f)})
            {
                const float here = static_cast<float>(strength[n]);
                mean_power += 0.25f * kPowerOfStrength * here * here;
            }
            const float own_tip = meanPhase(at(1.0f), at(2.0f), tip, own_step);
            // An antenna that gives another level than that of the pulse is no use, however steady it is.
            // Small differences are no noise: the level is not known that well.
            const float wrong = std::max(std::fabs(own_tip - (m_black - m_depth)) - 0.4f * kMhz, 0.0f) / 65536.0f;
            const float step_error = square(static_cast<int32_t>(std::lrint(own_tip)), own_step) + wrong * wrong;
            const float noise = step_error * mean_power;
            // Fast at first, then over 500 lines.
            m_noise_lines[antenna] = std::min(m_noise_lines[antenna] + 1, kCounted);
            const float part = std::max(0.002f, 1.0f / static_cast<float>(m_noise_lines[antenna]));
            m_noise[antenna] += (noise - m_noise[antenna]) * part;
            m_antenna_noise[antenna] += (step_error - m_antenna_noise[antenna]) * part;
        }
        const float step_noise = square(static_cast<int32_t>(std::lrint(tip)), step);
        m_step_noise += (step_noise - m_step_noise) * std::max(0.002f, 1.0f / static_cast<float>(m_noise_lines[0]));
    }

    // In the vertical interval other pulses lie here: then the level is far off and not used.
    const float porch = meanPhase(at(7.9f), at(9.2f), m_black, step);
    if (std::fabs(porch - m_black) < 0.5f * kMhz && tip_seen)
    {
        const auto cross = [a, b](int n) { return b[n] - a[n]; };
        const float porch_ab = meanPhase(at(7.9f), at(9.2f), m_black_ab, cross);
        const float long_tip = meanPhase(at(1.0f), at(4.0f), m_black - m_depth, step);
        const float depth = porch - long_tip;
        // With one bad antenna the phase between the two is noise.
        const float trust = std::min(line.certainty, 1.0f);
        m_black += 0.15f * (porch - m_black);
        // The pulse is a known step down: the part of it between the antennas gives the skew.
        // Around the vertical sync there are pulses of half the length, with a smaller mean.
        if (depth > 0.7f * m_depth)
        {
            m_depth += 0.02f * (std::clamp(depth, 0.9f * kMhz, 2.4f * kMhz) - m_depth);
            const float part = 0.5f * (1.0f - m_split);
            const float tip_ab = meanPhase(at(1.0f), at(4.0f), porch_ab - depth * part, cross);
            const float split = 1.0f - 2.0f * (porch_ab - tip_ab) / depth;
            m_split += 0.005f * trust * (std::clamp(split, -0.95f, -0.55f) - m_split);
        }
        m_black_ab += 0.05f * trust * (porch_ab - m_black_ab);
        // Both stay phases.
        m_black = m_black > 32768.0f ? m_black - 65536.0f : m_black < -32768.0f ? m_black + 65536.0f : m_black;
        m_black_ab = m_black_ab > 32768.0f ? m_black_ab - 65536.0f : m_black_ab < -32768.0f ? m_black_ab + 65536.0f : m_black_ab;
    }
}

//===================================================================================
//===================================================================================
// Starts without any echoes, and with how large they may be.
void AnalogDecoder::EchoCurve::reset()
{
    parts = {};
    variance = {};
    for (size_t n = 0; n < kParts; n++)
    {
        variance[n][n] = kEchoVariance[n];
    }
}

//===================================================================================
//===================================================================================
// What was not seen for a while goes back to the start, over about 500 lines.
//
// Whole turns of the constant part mean nothing, but they pile up: the phase between the antennas turns round and round
// when somebody moves, and the curve follows. They have to come off first. Five of them were pulled back to zero so
// strongly that the rest of the curve bent, until black and white looked alike, and it never came back.
//
// The sync teaches the curve at its own level and at black, but a whole turn between the two looks right as well. A curve
// that got there confirms itself. Echoes make some hundredths of a turn, so with more than half a one it starts again.
void AnalogDecoder::EchoCurve::age(float lines)
{
    parts[0] -= std::round(parts[0]);
    // About the sync level, in units of 5 MHz.
    constexpr float kSyncLevel = -0.4f;
    if (std::fabs(kSyncLevel * (parts[1] + kSyncLevel * parts[2])) > 0.5f)
    {
        reset();
        return;
    }
    // This is done for every line, and seldom for more than one at once.
    const float kept = lines == 1.0f ? 0.9980020f : std::exp(-0.002f * lines);
    for (size_t n = 0; n < kParts; n++)
    {
        parts[n] *= kept;
        for (float& value : variance[n])
        {
            value *= kept * kept;
        }
        variance[n][n] += (1.0f - kept * kept) * kEchoVariance[n];
    }
}

//===================================================================================
//===================================================================================
// The step of a Kalman filter for a single number.
void AnalogDecoder::EchoCurve::learn(float frequency, float phase, float error)
{
    const std::array<float, kParts> powers = {1.0f, frequency, frequency * frequency};
    std::array<float, kParts> gain = {};
    float total = error;
    float off = phase;
    for (size_t n = 0; n < kParts; n++)
    {
        for (size_t k = 0; k < kParts; k++)
        {
            gain[n] += variance[n][k] * powers[k];
        }
        total += powers[n] * gain[n];
        off -= powers[n] * parts[n];
    }
    off -= std::round(off);
    const float part_of_total = 1.0f / total;
    for (size_t n = 0; n < kParts; n++)
    {
        const float share = gain[n] * part_of_total;
        parts[n] += share * off;
        for (size_t k = 0; k < kParts; k++)
        {
            variance[n][k] -= share * gain[k];
        }
    }
}

//===================================================================================
//===================================================================================
// Place of a frequency above black in the tables.
size_t AnalogDecoder::EchoCurve::place(int32_t frequency)
{
    return static_cast<size_t>(std::clamp((frequency - kLowest) >> kPlaceShift, 0, kPlaces - 1));
}

//===================================================================================
//===================================================================================
// The middle of a place, in units of 5 MHz.
float AnalogDecoder::EchoCurve::frequency(size_t place)
{
    return static_cast<float>((static_cast<int32_t>(place) << kPlaceShift) + (1 << (kPlaceShift - 1)) + kLowest) / static_cast<float>(kFiveMhz);
}

//===================================================================================
//===================================================================================
// Fills the tables. Where the curve itself is not sure, the evidence counts less, as with more noise.
void AnalogDecoder::EchoCurve::draw(float error)
{
    constexpr int kTurn = kFiveMhz >> kPlaceShift;    // places in 5 MHz
    // The tables with as many places more at both ends, where the last one goes on. Everything is done place by place
    // without a branch, for the vectorizer.
    std::array<int8_t, kPlaces + 2 * kTurn> turns;
    std::array<float, kPlaces + kTurn> unsure;
    int8_t* __restrict middle = turns.data() + kTurn;
    for (int n = 0; n < kPlaces; n++)
    {
        const float f = static_cast<float>((n << kPlaceShift) + (1 << (kPlaceShift - 1)) + kLowest) * (1.0f / static_cast<float>(kFiveMhz));
        const float square = f * f;
        const float value = parts[0] + f * parts[1] + square * parts[2];
        const float off = variance[0][0] + square * variance[1][1] + square * square * variance[2][2] +
                          2.0f * (f * variance[0][1] + square * variance[0][2] + square * f * variance[1][2]);
        unsure[static_cast<size_t>(n)] = off < 0.0f ? 0.0f : off;
        // Whole turns fall away with the upper bits. What is added makes it positive, for the rounding.
        middle[n] = static_cast<int8_t>(static_cast<uint8_t>(static_cast<int32_t>(value * 256.0f + 65536.5f)));
    }
    std::fill(turns.begin(), turns.begin() + kTurn, middle[0]);
    std::fill(turns.end() - kTurn, turns.end(), middle[kPlaces - 1]);
    std::fill(unsure.end() - kTurn, unsure.end(), unsure[kPlaces - 1]);
    std::memcpy(as_it_is.data(), middle, kPlaces);
    std::memcpy(higher.data(), middle + kTurn, kPlaces);
    std::memcpy(lower.data(), middle - kTurn, kPlaces);
    for (size_t n = 0; n < kPlaces; n++)
    {
        share[n] = static_cast<int8_t>(static_cast<int32_t>(127.0f * error / (error + unsure[n] + unsure[n + kTurn])));
    }
}

//===================================================================================
//===================================================================================
// Teaches the curve with the sync pulse and the black level after it, whose frequencies are known, and
// draws it for the line.
void AnalogDecoder::learnFromSync(int first, const Line& line)
{
    m_curve.age(1.0f);
    const float error = std::max(line.noise + m_misfit, 1e-5f);
    const int16_t* a = m_phase_a.data() + first;
    const int16_t* b = m_phase_b.data() + first;
    const int16_t* steps = m_steps.data() + kLeading;
    const auto learn = [&](int from, int to, float level)
    {
        const int32_t centre = static_cast<int32_t>(std::lrint(m_black + level));
        const int32_t expected = static_cast<int32_t>(std::lrint(2.0f * (m_black - m_black_ab) + (1.0f + kFilterSplit) * level));
        int32_t start = 0;
        int32_t sum = 0;
        int32_t miss = 0;
        float square = 0;
        for (int n = from; n < to; n++)
        {
            const int32_t beside = wrap(steps[n] - centre);
            miss += beside;
            const int32_t more = static_cast<int32_t>((1.0f + kFilterSplit) * static_cast<float>(beside));
            const int16_t turn = wrap(a[n] + a[n + 1] - b[n - 1] - b[n] - expected - more);
            start = n == from ? turn : start;
            // From the first one on, so that it does not matter where the turn begins.
            const int32_t off = wrap(turn - start);
            sum += off;
            square += static_cast<float>(off) * static_cast<float>(off);
        }
        const float count = static_cast<float>(to - from);
        const float mean = static_cast<float>(sum) / count;
        // In the vertical interval there are other levels. And a phase that is not constant is noise.
        if (std::fabs(static_cast<float>(miss)) < 0.5f * kMhz * count && square / count - mean * mean < 0.01f * 65536.0f * 65536.0f)
        {
            m_curve.learn(level / 65536.0f, (static_cast<float>(start) + mean) / 65536.0f, error / 3.0f);
        }
    };
    learn(at(1.0f), at(4.0f), -m_depth);
    learn(at(7.9f), at(9.2f), 0.0f);
    m_curve.draw(error + 0.0005f);
}

//===================================================================================
//===================================================================================
// Teaches the curve with the decoded picture, which has all the other frequencies, and measures how well
// the curve fits.
//
// Decisions may be wrong, and then they would teach the wrong curve and confirm themselves: so they
// count much less than the sync, which is always right. Only places without edges count, because the
// antennas see an edge at different times.
void AnalogDecoder::learnFromPicture(const Line& line, const std::array<int16_t, kLineSamples>& brightness)
{
    // Every second sample inside the picture.
    constexpr size_t kFrom = 50;
    constexpr size_t kCount = 128;
    constexpr int32_t kEven = static_cast<int32_t>(0.3f * kLineMhz);
    constexpr float kDecisions = 0.02f;
    // How far each is off, and a one 23 bits above for their number. All of them can be in the same place, in a line of one
    // brightness: the sum of 128 still fits, on both sides.
    constexpr int kOneShift = 23;
    constexpr int32_t kOne = 1 << kOneShift;
    static_assert(static_cast<int64_t>(kCount) << 15 <= kOne / 2 && static_cast<int64_t>(kCount) * kOne <= 1 << 30);
    std::array<uint8_t, kCount> places;
    std::array<int32_t, kCount> packed;
#if GS_ANALOG_NEON
    static_assert(EchoCurve::kPlaces == 32 && EchoCurve::kPlaceShift == 10);
    const float square = static_cast<float>(neon::offFromCurve(&brightness[kFrom], &line.value[kFrom], &line.turn[kFrom], m_curve.as_it_is.data(), kEven,
                                                               EchoCurve::kLowest, wrap(kHigher), places.data(), packed.data(), kCount));
#else
    int64_t squares = 0;
    for (size_t k = 0; k < kCount; k++)
    {
        const size_t n = kFrom + 2 * k;
        const int32_t now = brightness[n];
        const bool even = std::abs(brightness[n + 1] - now) <= kEven && std::abs(now - brightness[n - 1]) <= kEven;
        const size_t place = EchoCurve::place(now);
        const int32_t off = even ? wrap(line.turn[n] - (now > line.value[n] ? kHigher : 0) - m_curve.as_it_is[place] * 256) : 0;
        places[k] = static_cast<uint8_t>(place);
        packed[k] = off + (even ? kOne : 0);
        squares += static_cast<int64_t>(off) * off;
    }
    const float square = static_cast<float>(squares);
#endif
    // Neighbours mostly have the same place. With a sum for each second one, none has to wait for the one before.
    std::array<std::array<int32_t, EchoCurve::kPlaces>, 2> both = {};
    for (size_t k = 0; k < kCount; k += 2)
    {
        both[0][places[k]] += packed[k];
        both[1][places[k + 1]] += packed[k + 1];
    }
    std::array<int32_t, EchoCurve::kPlaces> sums;
    std::array<int32_t, EchoCurve::kPlaces> counts;
    int count = 0;
    for (size_t place = 0; place < sums.size(); place++)
    {
        const int32_t all = both[0][place] + both[1][place];
        counts[place] = (all + kOne / 2) >> kOneShift;
        sums[place] = all - counts[place] * kOne;
        count += counts[place];
    }
    if (count < 10)
    {
        return;
    }
    const float misfit = square / static_cast<float>(count) / (65536.0f * 65536.0f) - line.noise;
    m_misfit = std::max(m_misfit + 0.05f * (misfit - m_misfit), 0.0f);
    // In a deep fade the phase of an antenna turns round and round. Phases that point anywhere have a mean
    // square of 1/12, however large their error is, and tell nothing: without this the curve followed
    // them, away from all that echoes can do, and needed ten fields to come back.
    const float spread = std::max(line.noise + m_misfit, 1e-5f);
    if (spread > 0.08f)
    {
        return;
    }
    const float error = spread / (1.0f - 12.0f * spread) / kDecisions;
    for (size_t place = 0; place < counts.size(); place++)
    {
        if (counts[place] >= 2)
        {
            const float number = static_cast<float>(counts[place]);
            const float phase = (static_cast<float>(sums[place]) / number + static_cast<float>(m_curve.as_it_is[place] * 256)) / 65536.0f;
            m_curve.learn(EchoCurve::frequency(place), phase, error / std::min(number, 5.0f));
        }
    }
}

//===================================================================================
//===================================================================================
// The black level of the fine steps is half of the other one, or that and 5 MHz: a frequency modulo 5 MHz tells no more. Which
// of the two it is the black after the sync pulse shows by itself, in a few lines also with much noise. It does not change
// but with another transmitter, or when somebody covers the antenna of this one.
void AnalogDecoder::trackFineBlack(int first, const Line& line)
{
    constexpr int kEnough = 8;
    constexpr float kSurelyNot = -0.2f;
    const float half = 0.5f * m_black;
    // When the other level goes round, its half jumps by 5 MHz.
    const bool other = m_fine_lines > 0 && std::fabs(static_cast<float>(wrap(static_cast<int32_t>(half - m_fine_black)))) > 16384.0f;
    const auto across = [](float level) { return level > 0.0f ? level - 32768.0f : level + 32768.0f; };
    m_fine_black = other ? across(half) : half;
    if (!line.good || m_held)
    {
        return;
    }
    const int16_t* a = m_phase_a.data() + first;
    const int16_t* between_a = m_between_a.data() + first;
    const int16_t* b = m_phase_b.data() + first;
    const int16_t* between_b = m_between_b.data() + first;
    const int32_t black = static_cast<int32_t>(std::lrint(m_fine_black)) - 16384;
    float of_a = 0;
    float of_b = 0;
    for (int n = at(7.9f); n < at(9.2f); n++)
    {
        of_a += sine(wrap(between_a[n] - a[n] - black)) + sine(wrap(a[n + 1] - between_a[n] - black));
        of_b += sine(wrap(between_b[n - 1] - b[n - 1] - black)) + sine(wrap(b[n] - between_b[n - 1] - black));
    }
    const float mean = ((1.0f - line.share_b) * of_a + line.share_b * of_b) / static_cast<float>(2 * (at(9.2f) - at(7.9f)));
    m_fine_sure = m_fine_lines == 0 ? 0.0f : m_fine_sure;
    m_fine_lines = std::min(m_fine_lines + 1, kEnough);
    m_fine_sure += (mean - m_fine_sure) / static_cast<float>(m_fine_lines);
    if (m_fine_sure < kSurelyNot)
    {
        m_fine_black = across(m_fine_black);
        m_fine_sure = -m_fine_sure;
    }
}

//===================================================================================
//===================================================================================
// Takes the frequencies over each 100 ns. All that a camera sends fits into the 10 MHz they can have, so each antenna alone
// knows them. The mean of two, less the frequency modulo 5 MHz, tells whether that is as it looks. Echoes do not matter,
// so neither their curve nor the time between the antennas is needed.
void AnalogDecoder::readFine(int first, Line& line)
{
    const int16_t* __restrict a = m_phase_a.data() + first;
    const int16_t* __restrict between_a = m_between_a.data() + first;
    // The step of B that goes with one of A ends at the sample of the same number.
    const int16_t* __restrict b = m_phase_b.data() + first - 1;
    const int16_t* __restrict between_b = m_between_b.data() + first - 1;
    const int32_t middle = static_cast<int32_t>(std::lrint(m_fine_black)) + kFineMiddle;
    const int32_t share = static_cast<int32_t>(line.share_b * 32767.0f);
    // As large as in processLine(): half of the phase between the two frequencies.
    constexpr int32_t kSure = kHigher / 2;
    const int16_t* __restrict value = line.value.data();
    int16_t* __restrict evidence = line.evidence.data();
    int16_t* __restrict lower = line.lower.data();
    int16_t* __restrict fine = line.fine.data();
#if GS_ANALOG_NEON
    static_assert(kLineSamples % 8 == 0 && 4 * kSure <= INT16_MAX && kFiveMhz == 1 << 14);
    neon::fineSteps({a, between_a, b, between_b}, wrap(middle), static_cast<int16_t>(share), kFineMiddle / 2, kFiveMhz, static_cast<int16_t>(4 * kSure), value,
                    fine, evidence, lower, kLineSamples);
#else
    const auto mean = [middle, share](int32_t step_a, int32_t step_b)
    {
        const int32_t of_a = static_cast<int16_t>(step_a - middle) >> 1;
        const int32_t of_b = static_cast<int16_t>(step_b - middle) >> 1;
        return static_cast<int16_t>(of_a + (((of_b - of_a) * share) >> 15) + kFineMiddle / 2);
    };
    for (int n = 0; n < kLineSamples; n++)
    {
        const int32_t early = mean(between_a[n] - a[n], between_b[n] - b[n]);
        const int32_t late = mean(a[n + 1] - between_a[n], b[n + 1] - between_b[n]);
        fine[2 * n] = static_cast<int16_t>(early);
        fine[2 * n + 1] = static_cast<int16_t>(late);
        const int32_t more = ((early + late) >> 1) - value[n];
        evidence[n] = static_cast<int16_t>(kSure - ((std::clamp(more, 0, kFiveMhz) * kSure) >> 13));
        lower[n] = static_cast<int16_t>(((std::clamp(-more, 0, kFiveMhz) * kSure) >> 13) - kSure);
    }
#endif
    // Only the noise of the mean counts, not that of both antennas as for the time between them.
    line.certainty = std::min(0.0005f / (line.noise * line.share_b * (1.0f - line.share_b) + 1e-6f), 4.0f);
    if (line.good && !m_held)
    {
        // The sync pulse has no detail but noise.
        float squares = 0;
        constexpr int kFrom = 2 * at(1.0f) + 1;
        constexpr int kTo = 2 * at(4.0f) - 1;
        for (int n = kFrom; n < kTo; n++)
        {
            const float detail = 0.25f * static_cast<float>(2 * fine[n] - fine[n - 1] - fine[n + 1]);
            squares += detail * detail;
        }
        m_fine_noise += (squares / static_cast<float>(kTo - kFrom) - m_fine_noise) * std::max(0.005f, 1.0f / static_cast<float>(m_noise_lines[0]));
    }
}

//===================================================================================
//===================================================================================
// The momentary frequencies are known absolutely, those of the steps modulo 5 MHz. On black after the sync pulse there is no
// detail, so the two differ by a multiple of that. The sync pulse shows the noise.
void AnalogDecoder::trackPairs(int first, const Line& line)
{
    if (!line.good || m_held)
    {
        return;
    }
    const int16_t* frequency = m_between_a.data() + first;
    float sum = 0;
    for (int n = at(7.9f); n < at(9.2f); n++)
    {
        sum += frequency[n];
    }
    const float black = sum / static_cast<float>(at(9.2f) - at(7.9f));
    constexpr int kFrom = at(1.0f);
    constexpr int kTo = at(4.0f);
    float mean = 0;
    float squares = 0;
    for (int n = kFrom; n < kTo; n++)
    {
        mean += frequency[n];
        squares += static_cast<float>(frequency[n]) * frequency[n];
    }
    mean /= static_cast<float>(kTo - kFrom);
    const float noise = squares / static_cast<float>(kTo - kFrom) - mean * mean;
    m_pair_lines = std::min(m_pair_lines + 1, 200);
    m_pair_black += (black - m_pair_black) / static_cast<float>(std::min(m_pair_lines, 16));
    m_pair_noise += (noise - m_pair_noise) / static_cast<float>(m_pair_lines);
    const float of_mhz = m_pair_noise * (5.0f / 16384.0f) * (5.0f / 16384.0f);
    if (m_pair_detail.noise == 0.0f || of_mhz > 1.2f * m_pair_detail.noise || of_mhz < 0.8f * m_pair_detail.noise)
    {
        m_pair_detail = PairPhases::detailFor(std::max(of_mhz, 0.001f));
    }
}

//===================================================================================
//===================================================================================
// Takes the momentary frequencies around each step as evidence for its multiple of 5 MHz.
void AnalogDecoder::readPairs(int first, Line& line)
{
    const int16_t* __restrict frequency = m_between_a.data() + first;
    // The black of the steps, a multiple of 5 MHz nearer to that of the frequencies.
    const float black = 0.25f * static_cast<float>(wrap(static_cast<int32_t>(std::lrint(m_black)) - 32 * PairPhases::kMiddle));
    const int32_t level = static_cast<int32_t>(std::lrint(black + 16384.0f * std::round((m_pair_black - black) / 16384.0f)));
    constexpr int32_t kSure = kHigher / 2;
    const int16_t* __restrict value = line.value.data();
    int16_t* __restrict evidence = line.evidence.data();
    int16_t* __restrict lower = line.lower.data();
#if GS_ANALOG_NEON
    neon::pairEvidence(frequency, wrap(level), kFiveMhz, static_cast<int16_t>(4 * kSure), value, evidence, lower, kLineSamples);
#else
    for (int n = 0; n < kLineSamples; n++)
    {
        // More of them than the two at the ends of the step make no difference to the picture.
        const int32_t more = static_cast<int16_t>(((frequency[n] + frequency[n + 1]) >> 1) - level) - value[n];
        evidence[n] = static_cast<int16_t>(kSure - ((std::clamp(more, 0, kFiveMhz) * kSure) >> 13));
        lower[n] = static_cast<int16_t>(((std::clamp(-more, 0, kFiveMhz) * kSure) >> 13) - kSure);
    }
#endif
    // With a strong signal, a tenth to three times this make the same picture. With noise added to a recording it was the best
    // from 14 to 30 dB.
    line.certainty = 0.5f;
    std::copy(frequency - PairPhases::kBeside, frequency + kLineSamples + PairPhases::kBeside, line.fine.begin());
}

//===================================================================================
//===================================================================================
// Parts the steps of a decided line into halves.
void AnalogDecoder::finePairs(const Line& line, const std::array<int16_t, kLineSamples>& brightness, std::array<int16_t, kFineSamples>& fine)
{
    const PairPhases::Detail& weights = m_pair_detail;
    const int16_t* __restrict frequency = line.fine.data() + PairPhases::kBeside;
    const int16_t* __restrict steps = brightness.data();
    int16_t* __restrict out = fine.data();
    // Those at the ends lack some of what is around them. They are far beside the picture.
    constexpr int kFrom = 2;
    constexpr int kTo = kLineSamples - 6;
    std::fill(fine.begin(), fine.begin() + 2 * kFrom, steps[0]);
    std::fill(fine.begin() + 2 * kTo, fine.end(), steps[kLineSamples - 1]);
#if GS_ANALOG_NEON
    static_assert((kTo - kFrom) % 8 == 0);
    neon::halves(frequency + kFrom, steps + kFrom, weights.frequencies, weights.steps, out + 2 * kFrom, kTo - kFrom);
#else
    for (int n = kFrom; n < kTo; n++)
    {
        int32_t detail = part(limited(frequency[n + 1] - frequency[n]), weights.frequencies[0]);
        detail = limited(detail + part(limited(frequency[n + 2] - frequency[n - 1]), weights.frequencies[1]));
        detail = limited(detail + part(limited(frequency[n + 3] - frequency[n - 2]), weights.frequencies[2]));
        detail = limited(detail + part(limited(steps[n + 1] - steps[n - 1]), weights.steps[0]));
        detail = limited(detail + part(limited(steps[n + 2] - steps[n - 2]), weights.steps[1]));
        out[2 * n] = limited(steps[n] - detail);
        out[2 * n + 1] = limited(steps[n] + detail);
    }
#endif
    if (line.good && !m_held)
    {
        // The sync pulse has no detail but noise.
        float squares = 0;
        constexpr int kSyncFrom = 2 * at(1.0f) + 1;
        constexpr int kSyncTo = 2 * at(4.0f) - 1;
        for (int n = kSyncFrom; n < kSyncTo; n++)
        {
            const float finest = 0.25f * static_cast<float>(2 * out[n] - out[n - 1] - out[n + 1]);
            squares += finest * finest;
        }
        m_fine_noise += (squares / static_cast<float>(kSyncTo - kSyncFrom) - m_fine_noise) / static_cast<float>(std::max(m_pair_lines, 1));
    }
}

//===================================================================================
//===================================================================================
// Works on the next line and draws the one before it, which needs its neighbours.
void AnalogDecoder::processLine()
{
    const int first = static_cast<int>(std::ceil(m_start));
    Line& line = m_lines[m_line_number % 3];
    line.has_fine = m_paired ? isPaired(first) : m_fine;
    if (m_paired)
    {
        changeNoise(line.has_fine);
    }
    mixAntennas(first, line);
    trackSync(first, line);

    line.offset = static_cast<float>(first - m_start);
    const int16_t* __restrict a = m_phase_a.data() + first;
    const int16_t* __restrict b = m_phase_b.data() + first;
    int16_t* __restrict value = line.value.data();
    int16_t* __restrict evidence = line.evidence.data();
    int16_t* __restrict lower = line.lower.data();
    const int32_t black = static_cast<int32_t>(std::lrint(m_black));
    const int16_t* __restrict steps = m_steps.data() + kLeading;
    // The phases of two samples of antenna A less those of the two of B that lie just before them:
    // twice the time between the antennas, a little of the step and, if the frequency is 5 MHz higher,
    // a quarter of a turn.
    const int32_t black_split = static_cast<int32_t>(std::lrint(2 * (m_black - m_black_ab)));
    constexpr int32_t kSplit = static_cast<int32_t>((1.0f + kFilterSplit) * 32768.0f + 0.5f);
    constexpr int32_t kMiddleSplit = static_cast<int32_t>((1.0f + kFilterSplit) * static_cast<float>(kMiddle) + 0.5f);
    // Echoes change the time between the antennas, by up to 40 ns in a fade when somebody walks by, and not
    // for all frequencies alike. So the time of the filters is taken here, and the curve adds the rest.
    if (line.has_fine)
    {
        if (m_paired)
        {
            trackPairs(first, line);
        }
        else
        {
            trackFineBlack(first, line);
        }
#if GS_ANALOG_NEON
        neon::valuesOf(steps, wrap(black + kMiddle), kMiddle / 4, value, kLineSamples);
#else
        for (int n = 0; n < kLineSamples; n++)
        {
            value[n] = static_cast<int16_t>((static_cast<int16_t>(steps[n] - black - kMiddle) >> 2) + kMiddle / 4);
        }
#endif
        if (m_paired)
        {
            readPairs(first, line);
        }
        else
        {
            readFine(first, line);
        }
    }
    else if (!m_held)
    {
        learnFromSync(first, line);
    }
    const int32_t offset = kMiddleSplit + black_split;
    int16_t* __restrict turns = line.turn.data();
#if GS_ANALOG_NEON
    static_assert(kLineSamples % 8 == 0);
    if (!line.has_fine)
    {
        const neon::Evidence set = {static_cast<int16_t>(black + kMiddle), kMiddle / 4, static_cast<int16_t>(kSplit), wrap(offset), wrap(kHigher),
                                    EchoCurve::kLowest, m_curve.as_it_is.data(), m_curve.higher.data(), m_curve.lower.data(), m_curve.share.data()};
        neon::evidence<EchoCurve::kPlaceShift>(set, steps, a, b, value, turns, evidence, lower, kLineSamples);
    }
#else
    for (int n = 0; n < (line.has_fine ? 0 : kLineSamples); n++)
    {
        const int32_t around_middle = static_cast<int16_t>(steps[n] - black - kMiddle);
        value[n] = static_cast<int16_t>((around_middle >> 2) + kMiddle / 4);
        const int32_t expected = ((around_middle * kSplit) >> 15) + offset;
        const int32_t turn = a[n] + a[n + 1] - b[n - 1] - b[n] - expected;
        turns[n] = static_cast<int16_t>(turn);
        const size_t place = EchoCurve::place(value[n]);
        const int32_t as_it_is = std::abs(static_cast<int32_t>(static_cast<int16_t>(turn - m_curve.as_it_is[place] * 256)));
        const int32_t as_higher = std::abs(static_cast<int32_t>(static_cast<int16_t>(turn - kHigher - m_curve.higher[place] * 256)));
        const int32_t as_lower = std::abs(static_cast<int32_t>(static_cast<int16_t>(turn + kHigher - m_curve.lower[place] * 256)));
        evidence[n] = static_cast<int16_t>((((as_higher - as_it_is) >> 1) * m_curve.share[place]) >> 7);
        lower[n] = static_cast<int16_t>((as_it_is - as_lower) >> 1);
    }
#endif
    trackVertical(line);
    if (m_colour)
    {
        const int32_t black_short = static_cast<int32_t>(std::lrint(m_black - m_black_ab));
        int16_t* __restrict short_step = line.short_step.data();
#if GS_ANALOG_NEON
        neon::shortSteps(a, b, wrap(black_short), short_step, kLineSamples);
#else
        for (int n = 0; n < kLineSamples; n++)
        {
            short_step[n] = static_cast<int16_t>(a[n + 1] - b[n] - black_short);
        }
#endif
        if (m_burst_state.carrier_step == 0)
        {
            m_burst_state.carrier_step = m_standard->carrier_turns / m_standard->period;
            designBurstFilter();
        }
        const float speed = m_held ? 0.0f : std::max(0.005f, 1.0f / static_cast<float>(m_burst_state.lines + 1));
        // The noise is known from the sync pulses. With the receiver tuned a little off they can lie at the edge
        // of its band, and then there is far more of it than in the picture. The bursts, on black, show that.
        const float less = m_burst_state.lines > kBurstKnown ? std::min(m_burst_state.noise / std::max(m_burst_state.expected, 1.0f), 1.0f) : 1.0f;
        const float noise = less * 0.5f * 39.4784f * std::min(line.noise, kMostNoise);
        m_burst_state.phase_noise[0] += speed * (noise * line.share_b - m_burst_state.phase_noise[0]);
        m_burst_state.phase_noise[1] += speed * (noise * (1.0f - line.share_b) - m_burst_state.phase_noise[1]);
        const auto differs = [this](size_t antenna)
        {
            const float before = std::max(m_filter.noise[antenna], kLeastPhaseNoise);
            const float now = std::max(m_burst_state.phase_noise[antenna], kLeastPhaseNoise);
            return now > 1.25f * before || now < 0.8f * before;
        };
        // Making the filter takes longer than a line, so not in every line while the noise is still being measured.
        const bool due = m_filter.split == 0.0f || m_line_number % 32 == 0;
        if (due && (std::fabs(m_filter.split - m_split) > 0.01f || differs(0) || differs(1) || std::abs(m_filter.ratio - carrierRatio()) > 0.05f))
        {
            designColourFilter();
        }
        const int64_t sample = m_dropped + first;
        m_burst_state.carrier += m_burst_state.carrier_step * static_cast<double>(sample - m_burst_state.carrier_sample);
        m_burst_state.carrier -= std::floor(m_burst_state.carrier);
        m_burst_state.carrier_sample = sample;
        line.carrier = static_cast<float>(m_burst_state.carrier);
        // trackVertical() has counted this line already. Which of the two kinds of lines is which, the
        // burst tells.
        const bool odd = ((m_half_line >> 1) & 1) != 0;
        line.red = !m_standard->pal ? 1.0f : odd ? -1.0f : 1.0f;
        if (line.row >= 0 && !m_held)
        {
            trackBurst(first, line);
        }
    }

    if (m_line_number >= 2)
    {
        const Line& middle = m_lines[(m_line_number + 2) % 3];
        if (middle.row >= 0)
        {
            Drawing& drawing = nextDrawing();
            decideLine(m_lines[(m_line_number + 1) % 3], middle, line, drawing);
            if (m_planned_field != m_field_start)
            {
                m_planned_field = m_field_start;
                m_large_field = m_fine && (!m_paired || m_keep_large || middle.has_fine);
                m_field_in_colour = m_colour && !m_held;
                m_mean = m_field_in_colour ? planColour() : ColourMean();
            }
            drawing.in_colour = m_field_in_colour;
            drawing.large = m_large_field;
            drawing.snow = isSnow();
            drawing.field = m_field_start;
            drawing.second = (m_field_start & 1) != 0;
            drawing.mean = m_mean;
            drawing.ends_field = middle.row == m_standard->height - 1;
            if (drawing.ends_field)
            {
                drawing.number = m_field_number++;
                drawing.sample = static_cast<uint64_t>(m_dropped + first);
            }
            giveDrawing();
        }
    }
    if (!m_held)
    {
        keepLevels();
    }
    m_line_number++;
    m_stats.lines++;
    m_start += m_period;
    // Lines that were only there for a moment were none of a camera.
    if (!m_held && m_kept.clock.sure() && (m_quality < kLinesLost || m_last_quality < kLinesFewer * m_usual_quality))
    {
        hold();
    }
    else if (!m_held && m_quality < kLinesLost)
    {
        m_locked = false;
    }
    else if (m_held && m_dropped + static_cast<int64_t>(m_start) - m_last_signal > kHeldSamples)
    {
        m_held = false;
        m_locked = false;
    }
}

//===================================================================================
//===================================================================================
// Finds the vertical sync, six half lines (five in PAL) that are low for most of their time, keeps
// counting when it is missed, and gives the line its row.
void AnalogDecoder::trackVertical(const Line& line)
{
    // The sync level looks like a grey 5 MHz higher. "evidence" cannot tell them apart: both 5 MHz
    // too low and exactly right are equally far from 5 MHz too high. "lower" does, but with echoes a
    // single half line of it may tell nothing. So the length finds the sync, and "lower" of all its
    // half lines together only has to exclude a grey area.
    const int32_t tip = static_cast<int32_t>(std::lrint(0.25f * (5.0f * kMhz - m_depth)));
    const auto broad = [this, &line, tip](float from_us, float to_us)
    {
        int count = 0;
        int32_t lower = 0;
        for (int n = at(from_us); n < at(to_us); n++)
        {
            const size_t k = static_cast<size_t>(n);
            count += std::abs(line.value[k] - tip) < static_cast<int32_t>(0.7f * kLineMhz) ? 1 : 0;
            lower += line.lower[k];
        }
        const int samples = at(to_us) - at(from_us);
        const bool found = count * 3 > samples * 2;
        const bool ends = !found && m_broad_run >= 4 && m_broad_run <= 7;
        const int run = m_broad_run;
        const float sure = m_broad_lower / static_cast<float>(std::max(run, 1));
        m_broad_run = found ? run + 1 : 0;
        m_broad_lower = found ? m_broad_lower + static_cast<float>(lower) / static_cast<float>(samples * (kHigher / 2)) : 0.0f;
        return std::pair{ends ? run : 0, sure};
    };
    const int field_length = m_standard->half_lines_per_field;
    // The braces keep their order.
    for (const auto& [run, sure] : {broad(8.0f, 25.0f), broad(39.8f, 56.8f)})
    {
        if (run > 0)
        {
            const int64_t start = m_half_line - run;
            const bool expected = m_field_start >= 0 && std::llabs(start - m_field_start - field_length) <= 1;
            // A grey area has -1.
            if ((expected && sure > -0.3f) || ((m_field_start < 0 || m_missed_fields >= 3) && sure > 0.0f))
            {
                m_field_start = start;
                m_missed_fields = 0;
            }
        }
        m_half_line++;
    }
    if (m_field_start >= 0 && m_half_line - m_field_start > field_length + 8)
    {
        m_field_start += field_length;
        m_missed_fields++;
    }
    // The second field starts in the middle of a line. Rounding down puts its rows half a line below
    // those of the first field, as they are on a screen.
    const int64_t row = m_field_start < 0 ? -1 : (m_half_line - 2 - m_field_start - m_standard->first_row) >> 1;
    m_lines[m_line_number % 3].row = row >= 0 && row < m_standard->height ? static_cast<int>(row) : -1;
}

//===================================================================================
//===================================================================================
// Decides for every sample of a line whether it is 5 MHz higher than it looks, and collects what drawing it
// needs.
//
// One sample is not enough on a weak signal. The lines above and below count too where they have
// the same frequency, and of all ways through the line the best one is taken, with a price for
// jumps of the brightness. When one antenna fades, the time between the two tells nothing any more:
// then the jumps decide, with a hint from the line above and from the last picture. Both hints are
// weak on purpose. With twice the hint of the last picture, fast movements had twice the errors, and
// a stronger one of the line above damages the text of the OSD.
//
// No camera sends anything much darker than black or brighter than white, so each has its price too.
// White of a PAL camera is 4.2 MHz above black and looks like 0.8 MHz below it: this price alone tells
// them apart, also with a single antenna. Without it white letters turned dark in fades. White of an NTSC
// camera is 5 MHz above black and looks exactly like it. A white stripe over the whole width is lost there
// with one antenna at 0 dB, because there is not even a jump.
//
// This takes a good part of the processor time. So the loops are split in a way that leaves only the search itself to be
// done value by value, and all others have numbers of 16 bits.
void AnalogDecoder::decideLine(const Line& above, const Line& line, const Line& below, Drawing& drawing)
{
    constexpr int kFrom = 44;
    constexpr int kTo = 316;
    const float step = (m_standard->last_pixel_us - m_standard->first_pixel_us) * kRate / static_cast<float>(m_standard->width - 1);
    const float scale = 255.0f / (m_depth * m_standard->white);
    const float first_place = m_standard->first_pixel_us * kRate - 0.5f - line.offset + line.early;
    m_drawer.waitFor(m_row_given[static_cast<size_t>(line.row)]);
    const uint8_t* last_row = &m_picture[static_cast<size_t>(line.row * m_standard->width)];

    // The evidence counts up to eight times. The votes are summed up in 1/8, which leaves room for that.
    Votes set;
    set.weight = shareOf(line.certainty * 0.25f);
    set.weight_above = shareOf(above.certainty * 0.125f);
    set.weight_below = shareOf(below.certainty * 0.125f);
    set.hint_above = m_last_row == line.row - 1 ? 512 : 0;
    set.brightest = static_cast<int16_t>(static_cast<int32_t>(0.25f * 1.2f * m_depth * m_standard->white) - Votes::kTurn);
    set.from_pixel = static_cast<int16_t>(std::lrint(64.0f / scale));
    // The pixels of the last picture at the samples.
    std::array<uint8_t, kLineSamples> last_pixels;
    const int32_t pixels_per_sample = static_cast<int32_t>(65536.0f / step);
    int32_t pixel = static_cast<int32_t>(((static_cast<float>(kFrom) - first_place) / step + 0.5f) * 65536.0f);
#if GS_ANALOG_NEON
    static_assert((kTo - kFrom) % 8 == 0);
    neon::pick(last_row, m_standard->width, pixel, pixels_per_sample, &last_pixels[kFrom], kTo - kFrom);
#else
    for (size_t n = kFrom; n < kTo; n++)
    {
        last_pixels[n] = last_row[std::clamp(pixel >> 16, 0, m_standard->width - 1)];
        pixel += pixels_per_sample;
    }
#endif
    // Whether a sample is higher than it looks depends on what the best way to "higher" costs more than the best one to "as
    // it is". From one sample to the next this difference follows the price of the change in between: it cannot get above
    // "from_low", where both ways come from "as it is", nor count as less than "from_high", where both come from "higher".
    // The rest of a step is in "base", also the votes for this sample. The prices are in 1/32768 of 20 MHz.
    std::array<int16_t, kLineSamples> from_low;
    std::array<int16_t, kLineSamples> from_high;
    std::array<int16_t, kLineSamples> base;
#if GS_ANALOG_NEON
    static_assert((kTo - kFrom) % 8 == 0);
    neon::weigh(set, &line.value[kFrom], &above.value[kFrom], &below.value[kFrom], &line.evidence[kFrom], &above.evidence[kFrom], &below.evidence[kFrom],
                &m_last_brightness[kFrom], &last_pixels[kFrom], &from_low[kFrom], &from_high[kFrom], &base[kFrom], kTo - kFrom);
#else
    const int16_t* __restrict values = line.value.data();
    for (size_t n = kFrom; n < kTo; n++)
    {
        const int32_t value = values[n];
        // Neighbours count where the lines have the same frequency.
        const auto neighbour = [n, value](const Line& other) { return std::abs(other.value[n] - value) < Votes::kSame ? other.evidence[n] : 0; };
        const auto hint = [value](int32_t known)
        {
            return std::min<int32_t>(std::abs(value + Votes::kTurn - known), Votes::kFar) - std::min<int32_t>(std::abs(value - known), Votes::kFar);
        };
        int32_t sum = part(line.evidence[n], set.weight);
        sum = limited(sum + part(neighbour(above), set.weight_above));
        sum = limited(sum + part(neighbour(below), set.weight_below));
        sum = limited(sum + part(hint(m_last_brightness[n]), set.hint_above));
        sum = limited(sum + part(hint(part(last_pixels[n] * 128, set.from_pixel)), Votes::kHintBefore));
        sum = limited(8 * sum);
        // The price for what no camera sends rises over half a MHz up to about that of a jump: edges overshoot, and the
        // levels are not exact.
        const auto price = [](int32_t beyond) { return 5 * std::clamp<int32_t>(beyond, 0, Votes::kUnlikely); };
        sum = limited(sum + price(value - set.brightest));
        sum = limited(sum - price(Votes::kDarkest - value));
        // A frequency that is too high as it is cannot be higher still, whatever the votes say.
        sum = value > Votes::kHighest ? 32767 : sum;

        const int32_t change = value - values[n - 1];
        const int32_t stay = std::min<int32_t>(std::abs(change), Votes::kLargestJump);
        const int32_t up = std::min<int32_t>(std::abs(change + Votes::kTurn), Votes::kLargestJump);
        const int32_t down = std::min<int32_t>(std::abs(change - Votes::kTurn), Votes::kLargestJump);
        from_low[n] = static_cast<int16_t>((up - stay) >> 1);
        from_high[n] = static_cast<int16_t>((stay - down) >> 1);
        base[n] = limited(sum + from_high[n]);
    }
#endif
    // The first sample has none before it.
    from_low[kFrom] = Votes::kTurn / 2;
    // Two bits for each sample, four samples in a byte: whether the best way comes from "higher", first the one to "as it
    // is", then the one to "higher".
    constexpr size_t kGroups = (kTo - kFrom) / 4;
    static_assert(kGroups % 2 == 0);
    std::array<uint8_t, kGroups> came;
    int32_t more = 1 << 20;
    for (size_t group = 0; group < kGroups; group++)
    {
        uint32_t bits = 0;
        for (size_t k = 0; k < 4; k++)
        {
            const size_t n = kFrom + 4 * group + k;
            const int32_t low = from_low[n];
            const int32_t high = from_high[n];
            bits |= (static_cast<uint32_t>(more < high) | static_cast<uint32_t>(more < low) << 1) << (2 * k);
            more = std::min(more, low) - std::min(more, high) + base[n];
        }
        came[group] = static_cast<uint8_t>(bits);
    }
    std::array<int16_t, kLineSamples>& brightness = drawing.brightness;
    // A line ends in black, like it begins. Otherwise, where a bright picture ends, black and white look alike to a
    // single antenna, and the hint of the last picture kept a white edge there: in a recording at 8 dB in 23 % of the
    // rows, now in 0.6 %. It is not certain, as the OSD of some cameras writes into this gap.
    constexpr int32_t kBrightEnd = 16384;
    uint32_t state = more + kBrightEnd < 0 ? 1 : 0;
    // Back along the best way, four samples at a time.
    const auto& back = wayBack();
    std::array<uint32_t, kGroups> higher;
    for (size_t group = kGroups; group-- > 0;)
    {
        const uint32_t four = back[state << 8 | came[group]];
        higher[group] = four;
        state = four & 1;
    }
    std::array<uint8_t, kTo - kFrom> marks;
    std::memcpy(marks.data(), higher.data(), marks.size());
#if GS_ANALOG_NEON
    neon::raise(&line.value[kFrom], marks.data(), &brightness[kFrom], kTo - kFrom);
#else
    for (size_t n = 0; n < marks.size(); n++)
    {
        brightness[kFrom + n] = static_cast<int16_t>(line.value[kFrom + n] + ((marks[n] & 128) << 7));
    }
#endif
    // Beside the picture is only black.
    std::copy(line.value.begin(), line.value.begin() + kFrom, brightness.begin());
    std::copy(line.value.begin() + kTo, line.value.end(), brightness.begin() + kTo);
    drawing.has_fine = line.has_fine;
    if (line.has_fine && m_paired)
    {
        finePairs(line, brightness, drawing.fine);
        drawing.fine_noise = m_fine_noise;
    }
    else if (line.has_fine)
    {
        // Where the fine steps do not fit to what was decided, noise has turned one of them round.
#if GS_ANALOG_NEON
        neon::takeFitting(line.fine.data(), brightness.data(), kFineOff, drawing.fine.data(), kLineSamples);
#else
        const int16_t* __restrict decided = brightness.data();
        const int16_t* __restrict fine = line.fine.data();
        int16_t* __restrict out = drawing.fine.data();
        for (int n = 0; n < kLineSamples; n++)
        {
            const int32_t off = ((fine[2 * n] + fine[2 * n + 1]) >> 1) - decided[n];
            const bool fits = off < kFineOff && off > -kFineOff;
            out[2 * n] = fits ? fine[2 * n] : decided[n];
            out[2 * n + 1] = fits ? fine[2 * n + 1] : decided[n];
        }
#endif
        drawing.fine_noise = m_fine_noise;
    }
    else if (!m_held)
    {
        learnFromPicture(line, brightness);
    }
    m_last_brightness = brightness;
    m_last_row = line.row;

    drawing.standard = m_standard;
    drawing.row = line.row;
    drawing.good = line.good;
    drawing.first_place = first_place;
    drawing.step = step;
    drawing.scale = scale;
    drawing.in_colour = m_colour;
    if (m_colour)
    {
        drawing.added = line.added;
        drawing.short_step = line.short_step;
        drawing.offset = line.offset;
        drawing.share_b = line.share_b;
        drawing.carrier = line.carrier;
        drawing.red = line.red;
        drawing.filter = m_filter;
        drawing.gain = carrierGain();
        drawing.carrier_step = m_burst_state.carrier_step;
        drawing.split = m_split;
        drawing.depth = m_depth;
        drawing.burst = m_burst_state.size;
        drawing.swing = m_burst_state.swing;
        drawing.colour_noise = colourNoise();
        drawing.colour = m_stats.colour;
    }
}

//===================================================================================
//===================================================================================
// Draws a line, and after the last one of a field hands the picture over.
void AnalogDecoder::drawLine(Drawing& drawing)
{
    const Standard& standard = *drawing.standard;
    // The last field may still be read there. At the fine rate the rows drawn below are ones before this one, for which this was
    // waited for already.
    m_finisher.waitFor(m_row_read[static_cast<size_t>(drawing.row)]);
    if (drawing.in_colour)
    {
        drawColour(drawing);
    }

    // The levels are in 1/16 of a pixel value.
    constexpr size_t kFrom = 40;
    std::array<int16_t, kLineSamples> levels;
    const int16_t to_level = shareOf(4.0f * 16.0f * drawing.scale);
#if GS_ANALOG_NEON
    static_assert((kLineSamples - kFrom) % 8 == 0);
    neon::scaled(&drawing.brightness[kFrom], to_level, &levels[kFrom], kLineSamples - kFrom);
#else
    for (size_t n = kFrom; n < kLineSamples; n++)
    {
        levels[n] = static_cast<int16_t>(part(drawing.brightness[n], to_level));
    }
#endif
    const int32_t width = standard.width;
    uint8_t* out = &m_picture[static_cast<size_t>(drawing.row * width)];
    const uint32_t places_per_pixel = static_cast<uint32_t>(drawing.step * 65536.0f + 0.5f);
    const uint32_t place = static_cast<uint32_t>(drawing.first_place * 65536.0f + 0.5f);
    drawPixels(levels.data(), place, places_per_pixel, out, width);

    // The shown picture follows the lines. When it was only made after the last one, that took some 4 ms on the
    // Radxa ZERO 3, by which every picture came later.
    constexpr int kRowsAtOnce = 8;
    if (drawing.field != m_drawn_field || drawing.row < m_next_row)
    {
        m_drawn_field = drawing.field;
        m_given_rows = 0;
        m_good_rows = 0;
        m_snow_rows = 0;
        m_next_row = drawing.row;
        m_next_fine_row = drawing.row;
        if (drawing.large && !m_drawn_large)
        {
            enlargeLastField(standard);
        }
        m_drawn_large = drawing.large;
    }
    // At the fine rate the last lines wait for the ones after them.
    int waiting = 0;
    if (drawing.large)
    {
        if (drawing.row != m_next_row)
        {
            // Those before a gap have nothing to wait for.
            drawFineUpTo(m_next_row - 1);
        }
        waiting = drawing.ends_field ? 0 : linesToOpposite(standard.pal);
        keepFine(drawing);
        drawFineUpTo(drawing.row - waiting);
    }
    m_good_rows += drawing.good ? 1 : 0;
    m_snow_rows += drawing.snow ? 1 : 0;
    m_row_snow[static_cast<size_t>(drawing.row)] = drawing.snow;
    m_next_row = drawing.row + 1;
    if (!drawing.ends_field)
    {
        const int ready = drawing.row - 1 - waiting;
        if (ready - m_given_rows >= kRowsAtOnce)
        {
            giveFinishing(drawing, ready);
        }
        return;
    }
    giveFinishing(drawing, standard.height);
}

//===================================================================================
//===================================================================================
// The rows that a gap leaves out show the last field, which was drawn at the normal size only.
void AnalogDecoder::enlargeLastField(const Standard& standard)
{
    const size_t pixels = static_cast<size_t>(standard.width) * static_cast<size_t>(standard.height);
    for (size_t n = 0; n < pixels; n++)
    {
        m_fine_picture[2 * n] = m_picture[n];
        m_fine_picture[2 * n + 1] = m_picture[n];
    }
}

//===================================================================================
//===================================================================================
// Keeps a line of the fine rate, and finds what lies around the frequency of the colour carrier in it. At 10 MS/s nothing else
// looks like that frequency, so the samples themselves show it.
//
// The carrier that drawColour() has found must not be used here. It is known for every fourth fine sample only, and a small
// constant error in it became a pattern of 2.5 and 5 MHz, seen as fine stripes on even areas; with its noise it was as strong as
// the carrier that was left.
void AnalogDecoder::keepFine(const Drawing& drawing)
{
    FineLine& line = m_waiting_lines[static_cast<size_t>(drawing.row) % m_waiting_lines.size()];
    line.plain = !drawing.has_fine;
    line.fine_noise = drawing.fine_noise;
    if (line.plain)
    {
        // The halves of each step, with the slope of the brightness. The colour carrier was taken out of it already.
        const int16_t* __restrict brightness = drawing.brightness.data();
        int16_t* __restrict fine = line.fine.data();
        for (size_t n = 1; n + 1 < kLineSamples; n++)
        {
            const int32_t slope = (brightness[n + 1] - brightness[n - 1]) >> 3;
            fine[2 * n] = static_cast<int16_t>(brightness[n] - slope);
            fine[2 * n + 1] = static_cast<int16_t>(brightness[n] + slope);
        }
        fine[0] = fine[1] = brightness[0];
        fine[kFineSamples - 2] = fine[kFineSamples - 1] = brightness[kLineSamples - 1];
    }
    else
    {
        line.fine = drawing.fine;
    }
    line.standard = drawing.standard;
    line.field = drawing.field;
    line.row = drawing.row;
    line.first_place = drawing.first_place;
    line.step = drawing.step;
    line.scale = drawing.scale;
    // As much as there is colour: without it the frequencies of the carrier are detail.
    line.share = drawing.in_colour && !line.plain ? std::min(drawing.colour, 1.0f) : 0.0f;
    line.comparable = line.share > 0.0f && drawing.good;
    if (line.share <= 0.0f)
    {
        return;
    }
    line.carrier = static_cast<double>(drawing.carrier) - drawing.carrier_step * static_cast<double>(drawing.offset);
    line.carrier_step = drawing.carrier_step;

    // A cosine and a sine at the carrier under a wide bell. Longer ones take less of the detail beside the carrier where the lines
    // cannot be compared, but leave more of the colour at its edges as dots: with 17 samples up to half as much again.
    constexpr size_t kSide = 4;
    std::array<float, kSide + 1> bell;
    std::array<float, kSide + 1> cosine;
    std::array<float, kSide + 1> sine;
    float bell_sum = 0;
    float cosine_sum = 0;
    for (size_t k = 0; k <= kSide; k++)
    {
        const float sides = k == 0 ? 1.0f : 2.0f;
        const std::complex<float> wave(unitVector(0.5 * drawing.carrier_step * static_cast<double>(k)));
        bell[k] = 0.5f + 0.5f * std::cos(3.14159265f * static_cast<float>(k) / static_cast<float>(kSide + 1));
        cosine[k] = wave.real();
        sine[k] = wave.imag();
        bell_sum += sides * bell[k];
        cosine_sum += sides * bell[k] * cosine[k];
    }
    // The cosine less some of the bell, so that even areas give nothing.
    std::array<float, kSide + 2> even = {};
    float even_gain = 0;
    float odd_gain = 0;
    for (size_t k = 0; k <= kSide; k++)
    {
        const float sides = k == 0 ? 1.0f : 2.0f;
        even[k] = bell[k] * (cosine[k] - cosine_sum / bell_sum);
        even_gain += sides * even[k] * cosine[k];
        odd_gain += sides * bell[k] * sine[k] * sine[k];
    }
    // The noise of the phases is even, and the brightness is made of their differences: so a filter lets as much of it through
    // as the squares of the differences of its weights. Those of the finest detail, -1/4, 1/2 and -1/4, give 1.25.
    float squares = 0;
    for (size_t k = 0; k <= kSide; k++)
    {
        const float difference = (even[k] - even[k + 1]) / even_gain;
        squares += 2.0f * difference * difference;
    }
    line.carrier_noise = 2.0f * line.fine_noise * squares / 1.25f;

    // The weights are for the mean of the two samples at the same distance, or half of their difference. The one of the sample
    // itself is what makes their sum exactly nothing.
    std::array<int16_t, kSide + 1> even_weights;
    std::array<int16_t, kSide + 1> odd_weights = {};
    int32_t others = 0;
    for (size_t k = 1; k <= kSide; k++)
    {
        even_weights[k] = shareOf(2.0f * even[k] / even_gain);
        odd_weights[k] = shareOf(2.0f * bell[k] * sine[k] / odd_gain);
        others += even_weights[k];
    }
    even_weights[0] = limited(-others);
    const int16_t* __restrict here = &line.fine[FineLine::kFrom];
    int16_t* __restrict re = &line.re[FineLine::kFrom];
    int16_t* __restrict im = &line.im[FineLine::kFrom];
    static_assert(FineLine::kFrom + FineLine::kCount + kSide <= kFineSamples);
#if GS_ANALOG_NEON
    static_assert(FineLine::kCount % 8 == 0);
    neon::filterBoth(here, even_weights, odd_weights, re, im, FineLine::kCount);
#else
    for (size_t n = 0; n < FineLine::kCount; n++)
    {
        const int16_t* middle = here + n;
        int32_t of_even = part(middle[0], even_weights[0]);
        int32_t of_odd = 0;
        for (size_t k = 1; k <= kSide; k++)
        {
            const int32_t before = middle[-static_cast<ptrdiff_t>(k)];
            const int32_t after = middle[k];
            of_even = limited(of_even + part((before + after) >> 1, even_weights[k]));
            of_odd = limited(of_odd + part((before - after) >> 1, odd_weights[k]));
        }
        re[n] = static_cast<int16_t>(of_even);
        im[n] = static_cast<int16_t>(of_odd);
    }
#endif
}

//===================================================================================
//===================================================================================
// Draws the lines of the fine rate that wait, up to a row.
void AnalogDecoder::drawFineUpTo(int row)
{
    for (; m_next_fine_row <= row; m_next_fine_row++)
    {
        FineLine& line = m_waiting_lines[static_cast<size_t>(m_next_fine_row) % m_waiting_lines.size()];
        // A gap may have left the row out.
        if (line.row == m_next_fine_row && line.field == m_drawn_field)
        {
            separateFine(line);
            drawFine(line);
        }
    }
}

//===================================================================================
//===================================================================================
// Takes the colour out of the brightness of the fine rate. Fine detail has the same frequencies as the colour carrier, but the
// carrier is opposite in the line above and below, or in PAL in the second ones, and detail is mostly the same there.
//
// With z what lies around the carrier here, w the same at this place of the other line, and u the turn of the carrier from here
// to there, z = b + c and w = b + u c, where b is brightness and c is colour. So b = (w - u z) / (1 - u). Each of the two lines
// gives its own b. Where the picture changes from line to line both are wrong, but in different ways: their mean is only used as
// far as they agree, and the rest counts as colour. So at worst this is a filter around the carrier, which leaves nothing of
// detail of 3.5 MHz in NTSC.
//
// How far they agree changes slowly along the line, so it is computed for every second sample only. With all of them the pictures
// were no better.
void AnalogDecoder::separateFine(FineLine& line) const
{
    if (line.share <= 0.0f)
    {
        return;
    }
    // What b is made of, for one of the two lines: the values of that line, and the factors for z and for w.
    struct Other
    {
        const int16_t* re;
        const int16_t* im;
        std::array<int16_t, 2> own;
        std::array<int16_t, 2> there;
    };
    std::array<Other, 2> others;
    // The largest way between the same place in two lines, in fine samples. At both ends of the line as many values are missing.
    constexpr int kReach = 3;
    const auto fits = [this, &line](int row, Other& other)
    {
        if (row < 0)
        {
            return false;
        }
        const FineLine& there = m_waiting_lines[static_cast<size_t>(row) % m_waiting_lines.size()];
        if (there.row != row || there.field != line.field || !there.comparable)
        {
            return false;
        }
        const float way = 2.0f * (there.first_place - line.first_place);
        const std::complex<double> turn = unitVector(there.carrier - line.carrier);
        const std::complex<double> room = 1.0 - turn;
        // With less than a quarter of a turn between them the lines say little.
        if (std::fabs(way) >= static_cast<float>(kReach) || std::norm(room) < 2.0)
        {
            return false;
        }
        // The nearest value there does, turned by what is left of the way. Seen from the line above and from the one below that lies
        // on opposite sides, so what is wrong with it cancels.
        const float whole = std::floor(way + 0.5f);
        const std::complex<double> inverse = std::conj(room) / std::norm(room);
        const auto shares = [](const std::complex<double>& of) { return std::array<int16_t, 2>{shareOf(static_cast<float>(of.real())), shareOf(static_cast<float>(of.imag()))}; };
        const size_t place = static_cast<size_t>(static_cast<int>(FineLine::kFrom) + static_cast<int>(whole));
        other.re = &there.re[place];
        other.im = &there.im[place];
        other.own = shares(-times(turn, inverse));
        other.there = shares(times(inverse, unitVector(0.5 * line.carrier_step * static_cast<double>(way - whole))));
        return true;
    };
    const int distance = linesToOpposite(line.standard->pal);
    const bool compared = line.comparable && fits(line.row - distance, others[0]) && fits(line.row + distance, others[1]);

    // The mean of both b has 3/8 of the noise of z. Counted twice, noise alone hardly passes for detail.
    const float noise = 2.0f * 0.375f * line.carrier_noise;
    const int16_t share = shareOf(line.share);
    const int16_t* __restrict re = &line.re[FineLine::kFrom];
    const int16_t* __restrict im = &line.im[FineLine::kFrom];
    int16_t* __restrict fine = &line.fine[FineLine::kFrom];
    static_assert(FineLine::kCount % 16 == 0 && FineLine::kFrom >= kReach && FineLine::kFrom + FineLine::kCount + kReach <= kFineSamples);
#if GS_ANALOG_NEON
    if (compared)
    {
        neon::takeColour(re, im, others, noise, share, fine, FineLine::kCount);
    }
    else
    {
        neon::takeShare(re, share, fine, FineLine::kCount);
    }
#else
    // The real or the imaginary part of b from one line.
    const auto bright = [re, im](const Other& other, size_t n, bool real)
    {
        const auto product = [real](int32_t x, int32_t y, const std::array<int16_t, 2>& by)
        {
            return real ? limited(part(x, by[0]) - part(y, by[1])) : limited(part(x, by[1]) + part(y, by[0]));
        };
        return limited(product(re[n], im[n], other.own) + product(other.re[n], other.im[n], other.there));
    };
    for (size_t n = 0; n < FineLine::kCount; n += 2)
    {
        std::array<int32_t, 2> colour = {re[n], re[n + 1]};
        if (compared)
        {
            const std::array<int32_t, 2> x = {bright(others[0], n, true), bright(others[1], n, true)};
            const std::array<int32_t, 2> y = {bright(others[0], n, false), bright(others[1], n, false)};
            const auto square = [](int32_t a, int32_t b) { return static_cast<float>(static_cast<uint32_t>(a * a) + static_cast<uint32_t>(b * b)); };
            const float differ = square((x[0] - x[1]) >> 1, (y[0] - y[1]) >> 1);
            const int32_t mean = (x[0] + x[1]) >> 1;
            const float doubt = (differ + noise) / (square(mean, (y[0] + y[1]) >> 1) + 1.0f);
            const int32_t sure = shareOf(1.0f - std::min(doubt, 1.0f));
            colour[0] = limited(colour[0] - part(mean, sure));
            colour[1] = limited(colour[1] - part((bright(others[0], n + 1, true) + bright(others[1], n + 1, true)) >> 1, sure));
        }
        fine[n] = limited(fine[n] - part(colour[0], share));
        fine[n + 1] = limited(fine[n + 1] - part(colour[1], share));
    }
#endif
}

//===================================================================================
//===================================================================================
// Draws the row with twice as many pixels. The noise of a frequency modulated signal grows with the frequency, so the finest
// detail has most of it. It is shown where it stands out from its noise, that is at edges and letters, and otherwise only as
// much of it as the picture of the normal rate has: with all of it even parts of a picture got grainy, without any gain.
void AnalogDecoder::drawFine(const FineLine& line)
{
    constexpr size_t kFrom = 88;
    constexpr size_t kReachOfMean = 2;
    // The last ones are black, and need no detail.
    constexpr size_t kCount = kFineSamples - 8 - kFrom;
    // What is left out of the detail, as a share of twice as much, is "least" and "noise" through the sum of the five squares
    // and 5, but not more than "most". The levels are in 1/16 of a pixel value; the curve through four of them needs their
    // differences to fit into 16 bits.
    struct Shown
    {
        float least;
        float noise;
        float most;
        int16_t to_level;
        int16_t largest;
    };
    const Standard& standard = *line.standard;
    const int16_t* __restrict fine = line.fine.data();
    const float noise = kDetailNoise * std::max(line.fine_noise, 1.0f);
    const int16_t to_level = shareOf(4.0f * 16.0f * line.scale);
    const Shown set = line.plain ? Shown{0.0f, 0.0f, 0.0f, to_level, 16000}
                                 : Shown{0.5f * (1.0f - kMostDetail), 0.5f * kMostDetail * 5.0f * noise, 0.5f * (1.0f - kLeastDetail), to_level, 16000};
    std::array<int16_t, kFineSamples> levels;
    std::array<int16_t, kFineSamples> twice;
    std::array<int32_t, kFineSamples> squares;
    constexpr size_t kFromDetail = kFrom - kReachOfMean;
#if GS_ANALOG_NEON
    static_assert(kCount % 8 == 0 && kFromDetail + kCount + 8 < kFineSamples);
    neon::detailOf(&fine[kFromDetail], &twice[kFromDetail], &squares[kFromDetail], kCount + 8);
    neon::levelsOf(set, &fine[kFrom], &twice[kFrom], &squares[kFrom], &levels[kFrom], kCount);
#else
    for (size_t n = kFromDetail; n < kFrom + kCount + kReachOfMean; n++)
    {
        const int32_t detail = limited(fine[n] - ((fine[n - 1] + fine[n + 1]) >> 1));
        twice[n] = static_cast<int16_t>(detail);
        // Five of them fit into 32 bits.
        squares[n] = (detail * detail) >> 2;
    }
    for (size_t n = kFrom; n < kFrom + kCount; n++)
    {
        const float strength = static_cast<float>(squares[n - 2] + squares[n - 1] + squares[n] + squares[n + 1] + squares[n + 2]);
        const int32_t less = shareOf(std::min(set.least + set.noise / (strength + 5.0f), set.most));
        const int32_t value = limited(fine[n] - part(twice[n], less));
        levels[n] = static_cast<int16_t>(std::clamp<int32_t>(part(value, set.to_level), -set.largest, set.largest));
    }
#endif
    for (size_t n = kFrom + kCount; n < kFineSamples; n++)
    {
        levels[n] = static_cast<int16_t>(std::clamp<int32_t>(part(fine[n], set.to_level), -set.largest, set.largest));
    }

    // Two pixels lie in the place of one of the others.
    const int32_t width = 2 * standard.width;
    uint8_t* out = &m_fine_picture[static_cast<size_t>(line.row * width)];
    const uint32_t places_per_pixel = static_cast<uint32_t>(line.step * 65536.0f + 0.5f);
    const uint32_t place = static_cast<uint32_t>((2.0f * line.first_place - 0.5f * line.step + 0.5f) * 65536.0f + 0.5f);
    drawPixels(levels.data(), place, places_per_pixel, out, width);
}

//===================================================================================
//===================================================================================
// Describes the shown picture, without what is known only at its end.
AnalogDecoder::Field AnalogDecoder::shownField(const Finishing& rows) const
{
    const Standard& standard = *rows.standard;
    Field field;
    field.pixels = m_shown.data();
    field.width = rows.large ? 2 * standard.width : standard.width;
    field.height = rows.large ? 2 * standard.height : standard.height;
    field.lines = standard.height;
    field.colour_width = standard.width / 2;
    field.pal = standard.pal;
    field.second = rows.second;
    if (rows.in_colour && rows.mean.colour > 0.0f)
    {
        field.colour_u = m_colour_u.data();
        field.colour_v = m_colour_v.data();
    }
    return field;
}

//===================================================================================
//===================================================================================
// Describes the rows that can be finished now, also those that a gap left out: they show the last field.
void AnalogDecoder::giveFinishing(const Drawing& drawing, int to)
{
    const uint64_t given = m_finisher.given();
    if (given >= m_finishings.size())
    {
        m_finisher.waitFor(given + 1 - m_finishings.size());
    }
    Finishing& rows = m_finishings[given % m_finishings.size()];
    rows.standard = drawing.standard;
    rows.large = drawing.large;
    rows.from = m_given_rows;
    rows.to = to;
    rows.second = drawing.second;
    rows.in_colour = drawing.in_colour;
    rows.mean = drawing.mean;
    rows.ends_field = drawing.ends_field;
    if (drawing.ends_field)
    {
        rows.number = drawing.number;
        rows.sample = drawing.sample;
        rows.good_lines = static_cast<float>(m_good_rows) / static_cast<float>(drawing.standard->height);
        rows.snow = 2 * m_snow_rows > drawing.standard->height;
    }
    m_given_rows = to;
    if (!m_finisher.runs())
    {
        finishRows(rows);
        return;
    }
    // finishColour() reads two rows more on both sides.
    for (int row = std::max(rows.from - 2, 0); row < std::min(to + 2, drawing.standard->height); row++)
    {
        m_row_read[static_cast<size_t>(row)] = given + 1;
    }
    m_finisher.give(true);
}

//===================================================================================
//===================================================================================
// Goes on with the shown picture, and passes it on after its last row.
void AnalogDecoder::finishRows(const Finishing& rows)
{
    const Standard& standard = *rows.standard;
    steadyPicture(standard, rows.large, rows.second, rows.from, rows.to);
    if (rows.in_colour)
    {
        finishColour(standard, rows.second, rows.mean, rows.from, rows.to);
    }
    Field field = shownField(rows);
    if (m_on_rows)
    {
        // Two rows of the fine picture lie around each line, and drawField() needs the two lines after them.
        const auto shown_rows = [&rows, &standard](int lines) { return !rows.large ? lines : lines == standard.height ? 2 * lines : std::max(2 * lines - 4, 0); };
        m_on_rows(field, shown_rows(rows.from), shown_rows(rows.to));
    }
    if (rows.ends_field)
    {
        field.number = rows.number;
        field.sample = rows.sample;
        field.good_lines = rows.good_lines;
        field.snow = rows.snow;
        m_on_field(field);
    }
}

//===================================================================================
//===================================================================================
// Makes the filter that passes the colour carrier and stops the brightness, for the present time
// between the antennas.
//
// A phase has a weight for each sample of both antennas around the middle. The weights are the best
// ones in the sense of least squares for a list of frequencies: one at the carrier, falling off to
// both sides, and none at all others, above all at the low ones, where the brightness is strong. The
// noise of each antenna counts like a further frequency: while one of them is in a fade the filter leans
// on the other, as far as it can without letting the brightness through, which would be seen as coloured
// edges. The sum of the weights of each antenna has to be zero, because the phase itself has no meaning.
//
// Echoes change the carrier of each antenna, in its strength and its phase. With the time between the antennas the carrier
// is only an eighth of a turn away from brightness that looks like it, so the weights are large and of opposite sign, and a
// small difference in the carrier makes a large one in the colour. So the filter looks for the carrier as the antennas
// really receive it. In a recording of a still scene with two antennas (RTL8812EU, PAL) the colour was up to twice as
// strong as with one, or nearly gone, with coloured edges; the bursts of the two were 0.5 to 0.8 of each other.
void AnalogDecoder::designColourFilter()
{
    using Complex = std::complex<double>;
    constexpr int kUnknowns = 2 * kTaps - 1;
    constexpr int kFrequencies = 110;
    constexpr double kTurn = 6.283185307179586;
    constexpr double kNoise = 2000.0;                 // for a radian squared
    constexpr double kZeroSum = 1e6;
    constexpr double kWidth = 0.4;                    // MHz
    const double carrier = m_standard->carrier_turns / m_standard->period * static_cast<double>(kRate);
    const double later = 0.5 * (1.0 - static_cast<double>(m_split));
    // What is wanted counts for each antenna by the carrier it receives, one for the stronger one.
    const std::complex<float> ratio = carrierRatio();
    const double strongest = std::max(static_cast<double>(std::abs(ratio)), 1.0);
    const double of_a = 1.0 / strongest;
    const Complex of_b = std::conj(Complex(ratio)) / strongest;

    // Times in samples: antenna A from -kReach to kReach, then B, of which the last is outside.
    std::array<double, kUnknowns> time;
    for (int n = 0; n < kUnknowns; n++)
    {
        time[static_cast<size_t>(n)] = n < kTaps ? n - kReach : n - kTaps - kReach + later;
    }
    // For each frequency f and -f count the same. So the sums of the waves are real, and depend only on the time between
    // two samples: of the same antenna, or from A to B, where the first is that of -(kTaps - 1) samples.
    std::array<double, kTaps> same = {};
    std::array<double, 2 * kTaps - 1> across = {};
    // The equations: the last two columns are the real and the imaginary part of what is wanted.
    std::array<std::array<double, kUnknowns + 2>, kUnknowns> matrix = {};
    for (int k = 0; k < kFrequencies; k++)
    {
        const double mhz = -5.5 + 11.0 * (k + 0.5) / kFrequencies;
        const double wanted = std::exp(-(mhz - carrier) * (mhz - carrier) / (kWidth * kWidth));
        double weight = 1.0;
        if (std::fabs(mhz) < 3.0)
        {
            // The phase of a frequency modulated signal falls with the frequency.
            weight = 3.0 / std::max(std::fabs(mhz), 0.15);
        }
        else if (std::fabs(std::fabs(mhz) - carrier) > 0.9)
        {
            weight = 0.2;
        }
        weight *= weight;
        const double angle = kTurn * mhz / static_cast<double>(kRate);
        const Complex sample = std::polar(1.0, angle);
        const Complex to_b = std::polar(1.0, angle * later);
        Complex wave = weight;
        for (size_t n = 0; n < kTaps; n++)
        {
            same[n] += wave.real();
            // This many samples later and earlier.
            across[kTaps - 1 + n] += times(wave, to_b).real();
            if (n > 0)
            {
                across[kTaps - 1 - n] += times(std::conj(wave), to_b).real();
            }
            wave = times(wave, sample);
        }
        // Far from the carrier nothing is wanted.
        if (wanted > 1e-9)
        {
            Complex turned = std::polar(weight * wanted, angle * kReach);
            for (size_t n = 0; n < kTaps; n++)
            {
                const Complex b = times(times(turned, std::conj(to_b)), of_b);
                matrix[n][kUnknowns] += of_a * turned.real();
                matrix[n][kUnknowns + 1] += of_a * turned.imag();
                if (n + kTaps < kUnknowns)
                {
                    matrix[n + kTaps][kUnknowns] += b.real();
                    matrix[n + kTaps][kUnknowns + 1] += b.imag();
                }
                turned = times(turned, std::conj(sample));
            }
        }
    }
    for (size_t row = 0; row < kUnknowns; row++)
    {
        const size_t antenna = row < kTaps ? 0 : 1;
        for (size_t column = 0; column < kUnknowns; column++)
        {
            const size_t of_row = row % kTaps;
            const size_t of_column = column % kTaps;
            if ((column < kTaps) == (row < kTaps))
            {
                matrix[row][column] = kZeroSum + same[of_row < of_column ? of_column - of_row : of_row - of_column];
            }
            else
            {
                matrix[row][column] = antenna == 0 ? across[kTaps - 1 + of_column - of_row] : across[kTaps - 1 + of_row - of_column];
            }
        }
        matrix[row][row] += kNoise * static_cast<double>(std::max(m_burst_state.phase_noise[antenna], kLeastPhaseNoise));
    }
    // The matrix is positive definite, so the elimination needs no exchange of rows.
    for (size_t pivot = 0; pivot < kUnknowns; pivot++)
    {
        const double inverse = 1.0 / matrix[pivot][pivot];
        for (size_t row = pivot + 1; row < kUnknowns; row++)
        {
            const double factor = matrix[row][pivot] * inverse;
            for (size_t column = pivot; column < kUnknowns + 2; column++)
            {
                matrix[row][column] -= factor * matrix[pivot][column];
            }
        }
    }
    std::array<Complex, 2 * kTaps> weights = {};
    for (size_t row = kUnknowns; row-- > 0;)
    {
        Complex rest(matrix[row][kUnknowns], matrix[row][kUnknowns + 1]);
        for (size_t column = row + 1; column < kUnknowns; column++)
        {
            rest -= matrix[row][column] * weights[column];
        }
        weights[row] = rest / matrix[row][row];
    }

    std::array<Complex, 2> gain = {};
    for (size_t n = 0; n < kUnknowns; n++)
    {
        gain[n < kTaps ? 0 : 1] += weights[n] * std::polar(1.0, kTurn * carrier / static_cast<double>(kRate) * time[n]);
    }
    m_filter.gain = {std::complex<float>(gain[0]), std::complex<float>(gain[1])};
    m_filter.ratio = ratio;
    m_filter.energy = {};
    for (size_t n = 0; n < kUnknowns; n++)
    {
        m_filter.energy[n < kTaps ? 0 : 1] += static_cast<float>(std::norm(weights[n]));
    }

    // From weights of phases to weights of phase steps, which are small numbers. A phase after the
    // middle is the sum of the steps up to it, and that of antenna B the one of the next A less the
    // short step.
    for (int k = -kReach; k <= kReach; k++)
    {
        Complex sum = 0;
        for (int other = -kReach; other <= kReach; other++)
        {
            const Complex a = weights[static_cast<size_t>(other + kReach)];
            const Complex b = weights[static_cast<size_t>(other + kReach + kTaps)];
            if (k >= 0)
            {
                sum += (other > k ? a : 0.0) + (other >= k ? b : 0.0);
            }
            else
            {
                sum -= (other <= k ? a : 0.0) + (other < k ? b : 0.0);
            }
        }
        const size_t tap = static_cast<size_t>(k + kReach);
        const Complex b = weights[tap + kTaps];
        m_filter.step_re[tap] = static_cast<float>(sum.real());
        m_filter.step_im[tap] = static_cast<float>(sum.imag());
        m_filter.short_re[tap] = static_cast<float>(-b.real());
        m_filter.short_im[tap] = static_cast<float>(-b.imag());
    }
    m_filter.split = m_split;
    m_filter.noise = m_burst_state.phase_noise;
}

//===================================================================================
//===================================================================================
// Makes the filter for the burst. It lies on black, so unlike in the picture there is no brightness that
// has to be kept out: the best fit of a wave beside a constant and a slope uses all of the signal. With
// one antenna in a fade the burst is thirty times stronger against the noise than behind the filter of the
// picture, which needs both antennas.
void AnalogDecoder::designBurstFilter()
{
    m_burst_filter = {};
    std::array<std::array<double, kBurstLength>, 2> wave;
    for (int part = 0; part < 2; part++)
    {
        std::array<double, kBurstLength>& here = wave[static_cast<size_t>(part)];
        double mean = 0;
        double slope = 0;
        double squares = 0;
        for (int n = 0; n < kBurstLength; n++)
        {
            const double angle = 6.283185307179586 * m_burst_state.carrier_step * (kBurstFrom + n);
            const double place = n - (kBurstLength - 1) / 2;
            here[static_cast<size_t>(n)] = part == 0 ? std::cos(angle) : std::sin(angle);
            mean += here[static_cast<size_t>(n)] / kBurstLength;
            slope += here[static_cast<size_t>(n)] * place;
            squares += place * place;
        }
        for (int n = 0; n < kBurstLength; n++)
        {
            here[static_cast<size_t>(n)] -= mean + slope / squares * (n - (kBurstLength - 1) / 2);
        }
    }
    const auto product = [&wave](size_t a, size_t b)
    {
        double sum = 0;
        for (size_t n = 0; n < kBurstLength; n++)
        {
            sum += wave[a][n] * wave[b][n];
        }
        return sum;
    };
    const double cc = product(0, 0);
    const double cs = product(0, 1);
    const double ss = product(1, 1);
    const double determinant = cc * ss - cs * cs;
    for (size_t n = 0; n < kBurstLength; n++)
    {
        m_burst_filter.re[n] = static_cast<float>((ss * wave[0][n] - cs * wave[1][n]) / determinant);
        m_burst_filter.im[n] = static_cast<float>((cs * wave[0][n] - cc * wave[1][n]) / determinant);
        m_burst_filter.energy += m_burst_filter.re[n] * m_burst_filter.re[n] + m_burst_filter.im[n] * m_burst_filter.im[n];
    }
}

//===================================================================================
//===================================================================================
// Turns the carrier so that the burst of every line lies at 180 degrees, where it is by definition,
// and measures how strong it is. In PAL it lies 45 degrees to one side and to the other by turns,
// which shows the lines whose red part is turned round.
void AnalogDecoder::trackBurst(int first, const Line& line)
{
    const int32_t black = static_cast<int32_t>(std::lrint(m_black));
    // The antennas count by their noise, like in the picture.
    const auto fit = [this, black](const int16_t* phase)
    {
        std::array<float, 2> sum = {};
        int32_t total = 0;
        for (int n = 1; n < kBurstLength; n++)
        {
            total += wrap(phase[kBurstFrom + n] - phase[kBurstFrom + n - 1] - black);
            sum[0] += m_burst_filter.re[static_cast<size_t>(n)] * static_cast<float>(total);
            sum[1] += m_burst_filter.im[static_cast<size_t>(n)] * static_cast<float>(total);
        }
        return std::complex<float>(sum[0], sum[1]);
    };
    // The sample of antenna B before one of antenna A is almost at the same time, the one after it is 175 ns later: with
    // those the end of the burst was in the window of B only, which then seemed to receive less of it, down to 0.7 times.
    const float earlier = 0.5f * (1.0f + m_split);
    const std::complex<float> a = fit(m_phase_a.data() + first);
    const std::complex<float> b = times(fit(m_phase_b.data() + first - 1), std::complex<float>(unitVector(m_burst_state.carrier_step * static_cast<double>(earlier))));
    // Half of the carrier, the part that turns forwards, like in the picture.
    const std::complex<float> back(unitVector(-static_cast<double>(line.carrier)));
    const std::complex<float> burst = times(-0.5f * ((1.0f - line.share_b) * a + line.share_b * b), back);
    const float re = burst.real();
    float im = burst.imag();
    // Fast at first, then over about 20 lines for the phase and a field for the size.
    m_burst_state.lines = std::min(m_burst_state.lines + 1, kCounted);
    if (m_burst_state.lines == 1)
    {
        m_burst_state.re = std::hypot(re, im);
        m_burst_state.im = 0;
        m_burst_state.swing = 0;
        m_burst_state.of = {};
        m_burst_state.size = m_burst_state.re;
        m_burst_state.noise = m_burst_state.re * m_burst_state.re;
        m_burst_state.carrier += static_cast<double>(std::atan2(im, re)) / 6.283185307179586;
        return;
    }
    const float gain = std::max(0.05f, 1.0f / static_cast<float>(m_burst_state.lines));
    const float size = std::max(m_burst_state.re, 1.0f);
    const float slow = std::max(kBurstWeight, 1.0f / static_cast<float>(m_burst_state.lines));
    if (m_standard->pal)
    {
        m_burst_state.swing += slow * (im * line.red - m_burst_state.swing);
        im -= m_burst_state.swing * line.red;
    }
    const float turns = std::clamp(im / size, -1.0f, 1.0f) * 0.1591549f;
    m_burst_state.carrier += static_cast<double>(gain * turns);
    m_burst_state.carrier_step += static_cast<double>(0.25f * gain * gain * turns) / m_period;
    m_burst_state.re += slow * (re - m_burst_state.re);
    m_burst_state.im += slow * (im - m_burst_state.im);
    const float off_re = re - m_burst_state.re;
    const float off_im = im - m_burst_state.im;
    m_burst_state.noise += slow * (off_re * off_re + off_im * off_im - m_burst_state.noise);
    m_burst_state.size = std::sqrt(m_burst_state.re * m_burst_state.re + m_burst_state.swing * m_burst_state.swing);
    // What each antenna receives of it, turned back by the angle that the burst has in this line.
    const std::complex<float> angle = std::complex<float>(m_burst_state.re, -m_burst_state.swing * line.red) / std::max(m_burst_state.size, 1.0f);
    m_burst_state.of[0] += slow * (times(times(-0.5f * a, back), angle) - m_burst_state.of[0]);
    m_burst_state.of[1] += slow * (times(times(-0.5f * b, back), angle) - m_burst_state.of[1]);
    // Of two values that count by the noise of the other, the noise is the product through the sum.
    const float phase_noise = 0.5f * std::min(line.noise, kMostNoise) * line.share_b * (1.0f - line.share_b) * 65536.0f * 65536.0f;
    m_burst_state.expected += slow * (0.25f * m_burst_filter.energy * phase_noise - m_burst_state.expected);
}

//===================================================================================
//===================================================================================
// With hardly any burst in one antenna the ratio is only noise. The carrier then counts as equal.
std::complex<float> AnalogDecoder::carrierRatio() const
{
    const float a = std::norm(m_burst_state.of[0]);
    const float b = std::norm(m_burst_state.of[1]);
    if (m_burst_state.lines <= kBurstKnown || a < 0.0025f * b || b < 0.0025f * a || a == 0.0f)
    {
        return 1.0f;
    }
    return times(m_burst_state.of[1], std::conj(m_burst_state.of[0])) / a;
}

//===================================================================================
//===================================================================================
// The burst is the mean of both antennas, weighted by their noise, but the filter weighs them in its own way. So
// the colour has to be compared to what the filter leaves of the bursts of the two.
std::complex<float> AnalogDecoder::carrierGain() const
{
    const std::complex<float> alike = m_filter.gain[0] + m_filter.gain[1];
    if (m_burst_state.lines <= kBurstKnown)
    {
        return alike;
    }
    const std::complex<float> gain = (times(m_filter.gain[0], m_burst_state.of[0]) + times(m_filter.gain[1], m_burst_state.of[1])) / std::max(m_burst_state.size, 1.0f);
    // When next to nothing is left, the colour would be all noise.
    return std::norm(gain) > 0.01f * std::norm(alike) ? gain : alike;
}

//===================================================================================
//===================================================================================
// Decodes the colour of a line and takes the carrier out of its brightness, where it would be seen
// as dots.
void AnalogDecoder::drawColour(Drawing& drawing)
{
    const Standard& standard = *drawing.standard;
    const ColourFilter& filter = drawing.filter;
    const float gain = std::abs(drawing.gain);
    std::array<int16_t, kLineSamples>& brightness = drawing.brightness;
    // What echoes add between the antennas depends on the brightness, so the filter takes a part of it for colour. The curve
    // of learnFromPicture() must not be used against that: after somebody has walked by it can stay wrong for half a
    // minute. The brightness does not suffer, but the colour got bright fringes at all edges.
    // Even and odd samples apart, so that neighbouring places are neighbours in memory.
    constexpr size_t kFrom = kColourFrom - kReach;
    constexpr size_t kHalf = kColourPlaces + kReach + 1;
    std::array<std::array<int16_t, kHalf>, 2> steps;
    std::array<std::array<int16_t, kHalf>, 2> short_steps;
    size_t first = 0;
#if GS_ANALOG_NEON
    static_assert(kColourPlaces % 8 == 0 && kFrom + 2 * kColourPlaces <= kLineSamples);
    first = kColourPlaces;
    neon::colourSteps(&brightness[kFrom], &drawing.added[kFrom], &drawing.short_step[kFrom], {steps[0].data(), steps[1].data()},
                      {short_steps[0].data(), short_steps[1].data()}, first);
#endif
    for (size_t n = first; n < kHalf; n++)
    {
        for (size_t odd = 0; odd < 2; odd++)
        {
            // Beyond the end the last sample goes on.
            const size_t from = std::min(kFrom + 2 * n + odd, static_cast<size_t>(kLineSamples - 1));
            steps[odd][n] = limited(brightness[from] - (drawing.added[from] >> 2));
            short_steps[odd][n] = drawing.short_step[from];
        }
    }
    // The filter of both, in phase units; the steps are given in four of them. The weights are small: less than 0.05 for the
    // steps and 0.4 for the short ones. The strongest colour gives a tenth of what 16 bits can hold. The rest is for noise:
    // with half the unit, noise alone went beyond the end now and then, and came out with the wrong sign.
    std::array<std::array<int16_t, 4>, kTaps> weights;
    for (size_t k = 0; k < kTaps; k++)
    {
        weights[k] = {shareOf(4.0f * filter.step_re[k]), shareOf(4.0f * filter.step_im[k]), shareOf(filter.short_re[k]), shareOf(filter.short_im[k])};
    }
    std::array<int16_t, kColourPlaces + 1> re;
    std::array<int16_t, kColourPlaces + 1> im;
#if GS_ANALOG_NEON
    neon::filter<kColourPlaces>(weights, {steps[0].data(), steps[1].data()}, {short_steps[0].data(), short_steps[1].data()}, re.data(), im.data());
#else
    for (size_t n = 0; n < kColourPlaces; n++)
    {
        int32_t sum_re = 0;
        int32_t sum_im = 0;
        for (size_t k = 0; k < kTaps; k++)
        {
            const int32_t step = steps[k & 1][n + k / 2];
            const int32_t short_step = short_steps[k & 1][n + k / 2];
            sum_re += part(step, weights[k][0]) + part(short_step, weights[k][2]);
            sum_im += part(step, weights[k][1]) + part(short_step, weights[k][3]);
        }
        re[n] = static_cast<int16_t>(sum_re);
        im[n] = static_cast<int16_t>(sum_im);
    }
#endif
    re[kColourPlaces] = re[kColourPlaces - 1];
    im[kColourPlaces] = im[kColourPlaces - 1];

    const std::complex<double> sample_turn = unitVector(drawing.carrier_step);
    if (drawing.colour > 0.0f)
    {
        // The filter gives half of the carrier in the phase, the part that turns forwards. The step
        // of a sample is the difference of two phases. The places between are the mean of those
        // beside them, turned by one sample each.
        // A weak carrier gives no visible dots, but the noise found with it would be: so only as much
        // is taken out as the carrier is above the noise.
        const float picture_snr = gain * gain * drawing.burst * drawing.burst / std::max(drawing.colour_noise, 1.0f);
        // The brightness is given in four units of the phases.
        const std::complex<float> size = 0.25f * 2.0f * picture_snr / (picture_snr + 10.0f) / drawing.gain;
        // The steps of antenna B see it a little earlier.
        const std::complex<float> back(unitVector(-0.5 * drawing.carrier_step * static_cast<double>(1.0f + drawing.split)));
        const std::complex<float> z(sample_turn);
        const std::complex<float> mix = times(size, (1.0f - drawing.share_b) + drawing.share_b * back);
        const auto shares = [](const std::complex<float>& of) { return std::array<int16_t, 2>{shareOf(of.real()), shareOf(of.imag())}; };
        const std::array<int16_t, 2> even = shares(times(mix, z - 1.0f));
        const std::array<int16_t, 2> next = shares(0.5f * times(mix, 1.0f - std::conj(z)));
        const std::array<int16_t, 2> last = shares(0.5f * times(mix, times(z, z) - z));
#if GS_ANALOG_NEON
        neon::takeCarrier(re.data(), im.data(), even, last, next, &brightness[kColourFrom], kColourPlaces);
#else
        for (size_t n = 0; n < kColourPlaces; n++)
        {
            int16_t* here = &brightness[kColourFrom + 2 * n];
            here[0] = limited(here[0] - limited(part(re[n], even[0]) - part(im[n], even[1])));
            const int32_t of_last = limited(part(re[n], last[0]) - part(im[n], last[1]));
            const int32_t of_next = limited(part(re[n + 1], next[0]) - part(im[n + 1], next[1]));
            here[1] = limited(here[1] - limited(of_last + of_next));
        }
#endif
    }

    // Down to the colour: the carrier turns by the same angle from place to place.
    const double start = -(static_cast<double>(drawing.carrier) + kColourFrom * drawing.carrier_step) - static_cast<double>(std::arg(drawing.gain)) / 6.283185307179586;
    // The burst is half as large as the sync pulse is deep. What the camera and the transmitter take
    // from the carrier is the same for the burst and for the picture.
    const float burst = std::max(drawing.burst, 0.002f * drawing.depth);
    const float scale = 0.5f / (burst * gain * standard.white) * static_cast<float>(kColourUnit);
    // Where red is not turned round, the burst swings towards it. The burst was measured opposite to
    // the way it is sent, so there it is negative.
    const int16_t red = (drawing.swing > 0.0f ? -drawing.red : drawing.red) < 0.0f ? -1 : 1;
    // The first eight units, with the scale in them as far as it is less than 1, and the turn over eight places. The rest of
    // the scale is a power of two. No colour is larger than 0.63 of white, but with a weak signal its noise is, and cutting
    // that off would make the mean paler: there is room for four times white. The unit stays a little below 1: with the rounding of
    // every turn it could get there, and 32768 would come out as -32768, the opposite colour.
    int shift = 0;
    while (shift < 14 && scale >= 0.99f * static_cast<float>(1 << shift))
    {
        shift++;
    }
    const double small_scale = static_cast<double>(scale) / (1 << shift);
    std::array<std::array<int16_t, 8>, 2> units;
    const std::complex<double> place_turn = std::conj(times(sample_turn, sample_turn));
    std::complex<double> unit = small_scale * unitVector(start);
    for (size_t n = 0; n < 8; n++)
    {
        units[0][n] = shareOf(static_cast<float>(unit.real()));
        units[1][n] = shareOf(static_cast<float>(unit.imag()));
        unit = times(unit, place_turn);
    }
    const std::complex<double> two_places = times(place_turn, place_turn);
    const std::complex<double> four_places = times(two_places, two_places);
    const std::complex<double> eight_places = times(four_places, four_places);
    const std::array<int16_t, 2> step = {shareOf(static_cast<float>(eight_places.real())), shareOf(static_cast<float>(eight_places.imag()))};
    // The directions of blue and red. Drawing eight pixels reads a little beyond the last place.
    std::array<std::array<int16_t, kColourPlaces + 8>, 2> places;
#if GS_ANALOG_NEON
    neon::turn(re.data(), im.data(), kColourPlaces, units, step, shift, red, places[0].data(), places[1].data());
#else
    for (size_t n = 0; n < kColourPlaces; n++)
    {
        int16_t& unit_re = units[0][n % 8];
        int16_t& unit_im = units[1][n % 8];
        const int32_t u = limited(part(re[n], unit_re) - part(im[n], unit_im));
        const int32_t v = limited(part(re[n], unit_im) + part(im[n], unit_re));
        places[0][n] = static_cast<int16_t>(std::clamp(u * (int64_t{1} << shift), int64_t{-16384}, int64_t{16383}));
        places[1][n] = static_cast<int16_t>(red * std::clamp(v * (int64_t{1} << shift), int64_t{-16384}, int64_t{16383}));
        const int32_t next = part(unit_re, step[0]) - part(unit_im, step[1]);
        unit_im = static_cast<int16_t>(part(unit_im, step[0]) + part(unit_re, step[1]));
        unit_re = static_cast<int16_t>(next);
    }
#endif
    for (std::array<int16_t, kColourPlaces + 8>& of : places)
    {
        std::fill(of.begin() + kColourPlaces, of.end(), of[kColourPlaces - 1]);
    }

    const int width = standard.width / 2;
    const float pixel = (standard.last_pixel_us - standard.first_pixel_us) * kRate / static_cast<float>(standard.width - 1);
    int16_t* out_u = &m_raw_u[static_cast<size_t>(drawing.row * width)];
    int16_t* out_v = &m_raw_v[static_cast<size_t>(drawing.row * width)];
    const float first_place = 0.5f * (standard.first_pixel_us * kRate + 0.5f * pixel - drawing.offset - static_cast<float>(kColourFrom));
    uint32_t place = static_cast<uint32_t>(first_place * 65536.0f + 0.5f);
    const uint32_t places_per_pixel = static_cast<uint32_t>(pixel * 65536.0f + 0.5f);
#if GS_ANALOG_NEON
    neon::colours({places[0].data(), places[1].data()}, place, places_per_pixel, {out_u, out_v}, width);
#else
    for (int x = 0; x < width; x++)
    {
        const size_t here = place >> 16;
        const int32_t t = static_cast<int32_t>((place & 65535) >> 1);
        out_u[x] = static_cast<int16_t>(places[0][here] + part(limited(places[0][here + 1] - places[0][here]), t));
        out_v[x] = static_cast<int16_t>(places[1][here] + part(limited(places[1][here + 1] - places[1][here]), t));
        place += places_per_pixel;
    }
#endif
}

//===================================================================================
//===================================================================================
// Square of what the noise of the phases becomes behind the colour filter, in the unit of the phases.
float AnalogDecoder::colourNoise() const
{
    return kPhaseUnits * (m_burst_state.phase_noise[0] * m_filter.energy[0] + m_burst_state.phase_noise[1] * m_filter.energy[1]);
}

//===================================================================================
//===================================================================================
// Makes a picture that does not nod. In a frame the rows of the first field lie at 0, 2, 4... and those of the
// second at 1, 3, 5... So both are drawn for the heights in the middle: a quarter of the way to the next row,
// or to the one before. But the OSD of a camera writes the same rows into both fields, and then just this
// makes its letters nod, 25 times a second. The mean of the last two fields stands still in both cases, so it
// is shown wherever nothing moves. Where something moves only the new field is shown, without any delay.
//
// Snow has the brightness of the picture here and there by chance, which looks as if nothing moved. In the first field
// after it that left grey dots, so a row is never mixed with snow.
void AnalogDecoder::steadyPicture(const Standard& standard, bool large, bool second, int from, int to)
{
    const std::vector<uint8_t>& picture = large ? m_fine_picture : m_picture;
    const int width = large ? 2 * standard.width : standard.width;
    const int height = standard.height;
    std::vector<uint8_t>& last = m_fields[second ? 1 : 0];
    const std::vector<uint8_t>& other = m_fields[second ? 0 : 1];
    // Change since the last field of the same kind, with two places without any at both ends.
    std::array<uint8_t, 2 * kMaxWidth + 4> change = {};
    for (int row = from; row < to; row++)
    {
        const uint8_t* __restrict here = picture.data() + row * width;
        const uint8_t* __restrict beside = picture.data() + std::clamp(second ? row - 1 : row + 1, 0, height - 1) * width;
        const uint8_t* __restrict before = other.data() + row * width;
        uint8_t* __restrict old = last.data() + row * width;
        uint8_t* __restrict out = m_shown.data() + row * width;
        const size_t place = static_cast<size_t>(row);
        // Rows of another size are not comparable.
        const bool other_size = m_field_large[0][place] != large || m_field_large[1][place] != large;
        m_field_large[second ? 1 : 0][place] = large;
        if (other_size || (m_field_snow[second ? 0 : 1][place] && !m_row_snow[place]))
        {
            // Half of the range away from the new row: everything moves.
            for (int x = 0; x < width; x++)
            {
                old[x] = here[x] ^ 128;
            }
        }
        m_field_snow[second ? 1 : 0][place] = m_row_snow[place];
#if GS_ANALOG_NEON
        neon::steadyRow(here, beside, before, old, change.data() + 2, out, width);
#else
        uint8_t* __restrict out_change = change.data() + 2;
        for (int x = 0; x < width; x++)
        {
            const int16_t off = static_cast<int16_t>(here[x] - old[x]);
            out_change[x] = static_cast<uint8_t>(off < 0 ? -off : off);
            old[x] = here[x];
        }
        // Mean change over five places: less than 10 of 255 is noise, also at the edges of a weak picture, 26
        // surely a movement.
        const uint8_t* __restrict c = change.data();
        for (int x = 0; x < width; x++)
        {
            const int16_t sum = static_cast<int16_t>(c[x] + c[x + 1] + c[x + 2] + c[x + 3] + c[x + 4] - 50);
            const int32_t moving = std::min(410 * std::clamp<int32_t>(sum, 0, 80), 32767);
            // In 1/64 of a step.
            const int32_t steady = 32 * (here[x] + before[x]);
            const int32_t alone = 16 * (3 * here[x] + beside[x]);
            out[x] = static_cast<uint8_t>(std::clamp((steady + part(alone - steady, moving) + 32) >> 6, 0, 255));
        }
#endif
    }
}

//===================================================================================
//===================================================================================
// Decides how much of the colour of the next field is shown and how it is averaged, from the noise of the
// signal so far.
AnalogDecoder::ColourMean AnalogDecoder::planColour()
{
    const float snr = (m_burst_state.size * m_burst_state.size) / std::max(m_burst_state.noise, 1.0f);
    // The first field after the start is coloured by a carrier that is not followed exactly yet, and would stay in
    // the mean for half a second.
    m_stats.colour = m_burst_state.lines < kSettled ? 0.0f : std::clamp((snr - kWeakestBurst) / (kSureBurst - kWeakestBurst), 0.0f, 1.0f);
    m_stats.burst_snr = snr;
    // A moment without the carrier must not end the mean over the fields: the colour would vanish at once, and come
    // back with all its noise. It fades instead.
    m_colour_fields = m_stats.colour > 0.0f ? std::min(m_colour_fields + 1, kCounted) : std::max(m_colour_fields - 1, 0);

    // Noise of a field after the mean over the rows, as a part of white; drawing between two places takes a
    // fifth of it. The more there is, the longer the average over the fields gets and the coarser the colour.
    const float burst = std::max(m_burst_state.size, 0.002f * m_depth);
    const float noise = (m_standard->pal ? 0.47f : 0.61f) * 0.8f * 0.5f * std::sqrt(colourNoise()) / (burst * std::abs(carrierGain()) * m_standard->white);
    const float calm = kCalmColour / std::max(noise, 0.001f);
    // The first fields count equally, or the colour would come only slowly.
    const float still = std::max(std::clamp(kNewColour * calm * calm, kLeastNewColour, kNewColour), 1.0f / static_cast<float>(std::max(m_colour_fields, 1)));
    const float coarse = std::clamp(noise * 15.0f - 1.0f, 0.0f, 1.0f);
    // Where something moves there is no average yet. Rather pale for a moment than coloured noise.
    const float fading = (1.0f - std::min(kMovingColour / std::max(noise, 0.001f), 1.0f)) / std::max(1.0f - still, 0.01f);
    // Ten times the square of the noise that is left in the mean, twice that of five places, and with a weak
    // signal twice as much again.
    const float left = noise * (1.0f - 0.35f * coarse) * static_cast<float>(kColourUnit);
    const float doubt = std::max(still, kLeastDoubt);
    const float doubtful = 10.0f * (1.0f + coarse) * left * left * doubt / (2.0f - doubt);
    return {m_stats.colour, still, coarse, fading, doubtful};
}

//===================================================================================
//===================================================================================
// Takes the noise out of the colour of a field.
//
// Colour needs much more signal than brightness, and it may be coarse. So it is averaged with the
// rows above and below, and with the fields before where the picture does not move. How much, follows from
// the noise of the signal.
void AnalogDecoder::finishColour(const Standard& standard, bool second, const ColourMean& mean, int from, int to)
{
    RowMean set;
    set.still = shareOf(mean.still);
    int fading_shift = 0;
    // Above that it is all that there is, whatever moves.
    while (fading_shift < 8 && mean.fading >= static_cast<float>(1 << fading_shift))
    {
        fading_shift++;
    }
    set.fading = shareOf(mean.fading / static_cast<float>(1 << fading_shift));
    set.fading_shift = static_cast<int16_t>(fading_shift);
    set.own = shareOf(1.0f - mean.coarse * 0.6667f);
    set.near = shareOf(mean.coarse * 0.4444f);
    set.far = shareOf(mean.coarse * 0.2222f);
    set.colour = shareOf(mean.colour);

    const int width = standard.width / 2;
    const int height = standard.height;
    uint8_t* before = m_before[second ? 1 : 0].data();
    // Change of the brightness, with two places without any at both ends.
    std::array<int16_t, kColourWidth + 4> change = {};
    std::array<int16_t, kColourWidth> fresh;
    // The same times the share of the colour that is shown until there is a mean.
    std::array<int16_t, kColourWidth> fresh_colour;
    for (int row = from; row < to; row++)
    {
        const uint8_t* __restrict pixels = m_picture.data() + row * standard.width;
        uint8_t* __restrict old = before + row * width;
#if GS_ANALOG_NEON
        neon::freshness(pixels, old, change.data() + 2, set, fresh.data(), fresh_colour.data(), width);
#else
        int16_t* __restrict out_change = change.data() + 2;
        for (int x = 0; x < width; x++)
        {
            const int now = (pixels[2 * x] + pixels[2 * x + 1] + 1) >> 1;
            out_change[x] = static_cast<int16_t>(now - old[x]);
            old[x] = static_cast<uint8_t>(now);
        }
        // Mean change over five places: less than 4 of 255 is noise, 16 surely a movement.
        const int16_t* __restrict c = change.data();
        for (int x = 0; x < width; x++)
        {
            const int32_t sum = std::abs(c[x] + c[x + 1] + c[x + 2] + c[x + 3] + c[x + 4]);
            const int32_t beyond = std::clamp<int32_t>(sum - RowMean::kNoise, 0, RowMean::kMoving);
            const int32_t share = limited(beyond * RowMean::kPerStep + set.still);
            const int32_t paler = limited(part(share - set.still, set.fading) * (1 << set.fading_shift));
            fresh[static_cast<size_t>(x)] = static_cast<int16_t>(share);
            fresh_colour[static_cast<size_t>(x)] = static_cast<int16_t>(share - part(share, paler));
        }
#endif
        // Brightness that got through the filter changes its sign with every line in NTSC, and turns by
        // a quarter in PAL: over three or five rows it cancels. The difference of the same rows is almost all
        // brightness and noise. It gets the same means as the colour, and so tells how much of them is still in the
        // colour, whatever the receiver, the echoes and the picture are.
        const auto from_row = [row, height, width](int offset) { return std::clamp(row + offset, 0, height - 1) * width; };
        for (const auto& [raw, shown, leak] : {std::tuple{&m_raw_u, &m_mean_u, &m_leak_u}, std::tuple{&m_raw_v, &m_mean_v, &m_leak_v}})
        {
            const int16_t* __restrict higher = raw->data() + from_row(-2);
            const int16_t* __restrict up = raw->data() + from_row(-1);
            const int16_t* __restrict here = raw->data() + from_row(0);
            const int16_t* __restrict down = raw->data() + from_row(1);
            const int16_t* __restrict lower = raw->data() + from_row(2);
            std::array<std::array<int16_t, kColourWidth + 4>, 2> sums;
            int16_t* __restrict alike = sums[0].data() + 2;
            int16_t* __restrict unlike = sums[1].data() + 2;
#if GS_ANALOG_NEON
            neon::overRows({higher, up, here, down, lower}, standard.pal, set.colour, alike, unlike, width);
#else
            for (int x = 0; x < width; x++)
            {
                // Rounded down and up by turns.
                const int32_t beside = (up[x] + down[x]) >> 1;
                const int32_t rest = standard.pal ? (((higher[x] + lower[x]) >> 1) + here[x] + 1) >> 1 : here[x];
                alike[x] = static_cast<int16_t>(part((beside + rest + 1) >> 1, set.colour));
                unlike[x] = static_cast<int16_t>(part((beside - rest) >> 1, set.colour));
            }
#endif
            for (const auto& [from_rows, plane] : {std::pair{alike, shown}, std::pair{unlike, leak}})
            {
                int16_t* sum = from_rows;
                int16_t* __restrict out = plane->data() + row * width;
                std::array<int16_t, kColourWidth> coarse;
                if (set.far > 0)
                {
                    sum[-2] = sum[-1] = sum[0];
                    sum[width] = sum[width + 1] = sum[width - 1];
#if GS_ANALOG_NEON
                    neon::coarser(sum, set, coarse.data(), width);
#else
                    for (int x = 0; x < width; x++)
                    {
                        const int32_t near = (sum[x - 1] + sum[x + 1]) >> 1;
                        const int32_t far = (sum[x - 2] + sum[x + 2] + 1) >> 1;
                        coarse[static_cast<size_t>(x)] = static_cast<int16_t>(part(sum[x], set.own) + part(near, set.near) + part(far, set.far));
                    }
#endif
                    sum = coarse.data();
                }
#if GS_ANALOG_NEON
                neon::intoMean(sum, fresh.data(), fresh_colour.data(), out, width);
#else
                for (int x = 0; x < width; x++)
                {
                    const size_t n = static_cast<size_t>(x);
                    const int32_t next = out[x] - part(out[x], fresh[n]) + part(sum[x], fresh_colour[n]);
                    out[x] = static_cast<int16_t>(std::clamp(next, -4096, 4096));
                }
#endif
            }
        }
        // Where the mean is not stronger than its noise it is mostly noise, and is held back. So it is where
        // it is not stronger than the brightness in it: with echoes there can be much of that without any noise. The
        // strength is that of five places in five rows, or single ones stand out as coloured dashes; the two rows below
        // still have the mean of the field before. Of many places with nothing but noise some look like colour by
        // chance, so none counts as having less of it than the rows around have on average. While an antenna was in a
        // deep fade, these were bright streaks all over the picture.
        const int16_t* __restrict mean_u = m_mean_u.data() + row * width;
        const int16_t* __restrict mean_v = m_mean_v.data() + row * width;
        int16_t* __restrict shown_u = m_colour_u.data() + row * width;
        int16_t* __restrict shown_v = m_colour_v.data() + row * width;
        const auto rows_of = [&from_row](const std::vector<int16_t>& plane)
        {
            const int16_t* first = plane.data();
            return std::array<const int16_t*, 5>{first + from_row(-2), first + from_row(-1), first + from_row(0), first + from_row(1), first + from_row(2)};
        };
        const std::array<const int16_t*, 5> means_u = rows_of(m_mean_u);
        const std::array<const int16_t*, 5> means_v = rows_of(m_mean_v);
        const std::array<const int16_t*, 5> leaks_u = rows_of(m_leak_u);
        const std::array<const int16_t*, 5> leaks_v = rows_of(m_leak_v);
        std::array<std::array<int32_t, kColourWidth + 4>, 2> squares;
        int32_t* __restrict square = squares[0].data() + 2;
        int32_t* __restrict leaked = squares[1].data() + 2;
#if GS_ANALOG_NEON
        neon::squares(means_u, means_v, square, width);
        neon::squares(leaks_u, leaks_v, leaked, width);
        const int64_t all = neon::total(leaked, width);
#else
        int64_t all = 0;
        for (int x = 0; x < width; x++)
        {
            // Up to 25 times 2 * 4096^2 after the sum over the places, which fits.
            square[x] = 0;
            leaked[x] = 0;
            for (size_t n = 0; n < means_u.size(); n++)
            {
                square[x] += means_u[n][x] * means_u[n][x] + means_v[n][x] * means_v[n][x];
                leaked[x] += leaks_u[n][x] * leaks_u[n][x] + leaks_v[n][x] * leaks_v[n][x];
            }
            all += leaked[x];
        }
#endif
        m_leak_level += kLeakWeight * (5.0f * static_cast<float>(all) / static_cast<float>(width) - m_leak_level);
        const float least = std::max(kLeaked * m_leak_level, 5.0f * mean.doubtful);
        for (int32_t* of : {square, leaked})
        {
            of[-2] = of[-1] = of[0];
            of[width] = of[width + 1] = of[width - 1];
        }
#if GS_ANALOG_NEON
        neon::holdBack(square, leaked, kLeaked, least, mean_u, mean_v, shown_u, shown_v, width);
#else
        for (int x = 0; x < width; x++)
        {
            const float strength = static_cast<float>(square[x - 2] + square[x - 1] + square[x] + square[x + 1] + square[x + 2]);
            const float unlike = static_cast<float>(leaked[x - 2] + leaked[x - 1] + leaked[x] + leaked[x + 1] + leaked[x + 2]);
            // Both contain the noise, which counts once.
            const float doubtful = std::max(kLeaked * unlike, least);
            // The squares part noise from colour more clearly: less of the one is left, and less of the other is lost.
            const float whole = (strength + 1.0f) * (strength + 1.0f) + doubtful * doubtful;
            const int32_t taken = std::min(static_cast<int32_t>(32768.0f * doubtful * doubtful / whole), 32767);
            shown_u[x] = static_cast<int16_t>(mean_u[x] - part(mean_u[x], taken));
            shown_v[x] = static_cast<int16_t>(mean_v[x] - part(mean_v[x], taken));
        }
#endif
    }
}

//===================================================================================
//===================================================================================
// What the decoder found out about the signal.
AnalogDecoder::Stats AnalogDecoder::stats() const
{
    Stats result = m_stats;
    result.locked = m_locked;
    result.snow = isSnow();
    const bool known = m_locked && !m_held;
    result.pal = m_standard->pal;
    // A phase step is the difference of two phases, whose noise is half that of the signal each.
    const auto decibels = [known](float step_noise) { return known ? -10.0f * std::log10(std::max(39.4784f * step_noise, 1e-5f)) : 0.0f; };
    result.snr_db = decibels(m_step_noise);
    result.pairs = m_noise_of_pairs;
    result.antenna_snr_db = {decibels(m_antenna_noise[0]), decibels(m_antenna_noise[1])};
    // In snow the phase steps point anywhere: 1/12 of a turn squared.
    result.picture_noise = m_locked ? std::sqrt(result.snow ? 1.0f / 12.0f : m_step_noise) * 65536.0f / std::max(m_depth * m_standard->white, 1.0f) : 0.0f;
    result.period_us = static_cast<float>(m_period / kRate);
    result.sync_depth_mhz = m_depth / kMhz;
    result.skew_ns = 0.5f * (1.0f - m_split) * 1000.0f / kRate;
    if (!known || !m_colour)
    {
        result.colour = 0;
        result.burst_snr = 0;
    }
    else
    {
        // The filter works on phases: a frequency is as much larger as the carrier turns in a sample.
        result.burst_mhz = 2.0f * 6.2831853f * static_cast<float>(m_burst_state.carrier_step) * m_burst_state.size / kMhz;
    }
    return result;
}

namespace
{

//===================================================================================
//===================================================================================
// Draws a row of RGBA pixels of its brightness and, unless they are null, its colours: one value of each for two pixels.
void drawRow(const uint8_t* pixels, const int16_t* __restrict u, const int16_t* __restrict v, uint8_t* __restrict out, int row_width)
{
    if (u != nullptr)
    {
        const int width = row_width / 2;
#if GS_ANALOG_NEON
        std::array<std::array<int16_t, AnalogDecoder::kMaxWidth + 2>, 2> wider;
        for (const auto& [from, to] : {std::pair{u, wider[0].data()}, std::pair{v, wider[1].data()}})
        {
            std::copy(from, from + width, to + 1);
            to[0] = from[0];
            to[width + 1] = from[width - 1];
        }
        neon::colourRow(pixels, wider[0].data() + 1, wider[1].data() + 1, out, row_width);
#else
        for (int x = 0; x < width; x++)
        {
            const int left = std::max(x - 1, 0);
            const int right = std::min(x + 1, width - 1);
            for (int k = 0; k < 2; k++)
            {
                // Between the two nearest places of the colour. All in 1/1024 of a step of the
                // picture, 1/16 of which is a step of the colour.
                const int beside = k == 0 ? left : right;
                const int32_t blue = (3 * u[x] + u[beside]) >> 2;
                const int32_t red = (3 * v[x] + v[beside]) >> 2;
                const int32_t y = (pixels[2 * x + k] << 10) + 512;
                uint8_t* pixel = out + 4 * (2 * x + k);
                pixel[0] = static_cast<uint8_t>(std::clamp((y + 73 * red) >> 10, 0, 255));
                pixel[1] = static_cast<uint8_t>(std::clamp((y - 25 * blue - 37 * red) >> 10, 0, 255));
                pixel[2] = static_cast<uint8_t>(std::clamp((y + 130 * blue) >> 10, 0, 255));
                pixel[3] = 255;
            }
        }
#endif
        return;
    }
#if GS_ANALOG_NEON
    neon::greyRow(pixels, out, row_width);
#else
    for (int x = 0; x < row_width; x++)
    {
        const uint8_t value = pixels[x];
        out[4 * x] = value;
        out[4 * x + 1] = value;
        out[4 * x + 2] = value;
        out[4 * x + 3] = 255;
    }
#endif
}

//===================================================================================
//===================================================================================
// For a row of the fine picture: the nearest line first, then the one on the same side of it as the row, and the ones behind
// those two.
std::array<int, 4> linesAround(const AnalogDecoder::Field& field, int row)
{
    const int line = row / 2;
    const int side = row % 2 == 0 ? -1 : 1;
    const auto at_line = [&field](int number) { return std::clamp(number, 0, field.lines - 1); };
    return {line, at_line(line + side), at_line(line - side), at_line(line + 2 * side)};
}

#if !GS_ANALOG_NEON
//===================================================================================
//===================================================================================
// The mean of those four, with shares in 1/128.
int32_t mixedLines(int32_t near, int32_t beside, int32_t behind, int32_t beyond)
{
    return (111 * near + 29 * beside - 9 * behind - 3 * beyond + 64) >> 7;
}
#endif

//===================================================================================
//===================================================================================
// The brightness of a row of the fine picture.
void mixBrightness(const AnalogDecoder::Field& field, const std::array<int, 4>& lines, uint8_t* __restrict brightness)
{
    std::array<const uint8_t*, 4> from;
    std::transform(lines.begin(), lines.end(), from.begin(), [&field](int number) { return field.pixels + number * field.width; });
#if GS_ANALOG_NEON
    neon::mixLines(from, brightness, field.width);
#else
    for (int x = 0; x < field.width; x++)
    {
        brightness[x] = static_cast<uint8_t>(std::clamp(mixedLines(from[0][x], from[1][x], from[2][x], from[3][x]), 0, 255));
    }
#endif
}

//===================================================================================
//===================================================================================
// Twice as many places of a colour. "place" has one more before the first and after the last, which are filled here.
void widenColour(int16_t* __restrict place, int16_t* __restrict wide, int places)
{
    place[-1] = place[0];
    place[places] = place[places - 1];
#if GS_ANALOG_NEON
    neon::twiceAsWide(place, wide, places);
#else
    for (int x = 0; x < places; x++)
    {
        wide[2 * x] = static_cast<int16_t>((3 * place[x] + place[x - 1] + 2) >> 2);
        wide[2 * x + 1] = static_cast<int16_t>((3 * place[x] + place[x + 1] + 2) >> 2);
    }
#endif
}

} // namespace

//===================================================================================
//===================================================================================
// Draws rows of a field, in colour if it has one.
//
// With the fine rate a line becomes two rows, a quarter of a line above and below it, with a cubic curve through the four
// nearest lines. A mean of the two nearest made the letters of an OSD softer than they are.
void drawField(const AnalogDecoder::Field& field, uint8_t* rgba, int from_row, int to_row)
{
    const bool coloured = field.colour_u != nullptr;
    const int colours = field.colour_width;
    if (field.lines == field.height)
    {
        for (int row = from_row; row < to_row; row++)
        {
            drawRow(field.pixels + row * field.width, coloured ? field.colour_u + row * colours : nullptr, coloured ? field.colour_v + row * colours : nullptr,
                    rgba + 4 * row * field.width, field.width);
        }
        return;
    }
    std::array<uint8_t, 2 * AnalogDecoder::kMaxWidth> pixels;
    std::array<std::array<int16_t, AnalogDecoder::kMaxWidth>, 2> wide_colours;
    for (int row = from_row; row < to_row; row++)
    {
        const std::array<int, 4> lines = linesAround(field, row);
        mixBrightness(field, lines, pixels.data());
        for (size_t part = 0; part < (coloured ? wide_colours.size() : 0); part++)
        {
            const int16_t* plane = part == 0 ? field.colour_u : field.colour_v;
            std::array<const int16_t*, 4> colour_from;
            std::transform(lines.begin(), lines.end(), colour_from.begin(), [plane, colours](int number) { return plane + number * colours; });
            // The colour has half as many places as drawRow() takes.
            std::array<int16_t, AnalogDecoder::kMaxWidth / 2 + 2> places = {};
            int16_t* __restrict place = places.data() + 1;
#if GS_ANALOG_NEON
            neon::mixLines(colour_from, place, colours);
#else
            for (int x = 0; x < colours; x++)
            {
                place[x] = static_cast<int16_t>(mixedLines(colour_from[0][x], colour_from[1][x], colour_from[2][x], colour_from[3][x]));
            }
#endif
            widenColour(place, wide_colours[part].data(), colours);
        }
        drawRow(pixels.data(), coloured ? wide_colours[0].data() : nullptr, coloured ? wide_colours[1].data() : nullptr, rgba + 4 * row * field.width, field.width);
    }
}

//===================================================================================
//===================================================================================
// Draws rows of a field of the fine rate in planes. A row of colours lies in the middle of two rows of the picture, exactly
// where the line is that they are made of, so its colours are taken as they are.
void drawPlanes(const AnalogDecoder::Field& field, uint8_t* planes, int from_row, int to_row)
{
    for (int row = from_row; row < to_row; row++)
    {
        mixBrightness(field, linesAround(field, row), planes + row * field.width);
        if (row % 2 != 0)
        {
            continue;
        }
        uint8_t* __restrict pairs = planes + (field.height + row / 2) * field.width;
        if (field.colour_u == nullptr)
        {
            std::fill_n(pairs, field.width, uint8_t{128});
            continue;
        }
        const int colours = field.colour_width;
        std::array<std::array<int16_t, AnalogDecoder::kMaxWidth>, 2> wide;
        for (size_t part = 0; part < wide.size(); part++)
        {
            std::array<int16_t, AnalogDecoder::kMaxWidth / 2 + 2> places = {};
            std::copy_n((part == 0 ? field.colour_u : field.colour_v) + row / 2 * colours, colours, places.data() + 1);
            widenColour(places.data() + 1, wide[part].data(), colours);
        }
        // What drawRow() adds to the brightness for red and blue, divided by 1.402 and 1.772 as BT.601 has it: shares of
        // 1/16 in 1/32768, for colours that were multiplied by 8.
        constexpr int16_t kBlue = 4695;
        constexpr int16_t kRed = 3332;
#if GS_ANALOG_NEON
        neon::colourPairs(wide[0].data(), wide[1].data(), kBlue, kRed, pairs, 2 * colours);
#else
        const auto value = [](int32_t colour, int32_t share)
        {
            const int32_t product = (std::clamp(8 * colour, -32768, 32767) * share + (1 << 14)) >> 15;
            return static_cast<uint8_t>(std::clamp((product + 8) >> 4, -128, 127) + 128);
        };
        for (int x = 0; x < 2 * colours; x++)
        {
            pairs[2 * x] = value(wide[0][static_cast<size_t>(x)], kBlue);
            pairs[2 * x + 1] = value(wide[1][static_cast<size_t>(x)], kRed);
        }
#endif
    }
}

namespace
{

// How four neighbouring pixels of the wide picture are made of those of the narrow one: each of two that lie side by side.
struct WideFour
{
    // The first pixel of the wide picture, and the first one of the narrow picture that it reads. It reads up to eight.
    int to = 0;
    int first = 0;
    // From that one on, which bytes are those of the left and of the right pixels, and the share of the right ones in 1/128.
    std::array<uint8_t, 16> left = {};
    std::array<uint8_t, 16> right = {};
    std::array<uint8_t, 16> share = {};
};

//===================================================================================
//===================================================================================
// All of them for a row.
std::vector<WideFour> wideFours(int width, int wide_width)
{
    std::vector<WideFour> fours(static_cast<size_t>((wide_width + 3) / 4));
    for (size_t n = 0; n < fours.size(); n++)
    {
        WideFour& four = fours[n];
        // The last ones may be those of the four before again.
        four.to = std::min(4 * static_cast<int>(n), wide_width - 4);
        for (int k = 0; k < 4; k++)
        {
            const float at = std::clamp((static_cast<float>(four.to + k) + 0.5f) * static_cast<float>(width) / static_cast<float>(wide_width) - 0.5f,
                                        0.0f,
                                        static_cast<float>(width - 1));
            const int left = std::min(static_cast<int>(at), width - 2);
            if (k == 0)
            {
                four.first = std::min(left, width - 8);
            }
            for (int byte = 0; byte < 4; byte++)
            {
                const size_t place = static_cast<size_t>(4 * k + byte);
                four.left[place] = static_cast<uint8_t>(4 * (left - four.first) + byte);
                four.right[place] = static_cast<uint8_t>(four.left[place] + 4);
                four.share[place] = static_cast<uint8_t>(std::lround((at - static_cast<float>(left)) * 128.0f));
            }
        }
    }
    return fours;
}

} // namespace

//===================================================================================
//===================================================================================
// Mixes the two nearest pixels of the row for each new one. For AVI files and where the screen cannot do it: every later
// step has a third more pixels to handle then.
void widenPicture(const uint8_t* rgba, int width, int height, uint8_t* wide, int from_row, int to_row)
{
    // This is called for a few rows at a time. There are only four sizes.
    static const std::array<std::vector<WideFour>, 4> s_fours = {wideFours(320, wideWidth(240)), wideFours(384, wideWidth(288)),
                                                                 wideFours(640, wideWidth(480)), wideFours(768, wideWidth(576))};
    const std::vector<WideFour>& fours = s_fours[height == 240 ? 0 : height == 288 ? 1 : height == 480 ? 2 : 3];
    const int wide_width = wideWidth(height);
    for (int row = from_row; row < to_row; row++)
    {
        const uint8_t* from = rgba + 4 * row * width;
        uint8_t* to = wide + 4 * row * wide_width;
#if GS_ANALOG_NEON
        neon::widenRow(from, fours.data(), fours.size(), to);
#else
        for (const WideFour& four : fours)
        {
            const uint8_t* pixels = from + 4 * four.first;
            for (size_t n = 0; n < four.share.size(); n++)
            {
                const int32_t mixed = pixels[four.left[n]] * (128 - four.share[n]) + pixels[four.right[n]] * four.share[n] + 64;
                to[static_cast<size_t>(4 * four.to) + n] = static_cast<uint8_t>(mixed >> 7);
            }
        }
#endif
    }
}

} // namespace gs::analog
