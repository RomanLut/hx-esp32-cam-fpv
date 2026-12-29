#include "openipc_stream_recorder.h"

#include <cerrno>
#include <utility>

#include "Log.h"
#include "gs_recorder_thread.h"
#include "gs_recordings_storage.h"
#ifdef __ANDROID__
// Implemented in android_gs_native_bridge.cpp: MediaStore recording file descriptors.
int createRecordingFdFromNative(const std::string& path);
bool finalizeRecordingFdFromNative(bool keep);
#else
#include <fcntl.h>
#include <unistd.h>

#include "gs_sync_directory.h"
#endif

namespace gs::openipc
{

namespace
{

#ifndef __ANDROID__
// The file that createRecordingFile() created last, for closeRecordingFile().
thread_local std::string s_created_path;
#endif

//===================================================================================
//===================================================================================
// Creates a recording file (a MediaStore entry on Android); -1 on failure. Readable too:
// the recorder reads the header back to write the duration into it.
int createRecordingFile(const std::string& path)
{
#ifdef __ANDROID__
    return createRecordingFdFromNative(path);
#else
    const int fd = open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd >= 0)
    {
        s_created_path = path;
        gs::syncDirectoryOf(path);
    }
    return fd;
#endif
}

//===================================================================================
//===================================================================================
// Publishes the closed file that createRecordingFile() created last, or deletes it when nothing is in it.
bool publishRecordingFile(bool keep)
{
#ifdef __ANDROID__
    return finalizeRecordingFdFromNative(keep);
#else
    return keep || unlink(s_created_path.c_str()) == 0;
#endif
}

//===================================================================================
//===================================================================================
// "path_2.mp4" for the second file. The names stay unique when the camera changes twice within the second a timestamp
// resolves.
std::string pathOfFile(std::string path, int number)
{
    if (number > 1)
    {
        path.insert(path.rfind('.'), "_" + std::to_string(number));
    }
    return path;
}

//===================================================================================
//===================================================================================
// Creates the file with the next free number after "number", which it gets. An older recording can have the same time in
// its name, on a board without a clock battery, and its first file may be deleted.
int createNextFile(const std::string& first_path, int& number, std::string& path)
{
    while (true)
    {
        path = pathOfFile(first_path, number + 1);
        errno = 0;
        const int fd = createRecordingFile(path);
        if (fd < 0 && errno != EEXIST)
        {
            return -1;
        }
        number++;
        if (fd >= 0)
        {
            return fd;
        }
    }
}

}

//===================================================================================
//===================================================================================
// Finishes a recording still open.
StreamRecorder::~StreamRecorder()
{
    stop();
    wait();
}

//===================================================================================
//===================================================================================
// Starts the thread. The recording begins with the next keyframe.
void StreamRecorder::start(const std::string& path)
{
    stop();
    wait();
    {
        const std::lock_guard<std::mutex> control(m_control_mutex);
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_queue.clear();
        m_queue_bytes = 0;
        m_gap = false;
        m_dropped = 0;
        m_samples = 0;
        m_recording = true;
        m_thread = std::thread(&StreamRecorder::run, this, path);
    }
    if (m_want_keyframe)
    {
        m_want_keyframe();
    }
}

//===================================================================================
//===================================================================================
// The pictures in the queue still belong to the recording.
void StreamRecorder::stop()
{
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_recording = false;
    }
    m_more.notify_one();
}

//===================================================================================
//===================================================================================
// After stop(), or the thread would go on.
void StreamRecorder::wait()
{
    const std::lock_guard<std::mutex> control(m_control_mutex);
    if (m_thread.joinable())
    {
        m_thread.join();
    }
}

//===================================================================================
//===================================================================================
// False also after a failure.
bool StreamRecorder::isRecording() const
{
    const std::lock_guard<std::mutex> lock(m_mutex);
    return m_recording;
}

//===================================================================================
//===================================================================================
// Samples written so far.
uint64_t StreamRecorder::samples() const
{
    const std::lock_guard<std::mutex> lock(m_mutex);
    return m_samples;
}

//===================================================================================
//===================================================================================
// A picture that follows a missing one cannot be decoded, so a gap lasts until the next keyframe.
void StreamRecorder::add(AccessUnit&& unit, const AccessUnitAssembler& assembler, int width, int height)
{
    if (!unit.has_vcl)
    {
        return;
    }
    const std::chrono::steady_clock::time_point arrival = std::chrono::steady_clock::now();
    bool want_keyframe = false;
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_recording)
        {
            return;
        }
        const bool new_parameters = !m_parameters || m_parameters->sps != assembler.sps() || m_parameters->pps != assembler.pps() || m_parameters->vps != assembler.vps();
        const size_t bytes = unit.data.size() + (new_parameters ? assembler.sps().size() + assembler.pps().size() + assembler.vps().size() : 0);
        // After a gap half of the queue must be free, or the next one would come at once.
        const bool room = m_queue_bytes + bytes <= (m_gap ? kMaxQueueBytes / 2 : kMaxQueueBytes);
        if (!room || (m_gap && !unit.keyframe))
        {
            // Now and then, as the answer can get lost.
            constexpr uint32_t kPicturesBetweenRequests = 30;
            m_gap_pictures = m_gap ? m_gap_pictures + 1 : 1;
            want_keyframe = room && m_gap_pictures % kPicturesBetweenRequests == 0;
            m_gap = true;
            m_dropped++;
        }
        else
        {
            m_gap = false;
            if (new_parameters)
            {
                m_parameters = std::make_shared<const OpenIpcMp4Recorder::ParameterSets>(OpenIpcMp4Recorder::ParameterSets::of(assembler));
            }
            m_queue_bytes += bytes;
            m_queue.push_back({std::move(unit), m_parameters, width, height, arrival, bytes});
        }
    }
    m_more.notify_one();
    if (want_keyframe && m_want_keyframe)
    {
        m_want_keyframe();
    }
}

//===================================================================================
//===================================================================================
// A recording from its first to its last file.
void StreamRecorder::run(std::string path)
{
    setRecorderThreadPriority();
    m_unchecked_bytes = 0;
    int files = 1;
    const char* failure = nullptr;
    const int fd = createRecordingFile(path);
    bool open = fd >= 0;
    if (!open || !m_mp4.start(fd, path))
    {
        failure = "cannot create the file";
    }

    std::unique_lock<std::mutex> lock(m_mutex);
    while (failure == nullptr)
    {
        m_more.wait(lock, [this] { return !m_queue.empty() || !m_recording; });
        if (m_queue.empty())
        {
            break;
        }
        const Picture picture = std::move(m_queue.front());
        m_queue.pop_front();
        m_queue_bytes -= picture.bytes;
        const uint32_t dropped = std::exchange(m_dropped, 0);
        lock.unlock();
        if (dropped > 0 && s_recordingsStorage != nullptr)
        {
            s_recordingsStorage->reportRecordingGap(dropped);
        }
        failure = write(picture, path, files);
        lock.lock();
    }
    m_recording = false;
    m_queue.clear();
    m_queue_bytes = 0;
    lock.unlock();

    if (files == 0)
    {
        // The next file could not be created.
        open = false;
    }
    if (open)
    {
        const bool complete = m_mp4.stop();
        if (!(publish() && complete) && failure == nullptr)
        {
            failure = "cannot finish the file";
        }
    }
    else
    {
        m_mp4.stop();
    }
    if (s_recordingsStorage != nullptr)
    {
        if (failure != nullptr)
        {
            s_recordingsStorage->reportRecordingFailure(failure);
        }
        // For the display.
        s_recordingsStorage->refreshGroundStorageStatus();
    }
}

//===================================================================================
//===================================================================================
// Writes a picture, with another file when the stream has changed. Returns the reason when the recording cannot go on;
// "files", the number of the last file, is 0 then when no file is open.
const char* StreamRecorder::write(const Picture& picture, const std::string& first_path, int& files)
{
    m_mp4.writeAccessUnit(picture.unit, *picture.parameters, picture.width, picture.height, picture.arrival);
    if (m_mp4.needsNextFile())
    {
        // The recorder has closed the file and keeps the picture for the next one.
        const bool published = publish();
        std::string path;
        const int fd = createNextFile(first_path, files, path);
        if (fd < 0)
        {
            LOGE("Recording stopped: cannot create {}", path);
            files = 0;
            return "cannot create the next file";
        }
        m_mp4.continueInto(fd, path);
        if (!published)
        {
            return "cannot finish the file";
        }
    }
    if (!m_mp4.isRecording())
    {
        return "the recorder closed the file";
    }
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_samples = m_mp4.samplesWritten();
    }
    m_unchecked_bytes += picture.unit.data.size();
    if (m_unchecked_bytes >= RecordingsStorage::kSpaceCheckBytes)
    {
        m_unchecked_bytes = 0;
        if (s_recordingsStorage != nullptr && !s_recordingsStorage->hasRoomToContinue())
        {
            return "the storage is nearly full";
        }
    }
    return nullptr;
}

//===================================================================================
//===================================================================================
// After the recorder has closed a file. Without a keyframe there is nothing in it, and it is deleted.
bool StreamRecorder::publish()
{
    const bool keep = m_mp4.samplesWritten() > 0;
    if (!keep)
    {
        LOGI("Recording: no pictures came, the file is deleted");
    }
    return publishRecordingFile(keep);
}

}
