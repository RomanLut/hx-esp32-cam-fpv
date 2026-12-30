#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "avatar_fft.h"
#include "avatar_half.h"
#include "avatar_ldpc.h"
#include "avatar_signal.h"
#include "avatar_unfolder.h"

namespace gs::avatar
{

//===================================================================================
//===================================================================================
// What the words of a piece hold, see Unfolder.
enum class PieceFormat
{
    // Of an RTL8822B.
    BothAntennas,
    // Of an RTL8822E.
    OneAntenna,
};

// Rate of the recordings of the receiver.
constexpr double kRecordingRate = 20e6;

// Values of all carriers, or of those with data. Copies of whole vectors may write behind the last one.
constexpr size_t kSpare = 16;
using CarrierValues = std::array<float, kCarriers + kSpare>;
using DataValues = std::array<float, kDataCarriers + kSpare>;

//===================================================================================
//===================================================================================
// Values of all carriers with zeros before and behind, for what looks at the neighbours of each carrier or runs a
// little ahead or behind.
class PaddedValues
{
public:
    static constexpr size_t kPad = 32;

    PaddedValues()
    {
        std::fill_n(m_values.begin(), kPad, 0.0f);
        clearEnd();
    }
    float* data() { return &m_values[kPad]; }
    const float* data() const { return &m_values[kPad]; }
    float& operator[](size_t n) { return m_values[kPad + n]; }
    float operator[](size_t n) const { return m_values[kPad + n]; }
    // After a copy that wrote too much.
    void clearEnd() { std::fill_n(m_values.end() - kPad, kPad, 0.0f); }

private:
    alignas(16) std::array<float, kPad + kCarriers + kPad> m_values;
};

//===================================================================================
//===================================================================================
// One block of a burst, as far as it was received.
struct Block
{
    // Its place in the burst, 0 to 3, and how many of its symbols were in the recording.
    int place = 0;
    int symbols = 0;
    int bits_per_carrier = 0;
    // Code words that could be corrected, of 8 for each bit per carrier.
    int words = 0;
    // Distance of the received points from where they should be, in dB: -10 is bad, -30 very good.
    float error_db = 0.0f;
    // All words are right and the content makes sense.
    bool complete = false;
    // Counts the blocks of the stream. The VTX sends each one more than once, in another order.
    uint8_t number = 0;
    // A piece of the H.265 stream, cut anywhere.
    std::vector<uint8_t> video;
    // Messages of the VTX, see avatar_messages.h.
    std::vector<uint8_t> messages;
};

//===================================================================================
//===================================================================================
// What was found in a recording.
struct Reception
{
    // A signal with symbols of the right length is there: how much their starts repeat their ends, 0 to 1.
    float repetition = 0.0f;
    // The pilots were found. How well they match, 0 to 1.
    bool synced = false;
    float pilots = 0.0f;
    // The signal's centre against where it is expected, in carriers (10.9 kHz).
    double offset = 0.0;
    // Where the burst starts, in samples at 20 MS/s from the start of the recording; negative when that was before.
    double burst_start = 0.0;
    // Root mean square of the samples of each antenna.
    std::array<float, 2> levels = {};
    // Shape of the received points: 1.0 for 2 or 4 of them, 1.3 to 1.4 for more. The VTX sends video with 4 or more and
    // everything before that with 2.
    float shape = 0.0f;
    // A BPSK reply before video starts. During binding its identity is in Block::messages.
    bool answer = false;
    std::vector<Block> blocks;
    // Of a piece with two antennas: only one of them was used, as that was enough.
    bool one_antenna = false;
    // The first way was not enough, one antenna or both, so this piece is worse than others.
    bool second_try = false;
};

//===================================================================================
//===================================================================================
// Finds the signal of an Avatar VTX in a recording of 819 us, 16384 samples in the format of an RTL8822E or a piece of the
// converters' samples, and gives the blocks that it holds. That is at most one: a block takes 1234 us. Its code still corrects what is missing when 8
// of its 12 symbols are there.
//
// Keeps what it learned about the modulation from one recording to the next. One object for each thread.
class RecordingDecoder
{
public:
    // The signal's centre lies so far above the frequency that the adapter is tuned to, in whole MHz. A recording holds
    // 20 MHz, so what is further away than 10 MHz comes out on the other side; nothing is lost with that.
    explicit RecordingDecoder(int offset_mhz);

    // Samples in the format of the RTL8822E: antenna A with I in bits 0-11 and Q in 12-23, B with I in 44-55 and Q in
    // 32-43. `offset` is what the last recordings had, in carriers. Without it the signal is searched, up to 200 kHz to
    // each side; that takes much longer.
    Reception decode(const uint64_t* samples, size_t count, std::optional<double> offset);

    // The same for a piece of Unfolder::kWords words, see there. `start` is where the burst is expected to begin, as in
    // Reception::burst_start; the signal is found faster then, and also when that is wrong. Of two antennas, one alone is
    // tried first when that is worth it.
    Reception decodePiece(const uint64_t* words, std::optional<double> offset, std::optional<double> start, PieceFormat format = PieceFormat::BothAntennas);

    // Only binding needs the ID in the BPSK replies before video.
    void readReplies(bool enabled) { m_read_replies = enabled; }

    // Bits for each carrier that the VTX was asked to send. Blocks that cannot be read are rarely tried with others then.
    // Not for a VTX that changes them from burst to burst.
    void expectBits(int bits_per_carrier) { m_asked_bits = bits_per_carrier; }

    // Symbols that a block needs to be tried.
    static constexpr int kSymbolsNeeded = 8;

private:
    // Real and imaginary parts of all carriers in use.
    struct Carriers
    {
        PaddedValues re;
        PaddedValues im;
    };
    struct SymbolPlace
    {
        // Counted from the first one in the recording.
        int number = 0;
        // The samples were taken so much earlier than the symbol starts, which turns the carriers.
        int early = 0;
        // The first of them.
        size_t from = 0;
    };
    // A received symbol: its spectrum at each antenna, from carrier -1024 on.
    struct Symbol
    {
        SymbolPlace place;
        std::array<std::vector<float>, 2> re;
        std::array<std::vector<float>, 2> im;
    };
    // How the received pilots turn from each one to the next. Nothing has a value at first: there are nine for each symbol
    // when a burst is searched, and clearing them would be 28 KB.
    struct Turns
    {
        std::array<float, 2> power;
        // For each half of the pilots and each antenna.
        std::array<std::array<std::array<float, kPilots / 2>, 2>, 2> re;
        std::array<std::array<std::array<float, kPilots / 2>, 2>, 2> im;
    };
    // Where the pilots were found.
    struct Match
    {
        float quality = 0.0f;
        Layout layout = Layout::TwoAntennas;
        int shift = 0;
        // Of the burst, for the first received one.
        int symbol = 0;
    };
    // What was received at the places of the pilots at each antenna. A little more for whole vectors.
    struct Pilots
    {
        std::array<std::array<float, kPilots + kSpare>, 2> re;
        std::array<std::array<float, kPilots + kSpare>, 2> im;
    };
    // The equalized data carriers of a symbol, and how sure each is.
    struct Points
    {
        DataValues re;
        DataValues im;
        DataValues trust;
        // To be multiplied with re and im.
        std::array<float, 2> signs;
        // Which symbol of the block they are.
        int row;
    };
    // A pair of symbols from both antennas of the VTX, as far as it was received: the sums for the best estimate of the two
    // symbols of data in it, for each carrier. One is sent by each antenna first, then the other one, in part mirrored.
    struct Pair
    {
        // How strongly each of the two symbols came in, how much one looks like the other, and what was received of each.
        std::array<CarrierValues, 2> power;
        CarrierValues alike_re;
        CarrierValues alike_im;
        std::array<CarrierValues, 2> sum_re;
        std::array<CarrierValues, 2> sum_im;
        int symbols = 0;
    };
    // How alike the turns between the pilots of each half are in some symbols, and their power.
    struct Halves
    {
        std::array<float, 2> same = {};
        std::array<float, 2> power = {};
    };
    // How many antennas the VTX uses for the layout with two.
    enum class Senders
    {
        Unknown,
        One,
        Both,
    };
    // What a line of m_quantized is. The bits of a carrier each have a part of their own there, which consists of a stretch
    // for each code word, and a line has the same place in all stretches of its part.
    struct LinePlace
    {
        // Which bit of a word it is, and its place in m_filling.
        uint16_t bit;
        uint16_t filling;
        // Where the first word has it. Each word lies one stretch behind the one before it, and goes round at the end.
        uint16_t stretch;
    };
    // Whether a quick way is worth trying: one that failed several times is left out for a while.
    class QuickWay
    {
    public:
        bool pays();
        void tried(bool worked);

    private:
        int m_failures = 0;
        int m_rest = 0;
    };

    //===================================================================================
    //===================================================================================
    // Tracks whether one antenna is enough and which one needs less error correction.
    class OneAntennaWay
    {
    public:
        // Otherwise both are to be used.
        bool isNext();
        void tried(bool worked);
        void prefer(size_t antenna) { m_antenna = antenna; }
        size_t antenna() const { return m_antenna; }

    private:
        // The part of the tries that worked, over the last ten or so.
        float m_worked = kAfterRest;
        size_t m_antenna = 0;
        int m_rest = 0;
        uint32_t m_count = 0;

        static constexpr float kAfterRest = 0.85f;
    };

    void resample(const uint64_t* samples, size_t count, std::array<float, 2>& levels);
    // What m_re and m_im hold, or m_piece_re and m_piece_im. `quick`: only where the burst is expected and only with the last
    // modulation, as there is another way when that fails.
    Reception decodeSamples(Reception result, std::optional<double> offset, std::optional<double> expected, bool quick = false);
    // With `quick`: both antennas together were not tried yet, and cost less than the refined way with one.
    bool m_both_left = false;
    // The code words of a block that came out right so far. Each way of reading it (antennas, refined or not) gets other
    // words, so the next one only has to find those that are missing.
    struct KnownWords
    {
        int place = -1;
        int bits_per_carrier = 0;
        uint64_t right = 0;
        std::vector<uint8_t> content;
    };
    KnownWords m_known;
    std::vector<uint8_t> m_filled_content;
    // Start of a symbol, and how much the signal is off, within half a carrier.
    float findSymbols(std::optional<size_t> expected, size_t& start, double& offset) const;
    // Of all symbols in m_symbols, first their places and then their spectra.
    void placeSymbols(size_t start);
    void transformSymbols();
    void transformSymbol(const SymbolPlace& place, Symbol& symbol);
    // Symbols that are needed to find the burst.
    static constexpr int kLeastSymbols = 4;
    void takePilots(const Symbol& symbol, Layout layout, int burst_symbol, int shift, Pilots& pilots) const;
    void measureTurns(const Pilots& pilots, Turns& turns) const;
    void measureTurns(const Symbol& symbol, Layout layout, int burst_symbol, int shift, Turns& turns) const;
    float sameOf(const Turns& turns, Layout layout, int burst_symbol, size_t half) const;
    float fitOf(const Turns& turns, Layout layout, int burst_symbol) const;
    void addHalves(const Turns& turns, Layout layout, int burst_symbol, Halves& halves) const;
    static bool areBothSent(const Halves& halves);
    bool isFromBothAntennas(const Match& match, int first, bool has_spectra);
    static float pilotQuality(float sum, int symbols);
    Match findPilots(Layout layout, int shift, std::optional<int> expected = std::nullopt) const;
    Match findKnownPilots(int shift, std::optional<int> expected) const;
    Match searchPilots() const;
    int symbolsIn(const Match& match, int place) const;
    std::optional<int> placeOf(const Match& match) const;
    bool equalize(const Symbol& symbol, const Match& match, int burst_symbol, int bits_per_carrier, bool refine, Points& points, float& error, float& shape);
    bool findSilentPilots(const Pilots& pilots, Layout layout);
    // The same as equalize() without `refine` for a symbol that m_half has the spectrum of.
    bool equalizeHalf(const Pilots& pilots, const SymbolPlace& place, const Match& match, int burst_symbol, int bits_per_carrier, HalfReader::Points& points, float& error, float& shape, float& size);
    void addToPair(const Symbol& symbol, const Match& match, int burst_symbol);
    void separatePair(const Row& row, int first_row, int bits_per_carrier, Points* points, float& errors, float& shape) const;
    bool m_read_replies = false;
    void readReply(size_t symbols, Block& block);
    static bool isAnswer(const Points& points);
    bool isAnswer(const HalfReader::Points& points) const;
    void takeHalfBits(size_t symbols, int bits_per_carrier, float size);
    template <int kBits, typename Run>
    static void forBits(const Points& points, size_t axis, size_t d, Run run);
    template <int kBits>
    void addSizes(const Points& points);
    template <int kBits>
    void takeBits(size_t symbols);
    void takeCarriers(const Symbol& symbol, size_t antenna, int shift, float slope, Carriers& to) const;
    void correct(Block& block);
    // Both for kVectors * 16 code words.
    template <size_t kVectors>
    void fillFilling(const std::vector<LinePlace>& places);
    template <size_t kVectors>
    void collectWords(const std::vector<LinePlace>& places, uint64_t which);
    static bool readContent(const std::vector<uint8_t>& bits, Block& block);
    // One part of m_quantized after the other.
    const std::vector<LinePlace>& placesOf(int bits_per_carrier);

    const int m_offset_mhz;
    SymbolFft m_fft;
    LdpcDecoder m_ldpc;
    FillingDecoder m_filling;
    QuickWay m_filling_way;
    // Without refining the channel: for all that was received, and for one of two antennas.
    QuickWay m_plain_way;
    QuickWay m_plain_quick_way;
    OneAntennaWay m_one_antenna_way;
    // Relative noise after equalization, accumulated only for dual-antenna 64-QAM pilot measurements.
    std::array<float, 2> m_pilot_error = {};
    // One antenna after both together were not enough.
    QuickWay m_rescue_way;

    // Taps of the resampler for each of its 28 phases.
    std::vector<float> m_taps;
    std::array<std::vector<float>, 4> m_input;
    // Only when there are pieces.
    std::unique_ptr<Unfolder> m_unfolder;
    // How many antennas the signal is from. With one, the second half of each pair below has nothing.
    size_t m_antennas = 2;
    std::array<std::vector<float>, 2> m_re;
    std::array<std::vector<float>, 2> m_im;
    // Those of a piece, to be multiplied with the scale: half as much memory to write and to read.
    bool m_is_piece = false;
    std::array<std::vector<int16_t>, 2> m_piece_re;
    std::array<std::vector<int16_t>, 2> m_piece_im;
    std::array<float, 2> m_piece_scales = {};
    // Samples of each.
    size_t m_count = 0;
    std::vector<Symbol> m_symbols;
    size_t m_symbol_count = 0;
    // The only one that is worked on, when each symbol goes from its samples to its points at once.
    Symbol m_passing;
    Turns m_turns;
    // Where the first of them starts, in resampled samples of the recording.
    int m_first_start = 0;

    // For the usual way in one pass, when the processor can calculate with 16 bits. All others go without it.
    std::unique_ptr<HalfReader> m_half;
    std::vector<HalfReader::Points> m_half_points;
    Pilots m_pilots;

    // Which half of the pilots is not sent, or -1.
    int m_silent_comb = -1;
    std::array<Points, kBlockSymbols> m_points;
    Pair m_pair;
    // How sure all bits of m_points are, added up.
    alignas(16) std::array<float, 4> m_sizes = {};
    // Of the last block that was read.
    Senders m_senders = Senders::Unknown;

    // Soft bits in reverse order of 16-carrier groups, with the original lane order inside each group.
    std::vector<int8_t> m_quantized;
    // Which of its symbols were received. The others have old values.
    std::array<bool, kBlockSymbols> m_has_row = {};
    // The bits of the code words that are left for m_ldpc, one word after the other, each as m_ldpc takes it.
    std::vector<int8_t> m_left_words;
    // The same with 16 words side by side.
    std::vector<int8_t> m_left_by_bit;
    std::array<std::vector<LinePlace>, 3> m_places;
    int m_last_bits = kMostBits;
    std::optional<int> m_asked_bits;
    // With others than these two.
    QuickWay m_other_bits_way;
    // Unread pieces in a row after which the VTX may send with another modulation than the one that it was asked for. For
    // single ones the others never helped in 500 cases, but took a third of the time of a lost block, for which all
    // pictures behind it had to wait. Before the first one that was read nothing is known, so they are tried at once.
    static constexpr int kUnreadUntilOthers = 2;
    // With a signal but without a block that could be read.
    int m_unread_pieces = kUnreadUntilOthers;
    Layout m_last_layout = Layout::TwoAntennas;
    // A block was complete with it.
    bool m_layout_proven = false;
};

} // namespace gs::avatar
