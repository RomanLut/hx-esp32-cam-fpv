#pragma once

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
// the only missing one. Works on up to 64 code words at once, one in each bit of a number.
class FillingDecoder
{
public:
    FillingDecoder();

    // For each bit of the code words, those words in which it is missing and those in which it is 1. A missing one has to
    // be 0. To be filled before each correct().
    uint64_t* missing() { return m_missing.data(); }
    uint64_t* ones() { return m_ones.data(); }
    // Returns those of the words that fulfil all checks.
    uint64_t correct(uint64_t words);
    // The 144 bytes of information of each word, one word after the other.
    void information(size_t words, uint8_t* bytes) const;

private:
    std::vector<uint64_t> m_missing;
    std::vector<uint64_t> m_ones;
};

// The 1152 check bits that belong to 1152 bits of information, for tests: one bit per byte, both together in `word`.
void ldpcEncode(uint8_t* word);

} // namespace gs::avatar
