#pragma once

#include <cstddef>
#include <cstdint>

namespace gs::kms
{

//===================================================================================
//===================================================================================
// The pixel clock of the HDMI output, changed by millionths while the display runs. The display follows
// without a dark moment, which a change of the display mode always brings. Only the Rockchip RK3566 / RK3568
// and the Raspberry Pi 4, as root; on other computers open() fails.
class DisplayClock
{
public:
    ~DisplayClock();

    // Whether open() can be expected to work once the display runs with this clock.
    static bool canChange(uint32_t pixel_clock_khz);

    // After every change of the display mode. False when the clock of this mode cannot be changed. The outputs
    // count from 1, as the numbers of the connectors.
    bool open(uint32_t pixel_clock_khz, int hdmi_output);
    // Back to the nominal clock.
    void close();
    bool isOpen() const { return m_registers != nullptr; }
    void set(double ppm);
    // The range of set().
    double slowest() const { return m_slowest; }
    double fastest() const { return m_fastest; }

private:
    bool openRockchip(uint32_t pixel_clock_khz);
    bool openRaspberryPi(uint32_t pixel_clock_khz, int hdmi_output);
    bool map(uint64_t address);

    // One page with the register that set() writes. Its lowest bits, those in m_mask, are proportional to the clock:
    // m_nominal belongs to the nominal clock, and one step more to 1 / m_steps of it.
    volatile uint32_t* m_registers = nullptr;
    size_t m_register = 0;
    uint32_t m_mask = 0;
    uint32_t m_other_bits = 0;
    uint32_t m_nominal = 0;
    double m_steps = 0.0;
    double m_slowest = 0.0;
    double m_fastest = 0.0;
};

}
