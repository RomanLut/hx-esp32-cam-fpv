#include "avatar_ldpc.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <tuple>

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

// Bits or checks in a vector register.
constexpr int kWide = 16;
// Vectors of the 96 bits or checks of a matrix.
constexpr int kVectors = kTurn / kWide;
// The bits of a matrix, and the first 16 once more behind them: a vector of turned bits can then go over the end.
constexpr int kStride = kTurn + kWide;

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
#if defined(__aarch64__)
inline bool anySet(Bytes a) { return vmaxvq_u8(vreinterpretq_u8_s8(a)) != 0; }
#else
inline bool anySet(Bytes a)
{
    const int64x2_t halves = vreinterpretq_s64_s8(a);
    return (vgetq_lane_s64(halves, 0) | vgetq_lane_s64(halves, 1)) != 0;
}
#endif
// The signs of 16 values as two bytes, the first value highest in each.
inline uint32_t negatives(Bytes a)
{
    static const uint8_t kWeights[16] = {128, 64, 32, 16, 8, 4, 2, 1, 128, 64, 32, 16, 8, 4, 2, 1};
    const uint8x16_t bits = vandq_u8(vreinterpretq_u8_s8(vshrq_n_s8(a, 7)), vld1q_u8(kWeights));
    uint8x8_t sums = vpadd_u8(vget_low_u8(bits), vget_high_u8(bits));
    sums = vpadd_u8(sums, sums);
    sums = vpadd_u8(sums, sums);
    return static_cast<uint32_t>(vget_lane_u8(sums, 0)) | static_cast<uint32_t>(vget_lane_u8(sums, 1)) << 8;
}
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
inline bool anySet(Bytes a) { return _mm_testz_si128(a, a) == 0; }
inline uint32_t negatives(Bytes a)
{
    const __m128i order = _mm_setr_epi8(7, 6, 5, 4, 3, 2, 1, 0, 15, 14, 13, 12, 11, 10, 9, 8);
    return static_cast<uint32_t>(_mm_movemask_epi8(_mm_shuffle_epi8(a, order)));
}
#else
//===================================================================================
//===================================================================================
// For compilers without vector instructions.
struct Bytes
{
    int8_t v[kWide];
};
template <typename F>
inline Bytes each(F f)
{
    Bytes r;
    for (int n = 0; n < kWide; n++)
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
inline bool anySet(Bytes a) { return std::any_of(std::begin(a.v), std::end(a.v), [](int8_t value) { return value != 0; }); }
inline uint32_t negatives(Bytes a)
{
    uint32_t signs = 0;
    for (int n = 0; n < kWide; n++)
    {
        signs |= a.v[n] < 0 ? 1u << (n / 8 * 8 + 7 - n % 8) : 0;
    }
    return signs;
}
#endif

//===================================================================================
//===================================================================================
// Calls `run(count, bits)` for the checks of a group in pieces in which the bits of every edge lie one after the other:
// `bits` are those of the first check of the piece.
template <size_t kEdges, typename Run>
inline void forRuns(const Group& group, Run run)
{
    int first = 0;
    while (first < kTurn)
    {
        int count = kTurn - first;
        std::array<size_t, kEdges> bits;
        for (size_t edge = 0; edge < kEdges; edge++)
        {
            const int turned = group.turned[edge];
            count = std::min(count, first + turned < kTurn ? kTurn - turned - first : 2 * kTurn - turned - first);
            bits[edge] = static_cast<size_t>(group.bit(static_cast<int>(edge), first));
        }
        run(static_cast<size_t>(count), bits);
        first += count;
    }
}

//===================================================================================
//===================================================================================
// Fills in the bits that are the only missing one of a check of the group.
template <size_t kEdges>
void fillGroup(const Group& group, uint64_t* all_missing, uint64_t* all_ones, uint64_t inverted)
{
    forRuns<kEdges>(group, [&](size_t count, const std::array<size_t, kEdges>& bits)
    {
        for (size_t check = 0; check < count; check++)
        {
            uint64_t missing[kEdges];
            uint64_t any = 0;
            uint64_t several = 0;
            for (size_t edge = 0; edge < kEdges; edge++)
            {
                missing[edge] = all_missing[bits[edge] + check];
                several |= any & missing[edge];
                any |= missing[edge];
            }
            const uint64_t single = any & ~several;
            if (single == 0)
            {
                continue;
            }
            uint64_t sum = inverted;
            for (size_t edge = 0; edge < kEdges; edge++)
            {
                sum ^= all_ones[bits[edge] + check];
            }
            sum &= single;
            for (size_t edge = 0; edge < kEdges; edge++)
            {
                all_ones[bits[edge] + check] |= sum & missing[edge];
                all_missing[bits[edge] + check] = missing[edge] & ~single;
            }
        }
    });
}

//===================================================================================
//===================================================================================
// The words in which a check of the group is not fulfilled.
template <size_t kEdges>
uint64_t wrongWords(const Group& group, const uint64_t* ones, uint64_t inverted)
{
    uint64_t wrong = 0;
    forRuns<kEdges>(group, [&](size_t count, const std::array<size_t, kEdges>& bits)
    {
        for (size_t check = 0; check < count; check++)
        {
            uint64_t sum = inverted;
            for (size_t edge = 0; edge < kEdges; edge++)
            {
                sum ^= ones[bits[edge] + check];
            }
            wrong |= sum;
        }
    });
    return wrong;
}

//===================================================================================
//===================================================================================
// Where the vectors of the checks of a group find their bits in a word, and which bytes of the first vector of a matrix
// were written behind its end.
struct Places
{
    std::array<std::array<uint16_t, kMostEdges>, kVectors> from = {};
    std::array<uint16_t, kMostEdges> start = {};
    alignas(16) int8_t over[kMostEdges][kWide] = {};
};

//===================================================================================
//===================================================================================
// The places of all groups.
std::array<Places, kGroups> makePlaces()
{
    std::array<Places, kGroups> all_places = {};
    for (size_t g = 0; g < kGroups; g++)
    {
        const Group& group = s_groups[g];
        for (size_t edge = 0; edge < static_cast<size_t>(group.count); edge++)
        {
            const int start = group.first_bit[edge] / kTurn * kStride;
            all_places[g].start[edge] = static_cast<uint16_t>(start);
            for (int v = 0; v < kVectors; v++)
            {
                all_places[g].from[static_cast<size_t>(v)][edge] = static_cast<uint16_t>(start + (group.turned[edge] + v * kWide) % kTurn);
            }
            for (int n = 0; n < group.turned[edge] % kWide; n++)
            {
                all_places[g].over[edge][n] = -1;
            }
        }
    }
    return all_places;
}

const std::array<Places, kGroups> s_places = makePlaces();

//===================================================================================
//===================================================================================
// Is a check of the group not fulfilled? A bit of value 0 is not known, so a check with one is not, whatever the others
// say.
template <int kEdges>
bool wrongGroup(const Places& places, const int8_t* word, Bytes inverted)
{
    const Bytes zero = all(0);
    Bytes wrong = zero;
    for (size_t v = 0; v < kVectors; v++)
    {
        Bytes sum = inverted;
        for (size_t edge = 0; edge < kEdges; edge++)
        {
            const Bytes bit = load(word + places.from[v][edge]);
            sum = exclusive(sum, bit);
            wrong = either(wrong, equal(bit, zero));
        }
        wrong = either(wrong, negative(sum));
    }
    return anySet(wrong);
}

//===================================================================================
//===================================================================================
// Each check tells its bits what they must be as far as its other bits are right, as sure as the least sure of them. In
// the first round there is nothing yet that it said before. Two vectors at once keep the processor busy while it waits
// for results.
template <int kEdges, bool kFirst>
void askGroup(const Places& places, int8_t* word, int8_t* messages, Bytes inverted)
{
    const Bytes most = all(LdpcDecoder::kMostSure);
    constexpr size_t kAtOnce = 2;
    for (size_t v = 0; v < kVectors; v += kAtOnce, messages += kAtOnce * kEdges * kWide)
    {
        Bytes without[kEdges][kAtOnce];
        Bytes sign[kAtOnce] = {inverted, inverted};
        // More than that does not count.
        Bytes least[kAtOnce] = {most, most};
        Bytes second[kAtOnce] = {most, most};
        for (size_t edge = 0; edge < kEdges; edge++)
        {
            for (size_t n = 0; n < kAtOnce; n++)
            {
                Bytes bit = load(word + places.from[v + n][edge]);
                if constexpr (!kFirst)
                {
                    bit = subSaturated(bit, load(messages + (edge * kAtOnce + n) * kWide));
                }
                without[edge][n] = bit;
                const Bytes size = absolute(bit);
                sign[n] = exclusive(sign[n], bit);
                second[n] = smaller(second[n], larger(least[n], size));
                least[n] = smaller(least[n], size);
            }
        }
        const Bytes from_others[kAtOnce] = {threeQuarters(least[0]), threeQuarters(least[1])};
        const Bytes from_least[kAtOnce] = {threeQuarters(second[0]), threeQuarters(second[1])};
        for (size_t edge = 0; edge < kEdges; edge++)
        {
            for (size_t n = 0; n < kAtOnce; n++)
            {
                const Bytes value = choose(equal(absolute(without[edge][n]), least[n]), from_least[n], from_others[n]);
                const Bytes flip = negative(exclusive(sign[n], without[edge][n]));
                const Bytes said = subSaturated(exclusive(value, flip), flip);
                store(messages + (edge * kAtOnce + n) * kWide, said);
                store(word + places.from[v + n][edge], addSaturated(without[edge][n], said));
            }
        }
    }
    for (size_t edge = 0; edge < kEdges; edge++)
    {
        int8_t* first = word + places.start[edge];
        const Bytes bits = choose(load(places.over[edge]), load(first + kTurn), load(first));
        store(first, bits);
        store(first + kTurn, bits);
    }
}

} // namespace

//===================================================================================
//===================================================================================
// Reserves the memory.
LdpcDecoder::LdpcDecoder()
    : m_word(static_cast<size_t>(kColumns * kStride)), m_messages(messageCount())
{
}

//===================================================================================
//===================================================================================
// Goes through the checks group by group. The bits take in at once what a group says, so the next one works with it
// already. One word at a time: it and its messages fit into the fastest memory of the processor, and no word waits for
// another that needs more rounds.
bool LdpcDecoder::correct(int most_rounds)
{
    int8_t* word = m_word.data();
    // The bits go where the checks want them. From the last matrix on, as each moves to a higher place.
    for (size_t column = kColumns; column-- > 0;)
    {
        int8_t* to = word + column * kStride;
        std::memmove(to, word + column * kTurn, kTurn);
        store(to + kTurn, load(to));
    }
    for (int round = 0;; round++)
    {
        bool right = true;
        for (size_t g = 0; g < kGroups && right; g++)
        {
            const Bytes inverted = all(g == kInvertedGroup ? -1 : 0);
            right = !(s_groups[g].count == kMostEdges ? wrongGroup<kMostEdges>(s_places[g], word, inverted) : wrongGroup<kMostEdges - 1>(s_places[g], word, inverted));
        }
        if (right || round == most_rounds)
        {
            return right;
        }
        for (size_t g = 0; g < kGroups; g++)
        {
            const Bytes inverted = all(g == kInvertedGroup ? -1 : 0);
            int8_t* messages = &m_messages[static_cast<size_t>(s_groups[g].first_message)];
            if (s_groups[g].count == kMostEdges)
            {
                round == 0 ? askGroup<kMostEdges, true>(s_places[g], word, messages, inverted) : askGroup<kMostEdges, false>(s_places[g], word, messages, inverted);
            }
            else
            {
                round == 0 ? askGroup<kMostEdges - 1, true>(s_places[g], word, messages, inverted) : askGroup<kMostEdges - 1, false>(s_places[g], word, messages, inverted);
            }
        }
    }
}

//===================================================================================
//===================================================================================
// The first half of the word, eight bits in a byte, the first one highest.
void LdpcDecoder::information(uint8_t* bytes) const
{
    for (size_t column = 0; column < kGroups; column++)
    {
        for (size_t v = 0; v < kVectors; v++, bytes += 2)
        {
            const uint32_t signs = negatives(load(&m_word[column * kStride + v * kWide]));
            bytes[0] = static_cast<uint8_t>(signs);
            bytes[1] = static_cast<uint8_t>(signs >> 8);
        }
    }
}

//===================================================================================
//===================================================================================
// Reserves the memory.
FillingDecoder::FillingDecoder()
    : m_missing(kCodeBits), m_ones(kCodeBits)
{
}

//===================================================================================
//===================================================================================
// Goes through the checks until nothing more comes out of them.
uint64_t FillingDecoder::correct(uint64_t words)
{
    const auto missingWords = [this]
    {
        uint64_t missing = 0;
        size_t count = 0;
        for (const uint64_t bit : m_missing)
        {
            missing |= bit;
            count += static_cast<size_t>(std::popcount(bit));
        }
        return std::pair(missing, count);
    };
    auto [missing, count] = missingWords();
    while (missing != 0)
    {
        for (size_t g = 0; g < kGroups; g++)
        {
            const uint64_t inverted = g == kInvertedGroup ? words : 0;
            s_groups[g].count == kMostEdges ? fillGroup<kMostEdges>(s_groups[g], m_missing.data(), m_ones.data(), inverted)
                                            : fillGroup<kMostEdges - 1>(s_groups[g], m_missing.data(), m_ones.data(), inverted);
        }
        const size_t before = count;
        std::tie(missing, count) = missingWords();
        if (count == before)
        {
            break;
        }
    }
    uint64_t wrong = missing;
    for (size_t g = 0; g < kGroups; g++)
    {
        const uint64_t inverted = g == kInvertedGroup ? words : 0;
        wrong |= s_groups[g].count == kMostEdges ? wrongWords<kMostEdges>(s_groups[g], m_ones.data(), inverted)
                                                 : wrongWords<kMostEdges - 1>(s_groups[g], m_ones.data(), inverted);
    }
    return words & ~wrong;
}

//===================================================================================
//===================================================================================
// Turns 64 bits of all words at a time into 64 bits of each.
void FillingDecoder::information(size_t words, uint8_t* bytes) const
{
    constexpr size_t kInfoBytes = kInfoBits / 8;
    for (size_t first = 0; first < kInfoBits; first += 64)
    {
        uint64_t rows[64];
        std::copy_n(&m_ones[first], 64, rows);
        // Swaps halves of the square, then those of the halves and so on. The first bit ends up highest in its byte.
        uint64_t mask = 0x00000000ffffffffull;
        for (size_t size = 32; size != 0; size >>= 1, mask ^= mask << size)
        {
            for (size_t row = 0; row < 64; row = (row + size + 1) & ~size)
            {
                const uint64_t swap = ((rows[row] >> size) ^ rows[row + size]) & mask;
                rows[row] ^= swap << size;
                rows[row + size] ^= swap;
            }
        }
        for (size_t word = 0; word < words; word++)
        {
            uint64_t bits = rows[word];
            bits = (bits & 0x5555555555555555ull) << 1 | (bits >> 1 & 0x5555555555555555ull);
            bits = (bits & 0x3333333333333333ull) << 2 | (bits >> 2 & 0x3333333333333333ull);
            bits = (bits & 0x0f0f0f0f0f0f0f0full) << 4 | (bits >> 4 & 0x0f0f0f0f0f0f0f0full);
            std::memcpy(bytes + word * kInfoBytes + first / 8, &bits, sizeof(bits));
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
