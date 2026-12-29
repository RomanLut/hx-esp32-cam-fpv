#pragma once

#include <cstddef>
#include <cstdint>
#include <chrono>
#include <mutex>
#include <string>
#include <vector>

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
    // path is a new file in the recordings directory; the recorder creates it.
    virtual bool startExternalRecording(const std::string& path) = 0;
    virtual void stopExternalRecording() = 0;
    virtual bool isExternalRecording() const = 0;
};

//===================================================================================
//===================================================================================
// Provides shared recording logic with platform-specific storage operations.
class RecordingsStorage
{
public:
    virtual ~RecordingsStorage() = default;

    void refreshGroundStorageStatus();
    GroundStorageStatus groundStorageStatus() const;
    bool isRecording() const;
    void toggleRecording(int width, int height, const char* reason);
    // Ends a running recording, does nothing without one.
    void stopRecording(const char* reason);
    // fps is the frame rate of the source, 0 for an ESP32 camera, whose mode tells it.
    void writeVideoFrame(const uint8_t* frame_data, size_t frame_size, uint32_t frame_index, uint8_t fps = 0);
    std::vector<RecordingEntry> listRecordings() const;
    bool deleteRecording(const std::string& path);
    // Installs (or with nullptr removes, stopping it first) the external recorder.
    void setExternalRecorder(IExternalRecorder* recorder);
    // A recording ended by itself or could not start: logs why and shows it to the user.
    // Takes no lock that a recorder calls with, so an external one can report at any time.
    void reportRecordingFailure(const char* reason);
    // The text of that report for the status line; empty after a while, and as soon as a
    // recording runs again.
    std::string recordingAlert() const;
    // Where the raw samples of the analog mode are recorded, see SampleRecorder. Empty where that is not offered.
    virtual std::string sampleRecordingDirectory() const { return {}; }
    // A new file there, named by the time like the videos.
    std::string buildSamplePath(const char* extension) const;

protected:
    virtual bool queryGroundStorageStatus(GroundStorageStatus& status) const = 0;
    virtual std::string recordingDirectory() const = 0;
    virtual std::string recordingsListDirectory() const { return recordingDirectory(); }
    virtual bool openRecordingFile(const std::string& path) = 0;
    virtual bool writeRecordingData(const void* data, size_t size) = 0;
    virtual bool seekRecordingFile(long offset, int origin) = 0;
    // Both return false when data written before did not reach the storage: a buffered
    // write can succeed and fail only here.
    virtual bool flushRecordingFile() = 0;
    virtual bool closeRecordingFile() = 0;

private:
    bool startRecordingLocked(int width, int height, const char* reason);
    bool closeSegmentLocked(const char* reason);
    bool stopRecordingLocked(const char* reason);
    bool updateRecordingModeLocked(int width, int height, const Ground2Air_Config_Packet& config_snapshot, bool source_changed);
    bool writeAviFrameLocked(const uint8_t* frame_data, size_t frame_size, int width, int height);
    std::string buildRecordingPath(const char* extension) const;
    static std::string buildTimePath(const std::string& directory, const std::string& list_directory, const char* extension);
    void failRecordingLocked(const char* reason);
    void clearRecordingAlert();

    mutable std::mutex m_mutex;
    // The alert has its own lock: the renderer asks for it at every frame.
    mutable std::mutex m_alert_mutex;
    std::string m_alert;
    std::chrono::steady_clock::time_point m_alert_tp = {};
    GroundStorageStatus m_ground_storage_status = {};
    bool m_is_recording = false;
    uint8_t m_avi_fps = 0;
    // The fps argument of writeVideoFrame().
    uint8_t m_source_fps = 0;
    uint16_t m_avi_frame_width = 0;
    uint16_t m_avi_frame_height = 0;
    uint32_t m_avi_frame_count = 0;
    bool m_has_previous_video_frame = false;
    uint32_t m_previous_video_frame_index = 0;
    int m_previous_video_frame_width = 0;
    int m_previous_video_frame_height = 0;
    std::vector<uint8_t> m_previous_video_frame;
    bool m_avi_ov2640_high_fps = false;
    bool m_avi_ov3660_high_fps = false;
    bool m_avi_ov5640_high_fps = false;
    IExternalRecorder* m_external_recorder = nullptr;
};

extern RecordingsStorage* s_recordingsStorage;
