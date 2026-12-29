#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "gs_picture_recorder.h"
#include "gs_recordings_storage.h"
#include "gs_video_encoder.h"
#include "openipc_access_unit.h"
#include "openipc_stream_recorder.h"

namespace gs::openipc
{

//===================================================================================
//===================================================================================
// Records hardware-encoded H.264 or H.265 pictures in the same fragmented MP4 format as OpenIPC.
//
// The thread of the recorder encodes, and that of StreamRecorder writes. The end of a recording is their work too, so the
// menu does not wait.
class PictureMp4Recorder final : public IPictureRecorder, public IExternalRecorder
{
public:
    explicit PictureMp4Recorder(std::unique_ptr<IVideoEncoder> encoder);
    ~PictureMp4Recorder() override;

    void start() override;
    void stop() override;
    void add(const RecordedPicture& picture, FrameRate fps, uint32_t number) override;

    const char* recordingExtension() const override { return "mp4"; }
    bool startExternalRecording(const std::string& path) override;
    void stopExternalRecording() override;
    void waitForExternalRecording() override;
    bool isExternalRecording() const override;

private:
    struct Picture
    {
        Pixels pixels;
        bool planes = false;
        IVideoEncoder::Format format;
        uint32_t number = 0;
    };

    bool leavesOutLocked(uint32_t number);
    void run();
    void write(const Picture& picture);
    void fail(const char* reason);
    bool finish();
    static uint32_t ticks(uint32_t pictures, FrameRate fps);
    void addEncoded(const uint8_t* data, size_t size, uint32_t time_90k);

    std::thread m_thread;
    mutable std::mutex m_mutex;
    std::condition_variable m_more;
    std::condition_variable m_finished;
    // Guarded by m_mutex.
    std::deque<Picture> m_waiting;
    size_t m_waiting_bytes = 0;
    bool m_running = false;
    // The user wants a recording and it did not fail.
    bool m_recording = false;
    // It ended, and the thread still has to write the rest.
    bool m_finishing = false;
    uint32_t m_dropped = 0;
    // Pictures from now on of which only every second one is recorded, and how many that will be the next time.
    uint32_t m_half_rate_left = 0;
    uint32_t m_half_rate_next = 0;

    // Of the thread.
    std::unique_ptr<IVideoEncoder> m_encoder;
    AccessUnitAssembler m_assembler;
    // The stream the encoder makes now; no width without one.
    IVideoEncoder::Format m_format;
    uint32_t m_last_number = 0;
    uint32_t m_time_90k = 0;
    // The time is counted from the first picture with the same rate, so that nothing adds up.
    uint32_t m_base_number = 0;
    uint32_t m_base_time_90k = 0;

    StreamRecorder m_files;
};

}
