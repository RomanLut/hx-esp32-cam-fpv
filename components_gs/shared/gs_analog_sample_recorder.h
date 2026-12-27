#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "gs_analog_sample_file.h"

namespace gs::analog
{

//===================================================================================
//===================================================================================
// Records the raw samples of the analog mode, to improve the decoder with them later: 30 MB per second, twice as much with the
// high detail, see
// gs_analog_sample_file.h. The ground recording runs along, to see what the user saw.
//
// Works on its own thread. When the storage is too slow, samples are left out, and the decoder never waits.
class SampleRecorder
{
public:
    // What is known about a block of samples.
    struct Block
    {
        const uint8_t* samples = nullptr;
        std::chrono::steady_clock::time_point arrival;
        uint32_t run = 0;
        uint32_t sequence = 0;
        int channel_mhz = 0;
        int gain[2] = {};
        bool both_antennas = false;
        bool rtl8822e = false;
        uint32_t samples_per_second = 5000000;
    };

    ~SampleRecorder();

    // Starts a recording or ends the running one. Does nothing where the storage takes no samples, and outside the
    // analog mode. A recording ends by itself after two minutes, and before the storage is full.
    void toggle();
    // Also until the last samples are written.
    bool isRecording() const { return m_state != State::Idle; }
    // For the status line: why there is no recording, for a while after it failed.
    std::string alert() const;

    // The analog mode begins or ends, which ends a recording.
    void enterMode();
    void leaveMode();
    // The next block, on the decoding thread. A file has one rate: with another one the recording ends.
    void add(const Block& block);

private:
    enum class State
    {
        Idle,
        Recording,
        Ending,
    };

    void run();
    std::string record(const std::string& path);
    void setAlert(const std::string& text);

    // Held to start, to end and to leave the mode, not by the threads that work.
    std::mutex m_control_mutex;
    std::thread m_thread;
    bool m_in_mode = false;
    std::atomic<State> m_state = {State::Idle};

    // Held by the decoding thread while it copies a block, and by the writing one only to count.
    std::mutex m_mutex;
    std::condition_variable m_more;
    // Room for m_slots blocks as they are in the file; empty while nothing is recorded.
    std::vector<uint8_t> m_ring;
    uint64_t m_added = 0;
    uint64_t m_written = 0;
    uint32_t m_dropped = 0;
    // Of the first block, 0 before it.
    uint32_t m_samples_per_second = 0;
    std::chrono::steady_clock::time_point m_start;

    mutable std::mutex m_alert_mutex;
    std::string m_alert;
    std::chrono::steady_clock::time_point m_alert_time;
};

// The recorder of the app: the keys, the status line and the receiver share it.
SampleRecorder& sampleRecorder();

} // namespace gs::analog
