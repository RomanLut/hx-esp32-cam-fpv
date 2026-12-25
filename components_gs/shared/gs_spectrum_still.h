#pragma once

#include <array>
#include <complex>
#include <cstdint>
#include <deque>
#include <vector>

namespace gs::spectrum
{

constexpr int kStillWidth = 320;
constexpr int kStillHeight = 240;
// Places in a line where the color is measured. It is much coarser than the brightness.
constexpr int kStillColorWidth = 80;

//===================================================================================
//===================================================================================
// Puts a picture together from short pieces of an analog video signal.
//
// One capture of the radio lasts 0.8 ms, about 12 of the 262 lines of a TV field, and the
// next one follows 70 ms later. The time of every capture is known to a few microseconds,
// less than half a line. Its place in the picture is the number of whole lines that passed
// since the first capture, counted with the camera's own line period, which is fitted to all
// captures. Captures that contain the vertical sync show where the picture begins.
// The picture is made of the last captures, so it follows a changed scene in seconds.
//
// The color is a carrier on top of the brightness: its phase is the hue, its size the saturation,
// both compared with the burst, a short piece of the carrier before every line. The time of a
// capture is far too coarse to carry that phase over to the next one, but within a capture the
// carrier runs through, so its dozen bursts together give one phase for all its lines.
class AnalogStill
{
public:
    // Starts a new picture.
    void reset(bool pal);

    // Adds a demodulated capture that began at the time time_us of a steady clock. "unsmoothed"
    // is the same from demodulateFm() with the color carrier, or empty for no color. Returns
    // false when no line sync was found in it.
    bool addCapture(const std::vector<float>& demodulated,
                    const std::vector<float>& unsmoothed,
                    float rate_mhz,
                    double time_us);

    // Builds the picture, kStillWidth x kStillHeight, red, green and blue of every pixel. Missing
    // lines stay black. Without a steady burst it is black and white.
    // Returns the share of the lines that are present; 0 while the place of the vertical
    // sync is unknown.
    float render(std::vector<uint8_t>& rgb);

    int captureCount() const { return static_cast<int>(m_captures.size()); }
    // From the last render(): share of the captures with a clear burst, and its size, 0 when the
    // picture is black and white.
    float colorShare() const { return m_color_share; }
    float burstMhz() const { return m_burst_mhz; }

private:
    using ColorLine = std::array<std::complex<float>, kStillColorWidth>;

    // The lines of one capture, blanking level removed.
    struct Capture
    {
        // Time of the first line sync.
        double sync_us = 0.0;
        // Lines from the first line sync to the middle of the vertical sync, if seen.
        bool has_vertical = false;
        double vertical_lines = 0.0;
        std::vector<std::array<float, kStillWidth>> lines;
        // How far the line syncs are below the blanking level.
        float depth = 0.0f;
        // Size and phase of the color carrier in every line, against one that runs at its nominal
        // frequency through the whole capture: in the burst and in the picture.
        std::vector<std::complex<float>> bursts;
        std::vector<ColorLine> colors;
    };

    // What the bursts of a capture tell.
    struct Burst
    {
        // Clear enough to use the colors of the capture.
        bool clear = false;
        float size = 0.0f;
        // Direction of the burst in the first line, or in PAL the middle of its two directions.
        std::complex<float> direction;
        // Sign of the red part in the first line. PAL turns it round in every line.
        float red = 1.0f;
    };

    double nominalPeriod() const;
    double carrierMhz() const;
    void measureColor(const std::vector<float>& unsmoothed, float rate_mhz, double first_sync, float blank, Capture& capture) const;
    // Turns per microsecond by which the carrier of the camera is off its nominal frequency.
    double carrierError() const;
    Burst measureBurst(const Capture& capture, double carrier_error) const;
    // Adds up the color in the rows of the picture, blue (U) as the real and red (V) as the imaginary
    // part, in MHz. Leaves "rows" empty when there is none.
    void renderColor(const std::vector<std::vector<int>>& places, std::vector<ColorLine>& rows);

    void fitLinePeriod();
    double fieldLines() const { return m_pal ? 312.5 : 262.5; }

    bool m_pal = false;
    double m_period_us = 0.0;
    // Position of the syncs within the line period, 0..1.
    double m_phase = 0.0;
    std::deque<Capture> m_captures;
    float m_color_share = 0.0f;
    float m_burst_mhz = 0.0f;
};

} // namespace gs::spectrum
