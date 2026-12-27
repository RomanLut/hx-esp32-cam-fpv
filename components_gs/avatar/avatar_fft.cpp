#include "avatar_fft.h"

#include <array>
#include <cmath>
#include <cstddef>
#include <numbers>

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
template <int kSize, int kWidth>
void radix4(const float* __restrict turns, const float* __restrict in_re, const float* __restrict in_im, float* __restrict out_re, float* __restrict out_im)
{
    constexpr int kQuarter = kSize / 4;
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
template <int kSize>
void firstRadix4(const float* __restrict turns, const float* __restrict in_re, const float* __restrict in_im, float* __restrict out_re, float* __restrict out_im)
{
    constexpr int kQuarter = kSize / 4;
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

} // namespace

//===================================================================================
//===================================================================================
// Steps of 4 with a quarter of the samples as groups, then a quarter of that, down to 2, and one step of 2 at the end.
template <int kSize>
Fft<kSize>::Fft()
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
// Goes back and forth between the samples and the work memory. The last step can stay where it is.
template <int kSize>
void Fft<kSize>::transform(float* __restrict re, float* __restrict im)
{
    float* work_re = m_work_re.data();
    float* work_im = m_work_im.data();
    const float* turns = m_turns.data();
    firstRadix4<kSize>(turns, re, im, work_re, work_im);
    turns += 6 * (kSize / 4);
    radix4<kSize, 4>(turns, work_re, work_im, re, im);
    turns += 6 * (kSize / 16);
    radix4<kSize, 16>(turns, re, im, work_re, work_im);
    turns += 6 * (kSize / 64);
    radix4<kSize, 64>(turns, work_re, work_im, re, im);
    const float* from_re = re;
    const float* from_im = im;
    if constexpr (kSize == 2048)
    {
        turns += 6 * (kSize / 256);
        radix4<kSize, 256>(turns, re, im, work_re, work_im);
        from_re = work_re;
        from_im = work_im;
    }
    constexpr int kHalf = kSize / 2;
    for (int n = 0; n < kHalf; n += 4)
    {
        const Complexes a = loadBoth(from_re + n, from_im + n);
        const Complexes b = loadBoth(from_re + n + kHalf, from_im + n + kHalf);
        store(re + n, a.re + b.re);
        store(im + n, a.im + b.im);
        store(re + n + kHalf, a.re - b.re);
        store(im + n + kHalf, a.im - b.im);
    }
}

template class Fft<512>;
template class Fft<2048>;

} // namespace gs::avatar
