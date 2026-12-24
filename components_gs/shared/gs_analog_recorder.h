#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace gs::analog
{

//===================================================================================
//===================================================================================
// Ground recording of the analog mode: compresses the pictures to JPEG and gives them to
// RecordingsStorage, which writes the same AVI files as for the ESP32 cameras. The GS record key
// starts and stops it there as in the other modes.
//
// Works on its own thread: RecordingsStorage flushes the file every half second with its lock held,
// and the decoder must not wait for the storage, or samples get lost.
class AnalogRecorder
{
public:
    // An RGBA picture, not changed any more while the recorder has it.
    using Pixels = std::shared_ptr<std::vector<uint8_t>>;

    ~AnalogRecorder();

    void start();
    // Writes what still waits and ends a running recording.
    void stop();
    // The next picture. fps is the rate of the camera, number counts with this rate: the picture
    // before is repeated in the file for missing numbers, so its time stays right.
    void add(const Pixels& pixels, int width, int height, uint8_t fps, uint32_t number);

private:
    struct Picture
    {
        Pixels pixels;
        int width = 0;
        int height = 0;
        uint8_t fps = 0;
        uint32_t number = 0;
    };

    void run();

    std::thread m_thread;
    std::mutex m_mutex;
    std::condition_variable m_more;
    std::deque<Picture> m_waiting;
    bool m_running = false;
    uint32_t m_dropped = 0;
};

} // namespace gs::analog
