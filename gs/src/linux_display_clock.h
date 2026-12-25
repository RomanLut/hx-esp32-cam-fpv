#pragma once

#include <cstdint>

namespace gs::kms
{

//===================================================================================
//===================================================================================
// The pixel clock of the HDMI output, changed by millionths while the display runs. The display follows
// without a dark moment, which a change of the display mode always brings. Only the Rockchip RK3566 / RK3568,
// as root; on other computers open() fails.
class DisplayClock
{
public:
    ~DisplayClock();

    // Whether this computer has a clock that open() knows.
    static bool isAvailable();

    // After every change of the display mode. False when the clock of this mode cannot be changed.
    bool open(uint32_t pixel_clock_khz);
    // Back to the nominal clock.
    void close();
    bool isOpen() const { return m_registers != nullptr; }
    void set(double ppm);
    // The range of set().
    double slowest() const { return m_slowest; }
    double fastest() const { return m_fastest; }

private:
    volatile uint32_t* m_registers = nullptr;
    uint32_t m_nominal = 0;
    double m_multiplier = 0.0;
    double m_slowest = 0.0;
    double m_fastest = 0.0;
};

}
