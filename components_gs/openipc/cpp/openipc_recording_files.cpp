#include "openipc_recording_files.h"

#include "Log.h"
#include "gs_recordings_storage.h"

#ifdef __ANDROID__
// Implemented in android_gs_native_bridge.cpp: MediaStore recording file descriptors.
int createRecordingFdFromNative(const std::string& path);
void finalizeRecordingFdFromNative();
#else
#include <fcntl.h>
#endif

namespace gs::openipc
{

namespace
{

//===================================================================================
//===================================================================================
// Creates a recording file (a MediaStore entry on Android); -1 on failure. Readable too:
// the recorder reads the header back to write the duration into it.
int createRecordingFile(const std::string& path)
{
#ifdef __ANDROID__
    return createRecordingFdFromNative(path);
#else
    return open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
#endif
}

//===================================================================================
//===================================================================================
// Publishes the file that createRecordingFile() created last.
void publishRecordingFile()
{
#ifdef __ANDROID__
    finalizeRecordingFdFromNative();
#endif
}

//===================================================================================
//===================================================================================
// Tells the user that a recording ended by itself.
void reportRecordingEnded(const char* reason)
{
    if (s_recordingsStorage != nullptr)
    {
        s_recordingsStorage->reportRecordingFailure(reason);
    }
}

}

//===================================================================================
//===================================================================================
// Creates the first file and starts the recorder with it.
bool RecordingFiles::start(const std::string& path)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    finishLocked();
    const int fd = createRecordingFile(path);
    if (fd < 0)
    {
        return false;
    }
    // The recorder owns the descriptor from here on, also when start fails.
    if (!m_stream.startRecording(fd, path))
    {
        publishRecordingFile();
        return false;
    }
    m_open = true;
    m_path = path;
    m_files = 1;
    return true;
}

//===================================================================================
//===================================================================================
// Finishes the recording and publishes its last file.
void RecordingFiles::stop()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    finishLocked();
}

//===================================================================================
//===================================================================================
// The recorder closes its file by itself on a codec change or a failed write; the
// MediaStore entry is finalized here then. A changed resolution is not an end: the
// recording goes on in its next file.
void RecordingFiles::follow()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_open && m_stream.recordingNeedsNextFile())
    {
        continueLocked();
    }
    if (m_open && !m_stream.isRecording())
    {
        LOGW("The recording was ended by the recorder; finalizing it");
        finishLocked();
        reportRecordingEnded("the recorder closed the file");
    }
}

//===================================================================================
//===================================================================================
// Publishes the finished file and goes on in "<first file>_2.mp4", "_3" and so on. The
// names stay unique when the camera changes twice within the second a timestamp resolves.
void RecordingFiles::continueLocked()
{
    publishRecordingFile();
    m_files++;
    std::string path = m_path;
    path.insert(path.rfind('.'), "_" + std::to_string(m_files));
    const int fd = createRecordingFile(path);
    if (fd < 0)
    {
        LOGE("Recording stopped: cannot create {}", path);
        m_stream.stopRecording();
        m_open = false;
        reportRecordingEnded("cannot create the next file");
        return;
    }
    // On failure the recording has ended meanwhile; follow() publishes the file.
    m_stream.continueRecording(fd, path);
}

//===================================================================================
//===================================================================================
// Stops the recorder if needed and finalizes an open MediaStore entry (once).
void RecordingFiles::finishLocked()
{
    if (!m_open)
    {
        return;
    }
    const bool complete = m_stream.stopRecording();
    publishRecordingFile();
    m_open = false;
    if (!complete)
    {
        reportRecordingEnded("cannot finish the file");
    }
}

}
