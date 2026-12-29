#pragma once

#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>

//===================================================================================
//===================================================================================
// The numbers of the recordings on the SD card: files are named v<session>_<segment>, with three digits each because the
// file system is built without long names. A new session gets a number above all others, so no file of an older one is in
// its way, also when the user deleted the first segment of it.
class SdSessions
{
public:
    static constexpr uint32_t kCount = 1000;

    // Takes note of a file name of the card, in upper or lower case.
    void add(const char* name)
    {
        if (name[0] != 'v' && name[0] != 'V')
        {
            return;
        }
        char* end = nullptr;
        if (!std::isdigit(static_cast<unsigned char>(name[1])))
        {
            return;
        }
        const unsigned long session = std::strtoul(name + 1, &end, 10);
        if (*end == '_' && session < kCount)
        {
            m_used[session / 8] |= static_cast<uint8_t>(1U << (session % 8));
        }
    }

    // The number for a new session, which counts as used from now on. After 999 the free ones between the others are
    // taken. False when there is none.
    bool take(uint32_t& session)
    {
        uint32_t next = kCount;
        while (next > 0 && !isUsed(next - 1))
        {
            next--;
        }
        if (next == kCount)
        {
            next = 0;
            while (next < kCount && isUsed(next))
            {
                next++;
            }
        }
        if (next == kCount)
        {
            return false;
        }
        m_used[next / 8] |= static_cast<uint8_t>(1U << (next % 8));
        session = next;
        return true;
    }

private:
    bool isUsed(uint32_t session) const
    {
        return (m_used[session / 8] & (1U << (session % 8))) != 0;
    }

    uint8_t m_used[(kCount + 7) / 8] = {};
};
