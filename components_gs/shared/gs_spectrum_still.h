#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <vector>

namespace gs::spectrum
{

constexpr int kStillWidth = 320;
constexpr int kStillHeight = 240;

//===================================================================================
//===================================================================================
// Puts a black and white picture together from short pieces of an analog video signal.
//
// One capture of the radio lasts 0.8 ms, about 12 of the 262 lines of a TV field, and the
// next one follows 70 ms later. The time of every capture is known to a few microseconds,
// less than half a line. Its place in the picture is the number of whole lines that passed
// since the first capture, counted with the camera's own line period, which is fitted to all
// captures. Captures that contain the vertical sync show where the picture begins.
// The picture is made of the last captures, so it follows a changed scene in seconds.
class AnalogStill
{
public:
    // Starts a new picture.
    void reset(bool pal);

    // Adds a demodulated capture that began at the time time_us of a steady clock. Returns
    // false when no line sync was found in it.
    bool addCapture(const std::vector<float>& demodulated, float rate_mhz, double time_us);

    // Builds the picture, kStillWidth x kStillHeight, 0 = black. Missing lines stay black.
    // Returns the share of the lines that are present; 0 while the place of the vertical
    // sync is unknown.
    float render(std::vector<uint8_t>& pixels);

    int captureCount() const { return static_cast<int>(m_captures.size()); }

private:
    // The lines of one capture, blanking level removed.
    struct Capture
    {
        // Time of the first line sync.
        double sync_us = 0.0;
        // Lines from the first line sync to the middle of the vertical sync, if seen.
        bool has_vertical = false;
        double vertical_lines = 0.0;
        std::vector<std::array<float, kStillWidth>> lines;
    };

    void fitLinePeriod();
    double fieldLines() const { return m_pal ? 312.5 : 262.5; }

    bool m_pal = false;
    double m_period_us = 0.0;
    // Position of the syncs within the line period, 0..1.
    double m_phase = 0.0;
    std::deque<Capture> m_captures;
};

} // namespace gs::spectrum
