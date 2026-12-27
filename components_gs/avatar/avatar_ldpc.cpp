#include "avatar_ldpc.h"

#include <algorithm>
#include <array>
#include <cstring>

#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#elif defined(__SSE4_1__)
#include <smmintrin.h>
#endif

namespace gs::avatar
{

namespace
{

constexpr int kTurn = 96;
constexpr int kGroups = 12;
constexpr int kColumns = 2 * kGroups;
// Each check has 6 or 7 bits.
constexpr int kMostEdges = 7;
// Checks of this group come out as 1 with this transmitter.
constexpr int kInvertedGroup = 5;

// The base matrix of the standard: how far the unit matrix at each place is turned, -1 for none. The second half is the
// same for all codes of the standard: two diagonals, and one column that closes them.
constexpr int8_t kBase[kGroups][kColumns] = {
    {-1, 94, 73, -1, -1, -1, -1, -1, 55, 83, -1, -1, 7, 0, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1},
    {-1, 27, -1, -1, -1, 22, 79, 9, -1, -1, -1, 12, -1, 0, 0, -1, -1, -1, -1, -1, -1, -1, -1, -1},
    {-1, -1, -1, 24, 22, 81, -1, 33, -1, -1, -1, 0, -1, -1, 0, 0, -1, -1, -1, -1, -1, -1, -1, -1},
    {61, -1, 47, -1, -1, -1, -1, -1, 65, 25, -1, -1, -1, -1, -1, 0, 0, -1, -1, -1, -1, -1, -1, -1},
    {-1, -1, 39, -1, -1, -1, 84, -1, -1, 41, 72, -1, -1, -1, -1, -1, 0, 0, -1, -1, -1, -1, -1, -1},
    {-1, -1, -1, -1, 46, 40, -1, 82, -1, -1, -1, 79, 0, -1, -1, -1, -1, 0, 0, -1, -1, -1, -1, -1},
    {-1, -1, 95, 53, -1, -1, -1, -1, -1, 14, 18, -1, -1, -1, -1, -1, -1, -1, 0, 0, -1, -1, -1, -1},
    {-1, 11, 73, -1, -1, -1, 2, -1, -1, 47, -1, -1, -1, -1, -1, -1, -1, -1, -1, 0, 0, -1, -1, -1},
    {12, -1, -1, -1, 83, 24, -1, 43, -1, -1, -1, 51, -1, -1, -1, -1, -1, -1, -1, -1, 0, 0, -1, -1},
    {-1, -1, -1, -1, -1, 94, -1, 59, -1, -1, 70, 72, -1, -1, -1, -1, -1, -1, -1, -1, -1, 0, 0, -1},
    {-1, -1, 7, 65, -1, -1, -1, -1, 39, 49, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, 0, 0},
    {43, -1, -1, -1, -1, 66, -1, 41, -1, -1, -1, 26, 7, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, 0},
};

//===================================================================================
//===================================================================================
// The matrices of one group of checks that are there.
struct Group
{
    int count = 0;
    std::array<int, kMostEdges> first_bit = {};
    std::array<int, kMostEdges> turned = {};
    // Of its messages.
    int first_message = 0;

    // The bit of an edge of one check of the group.
    int bit(int edge, int check) const
    {
        const size_t e = static_cast<size_t>(edge);
        const int place = check + turned[e];
        return first_bit[e] + (place < kTurn ? place : place - kTurn);
    }
};

//===================================================================================
//===================================================================================
// The base matrix without its empty places.
std::array<Group, kGroups> makeGroups()
{
    std::array<Group, kGroups> groups = {};
    int message = 0;
    for (int g = 0; g < kGroups; g++)
    {
        Group& group = groups[static_cast<size_t>(g)];
        group.first_message = message;
        for (int column = 0; column < kColumns; column++)
        {
            if (kBase[g][column] >= 0)
            {
                group.first_bit[static_cast<size_t>(group.count)] = column * kTurn;
                group.turned[static_cast<size_t>(group.count)] = kBase[g][column];
                group.count++;
            }
        }
        message += group.count * kTurn;
    }
    return groups;
}

const std::array<Group, kGroups> s_groups = makeGroups();

//===================================================================================
//===================================================================================
// Number of messages of all checks.
size_t messageCount()
{
    const Group& last = s_groups.back();
    return static_cast<size_t>(last.first_message + last.count * kTurn);
}

// 16 signed bytes. Masks have all bits of a byte set or none.
#if defined(__aarch64__) || defined(__ARM_NEON)
using Bytes = int8x16_t;
inline Bytes load(const int8_t* from) { return vld1q_s8(from); }
inline void store(int8_t* to, Bytes a) { vst1q_s8(to, a); }
inline Bytes all(int8_t value) { return vdupq_n_s8(value); }
inline Bytes addSaturated(Bytes a, Bytes b) { return vqaddq_s8(a, b); }
inline Bytes subSaturated(Bytes a, Bytes b) { return vqsubq_s8(a, b); }
inline Bytes absolute(Bytes a) { return vqabsq_s8(a); }
inline Bytes smaller(Bytes a, Bytes b) { return vminq_s8(a, b); }
inline Bytes larger(Bytes a, Bytes b) { return vmaxq_s8(a, b); }
inline Bytes exclusive(Bytes a, Bytes b) { return veorq_s8(a, b); }
inline Bytes either(Bytes a, Bytes b) { return vorrq_s8(a, b); }
inline Bytes negative(Bytes a) { return vshrq_n_s8(a, 7); }
inline Bytes equal(Bytes a, Bytes b) { return vreinterpretq_s8_u8(vceqq_s8(a, b)); }
inline Bytes choose(Bytes mask, Bytes a, Bytes b) { return vbslq_s8(vreinterpretq_u8_s8(mask), a, b); }
inline Bytes threeQuarters(Bytes a) { return vsubq_s8(a, vshrq_n_s8(a, 2)); }
#elif defined(__SSE4_1__)
using Bytes = __m128i;
inline Bytes load(const int8_t* from) { return _mm_loadu_si128(reinterpret_cast<const __m128i*>(from)); }
inline void store(int8_t* to, Bytes a) { _mm_storeu_si128(reinterpret_cast<__m128i*>(to), a); }
inline Bytes all(int8_t value) { return _mm_set1_epi8(value); }
inline Bytes addSaturated(Bytes a, Bytes b) { return _mm_adds_epi8(a, b); }
inline Bytes subSaturated(Bytes a, Bytes b) { return _mm_subs_epi8(a, b); }
inline Bytes absolute(Bytes a) { return _mm_abs_epi8(_mm_max_epi8(a, _mm_set1_epi8(-127))); }
inline Bytes smaller(Bytes a, Bytes b) { return _mm_min_epi8(a, b); }
inline Bytes larger(Bytes a, Bytes b) { return _mm_max_epi8(a, b); }
inline Bytes exclusive(Bytes a, Bytes b) { return _mm_xor_si128(a, b); }
inline Bytes either(Bytes a, Bytes b) { return _mm_or_si128(a, b); }
inline Bytes negative(Bytes a) { return _mm_cmpgt_epi8(_mm_setzero_si128(), a); }
inline Bytes equal(Bytes a, Bytes b) { return _mm_cmpeq_epi8(a, b); }
inline Bytes choose(Bytes mask, Bytes a, Bytes b) { return _mm_blendv_epi8(b, a, mask); }
inline Bytes threeQuarters(Bytes a) { return _mm_sub_epi8(a, _mm_and_si128(_mm_srli_epi16(a, 2), _mm_set1_epi8(0x3f))); }
#else
//===================================================================================
//===================================================================================
// For compilers without vector instructions.
struct Bytes
{
    int8_t v[LdpcDecoder::kLanes];
};
template <typename F>
inline Bytes each(F f)
{
    Bytes r;
    for (int n = 0; n < LdpcDecoder::kLanes; n++)
    {
        r.v[n] = static_cast<int8_t>(f(n));
    }
    return r;
}
inline int saturated(int a) { return std::clamp(a, -128, 127); }
inline Bytes load(const int8_t* from) { return each([&](int n) { return from[n]; }); }
inline void store(int8_t* to, Bytes a) { std::memcpy(to, a.v, sizeof(a.v)); }
inline Bytes all(int8_t value) { return each([&](int) { return value; }); }
inline Bytes addSaturated(Bytes a, Bytes b) { return each([&](int n) { return saturated(a.v[n] + b.v[n]); }); }
inline Bytes subSaturated(Bytes a, Bytes b) { return each([&](int n) { return saturated(a.v[n] - b.v[n]); }); }
inline Bytes absolute(Bytes a) { return each([&](int n) { return saturated(a.v[n] < 0 ? -a.v[n] : a.v[n]); }); }
inline Bytes smaller(Bytes a, Bytes b) { return each([&](int n) { return std::min(a.v[n], b.v[n]); }); }
inline Bytes larger(Bytes a, Bytes b) { return each([&](int n) { return std::max(a.v[n], b.v[n]); }); }
inline Bytes exclusive(Bytes a, Bytes b) { return each([&](int n) { return a.v[n] ^ b.v[n]; }); }
inline Bytes either(Bytes a, Bytes b) { return each([&](int n) { return a.v[n] | b.v[n]; }); }
inline Bytes negative(Bytes a) { return each([&](int n) { return a.v[n] < 0 ? -1 : 0; }); }
inline Bytes equal(Bytes a, Bytes b) { return each([&](int n) { return a.v[n] == b.v[n] ? -1 : 0; }); }
inline Bytes choose(Bytes mask, Bytes a, Bytes b) { return each([&](int n) { return mask.v[n] != 0 ? a.v[n] : b.v[n]; }); }
inline Bytes threeQuarters(Bytes a) { return each([&](int n) { return a.v[n] - (a.v[n] >> 2); }); }
#endif

//===================================================================================
//===================================================================================
// The lanes whose byte is not zero.
uint32_t lanesSet(Bytes a)
{
    int8_t bytes[LdpcDecoder::kLanes];
    store(bytes, a);
    uint32_t lanes = 0;
    for (int n = 0; n < LdpcDecoder::kLanes; n++)
    {
        lanes |= bytes[n] != 0 ? 1u << n : 0;
    }
    return lanes;
}

constexpr uint32_t kAllLanes = (1u << LdpcDecoder::kLanes) - 1;

//===================================================================================
//===================================================================================
// Calls `run(first, count, bits)` for the checks of a group in pieces in which the bits of every edge lie one after the
// other in memory: `bits` are those of the first check of the piece.
template <int kEdges, typename Bits, typename Run>
inline void forRuns(const Group& group, Bits* all_bits, Run run)
{
    int first = 0;
    while (first < kTurn)
    {
        int count = kTurn - first;
        std::array<Bits*, kEdges> bits;
        for (int edge = 0; edge < kEdges; edge++)
        {
            const int turned = group.turned[static_cast<size_t>(edge)];
            const int until = first + turned < kTurn ? kTurn - turned : kTurn;
            count = std::min(count, until - first);
            bits[static_cast<size_t>(edge)] = all_bits + group.bit(edge, first) * LdpcDecoder::kLanes;
        }
        run(first, count, bits);
        first += count;
    }
}

//===================================================================================
//===================================================================================
// The lanes with a check of the group that is not fulfilled. A bit of value 0 is not known, so a check with one is not,
// whatever the others say.
template <int kEdges>
Bytes wrongLanes(const Group& group, const int8_t* all_bits, Bytes inverted)
{
    const Bytes zero = all(0);
    Bytes wrong = zero;
    forRuns<kEdges>(group, all_bits, [&](int, int count, const std::array<const int8_t*, kEdges>& bits)
    {
        for (int at = 0; at < count * LdpcDecoder::kLanes; at += LdpcDecoder::kLanes)
        {
            Bytes sum = inverted;
            Bytes unknown = zero;
            for (int edge = 0; edge < kEdges; edge++)
            {
                const Bytes bit = load(bits[static_cast<size_t>(edge)] + at);
                sum = exclusive(sum, bit);
                unknown = either(unknown, equal(bit, zero));
            }
            wrong = either(wrong, either(negative(sum), unknown));
        }
    });
    return wrong;
}

//===================================================================================
//===================================================================================
// Each check tells its bits what they must be as far as its other bits are right, as sure as the least sure of them.
template <int kEdges>
void askChecks(const Group& group, int8_t* all_bits, int8_t* messages, Bytes inverted)
{
    const Bytes most = all(LdpcDecoder::kMostSure);
    forRuns<kEdges>(group, all_bits, [&](int first, int count, const std::array<int8_t*, kEdges>& bits)
    {
        int8_t* message = messages + first * kEdges * LdpcDecoder::kLanes;
        for (int at = 0; at < count * LdpcDecoder::kLanes; at += LdpcDecoder::kLanes, message += kEdges * LdpcDecoder::kLanes)
        {
            Bytes without[kEdges];
            Bytes size[kEdges];
            Bytes sign = inverted;
            // More than that does not count.
            Bytes least = most;
            Bytes second = least;
            for (int edge = 0; edge < kEdges; edge++)
            {
                without[edge] = subSaturated(load(bits[static_cast<size_t>(edge)] + at), load(message + edge * LdpcDecoder::kLanes));
                size[edge] = absolute(without[edge]);
                sign = exclusive(sign, without[edge]);
                second = smaller(second, larger(least, size[edge]));
                least = smaller(least, size[edge]);
            }
            const Bytes from_others = threeQuarters(least);
            const Bytes from_least = threeQuarters(second);
            for (int edge = 0; edge < kEdges; edge++)
            {
                const Bytes value = choose(equal(size[edge], least), from_least, from_others);
                const Bytes flip = negative(exclusive(sign, without[edge]));
                const Bytes said = subSaturated(exclusive(value, flip), flip);
                store(message + edge * LdpcDecoder::kLanes, said);
                store(bits[static_cast<size_t>(edge)] + at, addSaturated(without[edge], said));
            }
        }
    });
}

} // namespace

//===================================================================================
//===================================================================================
// Reserves the memory.
LdpcDecoder::LdpcDecoder()
    : m_bits(static_cast<size_t>(kCodeBits) * kLanes), m_messages(messageCount() * kLanes)
{
}

//===================================================================================
//===================================================================================
// Goes through the checks group by group. The bits take in at once what a group says, so the next one works with it
// already.
uint32_t LdpcDecoder::correct(int most_rounds)
{
    std::fill(m_messages.begin(), m_messages.end(), static_cast<int8_t>(0));
    for (int round = 0;; round++)
    {
        // As long as there is another round, one wrong check is enough to know that it is needed.
        const bool last = round == most_rounds;
        Bytes wrong = all(0);
        bool right = true;
        for (int g = 0; g < kGroups && (right || last); g++)
        {
            const Group& group = s_groups[static_cast<size_t>(g)];
            const Bytes inverted = all(g == kInvertedGroup ? -1 : 0);
            wrong = either(wrong, group.count == kMostEdges ? wrongLanes<kMostEdges>(group, m_bits.data(), inverted) : wrongLanes<kMostEdges - 1>(group, m_bits.data(), inverted));
            right = lanesSet(wrong) == 0;
        }
        if (right || last)
        {
            return ~lanesSet(wrong) & kAllLanes;
        }
        for (int g = 0; g < kGroups; g++)
        {
            const Group& group = s_groups[static_cast<size_t>(g)];
            const Bytes inverted = all(g == kInvertedGroup ? -1 : 0);
            int8_t* messages = &m_messages[static_cast<size_t>(group.first_message) * kLanes];
            group.count == kMostEdges ? askChecks<kMostEdges>(group, m_bits.data(), messages, inverted) : askChecks<kMostEdges - 1>(group, m_bits.data(), messages, inverted);
        }
    }
}

//===================================================================================
//===================================================================================
// The sum of all groups of checks leaves only the first check group of the column that closes the diagonals; the others
// follow one after the other.
void ldpcEncode(uint8_t* word)
{
    std::array<std::array<uint8_t, kTurn>, kGroups> sums = {};
    std::array<uint8_t, kTurn> first = {};
    for (int g = 0; g < kGroups; g++)
    {
        for (int check = 0; check < kTurn; check++)
        {
            uint8_t sum = g == kInvertedGroup ? 1 : 0;
            for (int column = 0; column < kGroups; column++)
            {
                if (kBase[g][column] >= 0)
                {
                    sum ^= word[column * kTurn + (check + kBase[g][column]) % kTurn];
                }
            }
            sums[static_cast<size_t>(g)][static_cast<size_t>(check)] = sum;
            first[static_cast<size_t>(check)] ^= sum;
        }
    }
    uint8_t* checks = word + kInfoBits;
    std::copy(first.begin(), first.end(), checks);
    for (int g = 0; g + 1 < kGroups; g++)
    {
        for (int check = 0; check < kTurn; check++)
        {
            uint8_t sum = sums[static_cast<size_t>(g)][static_cast<size_t>(check)];
            sum ^= g > 0 ? checks[g * kTurn + check] : 0;
            sum ^= kBase[g][kGroups] >= 0 ? checks[(check + kBase[g][kGroups]) % kTurn] : 0;
            checks[(g + 1) * kTurn + check] = sum;
        }
    }
}

} // namespace gs::avatar
