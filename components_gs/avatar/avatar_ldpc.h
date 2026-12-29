#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "avatar_signal.h"

namespace gs::avatar
{

//===================================================================================
//===================================================================================
// Error correction of the video blocks: the LDPC code of IEEE 802.16e with 2304 bits and rate 1/2, one group of its
// checks inverted. Works on one code word at a time and weighs how sure each bit is.
class LdpcDecoder
{
public:
    // Largest absolute value that a received bit may have.
    static constexpr int kMostSure = 63;

    LdpcDecoder();

    // The received bits: positive is 0, negative is 1, and the size tells how sure that is. 0 for a bit that was not
    // received. To be filled before each correct().
    int8_t* bits() { return m_word.data(); }
    // True when the word fulfils all checks.
    bool correct(int most_rounds);
    // The 144 bytes of information of the corrected word.
    void information(uint8_t* bytes) const;

private:
    std::vector<int8_t> m_word;
    // What each check says about each of its bits.
    std::vector<int8_t> m_messages;
};

//===================================================================================
//===================================================================================
// The quick way for a good signal: takes every bit that is not sure as missing and finds it by the checks in which it is
// the only missing one. Works on up to 64 code words, 16 at once: each number has a bit for each of them. More at once
// would not fit into the first cache of a headset's processor, and all would have to wait for the slowest.
class FillingDecoder
{
public:
    FillingDecoder();

    // Where set() wants a bit of the code words.
    static constexpr size_t placeOf(size_t bit) { return bit / kTurn * kStride + bit % kTurn; }
    // How many code words there are: 16, 32, 48 or 64. To be called before set().
    void begin(size_t words) { m_words = words; }
    // The words in which a bit is missing and those in which it is 1; a missing one has to be 0. Each number has 16 words,
    // and there are `kParts` of them. To be called for all bits before each correct().
    template <size_t kParts>
    void set(size_t place, const uint16_t* missing, const uint16_t* ones)
    {
        uint16_t* to = &m_bits[place];
        for (size_t part = 0; part < kParts; part++, to += kPartSize)
        {
            to[0] = missing[part];
            to[kOnes] = ones[part];
        }
    }
    // Returns those of the words that fulfil all checks.
    uint64_t correct();
    // The 144 bytes of information of each word, one word after the other.
    void information(uint8_t* bytes) const;

private:
    // The code consists of matrices of this size. Behind each there is a copy of the first bits: the checks are done eight
    // at a time, and their bits can then go over the end.
    static constexpr size_t kTurn = 96;
    static constexpr size_t kStride = kTurn + 8;
    static constexpr size_t kOnes = kCodeBits / kTurn * kStride;
    static constexpr size_t kPartSize = 2 * kOnes;
    static constexpr size_t kAtOnce = 16;

    static uint16_t correctPart(uint16_t* missing);

    size_t m_words = 0;
    // For each 16 words the missing bits, then the ones.
    std::vector<uint16_t> m_bits;
};

// Error correction of the beacons: the same code with 576 bits, without inverted checks. Positive is 0, negative is 1,
// and the size tells how sure that is, in any unit. True when the corrected word fulfils all checks.
bool correctShortWord(std::array<float, 576>& word, int most_rounds);

// The 1152 check bits that belong to 1152 bits of information, for tests: one bit per byte, both together in `word`.
void ldpcEncode(uint8_t* word);

} // namespace gs::avatar
