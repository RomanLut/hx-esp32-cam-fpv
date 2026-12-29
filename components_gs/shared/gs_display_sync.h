#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace gs::display
{

//===================================================================================
//===================================================================================
// Keeps the refresh of the display in step with an analog or Walksnail Avatar camera: decides how much faster or slower
// than its nominal rate the display has to run, so that each picture is finished shortly before the
// display takes the next one. Without it the two drift through each other, and a picture waits for up to
// a whole refresh.
class DisplaySync
{
public:
    // How much the display can be sped up (positive) or slowed down, in millionths; lead_ms is how long before
    // the refresh a picture has to be finished at the latest.
    DisplaySync(double slowest_ppm, double fastest_ppm, double period_ms, double lead_ms)
        : m_slowest(slowest_ppm), m_fastest(fastest_ppm), m_period(period_ms), m_lead(lead_ms)
    {
    }

    // For every picture, how long after it was finished a refresh came, no matter which one. Also for those that were
    // never shown because the next one was there first: they are the late ones, and tell how much distance is needed.
    // True when ppm() may have changed.
    bool finished(double wait_ms)
    {
        // The difference to the first one, the short way round the refresh. Not to the last mean: half a refresh
        // from there they would fall on both sides.
        if (m_differences.empty())
        {
            m_wait = wait_ms;
        }
        double difference = wait_ms - m_wait;
        difference -= m_period * std::round(difference / m_period);
        m_differences.push_back(difference);
        if (m_differences.size() < kPictures)
        {
            return false;
        }
        std::sort(m_differences.begin(), m_differences.end());
        const double middle = m_differences[kPictures / 2];
        const double late = middle - m_differences[kPictures / 20];
        m_differences.clear();
        m_wait += middle;
        m_wait -= m_period * std::floor(m_wait / m_period);
        // Pictures come unevenly. More distance at once when they do, less only slowly.
        m_late = std::max(late, m_late + 0.05 * (late - m_late));

        double error = m_wait - target();
        if (error < -kSlowDown)
        {
            // The next refresh is nearer in time than waiting for this one to move back.
            error += m_period;
        }
        const double seconds = static_cast<double>(kPictures) * m_period / 1000.0;
        if (std::fabs(error) < 1.0)
        {
            m_offset = std::clamp(m_offset + 10.0 * error * seconds, -kMostOffset, kMostOffset);
        }
        m_ppm = std::clamp(m_offset + 200.0 * error, m_slowest, m_fastest);
        m_error = error;
        return true;
    }

    // No pictures any more: only the difference between the two clocks is kept.
    void stopped()
    {
        m_differences.clear();
        m_ppm = std::clamp(m_offset, m_slowest, m_fastest);
    }

    double ppm() const { return m_ppm; }
    double error() const { return m_error; }
    // Wait of a picture that is aimed at.
    double target() const { return m_lead + std::clamp(m_late, 0.5, 5.0) + 0.5; }

private:
    // Half a second.
    static constexpr size_t kPictures = 30;
    // A display can be slowed down only little, so just small errors are corrected that way.
    static constexpr double kSlowDown = 2.0;
    // Two crystals differ by less.
    static constexpr double kMostOffset = 200.0;

    const double m_slowest;
    const double m_fastest;
    const double m_period;
    const double m_lead;
    std::vector<double> m_differences;
    double m_wait = 0.0;
    double m_late = 1.0;
    double m_offset = 0.0;
    double m_error = 0.0;
    double m_ppm = 0.0;
};

//===================================================================================
//===================================================================================
// For a display on which every picture gets a refresh of its own (Auto / Even motion): of two pictures that were finished
// within one refresh the second one waits for the next, and so do all later ones. This says when none of them needs that
// any more, so that one picture can be given up to be faster again.
class SpareDelay
{
public:
    // For every picture, how long it had waited when the display took it. True when it is to be given up in favour of the
    // one behind it.
    bool taken(double waited_ms, double period_ms)
    {
        m_least = m_pictures == 0 ? waited_ms : std::min(m_least, waited_ms);
        if (++m_pictures < kPictures)
        {
            return false;
        }
        m_pictures = 0;
        return m_least > period_ms + kSpare;
    }

private:
    // Three seconds of 60 pictures. Simulated with the times of real pictures on a Radxa: with one second a picture that
    // is late came soon after one was given up, again and again; longer does not get better.
    static constexpr size_t kPictures = 180;
    static constexpr double kSpare = 2.5;

    size_t m_pictures = 0;
    double m_least = 0.0;
};

}
