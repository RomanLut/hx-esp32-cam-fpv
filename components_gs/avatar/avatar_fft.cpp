#include "avatar_fft.h"

#include <array>
#include <cmath>
#include <complex>
#include <cstddef>
#include <numbers>
#include <utility>

#include "avatar_vector.h"

namespace gs::avatar
{

namespace
{

//===================================================================================
//===================================================================================
// Real and imaginary parts of four complex numbers.
struct Complexes
{
    Four re;
    Four im;
};

inline Complexes loadBoth(const float* re, const float* im)
{
    return {load(re), load(im)};
}

inline Complexes turned(const Complexes& a, Four turn_re, Four turn_im)
{
    return {a.re * turn_re - a.im * turn_im, a.re * turn_im + a.im * turn_re};
}

//===================================================================================
//===================================================================================
// A transform of 4, in place.
inline void transformFour(Complexes& a, Complexes& b, Complexes& c, Complexes& d)
{
    const Complexes s = {a.re + c.re, a.im + c.im};
    const Complexes t = {b.re + d.re, b.im + d.im};
    const Complexes u = {a.re - c.re, a.im - c.im};
    const Complexes v = {b.re - d.re, b.im - d.im};
    a = {s.re + t.re, s.im + t.im};
    b = {u.re + v.im, u.im - v.re};
    c = {s.re - t.re, s.im - t.im};
    d = {u.re - v.im, u.im + v.re};
}

//===================================================================================
//===================================================================================
// One radix 4 step of Stockham's method: `groups` transforms of 4, each for `kWidth` samples that lie side by side. The
// results come out in order, so nothing has to be sorted at the end.
template <int kWidth>
void radix4(const float* __restrict turns, const float* __restrict in_re, const float* __restrict in_im, float* __restrict out_re, float* __restrict out_im)
{
    constexpr int kQuarter = Fft::kSize / 4;
    for (int g = 0; g < kQuarter / kWidth; g++, turns += 6, out_re += 4 * kWidth, out_im += 4 * kWidth)
    {
        const Four b_re = all(turns[0]), b_im = all(turns[1]);
        const Four c_re = all(turns[2]), c_im = all(turns[3]);
        const Four d_re = all(turns[4]), d_im = all(turns[5]);
        for (int n = 0; n < kWidth; n += 4, in_re += 4, in_im += 4)
        {
            Complexes a = loadBoth(in_re, in_im);
            Complexes b = loadBoth(in_re + kQuarter, in_im + kQuarter);
            Complexes c = loadBoth(in_re + 2 * kQuarter, in_im + 2 * kQuarter);
            Complexes d = loadBoth(in_re + 3 * kQuarter, in_im + 3 * kQuarter);
            transformFour(a, b, c, d);
            b = turned(b, b_re, b_im);
            c = turned(c, c_re, c_im);
            d = turned(d, d_re, d_im);
            store(out_re + n, a.re);
            store(out_im + n, a.im);
            store(out_re + n + kWidth, b.re);
            store(out_im + n + kWidth, b.im);
            store(out_re + n + 2 * kWidth, c.re);
            store(out_im + n + 2 * kWidth, c.im);
            store(out_re + n + 3 * kWidth, d.re);
            store(out_im + n + 3 * kWidth, d.im);
        }
    }
}

//===================================================================================
//===================================================================================
// The same for the first step, whose groups lie side by side instead: four of them at once. The turns of four groups
// lie together too.
void firstRadix4(const float* __restrict turns, const float* __restrict in_re, const float* __restrict in_im, float* __restrict out_re, float* __restrict out_im)
{
    constexpr int kQuarter = Fft::kSize / 4;
    for (int g = 0; g < kQuarter; g += 4, turns += 24)
    {
        Complexes a = loadBoth(in_re + g, in_im + g);
        Complexes b = loadBoth(in_re + g + kQuarter, in_im + g + kQuarter);
        Complexes c = loadBoth(in_re + g + 2 * kQuarter, in_im + g + 2 * kQuarter);
        Complexes d = loadBoth(in_re + g + 3 * kQuarter, in_im + g + 3 * kQuarter);
        transformFour(a, b, c, d);
        b = turned(b, load(turns), load(turns + 4));
        c = turned(c, load(turns + 8), load(turns + 12));
        d = turned(d, load(turns + 16), load(turns + 20));
        transpose(a.re, b.re, c.re, d.re);
        transpose(a.im, b.im, c.im, d.im);
        store(out_re + 4 * g, a.re);
        store(out_re + 4 * g + 4, b.re);
        store(out_re + 4 * g + 8, c.re);
        store(out_re + 4 * g + 12, d.re);
        store(out_im + 4 * g, a.im);
        store(out_im + 4 * g + 4, b.im);
        store(out_im + 4 * g + 8, c.im);
        store(out_im + 4 * g + 12, d.im);
    }
}

//===================================================================================
//===================================================================================
// A transform of 8, in place: two of 4, and the results of each differ only in the sign of the odd one.
inline void transformEight(std::array<Complexes, 8>& x)
{
    const Four scale = all(static_cast<float>(std::numbers::sqrt2 / 2));
    transformFour(x[0], x[2], x[4], x[6]);
    transformFour(x[1], x[3], x[5], x[7]);
    // Turned by an eighth, a quarter and three eighths of a circle.
    const std::array<Complexes, 4> odd = {{x[1], {(x[3].re + x[3].im) * scale, (x[3].im - x[3].re) * scale}, {x[5].im, -x[5].re}, {(x[7].im - x[7].re) * scale, -(x[7].re + x[7].im) * scale}}};
    const std::array<Complexes, 4> even = {x[0], x[2], x[4], x[6]};
    for (size_t k = 0; k < 4; k++)
    {
        x[k] = {even[k].re + odd[k].re, even[k].im + odd[k].im};
        x[k + 4] = {even[k].re - odd[k].re, even[k].im - odd[k].im};
    }
}

//===================================================================================
//===================================================================================
// Multiplies x[1] to x[7] with their turns, of which there are four numbers in each register: the real parts of 1, 2, 3 and
// of 4 to 7, then the imaginary ones.
inline void turnSeven(std::array<Complexes, 8>& x, const float* turns)
{
    const std::array<Four, 4> all_turns = {load(turns), load(turns + 4), load(turns + 8), load(turns + 12)};
    const auto turnOne = [&]<size_t k>(std::integral_constant<size_t, k>)
    {
        const Four re = all_turns[k / 4];
        const Four im = all_turns[2 + k / 4];
        constexpr int kLane = k % 4;
        x[k] = turned(x[k], picked<kLane, kLane, kLane, kLane>(re, re), picked<kLane, kLane, kLane, kLane>(im, im));
    };
    [&]<size_t... k>(std::index_sequence<k...>) { (turnOne(std::integral_constant<size_t, k + 1>()), ...); }(std::make_index_sequence<7>());
}

} // namespace

//===================================================================================
//===================================================================================
// Steps of 4 with a quarter of the samples as groups, then a quarter of that, down to 2, and one step of 2 at the end.
Fft::Fft()
    : m_work_re(kSize), m_work_im(kSize)
{
    const auto turn = [](int groups, int g, int k)
    {
        const double angle = -2.0 * std::numbers::pi * k * g / (4.0 * groups);
        return std::array<float, 2>{static_cast<float>(std::cos(angle)), static_cast<float>(std::sin(angle))};
    };
    for (int g = 0; g < kSize / 4; g += 4)
    {
        for (int k = 1; k < 4; k++)
        {
            for (size_t part = 0; part < 2; part++)
            {
                for (int lane = 0; lane < 4; lane++)
                {
                    m_turns.push_back(turn(kSize / 4, g + lane, k)[part]);
                }
            }
        }
    }
    for (int groups = kSize / 16; groups >= 2; groups /= 4)
    {
        for (int g = 0; g < groups; g++)
        {
            for (int k = 1; k < 4; k++)
            {
                const std::array<float, 2> both = turn(groups, g, k);
                m_turns.insert(m_turns.end(), both.begin(), both.end());
            }
        }
    }
}

//===================================================================================
//===================================================================================
// Goes back and forth between the samples and the work memory. The last step stays where it is.
void Fft::transform(float* __restrict re, float* __restrict im)
{
    float* work_re = m_work_re.data();
    float* work_im = m_work_im.data();
    const float* turns = m_turns.data();
    firstRadix4(turns, re, im, work_re, work_im);
    turns += 6 * (kSize / 4);
    radix4<4>(turns, work_re, work_im, re, im);
    turns += 6 * (kSize / 16);
    radix4<16>(turns, re, im, work_re, work_im);
    turns += 6 * (kSize / 64);
    radix4<64>(turns, work_re, work_im, re, im);
    constexpr int kHalf = kSize / 2;
    for (int n = 0; n < kHalf; n += 4)
    {
        const Complexes a = loadBoth(re + n, im + n);
        const Complexes b = loadBoth(re + n + kHalf, im + n + kHalf);
        store(re + n, a.re + b.re);
        store(im + n, a.im + b.im);
        store(re + n + kHalf, a.re - b.re);
        store(im + n + kHalf, a.im - b.im);
    }
}

//===================================================================================
//===================================================================================
// The transform of a part is one step of 8 without turns, one of 8 with 8 groups, and one of 4 with 64 groups.
SymbolFft::SymbolFft()
    : m_work(2 * kSize)
{
    const auto turn = [](size_t numerator, size_t size) { return std::polar(1.0, -2.0 * std::numbers::pi * static_cast<double>(numerator % size) / static_cast<double>(size)); };
    const auto addFour = [&turn](std::vector<float>& to, size_t n, size_t part)
    {
        for (int is_im = 0; is_im < 2; is_im++)
        {
            for (size_t lane = 0; lane < 4; lane++)
            {
                const std::complex<double> value = turn((n + lane) * part, kSize);
                to.push_back(static_cast<float>(is_im != 0 ? value.imag() : value.real()));
            }
        }
    };
    for (size_t n = 0; n < kPartSize; n += 4)
    {
        addFour(m_plain_turns, n, 1);
        for (const size_t part : {0, 1, 2, 4})
        {
            addFour(m_turns, n, part);
        }
    }
    const auto addTurns = [&](size_t radix, size_t groups)
    {
        for (size_t group = 0; group < groups; group++)
        {
            for (int is_im = 0; is_im < 2; is_im++)
            {
                for (size_t k = 0; k < radix; k++)
                {
                    const std::complex<double> value = turn(group * k, radix * groups);
                    m_small_turns.push_back(static_cast<float>(is_im != 0 ? value.imag() : value.real()));
                }
            }
        }
    };
    addTurns(8, 8);
    addTurns(4, 64);
    setOffset(0.0);
}

//===================================================================================
//===================================================================================
// A sample n of the part p is turned by p / 8 and n / 2048 of the offset.
void SymbolFft::setOffset(double carriers)
{
    const double angle = -2.0 * std::numbers::pi * carriers / static_cast<double>(kSize);
    for (size_t part = 0; part < kParts; part++)
    {
        const std::complex<double> value = std::polar(1.0, angle * static_cast<double>(part * kPartSize));
        m_part_turns[part] = static_cast<float>(value.real());
        m_part_turns[8 + part] = static_cast<float>(value.imag());
    }
    Complexes turn;
    for (size_t lane = 0; lane < 4; lane++)
    {
        const std::complex<double> value = std::polar(1.0, angle * static_cast<double>(lane));
        turn.re[lane] = static_cast<float>(value.real());
        turn.im[lane] = static_cast<float>(value.imag());
    }
    const std::complex<double> step = std::polar(1.0, angle * 4.0);
    const Four step_re = all(static_cast<float>(step.real()));
    const Four step_im = all(static_cast<float>(step.imag()));
    const float* plain = m_plain_turns.data();
    for (size_t at = 0; at < m_turns.size(); at += kTurnsSize, plain += 8)
    {
        store(&m_turns[at], turn.re);
        store(&m_turns[at + 4], turn.im);
        const Complexes one = turned(loadBoth(plain, plain + 4), turn.re, turn.im);
        store(&m_turns[at + 8], one.re);
        store(&m_turns[at + 12], one.im);
        turn = turned(turn, step_re, step_im);
    }
}

//===================================================================================
//===================================================================================
// The first step makes eight parts of 256 samples that are transformed on their own. Every eighth carrier comes from the
// same part, so four parts side by side give four carriers side by side, and nothing has to be sorted. Such four take 8 KB
// of work memory: on the Oculus Go steps over all samples, with much more memory, took twice as long.
template <typename Value>
void SymbolFft::run(const Value* in_re, const Value* in_im, float scale, float* out_re, float* out_im)
{
    // For each of the 256 samples the real numbers of four parts, then the imaginary ones; the other four parts behind that.
    constexpr size_t kFourParts = 8 * kPartSize;
    constexpr size_t kTurnsAhead = 6 * kTurnsSize;
    constexpr size_t kSamplesAhead = 128 / sizeof(Value);
    const Four scales = all(scale);
    float* const work = m_work.data();
    const float* turns = m_turns.data();
    // The first ones of each part, which nobody asks for below.
    for (size_t part = 0; part < kParts; part++)
    {
        for (size_t n = 0; n < kSamplesAhead; n += kSamplesAhead / 2)
        {
            __builtin_prefetch(in_re + n + part * kPartSize);
            __builtin_prefetch(in_im + n + part * kPartSize);
        }
    }
    for (size_t n = 0; n < kPartSize; n += 4, turns += kTurnsSize)
    {
        std::array<Complexes, 8> x;
        for (size_t part = 0; part < kParts; part++)
        {
            x[part].re = loadScaled(in_re + n + part * kPartSize, scales);
            x[part].im = loadScaled(in_im + n + part * kPartSize, scales);
        }
        // So many places at once are too much for the processor to fetch by itself what comes next.
        const size_t next = n / 4 % 4 * 2;
        for (size_t part = next; part < next + 2; part++)
        {
            __builtin_prefetch(in_re + n + kSamplesAhead + part * kPartSize);
            __builtin_prefetch(in_im + n + kSamplesAhead + part * kPartSize);
        }
        __builtin_prefetch(turns + kTurnsAhead);
        __builtin_prefetch(turns + kTurnsAhead + 16);
        turnSeven(x, m_part_turns.data());
        transformEight(x);
        // With all eight in the table it takes 16 KB, half of the first cache, and each transform had to fetch it again.
        std::array<Complexes, 8> turn;
        turn[0] = loadBoth(turns, turns + 4);
        turn[1] = loadBoth(turns + 8, turns + 12);
        const Complexes by_two = loadBoth(turns + 16, turns + 20);
        const Complexes by_four = loadBoth(turns + 24, turns + 28);
        turn[2] = turned(turn[0], by_two.re, by_two.im);
        turn[3] = turned(turn[1], by_two.re, by_two.im);
        for (size_t part = 0; part < 4; part++)
        {
            turn[part + 4] = turned(turn[part], by_four.re, by_four.im);
        }
        for (size_t part = 0; part < kParts; part++)
        {
            x[part] = turned(x[part], turn[part].re, turn[part].im);
        }
        for (size_t half = 0; half < 2; half++)
        {
            Complexes* const four = &x[4 * half];
            transpose(four[0].re, four[1].re, four[2].re, four[3].re);
            transpose(four[0].im, four[1].im, four[2].im, four[3].im);
            float* const to = work + half * kFourParts + 8 * n;
            for (size_t k = 0; k < 4; k++)
            {
                store(to + 8 * k, four[k].re);
                store(to + 8 * k + 4, four[k].im);
            }
        }
    }
    for (size_t half = 0; half < 2; half++)
    {
        float* const own = work + half * kFourParts;
        for (size_t n = 0; n < 32; n++)
        {
            std::array<Complexes, 8> x;
            for (size_t k = 0; k < 8; k++)
            {
                const float* const from = own + 8 * (n + 32 * k);
                x[k] = loadBoth(from, from + 4);
            }
            transformEight(x);
            for (size_t k = 0; k < 8; k++)
            {
                float* const to = own + 8 * (n + 32 * k);
                store(to, x[k].re);
                store(to + 4, x[k].im);
            }
        }
        const float* small_turns = m_small_turns.data();
        for (size_t group = 0; group < 8; group++, small_turns += 16)
        {
            for (size_t n = 0; n < 4; n++)
            {
                std::array<Complexes, 8> x;
                for (size_t k = 0; k < 8; k++)
                {
                    const float* const from = own + 8 * (32 * group + 4 * k + n);
                    x[k] = loadBoth(from, from + 4);
                }
                turnSeven(x, small_turns);
                transformEight(x);
                for (size_t k = 0; k < 8; k++)
                {
                    float* const to = own + 8 * (32 * group + 4 * k + n);
                    store(to, x[k].re);
                    store(to + 4, x[k].im);
                }
            }
        }
        for (size_t group = 0; group < 64; group++, small_turns += 8)
        {
            // Every step before this one works in place, which saves work memory and leaves the groups in another order.
            const float* const from = own + 32 * (group / 8 + group % 8 * 8);
            Complexes a = loadBoth(from, from + 4);
            Complexes b = loadBoth(from + 8, from + 12);
            Complexes c = loadBoth(from + 16, from + 20);
            Complexes d = loadBoth(from + 24, from + 28);
            const Four re = load(small_turns);
            const Four im = load(small_turns + 4);
            b = turned(b, picked<1, 1, 1, 1>(re, re), picked<1, 1, 1, 1>(im, im));
            c = turned(c, picked<2, 2, 2, 2>(re, re), picked<2, 2, 2, 2>(im, im));
            d = turned(d, picked<3, 3, 3, 3>(re, re), picked<3, 3, 3, 3>(im, im));
            transformFour(a, b, c, d);
            // The upper half of the carriers are the negative ones.
            const size_t to = 8 * group + 4 * half;
            constexpr size_t kQuarter = kSize / 4;
            store(out_re + to, c.re);
            store(out_im + to, c.im);
            store(out_re + to + kQuarter, d.re);
            store(out_im + to + kQuarter, d.im);
            store(out_re + to + 2 * kQuarter, a.re);
            store(out_im + to + 2 * kQuarter, a.im);
            store(out_re + to + 3 * kQuarter, b.re);
            store(out_im + to + 3 * kQuarter, b.im);
        }
    }
}

//===================================================================================
//===================================================================================
void SymbolFft::transform(const float* in_re, const float* in_im, float* out_re, float* out_im)
{
    run(in_re, in_im, 1.0f, out_re, out_im);
}

//===================================================================================
//===================================================================================
void SymbolFft::transform(const int16_t* in_re, const int16_t* in_im, float scale, float* out_re, float* out_im)
{
    run(in_re, in_im, scale, out_re, out_im);
}

} // namespace gs::avatar
