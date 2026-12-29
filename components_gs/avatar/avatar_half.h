#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

#include "avatar_signal.h"

namespace gs::avatar
{

//===================================================================================
//===================================================================================
// The usual way of a symbol from its samples to its bits, in numbers of 16 bits: twice as many at once and half as much
// memory, for processors like the Cortex-A55 of the Radxa ZERO 3, which has little of both. A symbol goes over the carriers
// once, as the 8 carriers between two pilots are just one register. The numbers have 11 bits, so what they add to the signal
// is 60 dB below it. Everything about the pilots alone stays with RecordingDecoder.
//
// Its file is compiled for these processors, whatever the others are compiled for, so nothing in it may come from a header
// that others share and that is not only declared there: the linker keeps one copy for all.
class HalfReader
{
public:
    // Values behind the last carrier that may be overwritten.
    static constexpr size_t kSpare = 32;

    // The points of the data, counted in half steps between two levels, without the signs that each carrier has. As 16 bits
    // that others do not look at.
    struct Points
    {
        alignas(16) uint16_t re[kDataCarriers + kSpare];
        alignas(16) uint16_t im[kDataCarriers + kSpare];
        alignas(16) uint16_t trust[kDataCarriers + kSpare];
        // To be multiplied with re and im.
        float signs[2];
        // Which symbol of the block they are.
        int row;
    };

    // What the pilots tell about the channel of an antenna.
    struct Channel
    {
        // At each pilot that is sent, with the carriers turned back.
        const float* re;
        const float* im;
        // How far they are turned back there, and from each carrier to the next.
        const float* turn_re;
        const float* turn_im;
        float slope;
        // One divided by the noise.
        float trust;
    };
    struct Task
    {
        Channel channels[2];
        size_t antennas;
        const Row* row;
        // Of the burst.
        int symbol;
        // Of the carriers.
        int shift;
        size_t first_pilot;
        size_t pilot_step;
        int bits_per_carrier;
    };
    struct Result
    {
        // Mean square of the distances to the nearest points that can be sent, for a mean power of 1.
        float error;
        // See Reception::shape.
        float shape;
        // Mean of the sizes of all bits.
        float size;
    };

    // Nothing when this processor cannot do it.
    static std::unique_ptr<HalfReader> make();
    virtual ~HalfReader() = default;

    // How far the signal is off, in carriers. To be called before the first symbol.
    virtual void setOffset(double carriers) = 0;
    // The spectrum of a symbol at an antenna, which stays until the next one.
    virtual void transform(size_t antenna, const int16_t* re, const int16_t* im, float scale) = 0;
    // What was received at kPilots places in the spectrum, counted from `first` on.
    virtual void takePilots(size_t antenna, const uint16_t* places, int first, float* re, float* im) const = 0;
    virtual Result equalize(const Task& task, Points& points) = 0;
    // Adds what RecordingDecoder::isAnswer() needs: the power, the difference of both axes and their product.
    virtual void addAxes(const Points& points, float* sums) const = 0;
    // Brings the bits of a symbol into the numbers of LdpcDecoder. Each bit of a carrier goes `distance` behind the one before.
    virtual void takeBits(const Points& points, int bits_per_carrier, float scale, int8_t* to, size_t distance) const = 0;
};

} // namespace gs::avatar
