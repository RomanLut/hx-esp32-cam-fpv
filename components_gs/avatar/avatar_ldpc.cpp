#include "avatar_ldpc.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>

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
// A bit of 16 code words for each of eight checks.
using Eight = uint16_t __attribute__((vector_size(16)));

inline Eight loadEight(const uint16_t* from)
{
#if defined(__ARM_NEON) && !defined(__aarch64__)
    // See loaded() in avatar_vector.h.
    return vld1q_u16(from);
#else
    Eight values;
    std::memcpy(&values, from, sizeof(values));
    return values;
#endif
}

inline void storeEight(uint16_t* to, Eight values)
{
#if defined(__ARM_NEON) && !defined(__aarch64__)
    vst1q_u16(to, values);
#else
    std::memcpy(to, &values, sizeof(values));
#endif
}

// The bits of all eight.
inline uint16_t allBits(Eight a)
{
    std::array<uint64_t, 2> halves;
    std::memcpy(halves.data(), &a, sizeof(a));
    uint64_t bits = halves[0] | halves[1];
    bits |= bits >> 32;
    return static_cast<uint16_t>(bits | bits >> 16);
}

//===================================================================================
//===================================================================================
// Where the checks of a group, eight at a time, find their bits in the numbers of a FillingDecoder.
struct FillingPlaces
{
    static constexpr size_t kAtOnce = 8;
    static constexpr size_t kSteps = kTurn / kAtOnce;
    std::array<std::array<uint16_t, kMostEdges>, kSteps> from = {};
    std::array<uint16_t, kMostEdges> start = {};
    // So many of the first bits of a matrix are written behind its end.
    std::array<uint16_t, kMostEdges> over = {};
};

//===================================================================================
//===================================================================================
// The places of all groups.
std::array<FillingPlaces, kGroups> makeFillingPlaces()
{
    std::array<FillingPlaces, kGroups> all_places = {};
    for (size_t g = 0; g < kGroups; g++)
    {
        const Group& group = s_groups[g];
        FillingPlaces& places = all_places[g];
        for (size_t edge = 0; edge < static_cast<size_t>(group.count); edge++)
        {
            const size_t start = FillingDecoder::placeOf(static_cast<size_t>(group.first_bit[edge]));
            const auto turned = static_cast<size_t>(group.turned[edge]);
            places.start[edge] = static_cast<uint16_t>(start);
            places.over[edge] = static_cast<uint16_t>(turned % FillingPlaces::kAtOnce);
            for (size_t step = 0; step < FillingPlaces::kSteps; step++)
            {
                places.from[step][edge] = static_cast<uint16_t>(start + (turned + step * FillingPlaces::kAtOnce) % kTurn);
            }
        }
    }
    return all_places;
}

const std::array<FillingPlaces, kGroups> s_filling_places = makeFillingPlaces();

//===================================================================================
//===================================================================================
// For each group the others that share bits with it, a bit for each.
constexpr std::array<uint32_t, kGroups> makeNeighbours()
{
    std::array<uint32_t, kGroups> neighbours = {};
    for (size_t a = 0; a < kGroups; a++)
    {
        for (size_t b = 0; b < kGroups; b++)
        {
            for (size_t column = 0; column < kColumns; column++)
            {
                if (a != b && kBase[a][column] >= 0 && kBase[b][column] >= 0)
                {
                    neighbours[a] |= 1u << b;
                }
            }
        }
    }
    return neighbours;
}

constexpr std::array<uint32_t, kGroups> kNeighbours = makeNeighbours();

// In these orders the checks of real recordings, which lack a third of all bits, needed the fewest rounds, 4 and 7 % less
// than one after the other.
constexpr std::array<uint8_t, kGroups> kFillingOrder = {9, 11, 3, 5, 7, 8, 4, 0, 1, 2, 6, 10};
constexpr std::array<uint8_t, kGroups> kAskingOrder = {11, 9, 4, 7, 0, 5, 2, 6, 10, 1, 8, 3};

//===================================================================================
//===================================================================================
// Fills in the bits that are the only missing one of a check of the group. False if there are none.
template <size_t kEdges>
bool fillGroup(const FillingPlaces& places, uint16_t* all_missing, uint16_t* all_ones, uint16_t inverted)
{
    const ptrdiff_t ones_behind = all_ones - all_missing;
    const Eight all_inverted = Eight{} + inverted;
    Eight filled = {};
    for (const std::array<uint16_t, kMostEdges>& from : places.from)
    {
        // The compiler reads `from` again after each number that is stored, as that could have changed it. These it keeps.
        uint16_t* at[kEdges];
        Eight missing[kEdges];
        Eight ones[kEdges];
        Eight any = {};
        Eight several = {};
        Eight sum = all_inverted;
        for (size_t edge = 0; edge < kEdges; edge++)
        {
            at[edge] = all_missing + from[edge];
            missing[edge] = loadEight(at[edge]);
            ones[edge] = loadEight(at[edge] + ones_behind);
            several |= any & missing[edge];
            any |= missing[edge];
            sum ^= ones[edge];
        }
        const Eight single = any & ~several;
        sum &= single;
        filled |= single;
        for (size_t edge = 0; edge < kEdges; edge++)
        {
            storeEight(at[edge], missing[edge] & ~single);
            storeEight(at[edge] + ones_behind, ones[edge] | (sum & missing[edge]));
        }
    }
    if (allBits(filled) == 0)
    {
        return false;
    }
    for (size_t edge = 0; edge < kEdges; edge++)
    {
        for (uint16_t* const all : {all_missing, all_ones})
        {
            uint16_t* const first = all + places.start[edge];
            std::copy_n(first + kTurn, places.over[edge], first);
            std::copy_n(first, FillingPlaces::kAtOnce, first + kTurn);
        }
    }
    return true;
}

//===================================================================================
//===================================================================================
// The words in which a check of the group is not fulfilled.
template <size_t kEdges>
uint16_t wrongWords(const FillingPlaces& places, const uint16_t* ones, uint16_t inverted)
{
    const Eight all_inverted = Eight{} + inverted;
    Eight wrong = {};
    for (const std::array<uint16_t, kMostEdges>& from : places.from)
    {
        Eight sum = all_inverted;
        for (size_t edge = 0; edge < kEdges; edge++)
        {
            sum ^= loadEight(ones + from[edge]);
        }
        wrong |= sum;
    }
    return allBits(wrong);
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
        // See fillGroup().
        int8_t* at[kEdges][kAtOnce];
        Bytes without[kEdges][kAtOnce];
        Bytes sign[kAtOnce] = {inverted, inverted};
        // More than that does not count.
        Bytes least[kAtOnce] = {most, most};
        Bytes second[kAtOnce] = {most, most};
        for (size_t edge = 0; edge < kEdges; edge++)
        {
            for (size_t n = 0; n < kAtOnce; n++)
            {
                at[edge][n] = word + places.from[v + n][edge];
                Bytes bit = load(at[edge][n]);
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
                store(at[edge][n], addSaturated(without[edge][n], said));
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
        for (const size_t g : kAskingOrder)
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
    : m_bits(kPartSize * 64 / kAtOnce)
{
}

//===================================================================================
//===================================================================================
uint64_t FillingDecoder::correct()
{
    uint64_t right = 0;
    uint16_t* missing = m_bits.data();
    for (size_t first = 0; first < m_words; first += kAtOnce, missing += kPartSize)
    {
        right |= static_cast<uint64_t>(correctPart(missing)) << first;
    }
    return right;
}

//===================================================================================
//===================================================================================
// Goes through the checks until nothing more comes out of them. For 16 words, those that are not there are all 0 and wrong,
// as some checks want a 1.
uint16_t FillingDecoder::correctPart(uint16_t* missing)
{
    uint16_t* const ones = missing + kOnes;
    for (size_t start = 0; start < kPartSize; start += kStride)
    {
        std::copy_n(missing + start, kStride - kTurn, missing + start + kTurn);
    }
    const auto missingWords = [missing]
    {
        // Four sums, as the processor would wait for a single one.
        std::array<Eight, 4> words = {};
        static_assert(kOnes % (8 * words.size()) == 0);
        for (size_t n = 0; n < kOnes; n += 8 * words.size())
        {
            for (size_t k = 0; k < words.size(); k++)
            {
                words[k] |= loadEight(missing + n + 8 * k);
            }
        }
        return allBits((words[0] | words[1]) | (words[2] | words[3]));
    };
    const auto invertedOf = [](size_t g) { return static_cast<uint16_t>(g == kInvertedGroup ? 0xffff : 0); };
    uint16_t still_missing = missingWords();
    // A group has nothing more to do until another one that shares bits with it has filled some in.
    uint32_t waiting = (1u << kGroups) - 1;
    while (still_missing != 0 && waiting != 0)
    {
        for (const size_t g : kFillingOrder)
        {
            if ((waiting >> g & 1) == 0)
            {
                continue;
            }
            waiting &= ~(1u << g);
            const FillingPlaces& places = s_filling_places[g];
            const bool filled = s_groups[g].count == kMostEdges ? fillGroup<kMostEdges>(places, missing, ones, invertedOf(g)) : fillGroup<kMostEdges - 1>(places, missing, ones, invertedOf(g));
            if (filled)
            {
                waiting |= kNeighbours[g];
            }
        }
        still_missing = missingWords();
    }
    uint16_t wrong = still_missing;
    for (size_t g = 0; g < kGroups && wrong != 0xffff; g++)
    {
        const FillingPlaces& places = s_filling_places[g];
        wrong |= s_groups[g].count == kMostEdges ? wrongWords<kMostEdges>(places, ones, invertedOf(g)) : wrongWords<kMostEdges - 1>(places, ones, invertedOf(g));
    }
    return static_cast<uint16_t>(~wrong);
}

//===================================================================================
//===================================================================================
// Turns 16 bits of 16 words at a time into 16 bits of each, or 64 bits of all words where the processor has no
// instruction that adds neighbours in all of a vector.
void FillingDecoder::information(uint8_t* bytes) const
{
    constexpr size_t kInfoBytes = kInfoBits / 8;
#if defined(__aarch64__)
    constexpr uint8x16_t kFirstHighest = {128, 64, 32, 16, 8, 4, 2, 1, 128, 64, 32, 16, 8, 4, 2, 1};
    const uint16_t* part = &m_bits[kOnes];
    for (size_t word = 0; word < m_words; word += kAtOnce, part += kPartSize, bytes += kAtOnce * kInfoBytes)
    {
        for (size_t first = 0; first < kInfoBits; first += 16)
        {
            // The lower and the upper eight words of each number.
            const uint8x16x2_t halves = vld2q_u8(reinterpret_cast<const uint8_t*>(part + placeOf(first)));
            for (size_t half = 0; half < 2; half++)
            {
                const auto bitsOf = [&](uint8_t which) { return vandq_u8(vtstq_u8(halves.val[half], vdupq_n_u8(which)), kFirstHighest); };
                const uint8x16_t low = vpaddq_u8(vpaddq_u8(bitsOf(1), bitsOf(2)), vpaddq_u8(bitsOf(4), bitsOf(8)));
                const uint8x16_t high = vpaddq_u8(vpaddq_u8(bitsOf(16), bitsOf(32)), vpaddq_u8(bitsOf(64), bitsOf(128)));
                std::array<uint16_t, 8> two_bytes;
                vst1q_u16(two_bytes.data(), vreinterpretq_u16_u8(vpaddq_u8(low, high)));
                uint8_t* to = bytes + half * 8 * kInfoBytes + first / 8;
                for (const uint16_t& value : two_bytes)
                {
                    std::memcpy(to, &value, sizeof(value));
                    to += kInfoBytes;
                }
            }
        }
    }
#else
    for (size_t first = 0; first < kInfoBits; first += 64)
    {
        uint64_t rows[64] = {};
        const uint16_t* from = &m_bits[kOnes];
        for (size_t word = 0; word < m_words; word += kAtOnce, from += kPartSize)
        {
            for (size_t n = 0; n < 64; n++)
            {
                rows[n] |= static_cast<uint64_t>(from[placeOf(first + n)]) << word;
            }
        }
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
        for (size_t word = 0; word < m_words; word++)
        {
            uint64_t bits = rows[word];
            bits = (bits & 0x5555555555555555ull) << 1 | (bits >> 1 & 0x5555555555555555ull);
            bits = (bits & 0x3333333333333333ull) << 2 | (bits >> 2 & 0x3333333333333333ull);
            bits = (bits & 0x0f0f0f0f0f0f0f0full) << 4 | (bits >> 4 & 0x0f0f0f0f0f0f0f0full);
            std::memcpy(bytes + word * kInfoBytes + first / 8, &bits, sizeof(bits));
        }
    }
#endif
}

//===================================================================================
//===================================================================================
// One check after the other, each with what the ones before have found. The standard makes the matrices of the shorter codes
// from those of the longest: they are turned by less in proportion.
bool correctShortWord(std::array<float, 576>& word, int most_rounds)
{
    constexpr size_t kShortTurn = 24;
    constexpr size_t kChecks = kGroups * kShortTurn;
    using Edges = std::array<size_t, kMostEdges>;
    const auto edgesOf = [](size_t check) { return static_cast<size_t>(s_groups[check / kShortTurn].count); };
    const auto bitsOf = [&edgesOf](size_t check)
    {
        const Group& group = s_groups[check / kShortTurn];
        Edges bits{};
        for (size_t e = 0; e < edgesOf(check); e++)
        {
            const size_t turned = static_cast<size_t>(group.turned[e]) * kShortTurn / kTurn;
            bits[e] = static_cast<size_t>(group.first_bit[e]) / kTurn * kShortTurn + (check + turned) % kShortTurn;
        }
        return bits;
    };
    const auto fits = [&]
    {
        for (size_t check = 0; check < kChecks; check++)
        {
            const Edges bits = bitsOf(check);
            bool odd = false;
            for (size_t e = 0; e < edgesOf(check); e++)
            {
                odd ^= word[bits[e]] < 0.0f;
            }
            if (odd)
            {
                return false;
            }
        }
        return true;
    };
    // What each check said about each of its bits.
    std::array<float, kChecks * kMostEdges> said{};
    for (int round = 0; !fits(); round++)
    {
        if (round == most_rounds)
        {
            return false;
        }
        for (size_t check = 0; check < kChecks; check++)
        {
            const Edges bits = bitsOf(check);
            float* before = &said[check * kMostEdges];
            std::array<float, kMostEdges> others{};
            // The least sure bit limits what the check can say about the others.
            float least = std::numeric_limits<float>::max();
            float second = least;
            size_t least_at = 0;
            bool minus = false;
            for (size_t e = 0; e < edgesOf(check); e++)
            {
                others[e] = word[bits[e]] - before[e];
                minus ^= others[e] < 0.0f;
                const float size = std::abs(others[e]);
                if (size < least)
                {
                    second = least;
                    least = size;
                    least_at = e;
                }
                else
                {
                    second = std::min(second, size);
                }
            }
            constexpr float kTrust = 0.75f;
            for (size_t e = 0; e < edgesOf(check); e++)
            {
                const float size = kTrust * (e == least_at ? second : least);
                before[e] = minus != (others[e] < 0.0f) ? -size : size;
                word[bits[e]] = others[e] + before[e];
            }
        }
    }
    return true;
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
