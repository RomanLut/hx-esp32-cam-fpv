#pragma once

#include <vector>

namespace gs::avatar
{

//===================================================================================
//===================================================================================
// Fourier transform of 512 or 2048 samples, forward, not scaled. Real and imaginary parts in arrays of their own, for
// the vector instructions. Not for several threads at once.
template <int kSize>
class Fft
{
    static_assert(kSize == 512 || kSize == 2048);

public:
    Fft();

    // In place. With the two parts exchanged it is the transform backward.
    void transform(float* __restrict re, float* __restrict im);

private:
    // Turns of each radix 4 step: three complex numbers for each group, those of the first step for four groups together.
    std::vector<float> m_turns;
    std::vector<float> m_work_re;
    std::vector<float> m_work_im;
};

} // namespace gs::avatar
