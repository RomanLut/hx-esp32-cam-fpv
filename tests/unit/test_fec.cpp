#include "test_framework.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <random>
#include <vector>

#include "fec.h"

namespace
{

constexpr unsigned kData = 6;
constexpr unsigned kAll = 12;

//===================================================================================
//===================================================================================
// Product of two numbers of the field that the packets are made of, bit by bit.
uint8_t product(uint8_t a, uint8_t b)
{
    unsigned result = 0;
    for (int bit = 7; bit >= 0; bit--)
    {
        result = result << 1 ^ ((result & 0x80) != 0 ? 0x11du : 0u);
        result ^= (b >> bit & 1) != 0 ? a : 0u;
    }
    return static_cast<uint8_t>(result);
}

//===================================================================================
//===================================================================================
// Packets of random bytes that start "shift" bytes into their memory.
struct Packets
{
    Packets(unsigned count, size_t size, size_t shift, std::mt19937& random) : memory(count, std::vector<uint8_t>(size + shift))
    {
        for (std::vector<uint8_t>& packet : memory)
        {
            for (uint8_t& byte : packet)
            {
                byte = static_cast<uint8_t>(random());
            }
            places.push_back(packet.data() + shift);
        }
    }

    std::vector<std::vector<uint8_t>> memory;
    std::vector<uint8_t*> places;
};

} // namespace

// The processors with vector instructions do 16 bytes at a time and the rest one by one: every size and start in the
// memory must give what the plain formula does.
TEST(Fec, EncodesByTheFormula)
{
    init_fec();
    fec_t* code = fec_new(kData, kAll);
    std::mt19937 random(1);
    for (const size_t size : {1u, 15u, 16u, 17u, 31u, 47u, 64u, 1023u, 1024u, 1041u, 1472u})
    {
        // The plain version reads four bytes at once, so they must start at a multiple of that.
        for (const size_t shift : {0u, 4u, 12u})
        {
            const Packets data(kData, size, shift, random);
            Packets checks(kAll - kData, size, shift, random);
            fec_encode(code, data.places.data(), checks.places.data(), fec_block_nums() + kData, kAll - kData, size);
            bool right = true;
            for (unsigned check = 0; check < kAll - kData; check++)
            {
                const uint8_t* factors = code->enc_matrix + (kData + check) * kData;
                for (size_t n = 0; n < size; n++)
                {
                    uint8_t wanted = 0;
                    for (unsigned packet = 0; packet < kData; packet++)
                    {
                        wanted ^= product(factors[packet], data.places[packet][n]);
                    }
                    right = right && checks.places[check][n] == wanted;
                }
            }
            CHECK(right);
        }
    }
    fec_free(code);
}

// Any lost packets come back from as many check packets.
TEST(Fec, BringsBackLostPackets)
{
    init_fec();
    fec_t* code = fec_new(kData, kAll);
    std::mt19937 random(2);
    constexpr size_t kSize = 1041;
    const Packets data(kData, kSize, 0, random);
    Packets checks(kAll - kData, kSize, 0, random);
    fec_encode(code, data.places.data(), checks.places.data(), fec_block_nums() + kData, kAll - kData, kSize);
    for (unsigned lost = 1; lost < 1u << kData; lost++)
    {
        std::array<const gf*, kData> received = {};
        std::array<unsigned, kData> index = {};
        unsigned checks_used = 0;
        for (unsigned n = 0; n < kData; n++)
        {
            const bool is_lost = (lost >> n & 1) != 0;
            received[n] = is_lost ? checks.places[checks_used] : data.places[n];
            index[n] = is_lost ? kData + checks_used : n;
            checks_used += is_lost ? 1 : 0;
        }
        Packets back(checks_used, kSize, 0, random);
        fec_decode(code, received.data(), back.places.data(), index.data(), kSize);
        bool right = true;
        unsigned place = 0;
        for (unsigned n = 0; n < kData; n++)
        {
            if ((lost >> n & 1) != 0)
            {
                right = right && back.memory[place++] == data.memory[n];
            }
        }
        CHECK(right);
    }
    fec_free(code);
}
