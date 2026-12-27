#pragma once

#include <cstdint>
#include <vector>

#include "avatar_signal.h"

namespace gs::avatar
{

//===================================================================================
//===================================================================================
// Error correction of the video blocks: the LDPC code of IEEE 802.16e with 2304 bits and rate 1/2, one group of its
// checks inverted. Works on 16 code words at once, one in each lane of a vector register.
class LdpcDecoder
{
public:
    static constexpr int kLanes = 16;
    // Largest absolute value that a received bit may have.
    static constexpr int kMostSure = 63;

    LdpcDecoder();

    // Received bits, one after the other with their 16 lanes: positive is 0, negative is 1, and the size tells how sure
    // that is. 0 for a bit that was not received. To be filled before each correct().
    int8_t* bits() { return m_bits.data(); }
    // Corrects them in place. Returns the lanes whose words fulfil all checks.
    uint32_t correct(int most_rounds);

private:
    // One value for each lane.
    std::vector<int8_t> m_bits;
    // What each check says about each of its bits.
    std::vector<int8_t> m_messages;
};

// The 1152 check bits that belong to 1152 bits of information, for tests: one bit per byte, both together in `word`.
void ldpcEncode(uint8_t* word);

} // namespace gs::avatar
