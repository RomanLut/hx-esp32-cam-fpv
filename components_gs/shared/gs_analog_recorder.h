#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#include "gs_picture_recorder.h"

namespace gs::analog
{

//===================================================================================
//===================================================================================
// Ground recording of the analog mode: compresses the pictures to JPEG and gives them to
// RecordingsStorage, which writes the same AVI files as for the ESP32 cameras. The GS record key
// starts and stops it there as in the other modes. Where a hardware encoder is faster than the CPU,
// PictureMp4Recorder takes its place.
//
// RecordingsStorage flushes the file every half second with its lock held, which is why the decoder
// does not call it. Many players do not know pixels in AVI files that are not square, so squeezed pictures are stretched
// here. For missing numbers the picture before is repeated in the file.
class AnalogRecorder final : public IPictureRecorder
{
public:
    ~AnalogRecorder() override;

    void start() override;
    void stop() override;
    void add(const Pixels& pixels, int width, int height, bool squeezed, uint8_t fps, uint32_t number) override;

private:
    struct Picture
    {
        Pixels pixels;
        int width = 0;
        int height = 0;
        bool squeezed = false;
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
    // Of the thread: the last stretched picture.
    std::vector<uint8_t> m_wide_picture;
};

} // namespace gs::analog
