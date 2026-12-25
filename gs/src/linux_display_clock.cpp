#include "linux_display_clock.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iterator>
#include <string>
#include <sys/mman.h>
#include <unistd.h>

#include "Log.h"

namespace gs::kms
{

namespace
{

// Clock unit for the power domain of the RK3566 / RK3568. Its HPLL makes the pixel clock of the HDMI output
// and nothing else: 24 MHz / divider * (multiplier + fraction / 2^24) / post dividers.
constexpr off_t kClockUnit = 0xfdd00000;
constexpr size_t kClockUnitSize = 4096;
constexpr size_t kHpll0 = 0x40 / 4;
constexpr size_t kHpll1 = 0x44 / 4;
constexpr size_t kHpll2 = 0x48 / 4;
constexpr uint32_t kFractionMask = 0xffffff;
constexpr double kFractionOne = 16777216.0;
// In kHz.
constexpr double kCrystal = 24000.0;
// Displays have to accept 0.5 % (VESA). Only this much was tried.
constexpr double kMostPpm = 2000.0;

//===================================================================================
//===================================================================================
// Whether this computer has the clock unit above.
bool isSupportedChip()
{
    std::ifstream file("/proc/device-tree/compatible", std::ios::binary);
    const std::string compatible((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    return compatible.find("rockchip,rk3566") != std::string::npos || compatible.find("rockchip,rk3568") != std::string::npos;
}

}

//===================================================================================
//===================================================================================
DisplayClock::~DisplayClock()
{
    close();
}

//===================================================================================
//===================================================================================
bool DisplayClock::isAvailable()
{
    return isSupportedChip() && access("/dev/mem", R_OK | W_OK) == 0;
}

//===================================================================================
//===================================================================================
// The kernel has no interface for this (its own rockchip_pll_clk_compensation() does the same for audio
// clocks), so the register is written directly. The fraction alone can be changed while the PLL runs. The
// kernel writes it only with a new display mode.
bool DisplayClock::open(uint32_t pixel_clock_khz)
{
    close();
    if (!isSupportedChip())
    {
        return false;
    }
    const int fd = ::open("/dev/mem", O_RDWR | O_SYNC | O_CLOEXEC);
    if (fd < 0)
    {
        LOGW("Display clock: {}", std::strerror(errno));
        return false;
    }
    void* memory = mmap(nullptr, kClockUnitSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, kClockUnit);
    const int error = errno;
    ::close(fd);
    if (memory == MAP_FAILED)
    {
        LOGW("Display clock: {}", std::strerror(error));
        return false;
    }
    volatile uint32_t* registers = static_cast<volatile uint32_t*>(memory);
    const uint32_t first = registers[kHpll0];
    const uint32_t second = registers[kHpll1];
    m_nominal = registers[kHpll2];
    const double fraction = m_nominal & kFractionMask;
    const uint32_t dividers = (second & 0x3f) * ((first >> 12) & 7) * ((second >> 6) & 7);
    // The whole multiplier cannot be changed without a jump. So the PLL has to use the fraction already: it does
    // at 59.94 Hz, not at 60 Hz.
    const bool uses_fraction = (second & (1u << 12)) == 0 && fraction > 0;
    m_multiplier = (first & 0xfff) + fraction / kFractionOne;
    const double khz = dividers != 0 ? kCrystal * m_multiplier / dividers : 0.0;
    if (!uses_fraction || std::fabs(khz - pixel_clock_khz) > 1e-4 * pixel_clock_khz)
    {
        LOGI("Display clock: cannot be changed at {} kHz (HPLL {:.1f} kHz)", pixel_clock_khz, khz);
        munmap(memory, kClockUnitSize);
        return false;
    }
    m_registers = registers;
    const double ppm_per_step = 1e6 / (kFractionOne * m_multiplier);
    m_slowest = std::max(-kMostPpm, -(fraction - 1.0) * ppm_per_step);
    m_fastest = std::min(kMostPpm, (kFractionMask - fraction) * ppm_per_step);
    LOGI("Display clock: {:.1f} kHz, can be changed by {:.0f} to {:.0f} ppm", khz, m_slowest, m_fastest);
    return true;
}

//===================================================================================
//===================================================================================
void DisplayClock::close()
{
    if (m_registers == nullptr)
    {
        return;
    }
    set(0.0);
    munmap(const_cast<uint32_t*>(m_registers), kClockUnitSize);
    m_registers = nullptr;
}

//===================================================================================
//===================================================================================
// Sets the difference to the nominal clock.
void DisplayClock::set(double ppm)
{
    if (m_registers == nullptr)
    {
        return;
    }
    const double steps = std::clamp(ppm, m_slowest, m_fastest) * 1e-6 * m_multiplier * kFractionOne;
    const uint32_t fraction = static_cast<uint32_t>(static_cast<int64_t>(m_nominal & kFractionMask) + std::llround(steps));
    m_registers[kHpll2] = (m_nominal & ~kFractionMask) | (fraction & kFractionMask);
}

}
