#include "avatar_signal.h"

#include <memory>

namespace gs::avatar
{

namespace
{

#include "avatar_tables.inc"

constexpr int kPilotSequence = 2047;
constexpr int kThird = kCodeBits / 3;

//===================================================================================
//===================================================================================
// Of the signs of the data, one after the other.
const std::vector<uint8_t>& dataSigns()
{
    static const std::vector<uint8_t> s_bits = shiftRegister({1, 1, 1, 0, 1, 1, 0, 1, 1, 1, 0}, {9, 11}, kPilotSequence);
    return s_bits;
}

// The rows of both layouts.
using Rows = std::array<std::array<Row, kBurstSymbols>, 2>;

//===================================================================================
//===================================================================================
// Computes the pilots and the signs of all symbols. The symbols come in pairs. The pilots move by three carriers from
// pair to pair with two antennas, and by six from symbol to symbol with one.
std::unique_ptr<Rows> makeRows()
{
    const std::vector<uint8_t> pilot_bits = shiftRegister({0, 1, 0, 1, 1, 0, 1, 1, 1, 1, 0}, {2, 3, 10, 11}, kPilotSequence);
    auto rows = std::make_unique<Rows>();
    for (int layout = 0; layout < 2; layout++)
    {
        const bool two = layout == static_cast<int>(Layout::TwoAntennas);
        for (int symbol = 0; symbol < kBurstSymbols; symbol++)
        {
            Row& row = (*rows)[static_cast<size_t>(layout)][static_cast<size_t>(symbol)];
            const int pair = symbol / 2;
            const int first = (8 + (two ? 3 * pair : 6 * symbol)) % 9;
            // Part of the pilot sequence that this symbol has. With two antennas the second symbol of a pair has an
            // earlier one, and the last 18 symbols of the burst go on elsewhere.
            const int step = two ? 1364 * pair / 3 - (symbol % 2 != 0 ? 455 : 0) : 682 * symbol / 3;
            const int phase = 1903 + step + (symbol >= 32 ? 231 : 0);
            size_t pilots = 0;
            size_t data = 0;
            for (int n = 0; n < kCarriers; n++)
            {
                const int carrier = carrierNumber(n);
                if ((carrier + 9 * kCarriers) % 9 == first)
                {
                    row.pilots[pilots] = static_cast<uint16_t>(n);
                    const size_t bit = static_cast<size_t>(phase) + pilots;
                    row.pilot_signs[pilots++] = pilot_bits[bit % kPilotSequence] != 0 ? 1.0f : -1.0f;
                    continue;
                }
                row.data[data] = static_cast<uint16_t>(n);
                row.data_signs[data++] = isDataInverted(carrier - symbol % 32) ? -1.0f : 1.0f;
            }
        }
    }
    return rows;
}

} // namespace

//===================================================================================
//===================================================================================
// Maximum length sequences are made that way.
std::vector<uint8_t> shiftRegister(std::vector<uint8_t> first, std::initializer_list<int> lags, size_t count)
{
    first.reserve(count);
    while (first.size() < count)
    {
        uint8_t bit = 0;
        for (const int lag : lags)
        {
            bit ^= first[first.size() - static_cast<size_t>(lag)];
        }
        first.push_back(bit);
    }
    first.resize(count);
    return first;
}

//===================================================================================
//===================================================================================
// The same for every burst.
const Row& rowOf(Layout layout, int symbol)
{
    static const std::unique_ptr<const Rows> s_rows = makeRows();
    return (*s_rows)[static_cast<size_t>(layout)][static_cast<size_t>(symbol)];
}

//===================================================================================
//===================================================================================
bool isDataInverted(int number)
{
    return dataSigns()[static_cast<size_t>((1758 - number + kPilotSequence) % kPilotSequence)] != 0;
}

//===================================================================================
//===================================================================================
// The groups of bits of a carrier are spread over the whole block, and each symbol is filled from its end.
int placeOnAir(int i, int bits_per_carrier)
{
    constexpr int kGroups = kDataCarriers * kBlockSymbols;
    const int group = static_cast<int>(int64_t{5185} * (i / bits_per_carrier) % kGroups);
    const int row = group / kDataCarriers;
    const int carrier = kDataCarriers - 1 - group % kDataCarriers;
    return (row * kDataCarriers + carrier) * bits_per_carrier + bits_per_carrier - 1 - i % bits_per_carrier;
}

//===================================================================================
//===================================================================================
// The three thirds of a code word are mixed alike.
int bitOfWord(int i)
{
    const int in_word = i % kCodeBits;
    return kBitOrder[in_word % kThird] + in_word / kThird * kThird;
}

//===================================================================================
//===================================================================================
const std::vector<uint8_t>& dataScrambler()
{
    static const std::vector<uint8_t> s_bits = shiftRegister(std::vector<uint8_t>(15, 1), {14, 15}, 32767);
    return s_bits;
}

} // namespace gs::avatar
