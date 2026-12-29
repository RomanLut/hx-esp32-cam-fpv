#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "openipc_access_unit.h"
#include "openipc_mp4_recorder.h"

namespace gs::openipc
{

//===================================================================================
//===================================================================================
// Records a received or encoded stream into MP4 files (MediaStore entries on Android).
//
// A thread, one for each recording, does everything that touches the storage: it creates, writes, syncs, closes and
// publishes the files. The thread that decodes the video only leaves the pictures in a queue. When the camera changes the
// stream (a new resolution), the recording goes on in "<first file>_2.mp4", "_3" and so on. Every picture that was added
// before stop() is written, also when it needs another file.
class StreamRecorder
{
public:
    // Called when the recording could use a keyframe now: at its start, and after pictures were left out.
    explicit StreamRecorder(std::function<void()> want_keyframe = {}) : m_want_keyframe(std::move(want_keyframe)) {}
    ~StreamRecorder();

    // path is that of the first file, which the thread creates. A failure is reported to the user.
    void start(const std::string& path);
    // Takes no more pictures. The thread still writes what waits.
    void stop();
    // Waits for the end of the files after stop().
    void wait();
    // Whether pictures are taken. Never waits for the storage.
    bool isRecording() const;
    // Called by the thread that decodes. Never waits for the storage: when that is too slow for too long, pictures are left
    // out up to the next keyframe.
    void add(AccessUnit&& unit, const AccessUnitAssembler& assembler, int width, int height);
    // How many samples and files the last recording has.
    uint64_t samples() const;

    // Pictures that may wait, more than ten seconds of a camera with 24 Mbit/s.
    static constexpr size_t kMaxQueueBytes = 32 * 1024 * 1024;

private:
    struct Picture
    {
        AccessUnit unit;
        std::shared_ptr<const OpenIpcMp4Recorder::ParameterSets> parameters;
        int width = 0;
        int height = 0;
        std::chrono::steady_clock::time_point arrival;
        // What it adds to the queue, with the parameters where they are new.
        size_t bytes = 0;
    };

    void run(std::string path);
    const char* write(const Picture& picture, const std::string& first_path, int& files);
    bool publish();

    std::function<void()> m_want_keyframe;
    // start(), stop() and wait().
    std::mutex m_control_mutex;
    std::thread m_thread;

    // Held for moments only.
    mutable std::mutex m_mutex;
    std::condition_variable m_more;
    std::deque<Picture> m_queue;
    size_t m_queue_bytes = 0;
    bool m_recording = false;
    // The queue was full; the next picture to take is a keyframe.
    bool m_gap = false;
    // Pictures left out in this gap, and those not reported yet.
    uint32_t m_gap_pictures = 0;
    uint32_t m_dropped = 0;
    std::shared_ptr<const OpenIpcMp4Recorder::ParameterSets> m_parameters;
    uint64_t m_samples = 0;

    // Of the thread.
    OpenIpcMp4Recorder m_mp4;
    uint64_t m_unchecked_bytes = 0;
};

}
