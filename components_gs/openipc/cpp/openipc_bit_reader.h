#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace gs::openipc
{

//===================================================================================
//===================================================================================
// Bit reader over the payload of a NAL unit. Reading past the end returns zeros and
// clears ok().
class BitReader
{
public:
    // Removes the emulation prevention bytes (00 00 03 -> 00 00).
    BitReader(const uint8_t* data, size_t size)
    {
        m_data.reserve(size);
        int zeros = 0;
        for (size_t i = 0; i < size; i++)
        {
            if (zeros >= 2 && data[i] == 3)
            {
                zeros = 0;
                continue;
            }
            zeros = data[i] == 0 ? zeros + 1 : 0;
            m_data.push_back(data[i]);
        }
    }

    bool ok() const
    {
        return m_ok;
    }

    // In bits, without the emulation prevention bytes.
    size_t position() const
    {
        return m_position;
    }

    size_t bitCount() const
    {
        return m_data.size() * 8;
    }

    uint32_t bits(int count)
    {
        uint32_t value = 0;
        for (int i = 0; i < count; i++)
        {
            value = (value << 1) | bit();
        }
        return value;
    }

    bool flag()
    {
        return bit() != 0;
    }

    void skip(int count)
    {
        for (int i = 0; i < count; i++)
        {
            bit();
        }
    }

    // Exp-Golomb code, ue(v).
    uint32_t ue()
    {
        int zeros = 0;
        while (m_ok && bit() == 0)
        {
            zeros++;
        }
        if (!m_ok || zeros > 31)
        {
            m_ok = false;
            return 0;
        }
        return ((1u << zeros) - 1) + bits(zeros);
    }

    // Signed Exp-Golomb code, se(v).
    int32_t se()
    {
        const uint32_t code = ue();
        const int32_t half = static_cast<int32_t>((static_cast<uint64_t>(code) + 1) / 2);
        return (code & 1) != 0 ? half : -half;
    }

private:
    uint32_t bit()
    {
        if (m_position >= m_data.size() * 8)
        {
            m_ok = false;
            return 0;
        }
        const uint32_t value = (m_data[m_position / 8] >> (7 - m_position % 8)) & 1;
        m_position++;
        return value;
    }

    std::vector<uint8_t> m_data;
    size_t m_position = 0;
    bool m_ok = true;
};

}
