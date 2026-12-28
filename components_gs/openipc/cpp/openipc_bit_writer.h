#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace gs::openipc
{

//===================================================================================
//===================================================================================
// Appends a payload with the emulation prevention bytes (00 00 -> 00 00 03).
inline void appendProtected(const std::vector<uint8_t>& payload, std::vector<uint8_t>& out)
{
    int zeros = 0;
    for (const uint8_t byte : payload)
    {
        if (zeros >= 2 && byte <= 3)
        {
            out.push_back(3);
            zeros = 0;
        }
        zeros = byte == 0 ? zeros + 1 : 0;
        out.push_back(byte);
    }
}

//===================================================================================
//===================================================================================
// Puts bits together to the payload of a NAL unit.
class BitWriter
{
public:
    void bits(uint32_t value, int count)
    {
        for (int i = count - 1; i >= 0; i--)
        {
            if (m_count++ % 8 == 0)
            {
                m_data.push_back(0);
            }
            m_data.back() = static_cast<uint8_t>(m_data.back() | (((value >> i) & 1) << (7 - (m_count - 1) % 8)));
        }
    }

    // Zeros up to the next byte.
    void align()
    {
        m_count = m_data.size() * 8;
    }

    const std::vector<uint8_t>& data() const
    {
        return m_data;
    }

    // Appends the payload with the emulation prevention bytes (00 00 -> 00 00 03).
    void append(std::vector<uint8_t>& out) const
    {
        appendProtected(m_data, out);
    }

    // Exp-Golomb code, ue(v), of a number below 65535.
    void ue(uint32_t value)
    {
        int length = 1;
        while (((value + 1) >> length) != 0)
        {
            length++;
        }
        bits(value + 1, 2 * length - 1);
    }

private:
    std::vector<uint8_t> m_data;
    size_t m_count = 0;
};

}
