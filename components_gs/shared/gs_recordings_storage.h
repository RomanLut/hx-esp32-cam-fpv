#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "gs_camera_hardware.h"
#include "gs_frame_rate.h"
#include "packets.h"

//===================================================================================
//===================================================================================
// Describes a single recording file available for playback.
struct RecordingEntry
{
    std::string name;   // filename without extension
    std::string extension;
    std::string path;
    size_t size_kb = 0;
};

//===================================================================================
//===================================================================================
// Describes ground storage capacity and free space for recordings.
struct GroundStorageStatus
{
    uint64_t free_space_bytes = 0;
    uint64_t total_space_bytes = 0;
};

//===================================================================================
//===================================================================================
// Less than 5% is free, in any unit. The menu shows such a storage in red. One of unknown size is not low.
constexpr bool isStorageLow(uint64_t free_space, uint64_t total_space)
{
    return total_space > 0 && free_space * 20 < total_space;
}

//===================================================================================
//===================================================================================
// A recorder that writes its own container from a stream the AVI path does not carry
// (OpenIPC: H.264/H.265 into MP4). While one is installed, the GS record toggle drives
// it instead of the AVI recorder.
class IExternalRecorder
{
public:
    virtual ~IExternalRecorder() = default;
    virtual const char* recordingExtension() const = 0;
    // path is a new file in the recordings directory; the recorder creates it. It may do so later, on its own thread, and
    // report a failure with reportRecordingFailure().
    virtual bool startExternalRecording(const std::string& path) = 0;
    // Takes no more pictures. The file may still be written after that.
    virtual void stopExternalRecording() = 0;
    // Waits until a stopped recording is complete in its file.
    virtual void waitForExternalRecording() = 0;
    // Asked for every drawn picture: must not wait for the storage.
    virtual bool isExternalRecording() const = 0;
};

//===================================================================================
//===================================================================================
// Something between the camera and RecordingsStorage in which frames wait, such as a compression.
class IFrameSource
{
public:
    virtual ~IFrameSource() = default;
    // Waits until all frames of the recording that was stopped have been given to writeVideoFrame(). Called by the
    // writing thread.
    virtual void finishFrames() = 0;
};

//===================================================================================
//===================================================================================
// Provides shared recording logic with platform-specific storage operations.
//
// The AVI files are written by a thread of their own, one for each recording: it alone opens, writes, splits, syncs and
// closes them. A storage can take seconds for any of that, so the threads that receive and draw only leave frames in a
// queue and read a flag.
//
// A derived class has to call stopRecording() in its destructor, as the thread calls its methods.
class RecordingsStorage
{
public:
    virtual ~RecordingsStorage() = default;

    // False when the storage does not tell it.
    bool refreshGroundStorageStatus();
    GroundStorageStatus groundStorageStatus() const;
    // Never waits for the storage.
    bool isRecording() const;
    // Starts a recording, or ends the running one without waiting for the end of its file.
    void toggleRecording(int width, int height, const char* reason);
    // Ends a running recording and waits until its file is complete: before a playback, an exit or another mode.
    void stopRecording(const char* reason);
    // Starts a recording if none runs, for something that wants a video beside it. Returns its number, or 0 when there is
    // one already or it cannot start.
    uint32_t startIfIdle(const char* reason);
    // Ends that recording, but not one that the user started later.
    void stopIfOwned(uint32_t recording, const char* reason);
    // Takes a frame for the running recording. It is copied and written later. fps is the frame rate of the source,
    // unknown for an ESP32 camera, whose mode tells it. A frame that has waited somewhere brings the number of its
    // recording: it is taken also after the stop, but not into another recording.
    void writeVideoFrame(const uint8_t* frame_data, size_t frame_size, uint32_t frame_index, gs::FrameRate fps = {}, uint32_t recording = 0);
    // The number of the running AVI recording, 0 without one.
    uint32_t runningRecording() const;
    // Whether frames with this number are still taken.
    bool takesFramesOf(uint32_t recording) const;
    // Installs the source of the frames, or with nullptr removes it, which ends a running recording first.
    void setFrameSource(IFrameSource* source);
    // Waits until all frames so far are in the file.
    void waitUntilWritten();
    std::vector<RecordingEntry> listRecordings() const;
    bool deleteRecording(const std::string& path);
    // Installs (or with nullptr removes, stopping it first) the external recorder.
    void setExternalRecorder(IExternalRecorder* recorder);
    // Whether there is room to start a recording, and for a running one to go on. The same for all kinds of files.
    bool hasRoomToStart();
    bool hasRoomToContinue();
    // How much may be written between two looks at the free space.
    static constexpr uint64_t kSpaceCheckBytes = 8 * 1024 * 1024;
    // A recording ended by itself or could not start: logs why and shows it to the user.
    // Takes no lock that a recorder calls with, so an external one can report at any time.
    void reportRecordingFailure(const char* reason);
    // The recording goes on, but the storage was too slow for some pictures.
    void reportRecordingGap(uint32_t pictures);
    // The text of the last report for the status line; empty after a while, and as soon as a
    // recording starts again.
    std::string recordingAlert() const;
    // Where the raw samples of the analog mode are recorded, see SampleRecorder. Empty where that is not offered.
    virtual std::string sampleRecordingDirectory() const { return {}; }
    // A new file there, named by the time like the videos.
    std::string buildSamplePath(const char* extension) const;

protected:
    virtual bool queryGroundStorageStatus(GroundStorageStatus& status) const = 0;
    virtual std::string recordingDirectory() const = 0;
    virtual std::string recordingsListDirectory() const { return recordingDirectory(); }
    // The following are called by the writing thread only.
    virtual bool openRecordingFile(const std::string& path) = 0;
    virtual bool writeRecordingData(const void* data, size_t size) = 0;
    virtual bool seekRecordingFile(long offset, int origin) = 0;
    // Cuts the file off after "size" bytes and goes on writing there.
    virtual bool truncateRecordingFile(uint64_t size) = 0;
    // Brings the data to the storage. Both return false when data written before did not get there: a write can succeed
    // and fail only here. Called often, so without "now" it may be left for the next time.
    virtual bool flushRecordingFile(bool now) = 0;
    // Brings the data to the storage too. Without "keep" the file is deleted: there is nothing in it.
    virtual bool closeRecordingFile(bool keep) = 0;

private:
    //===================================================================================
    //===================================================================================
    // A frame on its way to the file, with the camera settings of its time.
    struct QueuedFrame
    {
        std::vector<uint8_t> data;
        uint32_t index = 0;
        gs::FrameRate fps;
        Ground2Air_Config_Packet config = {};
        CameraHardware hardware;
    };

    static void addCameraState(QueuedFrame& frame);

    // With m_control_mutex held.
    uint32_t start(int width, int height, const char* reason);
    void stop(const char* reason, bool wait);

    // Of the writing thread.
    void run(std::string reason);
    bool writeFrame(QueuedFrame& frame);
    bool openSegment(int width, int height, const QueuedFrame& frame, const char* reason);
    gs::FrameRate frameRateOf(int width, int height, const QueuedFrame& frame) const;
    void setSegmentFormat(int width, int height, const QueuedFrame& frame);
    bool closeSegment(const char* reason, bool damaged = false);
    bool writeSegmentEnd(bool& indexed);
    bool followSource(int width, int height, const QueuedFrame& frame, bool source_changed);
    bool writeAviFrame(const std::vector<uint8_t>& frame);
    bool flushSegment();
    bool checkSpace(size_t written);

    std::string buildRecordingPath(const char* extension) const;
    static std::string buildTimePath(const std::string& directory, const std::string& list_directory, const char* extension);
    void setAlert(const char* text);
    void clearRecordingAlert();

    // Held while a recording is started or ended, which may take long. Never needed to draw or to receive.
    std::mutex m_control_mutex;
    std::thread m_thread;

    // Held for moments only, for the following up to the alert.
    mutable std::mutex m_mutex;
    std::condition_variable m_more;
    std::condition_variable m_written;
    IExternalRecorder* m_external_recorder = nullptr;
    IFrameSource* m_frame_source = nullptr;
    std::deque<QueuedFrame> m_queue;
    size_t m_queue_bytes = 0;
    uint32_t m_dropped = 0;
    // Between start and stop.
    bool m_is_recording = false;
    // Frames of the recording with the number m_recording are taken: longer, those of the frame source come later.
    bool m_takes_frames = false;
    // The thread has something to do besides the queue: it opens or writes a file.
    bool m_writing = false;
    // Number of the last recording.
    uint32_t m_recording = 0;

    // Its own lock, as reportRecordingFailure() needs it.
    mutable std::mutex m_status_mutex;
    GroundStorageStatus m_ground_storage_status = {};

    // The alert has its own lock: the renderer asks for it at every frame.
    mutable std::mutex m_alert_mutex;
    std::string m_alert;
    std::chrono::steady_clock::time_point m_alert_tp = {};
    // Missing pictures that are not in the log yet.
    uint32_t m_gap_pictures = 0;
    std::chrono::steady_clock::time_point m_gap_logged = {};

    // Of the writing thread.
    bool m_segment_open = false;
    gs::FrameRate m_avi_fps;
    // The last that is known.
    CameraHardware m_hardware;
    // The fps argument of writeVideoFrame().
    gs::FrameRate m_source_fps;
    uint16_t m_avi_frame_width = 0;
    uint16_t m_avi_frame_height = 0;
    uint32_t m_avi_frame_count = 0;
    // Up to the end of the last whole frame.
    uint64_t m_segment_size = 0;
    uint32_t m_unflushed_frames = 0;
    // The storage has lost something of the segment, nobody knows what.
    bool m_flush_failed = false;
    // No room to go on.
    bool m_full = false;
    uint64_t m_unchecked_bytes = 0;
    bool m_has_previous_video_frame = false;
    uint32_t m_previous_video_frame_index = 0;
    std::vector<uint8_t> m_previous_video_frame;
};

extern RecordingsStorage* s_recordingsStorage;
