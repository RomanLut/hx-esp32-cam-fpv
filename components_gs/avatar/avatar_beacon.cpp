#include "avatar_beacon.h"

#include <algorithm>
#include <bit>
#include <bitset>
#include <cmath>
#include <numbers>

#include "avatar_fft.h"
#include "avatar_ldpc.h"
#include "avatar_signal.h"
#include "avatar_vector.h"

namespace gs::avatar
{

namespace
{

#include "avatar_beacon_tables.inc"

using Complex = std::complex<double>;

constexpr double kTurn = 2.0 * std::numbers::pi;

constexpr size_t kBeaconSymbol = kBeaconFft + kBeaconPrefix;
constexpr size_t kFixedSymbols = 3;
static_assert(kFirstBeaconCarriers == kFixedSymbols - 1);
static_assert(kBeaconSamples == kBeaconLead + kBeaconSymbols * kBeaconSymbol);
constexpr size_t kMessageBits = kBeaconMessageBytes * 8;

// The packet: symbols of 3.6 us at 40 MS/s.
constexpr size_t kWifiFft = 128;
constexpr size_t kWifiPrefix = 16;
constexpr size_t kWifiSymbol = kWifiFft + kWifiPrefix;
constexpr double kWifiRate = 40e6;
constexpr size_t kWifiCarriers = 108;
constexpr size_t kWifiCodedBits = kWifiCarriers * 6;
constexpr size_t kWifiBits = kWifiCodedBits / 6 * 5;
// Symbols before the beacon, along it and in all.
constexpr size_t kSymbolsBefore = 2;
constexpr size_t kSymbolsAlong = 261;
constexpr size_t kWifiSymbols = kSymbolsBefore + kSymbolsAlong + 1;
constexpr size_t kServiceBits = 16;
constexpr size_t kTailBits = 6;
constexpr size_t kChecksumBytes = 4;
static_assert(kSymbolsAlong * kWifiSymbol * 7 >= kBeaconSamples * 50);
static_assert(kServiceBits + (kBeaconPacketBytes + kChecksumBytes) * 8 + kTailBits <= kWifiSymbols * kWifiBits);

// 5.6 MS/s to 40 MS/s.
constexpr size_t kUp = 50;
constexpr size_t kDown = 7;

// The packet is a request for WiFi networks to everybody, from an address that nobody has.
constexpr std::array<uint8_t, 24> kPacketHeader = {
    0x40, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x02, 0x41,
    0x56, 0x41, 0x54, 0x52, 0x02, 0x41, 0x56, 0x41, 0x54, 0x52, 0x00, 0x00};

// The bits of one symbol of the packet.
using SymbolBits = std::bitset<kWifiBits>;

//===================================================================================
//===================================================================================
// Number of a carrier of the packet: -58 to 58 without the pilots and the three in the middle.
const std::array<int, kWifiCarriers>& wifiCarriers()
{
    static const std::array<int, kWifiCarriers> s_carriers = []
    {
        std::array<int, kWifiCarriers> carriers{};
        size_t n = 0;
        for (int k = -58; k <= 58; k++)
        {
            const int distance = std::abs(k);
            if (distance > 1 && distance != 11 && distance != 25 && distance != 53)
            {
                carriers[n++] = k;
            }
        }
        return carriers;
    }();
    return s_carriers;
}

//===================================================================================
//===================================================================================
// Which coded bit each place of a symbol gets: the interleaver of 802.11n for 40 MHz and 64QAM.
std::array<size_t, kWifiCodedBits> wifiInterleaver()
{
    constexpr size_t kColumns = 18;
    constexpr size_t kRows = 36;
    constexpr size_t kGroup = 3;
    std::array<size_t, kWifiCodedBits> bit_at{};
    for (size_t k = 0; k < kWifiCodedBits; k++)
    {
        const size_t i = kRows * (k % kColumns) + k / kColumns;
        bit_at[kGroup * (i / kGroup) + (i + kWifiCodedBits - kColumns * i / kWifiCodedBits) % kGroup] = k;
    }
    return bit_at;
}

//===================================================================================
//===================================================================================
// The scrambler of 802.11, x^7 + x^4 + 1.
std::array<uint8_t, 127> wifiScrambler()
{
    std::array<uint8_t, 127> bits{};
    int state = BeaconPacketMaker::kScramblerStart;
    for (uint8_t& bit : bits)
    {
        bit = static_cast<uint8_t>((state >> 6 ^ state >> 3) & 1);
        state = (state << 1 | bit) & 127;
    }
    return bits;
}

//===================================================================================
//===================================================================================
// The three bits that give the value nearest to `value` out of -7, -5 ... 7; the first of them is the lowest one.
unsigned nearestLevel(float value)
{
    const int level = static_cast<int>(std::clamp(std::floor(value / 2.0f) + 4.0f, 0.0f, 7.0f));
    const unsigned gray = static_cast<unsigned>(level ^ (level >> 1));
    return (gray >> 2 & 1u) | (gray & 2u) | (gray & 1u) << 2;
}

//===================================================================================
//===================================================================================
// One symbol of the beacon with its prefix: each carrier has one of two opposite values, turned by `quarters` * 90
// degrees.
void addBeaconSymbol(Fft& fft, const std::array<bool, kBeaconCarriers>& minus, size_t quarters, Complex* out)
{
    constexpr std::array<std::array<float, 2>, 4> kQuarters = {{{1.0f, 0.0f}, {0.0f, 1.0f}, {-1.0f, 0.0f}, {0.0f, -1.0f}}};
    const float size = 1.0f / std::sqrt(static_cast<float>(kBeaconCarriers));
    std::array<float, kBeaconFft> re{};
    std::array<float, kBeaconFft> im{};
    for (size_t k = 0; k < kBeaconCarriers; k++)
    {
        // Carriers -216 to -1 and 1 to 216.
        const size_t bin = k < kBeaconCarriers / 2 ? k + kBeaconFft - kBeaconCarriers / 2 : k - kBeaconCarriers / 2 + 1;
        const float value = minus[k] ? -size : size;
        re[bin] = kQuarters[quarters % 4][0] * value;
        im[bin] = kQuarters[quarters % 4][1] * value;
    }
    // Backward.
    fft.transform(im.data(), re.data());
    for (size_t n = 0; n < kBeaconSymbol; n++)
    {
        const size_t from = (n + kBeaconFft - kBeaconPrefix) % kBeaconFft;
        out[n] = Complex(re[from], im[from]);
    }
}

//===================================================================================
//===================================================================================
// The low-pass filter that makes 40 MS/s out of 5.6 MS/s: tap[phase][n] belongs to the input sample n - kHalf + 1 after
// the last one before the output sample.
struct Interpolator
{
    static constexpr size_t kHalf = 10;
    std::array<std::array<float, 2 * kHalf>, kUp> taps{};

    Interpolator()
    {
        for (size_t phase = 0; phase < kUp; phase++)
        {
            std::array<double, 2 * kHalf> values{};
            double sum = 0.0;
            for (size_t n = 0; n < 2 * kHalf; n++)
            {
                const double x = static_cast<double>(n) - static_cast<double>(kHalf - 1) - static_cast<double>(phase) / kUp;
                const double window = 0.5 + 0.5 * std::cos(std::numbers::pi * std::min(1.0, std::abs(x) / kHalf));
                values[n] = window * (std::abs(x) < 1e-9 ? 1.0 : std::sin(std::numbers::pi * x) / (std::numbers::pi * x));
                sum += values[n];
            }
            std::transform(values.begin(), values.end(), taps[phase].begin(), [sum](double value) { return static_cast<float>(value / sum); });
        }
    }
};

//===================================================================================
//===================================================================================
// Finds the bits of a packet's symbol that give wanted coded bits. A symbol has 648 coded bits but only 540 of its own,
// so not all wishes can be met: those added first count most. Which can be met depends only on the places, not on the
// values, so the equations are solved once for each kind of symbol. The wishes that are the same for all symbols are added
// up then too. What a symbol then costs is one addition of 540 bits for each of the others.
class SymbolSolver
{
public:
    // Wishes that a bit of the packet has a value that is known before.
    void wishBit(size_t bit)
    {
        SymbolBits equation;
        equation.set(bit);
        wish(equation, {Source::Known, bit, 0});
    }

    // Wishes a bit of a carrier: as `point` of the caller tells, or always `value`.
    void wishPoint(size_t place, size_t point)
    {
        wishCoded(place, {Source::Point, point, 0});
    }
    void wishValue(size_t place, bool value)
    {
        wishCoded(place, {value ? Source::One : Source::Zero, 0, 0});
    }

    // To be called after the last wish.
    void solve()
    {
        // From the equations with few bits on: each is left with a single one of the bits it is known for.
        for (size_t bit = 0; bit < kWifiBits; bit++)
        {
            if (m_of_bit[bit] < 0)
            {
                continue;
            }
            Equation& equation = m_equations[static_cast<size_t>(m_of_bit[bit])];
            for (size_t lower = 0; lower < bit; lower++)
            {
                if (equation.bits[lower] && m_of_bit[lower] >= 0)
                {
                    const Equation& other = m_equations[static_cast<size_t>(m_of_bit[lower])];
                    equation.bits ^= other.bits;
                    equation.wishes ^= other.wishes;
                }
            }
        }
        for (size_t n = 0; n < m_wishes.size(); n++)
        {
            const Wish& wish = m_wishes[n];
            SymbolBits effect;
            for (size_t bit = 0; bit < kWifiBits; bit++)
            {
                effect[bit] = m_of_bit[bit] >= 0 && m_equations[static_cast<size_t>(m_of_bit[bit])].wishes[n];
            }
            for (size_t bit = 0; bit < m_of_bits_before.size(); bit++)
            {
                m_of_bits_before[bit] ^= (wish.before >> bit & 1) != 0 ? effect : SymbolBits();
            }
            switch (wish.source)
            {
            case Source::Known:
                m_known.push_back({wish.index, effect});
                break;
            case Source::Point:
                m_points.push_back({wish.index, effect});
                break;
            case Source::One:
                m_always ^= effect;
                break;
            case Source::Zero:
                break;
            }
        }
        m_wishes.clear();
        m_equations.clear();
    }

    // `points`: what wishPoint() refers to. `known`: the bits of the packet from this symbol on. `before`: its last six
    // bits before, the latest in the lowest bit, which still act on the first coded bits.
    SymbolBits bitsFor(const uint8_t* points, const uint8_t* known, unsigned before) const
    {
        SymbolBits bits = m_always;
        for (size_t bit = 0; bit < m_of_bits_before.size(); bit++)
        {
            if ((before >> bit & 1) != 0)
            {
                bits ^= m_of_bits_before[bit];
            }
        }
        for (const Effect& effect : m_known)
        {
            if (known[effect.index] != 0)
            {
                bits ^= effect.bits;
            }
        }
        for (const Effect& effect : m_points)
        {
            if (points[effect.index] != 0)
            {
                bits ^= effect.bits;
            }
        }
        return bits;
    }

private:
    enum class Source
    {
        Known,
        Point,
        Zero,
        One,
    };
    struct Wish
    {
        Source source;
        size_t index;
        unsigned before;
    };
    // The bits that change when the known bit or the point `index` is 1.
    struct Effect
    {
        size_t index;
        SymbolBits bits;
    };
    // The sum of these bits is the sum of these wishes.
    struct Equation
    {
        SymbolBits bits;
        SymbolBits wishes;
    };

    // The coded bit at a place of the symbol, as sum of bits of the packet: convolutional code 133/171, of which 5/6
    // leaves out every other pair in part.
    void wishCoded(size_t place, Wish wish)
    {
        static const std::array<size_t, kWifiCodedBits> s_interleaver = wifiInterleaver();
        constexpr std::array<unsigned, 2> kCode = {0133, 0171};
        struct Kept
        {
            size_t bit;
            size_t code;
        };
        constexpr std::array<Kept, 6> kPuncturing = {{{0, 0}, {0, 1}, {1, 0}, {2, 1}, {3, 0}, {4, 1}}};
        const size_t coded = s_interleaver[place];
        const Kept& kept = kPuncturing[coded % 6];
        const size_t newest = coded / 6 * 5 + kept.bit;
        SymbolBits bits;
        for (size_t delay = 0; delay < 7; delay++)
        {
            if ((kCode[kept.code] >> (6 - delay) & 1) == 0)
            {
                continue;
            }
            if (newest >= delay)
            {
                bits.flip(newest - delay);
            }
            else
            {
                wish.before |= 1u << (delay - newest - 1);
            }
        }
        this->wish(bits, wish);
    }

    // Keeps the wish when it does not follow from the earlier ones.
    void wish(SymbolBits bits, const Wish& wish)
    {
        if (m_wishes.size() == kWifiBits)
        {
            return;
        }
        SymbolBits wishes;
        wishes.set(m_wishes.size());
        for (size_t bit = kWifiBits; bit-- > 0;)
        {
            if (!bits[bit])
            {
                continue;
            }
            if (m_of_bit[bit] < 0)
            {
                m_of_bit[bit] = static_cast<int>(m_equations.size());
                m_equations.push_back({bits, wishes});
                m_wishes.push_back(wish);
                return;
            }
            const Equation& other = m_equations[static_cast<size_t>(m_of_bit[bit])];
            bits ^= other.bits;
            wishes ^= other.wishes;
        }
    }

    std::vector<Wish> m_wishes;
    std::vector<Equation> m_equations;
    // The equation whose highest bit that is, or -1.
    std::array<int, kWifiBits> m_of_bit = []
    {
        std::array<int, kWifiBits> none{};
        none.fill(-1);
        return none;
    }();
    // What solve() finds. The last six bits of the symbol before act on several wishes each.
    std::vector<Effect> m_known;
    std::vector<Effect> m_points;
    std::array<SymbolBits, 6> m_of_bits_before;
    SymbolBits m_always;
};

//===================================================================================
//===================================================================================
// Matrix that gives the carriers `numbers` which come closest to a wave of one symbol: least squares, with a small
// penalty for power. Row by row, one for each carrier.
std::vector<Complex> bestFit(const std::vector<int>& numbers)
{
    constexpr double kPenalty = 0.05;
    const size_t count = numbers.size();
    // The equations (A* A + penalty) X = A*, side by side.
    const size_t width = count + kWifiSymbol;
    std::vector<Complex> m(count * width);
    std::vector<Complex> tones(count * kWifiSymbol);
    for (size_t n = 0; n < tones.size(); n++)
    {
        const int k = numbers[n / kWifiSymbol];
        const double turns = (static_cast<double>(n % kWifiSymbol) - kWifiPrefix) * k / kWifiFft + (k > 0 ? 0.25 : 0.0);
        tones[n] = std::polar(1.0 / std::sqrt(114.0), kTurn * turns);
    }
    const auto tone = [&tones](size_t n, size_t t) { return tones[n * kWifiSymbol + t]; };
    for (size_t row = 0; row < count; row++)
    {
        for (size_t t = 0; t < kWifiSymbol; t++)
        {
            const Complex left = std::conj(tone(row, t));
            m[row * width + count + t] = left;
            for (size_t column = 0; column < count; column++)
            {
                m[row * width + column] += left * tone(column, t);
            }
        }
        m[row * width + row] += kPenalty;
    }
    // The matrix is positive definite, so no rows need to be exchanged.
    for (size_t pivot = 0; pivot < count; pivot++)
    {
        const Complex scale = 1.0 / m[pivot * width + pivot];
        for (size_t column = 0; column < width; column++)
        {
            m[pivot * width + column] *= scale;
        }
        for (size_t row = 0; row < count; row++)
        {
            const Complex factor = m[row * width + pivot];
            for (size_t column = 0; row != pivot && column < width; column++)
            {
                m[row * width + column] -= factor * m[pivot * width + column];
            }
        }
    }
    std::vector<Complex> fit(count * kWifiSymbol);
    for (size_t row = 0; row < count; row++)
    {
        std::copy_n(&m[row * width + count], kWifiSymbol, &fit[row * kWifiSymbol]);
    }
    return fit;
}

//===================================================================================
//===================================================================================
// The way from the samples of the beacon to the carriers of a symbol that follow it, as one matrix: the filter that makes
// 40 MS/s, the turning to the beacon's place in the packet, and the best fit. All of them are sums that depend only on
// where between two samples of the beacon the symbol starts, and there are only 25 such places. Step by step it was five
// times as much work, and a Raspberry Pi 4 needed longer for a packet than a frame lasts: messages for the VTX, which
// consist of several new packets in a row, were always late and never arrived.
class BeaconToCarriers
{
public:
    // Samples of the beacon that a symbol depends on, rounded up to whole vectors.
    static constexpr size_t kInputs = 44;

    // `turns_per_sample`: how far the beacon's place in the packet turns it from one sample at 40 MS/s to the next.
    BeaconToCarriers(const std::vector<int>& numbers, double turns_per_sample, double level) : m_count(numbers.size()), m_values(kStarts * m_count * 2 * kInputs)
    {
        const Interpolator interpolator;
        const std::vector<Complex> fit = bestFit(numbers);
        std::vector<Complex> turned(fit.size());
        for (size_t n = 0; n < fit.size(); n++)
        {
            turned[n] = fit[n] * std::polar(level, kTurn * std::remainder(turns_per_sample * static_cast<double>(n % kWifiSymbol), 1.0));
        }
        for (size_t start = 0; start < kStarts; start++)
        {
            for (size_t n = 0; n < m_count; n++)
            {
                std::array<Complex, kInputs> sums{};
                for (size_t t = 0; t < kWifiSymbol; t++)
                {
                    const size_t place = start * kStartStep + t * kDown;
                    const Complex factor = turned[n * kWifiSymbol + t];
                    for (size_t tap = 0; tap < 2 * Interpolator::kHalf; tap++)
                    {
                        sums[place / kUp + tap] += factor * static_cast<double>(interpolator.taps[place % kUp][tap]);
                    }
                }
                float* values = &m_values[(start * m_count + n) * 2 * kInputs];
                for (size_t input = 0; input < kInputs; input++)
                {
                    values[input] = static_cast<float>(sums[input].real());
                    values[kInputs + input] = static_cast<float>(sums[input].imag());
                }
            }
        }
    }

    // The first of the kInputs samples of the beacon that `symbol` needs, counted from kMargin samples before it.
    static constexpr size_t kMargin = 4 * Interpolator::kHalf;
    static size_t firstInput(size_t symbol) { return kMargin + symbol * kWifiSymbol * kDown / kUp + 1 - Interpolator::kHalf; }

    // Value of the carrier number `n`, before the turn of the first sample of the symbol. `re`, `im`: from firstInput() on.
    std::array<float, 2> carrier(size_t symbol, size_t n, const float* re, const float* im) const
    {
        const size_t start = symbol * kWifiSymbol * kDown % kUp / kStartStep;
        const float* row_re = &m_values[(start * m_count + n) * 2 * kInputs];
        const float* row_im = row_re + kInputs;
        // Four sums: with two, each addition has to wait for the one before.
        Four re_re = {};
        Four im_im = {};
        Four re_im = {};
        Four im_re = {};
        for (size_t input = 0; input < kInputs; input += 4)
        {
            const Four in_re = load(re + input);
            const Four in_im = load(im + input);
            re_re += load(row_re + input) * in_re;
            im_im += load(row_im + input) * in_im;
            re_im += load(row_re + input) * in_im;
            im_re += load(row_im + input) * in_re;
        }
        return {sumOf(re_re - im_im), sumOf(re_im + im_re)};
    }

private:
    // A symbol is 20 and 8/50 samples of the beacon long, so each starts at a multiple of 2/50.
    static constexpr size_t kStartStep = 2;
    static constexpr size_t kStarts = kUp / kStartStep;
    static_assert(kWifiSymbol * kDown % kStartStep == 0 && kUp % kStartStep == 0);
    static_assert((kUp - kStartStep + (kWifiSymbol - 1) * kDown) / kUp + 2 * Interpolator::kHalf <= kInputs);

    size_t m_count;
    // For each start and carrier the real parts, then the imaginary ones.
    std::vector<float> m_values;
};

} // namespace

//===================================================================================
//===================================================================================
// The bytes that are always the same were the same in all beacons that were seen; what they mean is not known.
BeaconMessage makeBeaconMessage(const BeaconContent& content)
{
    const bool connected = content.connected_for >= 0;
    std::vector<uint8_t> element;
    if (connected)
    {
        element = content.command;
        element.resize(std::min<size_t>(element.size(), kBeaconMessageBytes - 25));
    }
    else
    {
        // The clock of the goggles, in us.
        const auto clock = static_cast<uint64_t>(100000.0 + content.number * kFrameUs + 0.5);
        element.push_back(0x23);
        for (int n = 0; n < 8; n++)
        {
            element.push_back(static_cast<uint8_t>(clock >> (8 * n)));
        }
    }
    // This value rises while the connection is young.
    unsigned level = 0;
    if (connected)
    {
        constexpr std::array<int, 6> kLevels = {0x4f38, 0x56b4, 0x5998, 0x5eec, 0x6300, 0x6600};
        constexpr int kStep = 19;
        const size_t step = std::min<size_t>(static_cast<size_t>(content.connected_for / kStep), kLevels.size() - 1);
        const int next = kLevels[std::min(step + 1, kLevels.size() - 1)];
        level = static_cast<unsigned>(kLevels[step] + (next - kLevels[step]) * (content.connected_for % kStep) / kStep) >> 2;
    }
    BeaconMessage message{};
    message[2] = static_cast<uint8_t>(22 + element.size());
    message[3] = connected ? 0xc8 : 0x48;
    message[4] = static_cast<uint8_t>(content.number % 32 << 3);
    message[5] = 0x01;
    message[6] = 0x02;
    message[7] = static_cast<uint8_t>(connected ? content.modulation : 7);
    const int channel = content.channel_mhz - 4900;
    message[8] = static_cast<uint8_t>(channel);
    // No second channel, 20 MHz.
    message[9] = static_cast<uint8_t>(0xf0 | (channel >> 8 & 3));
    message[10] = 0x4f;
    message[11] = static_cast<uint8_t>(level << 2);
    message[12] = static_cast<uint8_t>(level >> 6);
    message[14] = 0xc0;
    message[15] = connected ? 0x03 : 0x06;
    for (size_t n = 0; n < 4; n++)
    {
        message[17 + n] = static_cast<uint8_t>(content.goggles >> (24 - 8 * n));
        message[21 + n] = static_cast<uint8_t>(content.vtx >> (24 - 8 * n));
    }
    std::copy(element.begin(), element.end(), message.begin() + 25);
    return message;
}

//===================================================================================
//===================================================================================
// Whitens the message and adds as many check bits, group by group from all groups of the message.
std::array<uint8_t, 576> codeBeacon(const BeaconMessage& message)
{
    constexpr size_t kGroup = 24;
    constexpr size_t kGroups = kMessageBits / kGroup;
    static const std::vector<uint8_t> s_whitening =
        shiftRegister({0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 0, 1, 1}, {14, 15}, kMessageBits);
    std::array<uint8_t, 2 * kMessageBits> bits{};
    std::array<uint32_t, kGroups> groups{};
    for (size_t n = 0; n < kMessageBits; n++)
    {
        bits[n] = (message[n / 8] >> (7 - n % 8) & 1) ^ s_whitening[n];
        groups[n / kGroup] |= static_cast<uint32_t>(bits[n]) << (n % kGroup);
    }
    for (size_t n = 0; n < kMessageBits; n++)
    {
        const size_t turn = n % kGroup;
        uint32_t sum = 0;
        for (size_t group = 0; group < kGroups; group++)
        {
            const uint32_t row = kBeaconChecks[n / kGroup * kGroups + group];
            sum ^= groups[group] & (row << turn | row >> (kGroup - turn));
        }
        bits[kMessageBits + n] = std::popcount(sum) % 2 != 0;
    }
    return bits;
}

//===================================================================================
//===================================================================================
// The first half are the bits of the message.
std::optional<BeaconMessage> decodeBeacon(std::array<float, 576> values)
{
    constexpr int kMostRounds = 30;
    if (!correctShortWord(values, kMostRounds))
    {
        return {};
    }
    // Whitening again takes it away.
    BeaconMessage whitened{};
    for (size_t n = 0; n < kMessageBits; n++)
    {
        whitened[n / 8] |= static_cast<uint8_t>((values[n] < 0.0f ? 1 : 0) << (7 - n % 8));
    }
    const std::array<uint8_t, 576> plain = codeBeacon(whitened);
    BeaconMessage message{};
    for (size_t n = 0; n < kMessageBits; n++)
    {
        message[n / 8] |= static_cast<uint8_t>(plain[n] << (7 - n % 8));
    }
    return message;
}

//===================================================================================
//===================================================================================
BeaconCarrier beaconCarrier(size_t symbol, size_t carrier)
{
    if (symbol < kFixedSymbols)
    {
        return {true, (kBeaconReference[carrier / 8] >> (carrier % 8) & 1) != 0, 0};
    }
    constexpr uint16_t kFixed = 32768;
    const uint16_t entry = kBeaconMap[(symbol - kFixedSymbols) * kBeaconCarriers + carrier];
    if ((entry & kFixed) != 0)
    {
        return {true, (entry & 1) != 0, 0};
    }
    return {false, (entry >> 10 & 1) != 0, entry & 1023u};
}

//===================================================================================
//===================================================================================
// The four carriers of a coded bit of the only message have two bits of the first message, or of the second one if they are in
// the later symbols. kFirstOfPair tells which of the four, in the order of the symbols and carriers, have the first of the two.
SharedBeaconCarrier sharedBeaconCarrier(size_t symbol, size_t carrier)
{
    constexpr size_t kDataCarriers = (kBeaconSymbols - kFixedSymbols) * kBeaconCarriers;
    static const std::vector<SharedBeaconCarrier> s_carriers = []
    {
        constexpr unsigned kUnknown = 0xf;
        std::vector<SharedBeaconCarrier> carriers(kDataCarriers);
        std::array<unsigned, 576> seen{};
        for (size_t n = 0; n < kDataCarriers; n++)
        {
            const BeaconCarrier only = beaconCarrier(kFixedSymbols + n / kBeaconCarriers, n % kBeaconCarriers);
            if (only.fixed)
            {
                continue;
            }
            const char digit = kFirstOfPair[only.bit % kMessageBits];
            const unsigned first = static_cast<unsigned>(digit <= '9' ? digit - '0' : digit - 'a' + 10);
            SharedBeaconCarrier& shared = carriers[n];
            shared.second_message = only.bit >= kMessageBits;
            shared.or_next = first == kUnknown;
            shared.bit = 2 * (only.bit % kMessageBits) + ((first >> seen[only.bit]++ & 1) != 0 ? 0 : 1);
        }
        return carriers;
    }();
    return s_carriers[(symbol - kFixedSymbols) * kBeaconCarriers + carrier];
}

//===================================================================================
//===================================================================================
// The first three symbols never change; each of the others carries the coded bits several times.
std::vector<Complex> makeBeaconWave(const BeaconMessage& message, BeaconForm form)
{
    constexpr double kHeadScale = 1.0 / 8192.0;
    const std::array<uint8_t, 576> bits = codeBeacon(message);
    const auto bitOf = [&](size_t symbol, size_t carrier, const BeaconCarrier& only)
    {
        if (form == BeaconForm::kOneMessage)
        {
            return bits[only.bit] != 0;
        }
        const size_t bit = sharedBeaconCarrier(symbol, carrier).bit;
        return (bits[bit] != 0) != (bit >= kMessageBits);
    };
    std::vector<Complex> wave(kBeaconSamples);
    constexpr size_t kHeadSamples = std::size(kBeaconHead) / 2;
    static_assert(kHeadSamples == kBeaconLead + (kFixedSymbols - 1) * kBeaconSymbol);
    for (size_t n = 0; n < kHeadSamples; n++)
    {
        wave[n] = Complex(kBeaconHead[2 * n], kBeaconHead[2 * n + 1]) * kHeadScale;
    }
    Fft fft;
    std::array<bool, kBeaconCarriers> minus{};
    for (size_t symbol = kFixedSymbols - 1; symbol < kBeaconSymbols; symbol++)
    {
        for (size_t k = 0; k < kBeaconCarriers; k++)
        {
            const BeaconCarrier carrier = beaconCarrier(symbol, k);
            minus[k] = carrier.minus != (!carrier.fixed && bitOf(symbol, k, carrier));
        }
        addBeaconSymbol(fft, minus, symbol - (kFixedSymbols - 1), &wave[kBeaconLead + symbol * kBeaconSymbol]);
    }
    return wave;
}

//===================================================================================
//===================================================================================
// All that depends only on the beacon's place in the packet.
struct BeaconPacketMaker::Plan
{
    double turns_per_sample = 0.0;
    // Carriers that follow the beacon, and the matrix that finds their values.
    std::vector<size_t> carriers;
    std::optional<BeaconToCarriers> to_carriers;
    // The bits of the packet that are known before, as they go on air.
    std::vector<uint8_t> known;
    std::array<uint8_t, 127> scrambler = wifiScrambler();
    // What it does to each symbol. After 127 symbols it starts anew.
    std::vector<SymbolBits> scrambling;
    // For the first symbol, those beside the beacon, those along it, and the last.
    SymbolSolver first;
    SymbolSolver quiet;
    SymbolSolver along;
    SymbolSolver last;
};

//===================================================================================
//===================================================================================
// The carriers beside the beacon shall be as weak as possible: of each value, the two highest bits of it decide that.
BeaconPacketMaker::BeaconPacketMaker(double offset_hz)
{
    constexpr double kCarrierHz = kWifiRate / kWifiFft;
    constexpr int kReach = 12;
    auto plan = std::make_unique<Plan>();
    plan->turns_per_sample = offset_hz / kWifiRate;
    const int centre = static_cast<int>(std::lround(offset_hz / kCarrierHz));
    std::vector<int> numbers;
    std::vector<bool> follows(kWifiCarriers);
    for (size_t n = 0; n < kWifiCarriers; n++)
    {
        const int number = wifiCarriers()[n];
        if (std::abs(number - centre) <= kReach)
        {
            follows[n] = true;
            plan->carriers.push_back(n);
            numbers.push_back(number);
        }
    }
    // The largest value of 64QAM is 7, their mean power 42. With this the beacon uses them well and few values are cut.
    const double level = 0.3 * std::sqrt(42.0);
    plan->to_carriers.emplace(numbers, plan->turns_per_sample, level);

    plan->known.assign(kWifiSymbols * kWifiBits, 0);
    for (size_t n = 0; n < kPacketHeader.size() * 8; n++)
    {
        plan->known[kServiceBits + n] = kPacketHeader[n / 8] >> (n % 8) & 1;
    }
    for (size_t n = 0; n < kServiceBits + kPacketHeader.size() * 8; n++)
    {
        plan->known[n] ^= plan->scrambler[n % plan->scrambler.size()];
        plan->first.wishBit(n);
    }
    plan->scrambling.resize(plan->scrambler.size());
    for (size_t n = 0; n < plan->scrambling.size() * kWifiBits; n++)
    {
        plan->scrambling[n / kWifiBits][n % kWifiBits] = plan->scrambler[n % plan->scrambler.size()] != 0;
    }
    // The checksum is up to the adapter, and what follows it is 0.
    for (size_t n = kServiceBits + kBeaconPacketBytes * 8; n < kWifiSymbols * kWifiBits; n++)
    {
        plan->last.wishBit(n - (kWifiSymbols - 1) * kWifiBits);
    }
    // The sign of each value matters most, then the second and the third bit.
    for (size_t bit = 0; bit < 3; bit++)
    {
        for (size_t n = 0; n < plan->carriers.size(); n++)
        {
            for (const size_t part : {bit, bit + 3})
            {
                plan->along.wishPoint(plan->carriers[n] * 6 + part, n * 6 + part);
            }
        }
    }
    const auto keepWeak = [&follows](SymbolSolver& solver, bool also_beacon)
    {
        for (const bool in_beacon : {false, true})
        {
            for (size_t n = 0; n < kWifiCarriers; n++)
            {
                for (size_t part = 0; part < 6 && follows[n] == in_beacon && (also_beacon || !in_beacon); part += 3)
                {
                    solver.wishValue(n * 6 + part + 1, true);
                    solver.wishValue(n * 6 + part + 2, false);
                }
            }
        }
    };
    keepWeak(plan->first, true);
    keepWeak(plan->quiet, true);
    keepWeak(plan->along, false);
    keepWeak(plan->last, true);
    for (SymbolSolver* solver : {&plan->first, &plan->quiet, &plan->along, &plan->last})
    {
        solver->solve();
    }
    m_plan = std::move(plan);
}

BeaconPacketMaker::~BeaconPacketMaker() = default;

//===================================================================================
//===================================================================================
// Symbol by symbol: the beacon as it has to look there, the carriers that come closest, the points nearest to them, the
// bits that give these points, and the content that the scrambler makes into these bits.
std::vector<uint8_t> BeaconPacketMaker::make(const BeaconMessage& message) const
{
    const std::vector<Complex> beacon = makeBeaconWave(message);
    // A symbol depends on samples a little before and behind it.
    constexpr size_t kMargin = BeaconToCarriers::kMargin;
    std::vector<float> beacon_re(beacon.size() + 2 * kMargin);
    std::vector<float> beacon_im(beacon.size() + 2 * kMargin);
    for (size_t n = 0; n < beacon.size(); n++)
    {
        beacon_re[kMargin + n] = static_cast<float>(beacon[n].real());
        beacon_im[kMargin + n] = static_cast<float>(beacon[n].imag());
    }
    // All bits of the symbols, with room for a whole word at the end.
    std::vector<uint8_t> air(kWifiSymbols * kWifiBits / 8 + 72);
    std::vector<uint8_t> points(m_plan->carriers.size() * 6);
    unsigned before = 0;
    for (size_t symbol = 0; symbol < kWifiSymbols; symbol++)
    {
        const bool along = symbol >= kSymbolsBefore && symbol < kSymbolsBefore + kSymbolsAlong;
        if (along)
        {
            const size_t number = symbol - kSymbolsBefore;
            const size_t input = BeaconToCarriers::firstInput(number);
            const double turns = m_plan->turns_per_sample * static_cast<double>(number * kWifiSymbol);
            const Complex first = std::polar(1.0, kTurn * std::remainder(turns, 1.0));
            const auto first_re = static_cast<float>(first.real());
            const auto first_im = static_cast<float>(first.imag());
            for (size_t n = 0; n < m_plan->carriers.size(); n++)
            {
                const auto [re, im] = m_plan->to_carriers->carrier(number, n, &beacon_re[input], &beacon_im[input]);
                const unsigned bits = nearestLevel(re * first_re - im * first_im) | nearestLevel(re * first_im + im * first_re) << 3;
                for (size_t bit = 0; bit < 6; bit++)
                {
                    points[n * 6 + bit] = bits >> bit & 1;
                }
            }
        }
        const SymbolSolver& solver = along                        ? m_plan->along
                                     : symbol == 0                ? m_plan->first
                                     : symbol == kWifiSymbols - 1 ? m_plan->last
                                                                  : m_plan->quiet;
        const size_t first_bit = symbol * kWifiBits;
        const SymbolBits bits = solver.bitsFor(points.data(), &m_plan->known[first_bit], before);
        before = 0;
        for (size_t n = 1; n <= 6; n++)
        {
            before |= static_cast<unsigned>(bits[kWifiBits - n]) << (n - 1);
        }
        // The bits of a symbol fill a whole number of half bytes. The lowest bit of a byte is the first on air.
        static_assert(kWifiBits % 4 == 0);
        const SymbolBits plain = bits ^ m_plan->scrambling[symbol % m_plan->scrambling.size()];
        constexpr SymbolBits kLowest(~0ull);
        for (size_t n = 0; n < kWifiBits; n += 64)
        {
            const uint64_t word = (plain >> n & kLowest).to_ullong();
            const size_t bit = first_bit + n;
            for (size_t byte = 0; byte < 9; byte++)
            {
                air[bit / 8 + byte] |= static_cast<uint8_t>(byte < 8 ? word << (bit % 8) >> (8 * byte) : bit % 8 == 0 ? 0 : word >> (64 - bit % 8));
            }
        }
    }
    return {air.begin() + kServiceBits / 8, air.begin() + kServiceBits / 8 + kBeaconPacketBytes};
}

} // namespace gs::avatar
