#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#include "gs_picture_recorder.h"
#include "gs_recordings_storage.h"

namespace gs::analog
{

//===================================================================================
//===================================================================================
// Ground recording of the analog mode: compresses the pictures to JPEG and gives them to
// RecordingsStorage, which writes the same AVI files as for the ESP32 cameras. The GS record key
// starts and stops it there as in the other modes. Where a hardware encoder is faster than the CPU,
// PictureMp4Recorder takes its place.
//
// The compression takes too long for the thread that decodes. Many players do not know pixels in AVI files that are not square, so squeezed pictures are stretched
// here. For missing numbers the picture before is repeated in the file.
class AnalogRecorder final : public IPictureRecorder, private IFrameSource
{
public:
    ~AnalogRecorder() override;

    void start() override;
    void stop() override;
    void add(const RecordedPicture& picture, FrameRate fps, uint32_t number) override;

private:
    struct Picture
    {
        RecordedPicture picture;
        FrameRate fps;
        uint32_t number = 0;
        // Of the recording it belongs to.
        uint32_t recording = 0;
    };

    void finishFrames() override;
    void run();

    std::thread m_thread;
    std::mutex m_mutex;
    std::condition_variable m_more;
    std::condition_variable m_done;
    std::deque<Picture> m_waiting;
    size_t m_waiting_bytes = 0;
    bool m_running = false;
    // The thread has a picture.
    bool m_compressing = false;
    uint32_t m_dropped = 0;
    // Of the thread: the last picture that came in planes, as RGBA, and the last stretched one.
    std::vector<uint8_t> m_rgba_picture;
    std::vector<uint8_t> m_wide_picture;
};

} // namespace gs::analog
