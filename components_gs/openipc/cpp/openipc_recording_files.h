#pragma once

#include <mutex>
#include <string>

namespace gs::openipc
{

//===================================================================================
//===================================================================================
// A received stream that can be recorded, see OpenIpcMp4Recorder.
class IRecordedStream
{
public:
    virtual ~IRecordedStream() = default;
    // Takes ownership of fd, also when it fails.
    virtual bool startRecording(int fd, const std::string& path) = 0;
    // The camera changed the stream (a new resolution): the recording goes on once
    // continueRecording() brings its next file.
    virtual bool recordingNeedsNextFile() const = 0;
    virtual bool continueRecording(int fd, const std::string& path) = 0;
    // False when the end of the file could not be written.
    virtual bool stopRecording() = 0;
    virtual bool isRecording() const = 0;
};

//===================================================================================
//===================================================================================
// Creates and publishes the files of a recording: MediaStore entries on Android. The
// methods may be called from any thread.
class RecordingFiles
{
public:
    explicit RecordingFiles(IRecordedStream& stream) : m_stream(stream) {}

    // path is that of the first file.
    bool start(const std::string& path);
    // Also publishes a file whose recorder already closed by itself.
    void stop();
    // To be called often, not on a thread that decodes the video: goes on in the next
    // file, or takes note that the recorder ended the recording.
    void follow();

private:
    void finishLocked();
    void continueLocked();

    IRecordedStream& m_stream;
    // Held while a file is opened, so that a recording being started is not mistaken for
    // an ended one.
    std::mutex m_mutex;
    // A file is open (created, not yet published). Kept apart from the recorder, which can
    // close its file by itself.
    bool m_open = false;
    // First file of the recording and the number of its files so far.
    std::string m_path;
    int m_files = 0;
};

}
