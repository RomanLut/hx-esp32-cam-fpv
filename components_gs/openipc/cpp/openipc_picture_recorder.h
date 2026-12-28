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
#include "openipc_mp4_recorder.h"
#include "openipc_recording_files.h"

namespace gs::openipc
{

//===================================================================================
//===================================================================================
// Records pictures as H.264 with a hardware encoder, into the same MP4 files as the video of the OpenIPC cameras. For
// devices whose CPU is too slow to compress every picture to JPEG beside the reception: the Raspberry Pi 4.
//
// The thread of the recorder encodes and writes; the end of a recording is its work too, so the menu does not wait.
class PictureMp4Recorder final : public IPictureRecorder, public IExternalRecorder, public IRecordedStream
{
public:
    explicit PictureMp4Recorder(std::unique_ptr<IVideoEncoder> encoder);
    ~PictureMp4Recorder() override;

    void start() override;
    void stop() override;
    void add(const RecordedPicture& picture, uint8_t fps, uint32_t number) override;

    const char* recordingExtension() const override { return "mp4"; }
    bool startExternalRecording(const std::string& path) override;
    void stopExternalRecording() override;
    bool isExternalRecording() const override;

    bool startRecording(int fd, const std::string& path) override { return m_mp4.start(fd, path); }
    bool recordingNeedsNextFile() const override { return m_mp4.needsNextFile(); }
    bool continueRecording(int fd, const std::string& path) override { return m_mp4.continueInto(fd, path); }
    bool stopRecording() override { return m_mp4.stop(); }
    bool isRecording() const override { return m_mp4.isRecording(); }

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
    void finish();
    void addEncoded(const uint8_t* data, size_t size, uint32_t time_90k);

    std::thread m_thread;
    mutable std::mutex m_mutex;
    std::condition_variable m_more;
    std::condition_variable m_finished;
    // Guarded by m_mutex.
    std::deque<Picture> m_waiting;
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

    OpenIpcMp4Recorder m_mp4;
    RecordingFiles m_files;
};

}
