#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace gs::analog
{

//===================================================================================
//===================================================================================
// Pictures per second for the status line, from counts over about half a second of real time.
//
// Such a count is one more or less than the last one although nothing has changed. That is averaged, or the number
// on the screen would never stand still. More than this is a real change and is shown at once: averaged, a freeze
// of a quarter of a second would hardly be seen in the number.
class PictureRate
{
public:
    // The rate with the pictures counted since the last call, "seconds" ago.
    float update(uint32_t pictures, double seconds)
    {
        // One picture in half a second is 2 per second.
        constexpr float kJitter = 3.0f;
        constexpr float kSmoothing = 0.15f;
        const float rate = static_cast<float>(pictures / seconds);
        // After a change the plain mean first: a count that was one short would otherwise stay in the number for seconds.
        m_counts = std::fabs(rate - m_rate) > kJitter ? 1 : m_counts + 1;
        m_rate += std::max(1.0f / static_cast<float>(m_counts), kSmoothing) * (rate - m_rate);
        return m_rate;
    }

private:
    float m_rate = 0.0f;
    uint32_t m_counts = 0;
};

//===================================================================================
//===================================================================================
// Tells when a picture rate has been below that of the camera for a second. A shorter gap is no alarm.
class LowRateAlarm
{
public:
    // With every new rate, "seconds" after the last one. True while the alarm is on.
    bool update(float rate, float full_rate, double seconds)
    {
        // NTSC has 59.94 fields per second and a count may be one short, so 59 is still the full rate.
        constexpr float kTolerance = 1.5f;
        constexpr double kDelay = 1.0;
        if (rate >= full_rate - kTolerance)
        {
            m_low = false;
            return false;
        }
        m_low_seconds = m_low ? m_low_seconds + seconds : 0.0;
        m_low = true;
        return m_low_seconds >= kDelay;
    }

private:
    bool m_low = false;
    double m_low_seconds = 0.0;
};

} // namespace gs::analog
