#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace gs::avatar
{

//===================================================================================
//===================================================================================
// Fourier transform of 512 samples, forward, not scaled. Real and imaginary parts in arrays of their own, for the vector
// instructions. Not for several threads at once.
class Fft
{
public:
    static constexpr int kSize = 512;

    Fft();

    // In place. With the two parts exchanged it is the transform backward.
    void transform(float* __restrict re, float* __restrict im);

private:
    // Turns of each radix 4 step: three complex numbers for each group, those of the first step for four groups together.
    std::vector<float> m_turns;
    std::vector<float> m_work_re;
    std::vector<float> m_work_im;
};

//===================================================================================
//===================================================================================
// The transform of the 2048 samples of a symbol, forward, with the frequency corrected on the way and the negative carriers
// first. Not for several threads at once.
// The NPU of the Radxa ZERO 3 (RK3566) does not help: it computes the two steps of all transforms of a piece as matrix
// products without an error in 0.45 ms, but the calls cost the processor 0.15 of the 0.57 ms that this takes, and moving
// 700 KB there and back about the rest (estimated).
class SymbolFft
{
public:
    static constexpr size_t kSize = 2048;

    SymbolFft();

    // How far the signal is off, in carriers. To be called before the first symbol.
    void setOffset(double carriers);
    void transform(const float* in_re, const float* in_im, float* out_re, float* out_im);
    // The same with samples that have to be multiplied with `scale` first.
    void transform(const int16_t* in_re, const int16_t* in_im, float scale, float* out_re, float* out_im);

private:
    template <typename Value>
    void run(const Value* in_re, const Value* in_im, float scale, float* out_re, float* out_im);

    static constexpr size_t kParts = 8;
    static constexpr size_t kPartSize = kSize / kParts;

    // The turns between the parts and the rest, for each four samples of a part: those of the parts 0 and 1 with the offset,
    // and what makes the ones of all other parts out of these. Real numbers, then imaginary ones.
    static constexpr size_t kTurnsSize = 32;
    std::vector<float> m_turns;
    // Those of part 1 without an offset.
    std::vector<float> m_plain_turns;
    // Of the offset alone, from part to part: the real numbers, then the imaginary ones.
    std::array<float, 16> m_part_turns = {};
    // Of the transform of a part.
    std::vector<float> m_small_turns;
    // For four parts side by side.
    std::vector<float> m_work;
};

} // namespace gs::avatar
