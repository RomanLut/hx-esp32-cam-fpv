#include "avatar_test_signal.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <numbers>

#include "avatar_ldpc.h"

namespace avatar_test
{

namespace
{

using namespace gs::avatar;
using Complex = std::complex<double>;

constexpr double kRate = 20e6;
constexpr int kSamples = 16384;
constexpr double kCarrierSpacing = kSampleRate / kFftSize;

//===================================================================================
//===================================================================================
// The coded bits of a block: records, scrambled, 1152 bits in each code word.
std::vector<uint8_t> codeBlock(const Content& content, int bits_per_carrier)
{
    constexpr size_t kRecord = 288;
    constexpr size_t kHeader = 8;
    const size_t words = static_cast<size_t>(kWordsPerBit * bits_per_carrier);
    const size_t records = words / 2;
    std::vector<uint8_t> body(records * (kRecord - kHeader));
    std::copy(content.messages.begin(), content.messages.end(), body.begin());
    std::copy(content.video.begin(), content.video.end(), body.begin() + static_cast<long>(content.messages.size()));
    const uint32_t start = static_cast<uint32_t>(content.messages.size()) * 32;
    const uint8_t header[kHeader] = {content.number, static_cast<uint8_t>(content.video.size() >> 8), static_cast<uint8_t>(content.video.size()),
                                     static_cast<uint8_t>(start >> 24), static_cast<uint8_t>(start >> 16), static_cast<uint8_t>(start >> 8), static_cast<uint8_t>(start), 0x5a};
    std::vector<uint8_t> coded(words * kCodeBits);
    for (size_t w = 0; w < words; w++)
    {
        uint8_t* word = &coded[w * kCodeBits];
        for (size_t n = 0; n < kInfoBits; n++)
        {
            const size_t at = w * kInfoBits + n;
            const size_t byte = at / 8 % kRecord;
            const uint8_t value = byte < kHeader ? header[byte] : body[at / 8 / kRecord * (kRecord - kHeader) + byte - kHeader];
            const uint8_t bit = static_cast<uint8_t>((value >> (7 - at % 8) & 1) ^ dataScrambler()[(5097 + at) % 32767]);
            word[n] = bit;
        }
        ldpcEncode(word);
    }
    return coded;
}

//===================================================================================
//===================================================================================
// Level of an axis for its bits, first bit first, in Gray code: 000 is the lowest one.
double levelOf(const uint8_t* bits, int count)
{
    int level = 0;
    int before = 0;
    for (int n = 0; n < count; n++)
    {
        before ^= bits[n];
        level = level * 2 + before;
    }
    return 2.0 * level - ((1 << count) - 1);
}

} // namespace

//===================================================================================
//===================================================================================
std::vector<uint64_t> makeRecording(const Content& content, int place, int bits_per_carrier, const Conditions& conditions, std::mt19937& random)
{
    // The points of the block, symbol by symbol.
    const std::vector<uint8_t> coded = codeBlock(content, bits_per_carrier);
    std::vector<uint8_t> on_air(static_cast<size_t>(kBlockSymbols * kDataCarriers * bits_per_carrier));
    for (int i = 0; i < static_cast<int>(coded.size()); i++)
    {
        on_air[static_cast<size_t>(placeOnAir(i, bits_per_carrier))] = coded[static_cast<size_t>(i / kCodeBits * kCodeBits + bitOfWord(i))];
    }
    const double unit = bits_per_carrier == 6 ? std::sqrt(42.0) : bits_per_carrier == 4 ? std::sqrt(10.0) : std::sqrt(2.0);
    const int half = bits_per_carrier / 2;
    std::normal_distribution<double> normal;

    std::array<std::vector<Complex>, 2> received;
    for (std::vector<Complex>& samples : received)
    {
        samples.resize(kSamples);
    }
    const double begin = (kHeaderSymbols + place * kBlockSymbols) * kSymbolUs + conditions.late_us;
    for (int symbol = 0; symbol < kBurstSymbols; symbol++)
    {
        const double symbol_start = symbol * kSymbolUs - begin;
        const int first = std::max(0, static_cast<int>(std::ceil(symbol_start * 20.0)));
        const int last = std::min(kSamples, static_cast<int>(std::ceil((symbol_start + kSymbolUs) * 20.0)));
        if (last <= first)
        {
            continue;
        }
        const Row& row = rowOf(Layout::TwoAntennas, symbol);
        std::vector<Complex> carriers(kCarriers);
        const int pair = symbol / 2;
        const bool odd_pilots = symbol % 2 == 0 ? pair % 3 != 2 : pair % 3 == 2;
        for (size_t k = 0; k < kPilots; k++)
        {
            if (((carrierNumber(row.pilots[k]) & 1) != 0) == odd_pilots)
            {
                carriers[row.pilots[k]] = row.pilot_signs[k];
            }
        }
        const int in_block = symbol - kHeaderSymbols - place * kBlockSymbols;
        const bool ours = in_block >= 0 && in_block < kBlockSymbols;
        const int block_pair = (symbol + kBurstSymbols * 6 - kHeaderSymbols) / 2;
        const int data_row = in_block / 2 * 2 + ((block_pair % 3 != 1) != odd_pilots ? 1 : 0);
        for (size_t d = 0; d < kDataCarriers; d++)
        {
            Complex point;
            if (ours)
            {
                std::array<uint8_t, kMostBits> bits;
                for (int b = 0; b < bits_per_carrier; b++)
                {
                    // All inverted but the first one.
                    const size_t at = static_cast<size_t>((data_row * kDataCarriers + static_cast<int>(d)) * bits_per_carrier + b);
                    bits[static_cast<size_t>(b)] = on_air[at] ^ (b > 0 ? 1 : 0);
                }
                point = Complex(levelOf(bits.data(), half), levelOf(&bits[static_cast<size_t>(half)], half)) / unit;
            }
            else
            {
                point = Complex((random() & 1) != 0 ? 0.7071 : -0.7071, (random() & 1) != 0 ? 0.7071 : -0.7071);
            }
            if (symbol % 2 != 0)
            {
                const bool middle = block_pair % 3 == 1;
                point = std::conj(point) * (middle != odd_pilots ? 1.0 : -1.0);
            }
            carriers[row.data[d]] = point * static_cast<double>(row.data_signs[d]);
        }
        for (int n = 0; n < kCarriers; n++)
        {
            const double frequency = carrierNumber(n) * kCarrierSpacing;
            for (size_t antenna = 0; antenna < 2; antenna++)
            {
                Complex channel = antenna == 0 ? Complex(1.0) : std::polar(0.8, 1.1);
                if (conditions.echoes)
                {
                    channel += std::polar(0.3, 2.0 + 2.0 * static_cast<double>(antenna) - 2.0 * std::numbers::pi * frequency * 60e-9);
                    channel += std::polar(0.12, 3.0 + static_cast<double>(antenna) - 2.0 * std::numbers::pi * frequency * 180e-9);
                }
                // The symbol itself begins behind its prefix.
                const double start_us = first / 20.0 - symbol_start - kPrefix / 22.4;
                Complex value = carriers[static_cast<size_t>(n)] * channel * std::polar(1.0, 2.0 * std::numbers::pi * frequency * start_us * 1e-6);
                const Complex step = std::polar(1.0, 2.0 * std::numbers::pi * frequency / kRate);
                Complex* out = received[antenna].data();
                for (int s = first; s < last; s++)
                {
                    out[s] += value;
                    value *= step;
                }
            }
        }
    }

    std::vector<uint64_t> words(kSamples);
    double walk = 0.0;
    std::array<double, 2> scales = {};
    for (size_t antenna = 0; antenna < 2; antenna++)
    {
        double power = 0.0;
        for (const Complex& sample : received[antenna])
        {
            power += std::norm(sample);
        }
        scales[antenna] = conditions.level / std::sqrt(power / kSamples);
    }
    const double noise = conditions.level * std::pow(10.0, -conditions.noise_db / 20.0) / std::numbers::sqrt2;
    for (int s = 0; s < kSamples; s++)
    {
        walk += conditions.phase_noise / std::sqrt(20.0) * normal(random);
        const Complex turn = std::polar(1.0, walk + 2.0 * std::numbers::pi * std::fmod((conditions.offset_mhz * 1e6 + conditions.carrier_error) / kRate * s, 1.0));
        std::array<uint64_t, 4> values = {};
        for (size_t antenna = 0; antenna < 2; antenna++)
        {
            const Complex value = received[antenna][static_cast<size_t>(s)] * turn * scales[antenna] + Complex(normal(random), normal(random)) * noise;
            values[2 * antenna] = static_cast<uint64_t>(std::lround(std::clamp(value.real(), -2048.0, 2047.0))) & 0xfff;
            values[2 * antenna + 1] = static_cast<uint64_t>(std::lround(std::clamp(value.imag(), -2048.0, 2047.0))) & 0xfff;
        }
        words[static_cast<size_t>(s)] = values[0] | values[1] << 12 | values[3] << 32 | values[2] << 44;
    }
    return words;
}

} // namespace avatar_test
