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

constexpr size_t kPageSize = 4096;
// Displays have to accept 0.5 % (VESA). Only this much was tried.
constexpr double kMostPpm = 2000.0;

// Clock unit for the power domain of the RK3566 / RK3568. Its HPLL makes the pixel clock of the HDMI output
// and nothing else: 24 MHz / divider * (multiplier + fraction / 2^24) / post dividers.
constexpr uint64_t kRockchipClockUnit = 0xfdd00000;
constexpr size_t kHpll0 = 0x40 / 4;
constexpr size_t kHpll1 = 0x44 / 4;
constexpr size_t kHpll2 = 0x48 / 4;
constexpr uint32_t kFractionMask = 0xffffff;
constexpr double kFractionOne = 16777216.0;
// In kHz.
constexpr double kRockchipCrystal = 24000.0;

// The two HDMI outputs of the Raspberry Pi 4 (BCM2711). The rate manager of an output sets the oscillator of its
// transmitter: 54 MHz * offset / 2^21, which is the pixel clock times 10 and a whole number.
constexpr uint64_t kRaspberryPiHdmi[] = {0xfef00000, 0xfef05000};
constexpr size_t kRateOffset = 0xf98 / 4;
constexpr uint32_t kRateOffsetOnly = 0x80000000;
// In kHz.
constexpr double kRateStep = 54000.0 / 2097152.0;

//===================================================================================
//===================================================================================
// Whether this computer has the chip.
bool hasChip(const char* name)
{
    std::ifstream file("/proc/device-tree/compatible", std::ios::binary);
    const std::string compatible((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    return compatible.find(name) != std::string::npos;
}

//===================================================================================
//===================================================================================
bool isRockchip()
{
    static const bool found = hasChip("rockchip,rk3566") || hasChip("rockchip,rk3568");
    return found;
}

//===================================================================================
//===================================================================================
bool isRaspberryPi4()
{
    static const bool found = hasChip("brcm,bcm2711");
    return found;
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
bool DisplayClock::canChange(uint32_t pixel_clock_khz)
{
    // The Rockchip makes 74.25 MHz and its multiples without the fraction, see openRockchip(). These are the modes of
    // 60 and 50 Hz, not that of 59.94 Hz.
    return (isRaspberryPi4() || (isRockchip() && pixel_clock_khz % 74250 != 0)) && access("/dev/mem", R_OK | W_OK) == 0;
}

//===================================================================================
//===================================================================================
// The kernel has no interface for this, so the register that sets the rate is written directly. The kernel (on the
// Raspberry Pi its firmware) writes it only with a new display mode.
bool DisplayClock::open(uint32_t pixel_clock_khz, int hdmi_output)
{
    close();
    const bool opened = isRockchip() ? openRockchip(pixel_clock_khz) : isRaspberryPi4() && openRaspberryPi(pixel_clock_khz, hdmi_output);
    if (!opened)
    {
        if (m_registers != nullptr)
        {
            munmap(const_cast<uint32_t*>(m_registers), kPageSize);
            m_registers = nullptr;
        }
        return false;
    }
    LOGI("Display clock: {} kHz, can be changed by {:.0f} to {:.0f} ppm", pixel_clock_khz, m_slowest, m_fastest);
    return true;
}

//===================================================================================
//===================================================================================
// Makes a page of registers accessible.
bool DisplayClock::map(uint64_t address)
{
    const int fd = ::open("/dev/mem", O_RDWR | O_SYNC | O_CLOEXEC);
    if (fd < 0)
    {
        LOGW("Display clock: {}", std::strerror(errno));
        return false;
    }
    // mmap() takes a signed 32-bit offset on 32-bit systems.
    void* memory = mmap64(nullptr, kPageSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, static_cast<off64_t>(address));
    const int error = errno;
    ::close(fd);
    if (memory == MAP_FAILED)
    {
        LOGW("Display clock: {}", std::strerror(error));
        return false;
    }
    m_registers = static_cast<volatile uint32_t*>(memory);
    return true;
}

//===================================================================================
//===================================================================================
// The kernel's own rockchip_pll_clk_compensation() does the same for audio clocks. The fraction alone can be
// changed while the PLL runs.
bool DisplayClock::openRockchip(uint32_t pixel_clock_khz)
{
    if (!map(kRockchipClockUnit))
    {
        return false;
    }
    const uint32_t first = m_registers[kHpll0];
    const uint32_t second = m_registers[kHpll1];
    const uint32_t third = m_registers[kHpll2];
    const double fraction = third & kFractionMask;
    const uint32_t dividers = (second & 0x3f) * ((first >> 12) & 7) * ((second >> 6) & 7);
    // The whole multiplier cannot be changed without a jump. So the PLL has to use the fraction already: it does
    // at 59.94 Hz, not at 60 Hz.
    const bool uses_fraction = (second & (1u << 12)) == 0 && fraction > 0;
    const double multiplier = (first & 0xfff) + fraction / kFractionOne;
    const double khz = dividers != 0 ? kRockchipCrystal * multiplier / dividers : 0.0;
    if (!uses_fraction || std::fabs(khz - pixel_clock_khz) > 1e-4 * pixel_clock_khz)
    {
        LOGI("Display clock: cannot be changed at {} kHz (HPLL {:.1f} kHz)", pixel_clock_khz, khz);
        return false;
    }
    m_register = kHpll2;
    m_mask = kFractionMask;
    m_other_bits = third & ~kFractionMask;
    m_nominal = third & kFractionMask;
    m_steps = kFractionOne * multiplier;
    m_slowest = std::max(-kMostPpm, -(fraction - 1.0) * 1e6 / m_steps);
    m_fastest = std::min(kMostPpm, (kFractionMask - fraction) * 1e6 / m_steps);
    return true;
}

//===================================================================================
//===================================================================================
// The offset is the whole rate, so every clock can be changed, up and down. Measured: the refresh follows it exactly.
bool DisplayClock::openRaspberryPi(uint32_t pixel_clock_khz, int hdmi_output)
{
    if (hdmi_output < 1 || hdmi_output > 2 || !map(kRaspberryPiHdmi[hdmi_output - 1]))
    {
        return false;
    }
    const uint32_t value = m_registers[kRateOffset];
    const double khz = (value & ~kRateOffsetOnly) * kRateStep;
    const double factor = std::round(khz / (10.0 * pixel_clock_khz));
    // A GS that was killed may have left the clock changed.
    if ((value & kRateOffsetOnly) == 0 || factor < 1.0 || std::fabs(khz / (10.0 * pixel_clock_khz * factor) - 1.0) > 1.5 * kMostPpm * 1e-6)
    {
        LOGI("Display clock: cannot be changed at {} kHz (HDMI {}, {:.1f} kHz)", pixel_clock_khz, hdmi_output, khz);
        return false;
    }
    m_register = kRateOffset;
    m_mask = ~kRateOffsetOnly;
    m_other_bits = kRateOffsetOnly;
    m_steps = 10.0 * pixel_clock_khz * factor / kRateStep;
    m_nominal = static_cast<uint32_t>(std::llround(m_steps));
    m_slowest = -kMostPpm;
    m_fastest = kMostPpm;
    set(0.0);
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
    munmap(const_cast<uint32_t*>(m_registers), kPageSize);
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
    const long long steps = std::llround(std::clamp(ppm, m_slowest, m_fastest) * 1e-6 * m_steps);
    m_registers[m_register] = m_other_bits | (static_cast<uint32_t>(static_cast<long long>(m_nominal) + steps) & m_mask);
}

}
