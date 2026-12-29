#include "avatar_test_signal.h"

#include <algorithm>
#include <array>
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

// 20 MS/s.
constexpr double kPerUs = 20.0;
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

//===================================================================================
//===================================================================================
// What both antennas receive around the centre of the signal, without noise: `count` samples, `per_us` in a microsecond,
// the first one `delay_us` after the start of the recording. The mean power is 1.
std::array<std::vector<Complex>, 2> makeSignal(const Content& content, int place, int bits_per_carrier, const Conditions& conditions, double per_us, double delay_us, int count,
                                               std::mt19937& random)
{
    // The points of the block, symbol by symbol.
    const std::vector<uint8_t> coded = codeBlock(content, bits_per_carrier);
    std::vector<uint8_t> on_air(static_cast<size_t>(kBlockSymbols * kDataCarriers * bits_per_carrier));
    for (int i = 0; i < static_cast<int>(coded.size()); i++)
    {
        on_air[static_cast<size_t>(placeOnAir(i, bits_per_carrier))] = coded[static_cast<size_t>(i / kCodeBits * kCodeBits + bitOfWord(i))];
    }
    if (conditions.answer)
    {
        const int width = conditions.repeated ? 768 : 1536;
        const int stride = conditions.repeated ? 2593 : 5185;
        for (int i = 0; i < width * kBlockSymbols; ++i)
        {
            const int at = stride * i % (width * kBlockSymbols);
            const int d = at / width * kDataCarriers + width - 1 - at % width;
            on_air[d] = coded[i / kCodeBits * kCodeBits + bitOfWord(i)];
            if (conditions.repeated)
            {
                on_air[d + width] = on_air[d];
            }
        }
    }
    const double unit = bits_per_carrier == 6 ? std::sqrt(42.0) : bits_per_carrier == 4 ? std::sqrt(10.0) : std::sqrt(2.0);
    const int half = bits_per_carrier / 2;

    std::array<std::vector<Complex>, 2> received;
    for (std::vector<Complex>& samples : received)
    {
        samples.resize(static_cast<size_t>(count));
    }
    const double begin = (kHeaderSymbols + place * kBlockSymbols) * kSymbolUs + conditions.late_us + delay_us;
    for (int symbol = 0; symbol < kBurstSymbols; symbol++)
    {
        const double symbol_start = symbol * kSymbolUs - begin;
        const int first = std::max(0, static_cast<int>(std::ceil(symbol_start * per_us)));
        const int last = std::min(count, static_cast<int>(std::ceil((symbol_start + kSymbolUs) * per_us)));
        if (last <= first)
        {
            continue;
        }
        const bool pairs = !conditions.one_antenna_layout;
        const Row& row = rowOf(pairs ? Layout::TwoAntennas : Layout::OneAntenna, symbol);
        const int pair = symbol / 2;
        // Each antenna of the VTX has its own half of the pilots, and sends the other one of the two symbols of data.
        for (size_t sender = 0; sender < (conditions.second_antenna > 0.0 ? 2 : 1); sender++)
        {
            std::vector<Complex> carriers(kCarriers);
            const bool odd_pilots = (symbol % 2 == 0 ? pair % 3 != 2 : pair % 3 == 2) != (sender == 1);
            for (size_t k = 0; k < kPilots; k++)
            {
                if (!pairs || ((carrierNumber(row.pilots[k]) & 1) != 0) == odd_pilots)
                {
                    carriers[row.pilots[k]] = row.pilot_signs[k];
                }
            }
            const int in_block = symbol - kHeaderSymbols - place * kBlockSymbols;
            const bool ours = in_block >= 0 && in_block < kBlockSymbols;
            const int block_pair = (symbol + kBurstSymbols * 6 - kHeaderSymbols) / 2;
            const int data_row = !pairs ? in_block : in_block / 2 * 2 + ((block_pair % 3 != 1) != odd_pilots ? 1 : 0);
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
                    if (conditions.answer)
                    {
                        point = Complex(on_air[data_row * kDataCarriers + d] ? 1.0 : -1.0, 0.0);
                    }
                }
                else
                {
                    point = Complex((random() & 1) != 0 ? 0.7071 : -0.7071, (random() & 1) != 0 ? 0.7071 : -0.7071);
                }
                if (pairs && symbol % 2 != 0)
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
                    if (sender == 1)
                    {
                        // Another way to each receiving antenna.
                        channel = conditions.second_antenna * (antenna == 0 ? std::polar(0.9, 2.0) : std::polar(1.0, -1.5));
                        if (conditions.echoes)
                        {
                            channel += conditions.second_antenna * std::polar(0.35, 0.5 - static_cast<double>(antenna) - 2.0 * std::numbers::pi * frequency * 90e-9);
                        }
                    }
                    // The symbol itself begins behind its prefix.
                    const double start_us = first / per_us - symbol_start - kPrefix / 22.4;
                    Complex value = carriers[static_cast<size_t>(n)] * channel * std::polar(1.0, 2.0 * std::numbers::pi * frequency * start_us * 1e-6);
                    const Complex step = std::polar(1.0, 2.0 * std::numbers::pi * frequency / (per_us * 1e6));
                    Complex* out = received[antenna].data();
                    for (int s = first; s < last; s++)
                    {
                        out[s] += value;
                        value *= step;
                    }
                }
            }
        }
    }

    for (std::vector<Complex>& samples : received)
    {
        double power = 0.0;
        for (const Complex& sample : samples)
        {
            power += std::norm(sample);
        }
        const double scale = 1.0 / std::sqrt(power / count);
        std::transform(samples.begin(), samples.end(), samples.begin(), [scale](Complex sample) { return sample * scale; });
    }
    return received;
}

//===================================================================================
//===================================================================================
// Noise of the 20 MHz around the centre of the signal, at times between the samples that it is given at.
class BandNoise
{
public:
    BandNoise(size_t count, double level, std::mt19937& random) : m_values(count + 2 * kReach)
    {
        std::normal_distribution<double> normal(0.0, level);
        std::generate(m_values.begin(), m_values.end(), [&] { return Complex(normal(random), normal(random)); });
    }

    // `fraction`, 0 to 1, after the sample number n.
    Complex at(size_t n, double fraction) const
    {
        Complex sum;
        for (int k = -kReach + 1; k <= kReach; k++)
        {
            const double x = std::numbers::pi * (fraction - k);
            const double sinc = std::abs(x) < 1e-9 ? 1.0 : std::sin(x) / x;
            sum += sinc * (0.5 + 0.5 * std::cos(x / (kReach + 1))) * m_values[static_cast<size_t>(static_cast<int>(n) + kReach + k - 1)];
        }
        return sum;
    }

private:
    static constexpr int kReach = 16;
    std::vector<Complex> m_values;
};

//===================================================================================
//===================================================================================
// How the centre of the signal turned since the start of the recording, without the noise of its phase.
double turnAt(const Conditions& conditions, double time_us)
{
    return 2.0 * std::numbers::pi * std::fmod((conditions.offset_mhz + conditions.carrier_error * 1e-6) * time_us, 1.0);
}

} // namespace

//===================================================================================
//===================================================================================
std::vector<uint64_t> makeRecording(const Content& content, int place, int bits_per_carrier, const Conditions& conditions, std::mt19937& random)
{
    const std::array<std::vector<Complex>, 2> received = makeSignal(content, place, bits_per_carrier, conditions, kPerUs, 0.0, kSamples, random);
    std::normal_distribution<double> normal;
    std::vector<uint64_t> words(kSamples);
    double walk = 0.0;
    const double noise = std::pow(10.0, -conditions.noise_db / 20.0) / std::numbers::sqrt2;
    for (int s = 0; s < kSamples; s++)
    {
        walk += conditions.phase_noise / std::sqrt(kPerUs) * normal(random);
        const Complex turn = std::polar(1.0, walk + turnAt(conditions, s / kPerUs));
        std::array<uint64_t, 4> values = {};
        for (size_t antenna = 0; antenna < 2; antenna++)
        {
            const Complex value = static_cast<double>(conditions.level) * (received[antenna][static_cast<size_t>(s)] * turn + Complex(normal(random), normal(random)) * noise);
            values[2 * antenna] = static_cast<uint64_t>(std::lround(std::clamp(value.real(), -2048.0, 2047.0))) & 0xfff;
            values[2 * antenna + 1] = static_cast<uint64_t>(std::lround(std::clamp(value.imag(), -2048.0, 2047.0))) & 0xfff;
        }
        words[static_cast<size_t>(s)] = values[0] | values[1] << 12 | values[3] << 32 | values[2] << 44;
    }
    return words;
}

//===================================================================================
//===================================================================================
std::vector<uint64_t> makePiece(const Content& content, int place, int bits_per_carrier, const Conditions& conditions, std::mt19937& random, gs::avatar::PieceFormat format)
{
    const bool one = format == gs::avatar::PieceFormat::OneAntenna;
    constexpr int kWords = 8192;
    constexpr double kWordsPerUs = 10.0;
    constexpr double kBetweenUs = 6.25e-3;
    std::normal_distribution<double> normal;
    std::vector<uint64_t> words(kWords);
    std::vector<double> walk(kWords);
    for (size_t n = 1; n < walk.size(); n++)
    {
        walk[n] = walk[n - 1] + conditions.phase_noise / std::sqrt(kWordsPerUs) * normal(random);
    }
    const double level = conditions.level / (one ? 4.0 : 5.0);
    // It comes through the filter in front of the converters, so it is much the same in both samples of a word.
    const double noise_level = std::pow(10.0, -conditions.noise_db / 20.0) / std::numbers::sqrt2;
    const std::array<BandNoise, 2> noise = {BandNoise(2 * kWords, noise_level, random), BandNoise(2 * kWords, noise_level, random)};
    // Both samples of a word are of the same signal.
    const std::mt19937 content_random = random;
    for (const bool early : {false, true})
    {
        const double delay_us = early ? 0.0 : kBetweenUs;
        std::mt19937 same_random = content_random;
        const std::array<std::vector<Complex>, 2> received = makeSignal(content, place, bits_per_carrier, conditions, kWordsPerUs, delay_us, kWords, same_random);
        for (size_t n = 0; n < words.size(); n++)
        {
            const Complex turn = std::polar(1.0, walk[n] + turnAt(conditions, static_cast<double>(n) / kWordsPerUs + delay_us));
            for (size_t antenna = 0; antenna < (one ? 1 : 2); antenna++)
            {
                const Complex value = level * (received[antenna][n] + noise[antenna].at(2 * n, delay_us * kPerUs)) * turn;
                std::array<double, 2> parts = {value.real() + 1.5, 1.05 * value.imag() + 0.04 * value.real() - 2.0};
                if (one)
                {
                    constexpr double kNoise = 0.8;
                    constexpr double kWrong = 0.025;
                    std::uniform_real_distribution<double> chance;
                    if (!early && chance(random) < kWrong)
                    {
                        parts[1] += chance(random) < 0.5 ? 64.0 : -64.0;
                    }
                    for (size_t part = 0; part < parts.size(); part++)
                    {
                        const auto bits = static_cast<uint64_t>(std::lround(std::clamp(parts[part] + kNoise * normal(random), -512.0, 511.0))) & 0x3ff;
                        words[n] |= bits << (10 * part + (early ? 0 : 32));
                    }
                    continue;
                }
                for (size_t part = 0; part < parts.size(); part++)
                {
                    const auto byte = static_cast<uint8_t>(static_cast<int8_t>(std::lround(std::clamp(parts[part], -128.0, 127.0))));
                    words[n] |= static_cast<uint64_t>(byte) << (8 * (part + (early ? 2 : 0) + 4 * antenna));
                }
            }
        }
    }
    return words;
}

} // namespace avatar_test
