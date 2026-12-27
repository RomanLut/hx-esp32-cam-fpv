#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <optional>

namespace gs
{

//===================================================================================
//===================================================================================
// Mean of some times that one thread measures and another one reads, without a lock.
class MeanTime
{
public:
    // Times that make no sense, below zero or above ten seconds, are left out.
    void add(std::chrono::steady_clock::duration time)
    {
        if (time >= time.zero() && time <= std::chrono::seconds(10))
        {
            m_sum += kOne + static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(time).count());
        }
    }

    // The mean in milliseconds since the last call, empty without any time.
    std::optional<float> take()
    {
        const uint64_t sum = m_sum.exchange(0);
        if (sum < kOne)
        {
            return std::nullopt;
        }
        return static_cast<float>(sum % kOne) / static_cast<float>(sum / kOne) * 0.001f;
    }

private:
    // The number of times is in the upper 24 bits, their sum in microseconds below them: enough for 100000 times of ten
    // seconds.
    static constexpr uint64_t kOne = uint64_t{1} << 40;

    std::atomic<uint64_t> m_sum = {0};
};

} // namespace gs
