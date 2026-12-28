#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

namespace gs::display
{

//===================================================================================
//===================================================================================
// Finds out by the times of its pictures whether an analog camera sends 60 (NTSC) or 50 (PAL) per second. The lines
// have to fit as well: 60 pictures of which every sixth is missing are 50 too.
class CameraRate
{
public:
    // A picture was finished. NTSC has 240 lines and PAL 288, or twice as many when they are enlarged.
    void finished(double time_ms, int lines)
    {
        if (m_pictures == 0 || time_ms - m_last > kPause || lines != m_lines)
        {
            m_lines = lines;
            start(time_ms);
            return;
        }
        m_pictures++;
        m_last = time_ms;
        const double seconds = (m_last - m_first) / 1000.0;
        if (seconds < kSeconds)
        {
            return;
        }
        const double rate = (m_pictures - 1) / seconds;
        // With other rates pictures are missing, that says nothing about the camera.
        if (std::fabs(rate - 60.0) < 1.0 && lines % 240 == 0)
        {
            m_hz = 60;
        }
        else if (std::fabs(rate - 50.0) < 1.0 && lines % 288 == 0)
        {
            m_hz = 50;
        }
        start(time_ms);
    }

    // The next camera may be another one.
    void forget()
    {
        m_pictures = 0;
        m_hz = 0;
    }

    // 60, 50, or 0 as long as it is not known.
    int hz() const { return m_hz; }

private:
    static constexpr double kPause = 100.0;
    static constexpr double kSeconds = 2.0;

    void start(double time_ms)
    {
        m_first = time_ms;
        m_last = time_ms;
        m_pictures = 1;
    }

    double m_first = 0.0;
    double m_last = 0.0;
    int m_pictures = 0;
    int m_lines = 0;
    int m_hz = 0;
};

//===================================================================================
//===================================================================================
// Finds out how many pictures per second a digital camera makes. Lost pictures do not change the result: a display
// that follows it would be dark for a moment on every bad link.
class DigitalRate
{
public:
    // A packet of a picture of an ESP32 camera, which numbers its pictures, has arrived.
    void numbered(uint32_t number, double time_ms)
    {
        const uint32_t step = number - m_number;
        // Another packet of the same picture, or a late one of the last ones.
        if (m_running && (step == 0 || step > UINT32_MAX - 4))
        {
            return;
        }
        // The camera started again, or nothing was received for a while.
        if (!m_running || step > kMostSteps || time_ms - m_last_ms > kPauseMs)
        {
            m_running = true;
            m_previous = 0.0;
            startWindow(number, time_ms);
        }
        m_number = number;
        m_last_ms = time_ms;
        if (time_ms - m_first_ms >= kWindowMs)
        {
            finishWindow(1000.0 * (number - m_first_number) / (time_ms - m_first_ms));
            startWindow(number, time_ms);
        }
    }

    // A picture of an OpenIPC camera has arrived, with the RTP time (90 kHz) at which the camera made it.
    void stamped(uint32_t rtp_time)
    {
        const uint32_t step = rtp_time - m_stamp;
        const bool usable = m_has_stamp && step > 0 && step < kMostRtpStep;
        const bool restart = m_has_stamp && step >= kMostRtpStep;
        m_stamp = rtp_time;
        m_has_stamp = true;
        if (restart)
        {
            m_steps.clear();
            m_steps_sum = 0;
            m_previous = 0.0;
        }
        if (!usable)
        {
            return;
        }
        m_steps.push_back(step);
        m_steps_sum += step;
        if (m_steps_sum >= static_cast<uint64_t>(kWindowMs * kRtpPerMs))
        {
            // Where a picture was lost the step is longer, with every third one lost half of the steps are. So neither the
            // mean nor the middle one.
            const auto step_of_camera = m_steps.begin() + static_cast<std::ptrdiff_t>(m_steps.size() / 4);
            std::nth_element(m_steps.begin(), step_of_camera, m_steps.end());
            finishWindow(1000.0 * kRtpPerMs / *step_of_camera);
            m_steps.clear();
            m_steps_sum = 0;
        }
    }

    // The next camera may be another one.
    void forget() { *this = {}; }

    // 0 as long as it is not known.
    double fps() const { return m_fps; }

private:
    static constexpr double kWindowMs = 2000.0;
    static constexpr double kPauseMs = 1000.0;
    static constexpr uint32_t kMostSteps = 200;
    static constexpr double kRtpPerMs = 90.0;
    static constexpr uint32_t kMostRtpStep = 90000;
    // Packets come in bursts, so two measurements of the same camera differ by this part at most.
    static constexpr double kSame = 0.03;

    void startWindow(uint32_t number, double time_ms)
    {
        m_first_number = number;
        m_first_ms = time_ms;
    }

    // Only two equal measurements in a row count.
    void finishWindow(double fps)
    {
        if (m_previous > 0.0 && std::fabs(fps / m_previous - 1.0) < kSame)
        {
            m_fps = (fps + m_previous) / 2.0;
        }
        m_previous = fps;
    }

    bool m_running = false;
    uint32_t m_number = 0;
    double m_last_ms = 0.0;
    uint32_t m_first_number = 0;
    double m_first_ms = 0.0;
    bool m_has_stamp = false;
    uint32_t m_stamp = 0;
    std::vector<uint32_t> m_steps;
    uint64_t m_steps_sum = 0;
    double m_previous = 0.0;
    double m_fps = 0.0;
};

//===================================================================================
//===================================================================================
// The rate of the live video of every mode. The receiving threads report to it, the render thread asks.
class LiveVideoRate
{
public:
    //===================================================================================
    //===================================================================================
    // Pictures per second of the camera, 0 when not known (yet).
    struct Rate
    {
        double fps = 0.0;
        // Those of an analog camera are exact: 50, or 60 / 1.001.
        bool analog = false;
        // The camera keeps its rate exactly and its pictures come evenly: the display can be kept in step with them.
        bool steady = false;
    };

    void esp32Packet(uint32_t frame_number, double time_ms)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_digital.numbered(frame_number, time_ms);
    }

    void openIpcPicture(uint32_t rtp_time, bool steady = false)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_digital.stamped(rtp_time);
        m_steady = steady;
    }

    void analogPicture(double time_ms, int lines)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_analog.finished(time_ms, lines);
    }

    // After a change of the mode.
    void forget()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_digital.forget();
        m_analog.forget();
        m_steady = false;
    }

    // Without reception it stays as it was.
    Rate rate() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_analog.hz() != 0)
        {
            return {m_analog.hz() == 50 ? 50.0 : 60.0 / 1.001, true, true};
        }
        if (m_steady)
        {
            // Such a camera has 30, 50, 60 or 100. The measured value is not exact.
            return {5.0 * std::round(m_digital.fps() / 5.0), false, m_digital.fps() > 0.0};
        }
        return {m_digital.fps(), false, false};
    }

private:
    mutable std::mutex m_mutex;
    DigitalRate m_digital;
    CameraRate m_analog;
    bool m_steady = false;
};

//===================================================================================
//===================================================================================
// The GS receives one camera, so there is one rate.
inline LiveVideoRate& liveVideoRate()
{
    static LiveVideoRate rate;
    return rate;
}

}
