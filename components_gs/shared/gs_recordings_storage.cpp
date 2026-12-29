#include "gs_recordings_storage.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include "Log.h"
#include "avi.h"
#include "gs_recorder_thread.h"
#include "gs_runtime_core.h"
#include "gs_runtime_state.h"
#include "gs_shared_runtime.h"
#include "gs_shared_state.h"
#include "jpeg_parser.h"
#include "packets.h"

namespace
{

constexpr uint32_t kMaxRepeatedMissingFrames = 40;
// A file with this many frames is full and the next one starts.
constexpr uint32_t kSplitFrameCount = DVR_MAX_FRAMES - 1;
constexpr uint64_t kSplitBytes = 50 * 1024 * 1024;
// Frames that may wait for the storage: many seconds of an ESP32 camera, a few of an analog one.
constexpr size_t kMaxQueueBytes = 32 * 1024 * 1024;
// Frames between two flushes.
constexpr uint32_t kFlushFrames = 30;
// How long the status line shows that the recording has ended.
constexpr auto kRecordingAlertTime = std::chrono::seconds(15);

//===================================================================================
//===================================================================================
// Counts skipped frame indexes between two increasing completed-frame numbers,
// clamped to the repeat cap. Lower numbers are treated as stream resets.
uint32_t countMissingFramesToRepeat(uint32_t current_frame_index, uint32_t previous_frame_index)
{
    if (current_frame_index <= previous_frame_index)
    {
        return 0;
    }

    const uint32_t skipped_frames = current_frame_index - previous_frame_index - 1u;
    return std::min(skipped_frames, kMaxRepeatedMissingFrames);
}

}

//===================================================================================
//===================================================================================
// Refreshes cached ground storage statistics from the platform-specific backend.
bool RecordingsStorage::refreshGroundStorageStatus()
{
    GroundStorageStatus status = {};
    const bool known = queryGroundStorageStatus(status);
    if (!known)
    {
        status = {};
    }
    std::lock_guard<std::mutex> lock(m_status_mutex);
    m_ground_storage_status = status;
    return known;
}

//===================================================================================
//===================================================================================
// Returns the latest cached ground storage status.
GroundStorageStatus RecordingsStorage::groundStorageStatus() const
{
    std::lock_guard<std::mutex> lock(m_status_mutex);
    return m_ground_storage_status;
}

//===================================================================================
//===================================================================================
// Reports whether ground video recording is currently active.
bool RecordingsStorage::isRecording() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_is_recording || (m_external_recorder != nullptr && m_external_recorder->isExternalRecording());
}

//===================================================================================
//===================================================================================
// Installs or removes the external recorder. Whatever records ends first, with a complete file: on Android only one
// file can be open at a time.
void RecordingsStorage::setExternalRecorder(IExternalRecorder* recorder)
{
    std::lock_guard<std::mutex> control(m_control_mutex);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_external_recorder == recorder)
        {
            return;
        }
    }
    stop("another recorder", true);
    std::lock_guard<std::mutex> lock(m_mutex);
    m_external_recorder = recorder;
}

//===================================================================================
//===================================================================================
// The source must stay until the writing thread has the last frames from it.
void RecordingsStorage::setFrameSource(IFrameSource* source)
{
    std::lock_guard<std::mutex> control(m_control_mutex);
    if (source == nullptr)
    {
        stop("the source of the frames ends", true);
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    m_frame_source = source;
}

//===================================================================================
//===================================================================================
// For frames that wait before they get to writeVideoFrame().
uint32_t RecordingsStorage::runningRecording() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_is_recording ? m_recording : 0;
}

//===================================================================================
//===================================================================================
// False after a failure, so nobody has to prepare them.
bool RecordingsStorage::takesFramesOf(uint32_t recording) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_takes_frames && recording == m_recording;
}

//===================================================================================
//===================================================================================
// More than a running recording needs, or a new one would end at once. A storage that does not tell its free space may
// have some: whether it works shows when the file is created.
bool RecordingsStorage::hasRoomToStart()
{
    return !refreshGroundStorageStatus() || groundStorageStatus().free_space_bytes >= kGSMinFreeSpaceToStartBytes;
}

//===================================================================================
//===================================================================================
// A storage that does not tell its free space is no reason to end a recording: a full one also refuses the data.
bool RecordingsStorage::hasRoomToContinue()
{
    return !refreshGroundStorageStatus() || groundStorageStatus().free_space_bytes >= kGSMinFreeSpaceBytes;
}

//===================================================================================
//===================================================================================
// Logs why there is no recording and keeps the alert for the status line. The free space
// is measured now: a write error on a full storage is reported as such.
void RecordingsStorage::reportRecordingFailure(const char* reason)
{
    const bool full = !hasRoomToContinue();
    LOGW("Recording is off: {}{}", reason, full ? ", the storage is full" : "");
    setAlert(full ? "GS STORAGE FULL, NOT RECORDING!" : "GS NOT RECORDING!");
}

//===================================================================================
//===================================================================================
// The user should know that the file has a gap. Called for every picture while the storage is too slow, so the log gets
// one line in a second.
void RecordingsStorage::reportRecordingGap(uint32_t pictures)
{
    {
        std::lock_guard<std::mutex> lock(m_alert_mutex);
        m_gap_pictures += pictures;
        const auto now = std::chrono::steady_clock::now();
        if (now - m_gap_logged >= std::chrono::seconds(1))
        {
            LOGW("The storage is too slow, {} pictures are missing in the recording", m_gap_pictures);
            m_gap_logged = now;
            m_gap_pictures = 0;
        }
    }
    setAlert("GS STORAGE TOO SLOW, PICTURES MISSING!");
}

//===================================================================================
//===================================================================================
// The text for the status line.
void RecordingsStorage::setAlert(const char* text)
{
    std::lock_guard<std::mutex> lock(m_alert_mutex);
    m_alert = text;
    m_alert_tp = std::chrono::steady_clock::now();
}

//===================================================================================
//===================================================================================
// Returns the alert while it is new.
std::string RecordingsStorage::recordingAlert() const
{
    std::lock_guard<std::mutex> lock(m_alert_mutex);
    return !m_alert.empty() && std::chrono::steady_clock::now() - m_alert_tp < kRecordingAlertTime ? m_alert : std::string();
}

//===================================================================================
//===================================================================================
// A new recording: an older alert is no longer true.
void RecordingsStorage::clearRecordingAlert()
{
    std::lock_guard<std::mutex> lock(m_alert_mutex);
    m_alert.clear();
}

//===================================================================================
//===================================================================================
// The record key.
void RecordingsStorage::toggleRecording(int width, int height, const char* reason)
{
    std::lock_guard<std::mutex> control(m_control_mutex);
    if (isRecording())
    {
        stop(reason, false);
    }
    else
    {
        start(width, height, reason);
    }
}

//===================================================================================
//===================================================================================
// Ends a recording if one runs. Also waits for the file of one that was ended just before.
void RecordingsStorage::stopRecording(const char* reason)
{
    std::lock_guard<std::mutex> control(m_control_mutex);
    stop(reason, true);
}

//===================================================================================
//===================================================================================
// Looks and starts at once, so that nobody else can start one in between.
uint32_t RecordingsStorage::startIfIdle(const char* reason)
{
    std::lock_guard<std::mutex> control(m_control_mutex);
    return isRecording() ? 0 : start(0, 0, reason);
}

//===================================================================================
//===================================================================================
// The user may have ended the recording and started another one meanwhile, which has another number.
void RecordingsStorage::stopIfOwned(uint32_t recording, const char* reason)
{
    std::lock_guard<std::mutex> control(m_control_mutex);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (recording == 0 || recording != m_recording)
        {
            return;
        }
    }
    stop(reason, true);
}

//===================================================================================
//===================================================================================
// Starts the external recorder or the thread that writes AVI files. Returns the number of the recording, 0 on failure.
// A file that cannot be created is reported by the thread that tries.
uint32_t RecordingsStorage::start(int width, int height, const char* reason)
{
    reason = reason != nullptr ? reason : "unknown";
    // The file of the recording before may not be complete yet.
    stop(reason, true);
    if (!hasRoomToStart())
    {
        LOGW("No recording: less than {} MB free ({})", kGSMinFreeSpaceToStartBytes / (1024 * 1024), reason);
        setAlert("GS STORAGE FULL, NOT RECORDING!");
        return 0;
    }
    clearRecordingAlert();

    IExternalRecorder* external = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        external = m_external_recorder;
    }
    if (external != nullptr)
    {
        // Only setExternalRecorder() takes it away, which waits for this method.
        const std::string path = buildRecordingPath(external->recordingExtension());
        const bool started = external->startExternalRecording(path);
        LOGI("External recording {} {} ({})", started ? "started" : "failed to start", path, reason);
        if (!started)
        {
            reportRecordingFailure("cannot create the file");
            return 0;
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        return ++m_recording;
    }

#ifndef WRITE_RAW_MJPEG_STREAM
    if (!prepAviBuffers())
    {
        reportRecordingFailure("no memory for the index");
        return 0;
    }
#endif
    m_source_fps = {};
    m_avi_frame_width = static_cast<uint16_t>(width);
    m_avi_frame_height = static_cast<uint16_t>(height);
    std::lock_guard<std::mutex> lock(m_mutex);
    m_queue.clear();
    m_queue_bytes = 0;
    m_dropped = 0;
    m_is_recording = true;
    m_takes_frames = true;
    m_writing = true;
    m_thread = std::thread(&RecordingsStorage::run, this, std::string(reason));
    return ++m_recording;
}

//===================================================================================
//===================================================================================
// Takes no more frames; those in the queue are still written. With "wait" the files are complete on return.
void RecordingsStorage::stop(const char* reason, bool wait)
{
    IExternalRecorder* external = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        external = m_external_recorder;
        m_is_recording = false;
    }
    m_more.notify_one();
    if (external != nullptr)
    {
        const bool running = external->isExternalRecording();
        // Also one that has failed: the recorder may not know it yet.
        external->stopExternalRecording();
        if (running)
        {
            LOGI("External recording stopped ({})", reason != nullptr ? reason : "");
        }
        if (wait)
        {
            external->waitForExternalRecording();
        }
    }
    if (wait && m_thread.joinable())
    {
        m_thread.join();
    }
}

//===================================================================================
//===================================================================================
// Leaves a frame for the writing thread. Called by the threads that receive, so it never waits for the storage: when
// that is too slow for too long, frames are left out. The one before is repeated for them as for frames lost on the air.
void RecordingsStorage::writeVideoFrame(const uint8_t* frame_data, size_t frame_size, uint32_t frame_index, gs::FrameRate fps, uint32_t recording)
{
    if (frame_data == nullptr || frame_size == 0)
    {
        return;
    }
    // With m_mutex held. Asked twice, as the recording can change while the frame is copied.
    const auto takeFrame = [&]()
    {
        if (!m_takes_frames || recording != m_recording)
        {
            return false;
        }
        if (m_queue_bytes + frame_size > kMaxQueueBytes)
        {
            m_dropped++;
            return false;
        }
        return true;
    };
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (recording == 0 && m_is_recording)
        {
            recording = m_recording;
        }
        if (!takeFrame())
        {
            return;
        }
    }

    QueuedFrame frame;
    frame.data.assign(frame_data, frame_data + frame_size);
    frame.index = frame_index;
    frame.fps = fps;
    addCameraState(frame);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!takeFrame())
        {
            return;
        }
        m_queue_bytes += frame_size;
        m_queue.push_back(std::move(frame));
    }
    m_more.notify_one();
}

//===================================================================================
//===================================================================================
// What the camera is and does now. The file may be opened much later, by a thread that must not read the globals of the
// display.
void RecordingsStorage::addCameraState(QueuedFrame& frame)
{
    frame.config = s_runtimeCore.session.copyConfigPacket();
    frame.hardware = CameraHardware::of(s_runtimeCore.session.copyLastAirStats());
}

//===================================================================================
//===================================================================================
// Returns when the thread has nothing to do.
void RecordingsStorage::waitUntilWritten()
{
    std::unique_lock<std::mutex> lock(m_mutex);
    m_written.wait(lock, [this] { return m_queue.empty() && !m_writing; });
}

//===================================================================================
//===================================================================================
// A recording from its first to its last file.
void RecordingsStorage::run(std::string reason)
{
    gs::setRecorderThreadPriority();
    m_segment_open = false;
    m_has_previous_video_frame = false;
    m_previous_video_frame.clear();
    m_full = false;
    const char* failure = nullptr;
    QueuedFrame none;
    addCameraState(none);
    m_hardware = none.hardware;
    if (!openSegment(m_avi_frame_width, m_avi_frame_height, none, reason.c_str()))
    {
        failure = "cannot create the file";
    }

    std::unique_lock<std::mutex> lock(m_mutex);
    bool finished = false;
    while (failure == nullptr)
    {
        m_writing = false;
        m_written.notify_all();
        m_more.wait(lock, [this] { return !m_queue.empty() || !m_is_recording; });
        if (m_queue.empty() && m_frame_source != nullptr && !finished)
        {
            // Stopped, but some frames are still there. It stays until this thread ends, see setFrameSource().
            IFrameSource* const source = m_frame_source;
            m_writing = true;
            lock.unlock();
            source->finishFrames();
            lock.lock();
            finished = true;
            continue;
        }
        if (m_queue.empty())
        {
            break;
        }
        QueuedFrame frame = std::move(m_queue.front());
        m_queue.pop_front();
        m_queue_bytes -= frame.data.size();
        const uint32_t dropped = m_dropped;
        m_dropped = 0;
        m_writing = true;
        lock.unlock();
        if (dropped > 0)
        {
            reportRecordingGap(dropped);
        }
        if (!writeFrame(frame))
        {
            failure = m_full ? "the storage is nearly full" : "cannot write the file";
        }
        lock.lock();
    }
    m_writing = true;
    m_is_recording = false;
    m_takes_frames = false;
    m_queue.clear();
    m_queue_bytes = 0;
    lock.unlock();

    if (!closeSegment(failure != nullptr ? failure : "stopped", failure != nullptr) && failure == nullptr)
    {
        failure = "cannot finish the file";
    }
    if (failure != nullptr)
    {
        reportRecordingFailure(failure);
    }
    m_previous_video_frame = {};
    refreshGroundStorageStatus();

    lock.lock();
    m_writing = false;
    m_written.notify_all();
}

//===================================================================================
//===================================================================================
// Appends a frame to the current file and repeats the previous
// frame for short frame-index gaps before writing the newly arrived frame.
bool RecordingsStorage::writeFrame(QueuedFrame& frame)
{
#ifdef WRITE_RAW_MJPEG_STREAM
    const uint32_t missing_frames = m_has_previous_video_frame
        ? countMissingFramesToRepeat(frame.index, m_previous_video_frame_index)
        : 0;
    for (uint32_t repeat_index = 0; repeat_index < missing_frames; ++repeat_index)
    {
        if (!writeRecordingData(m_previous_video_frame.data(), m_previous_video_frame.size()) || !checkSpace(m_previous_video_frame.size()))
        {
            return false;
        }
    }
    if (!writeRecordingData(frame.data.data(), frame.data.size()) || !checkSpace(frame.data.size()))
    {
        return false;
    }
    m_avi_frame_count++;
#else
    int width = 0;
    int height = 0;
    // The header is at the beginning; a damaged picture is not searched as a whole.
    constexpr size_t kMaxHeaderBytes = 2048;
    if (!getJPEGDimensions(frame.data.data(), width, height, std::min(frame.data.size(), kMaxHeaderBytes)))
    {
        LOGI("Received frame - unknown size!");
        return true;
    }

    // Not known for a moment when the connection starts anew, which says nothing about the camera.
    if (frame.hardware.known)
    {
        m_hardware = frame.hardware;
    }
    // Another source also numbers its frames differently.
    const bool source_changed = frame.fps != m_source_fps;
    const uint32_t missing_frames = m_has_previous_video_frame && !source_changed
        ? countMissingFramesToRepeat(frame.index, m_previous_video_frame_index)
        : 0;
    // Repeating happens before applying the newly arrived frame's mode. If the
    // new frame changes resolution/FPS, the gap is filled in the old AVI segment.
    // The AVI index has room for DVR_MAX_FRAMES: at the end of a segment only as many
    // repeats are written as leave the last place for the new frame, which splits the file.
    // A segment that has just ended gets none, and the next one does not begin with them.
    const uint32_t repeats = m_segment_open
        ? std::min(missing_frames, kSplitFrameCount - 1U - std::min(m_avi_frame_count, kSplitFrameCount - 1U))
        : 0;
    for (uint32_t repeat_index = 0; repeat_index < repeats; ++repeat_index)
    {
        if (!writeAviFrame(m_previous_video_frame))
        {
            return false;
        }
    }

    m_source_fps = frame.fps;
    if (!followSource(width, height, frame, source_changed) || !writeAviFrame(frame.data))
    {
        return false;
    }
#endif
    m_previous_video_frame = std::move(frame.data);
    m_previous_video_frame_index = frame.index;
    m_has_previous_video_frame = true;

#ifndef WRITE_RAW_MJPEG_STREAM
    // The next file begins with the next frame: when none comes, there is no empty file.
    if (m_avi_frame_count >= kSplitFrameCount || m_segment_size > kSplitBytes)
    {
        return closeSegment("auto_split_stop");
    }
#endif
    return true;
}

//===================================================================================
//===================================================================================
// Creates a new recording file with the header of an unfinished one.
bool RecordingsStorage::openSegment(int width, int height, const QueuedFrame& frame, const char* reason)
{
    const std::string path = buildRecordingPath(
#ifdef WRITE_RAW_MJPEG_STREAM
        "mjpeg"
#else
        "avi"
#endif
    );
    m_avi_frame_count = 0;
    m_segment_size = 0;
    m_unflushed_frames = 0;
    m_flush_failed = false;
    if (!openRecordingFile(path))
    {
        LOGW("Cannot create {}", path);
        return false;
    }
    m_segment_open = true;

#ifndef WRITE_RAW_MJPEG_STREAM
    setSegmentFormat(width, height, frame);
    buildUnfinishedAviHdr(m_avi_fps.rate, m_avi_fps.scale, m_avi_frame_width, m_avi_frame_height);
    if (!writeRecordingData(aviHeader, AVI_HEADER_LEN))
    {
        return false;
    }
    m_segment_size = AVI_HEADER_LEN;
#endif
    LOGI("start record:{} {}x{} {:.2f}fps reason:{}", path, m_avi_frame_width, m_avi_frame_height, m_avi_fps.perSecond(), reason);
    refreshGroundStorageStatus();
    return true;
}

//===================================================================================
//===================================================================================
// An ESP32 camera does not send its frame rate, but its mode and its sensor tell it.
gs::FrameRate RecordingsStorage::frameRateOf(int width, int height, const QueuedFrame& frame) const
{
    if (m_source_fps.known())
    {
        return m_source_fps;
    }
    const TVMode* mode_table = getVModeTable(m_hardware.is_esp32);
    const TVMode* mode = &mode_table[std::clamp(static_cast<int>(frame.config.camera.resolution), 0, static_cast<int>(Resolution::COUNT) - 1)];
    if (width != 0 && height != 0)
    {
        for (size_t index = 0; index < static_cast<size_t>(Resolution::COUNT); ++index)
        {
            if (mode_table[index].width == width && mode_table[index].height == height)
            {
                mode = &mode_table[index];
                break;
            }
        }
    }
    return gs::FrameRate(cameraModeFps(frame.config, *mode, m_hardware));
}

//===================================================================================
//===================================================================================
// Takes over the size and frame rate for the header.
void RecordingsStorage::setSegmentFormat(int width, int height, const QueuedFrame& frame)
{
    m_avi_fps = frameRateOf(width, height, frame);
    m_avi_frame_width = static_cast<uint16_t>(width);
    m_avi_frame_height = static_cast<uint16_t>(height);
}

//===================================================================================
//===================================================================================
// Finishes and closes the current file; false when a part of it was not written. "damaged": a write has failed, and the
// file may end with a part of a frame, which is cut off. A file without frames is deleted.
bool RecordingsStorage::closeSegment(const char* reason, bool damaged)
{
    if (!m_segment_open)
    {
        return true;
    }
    m_segment_open = false;
    bool complete = true;
#ifndef WRITE_RAW_MJPEG_STREAM
    if (m_avi_frame_count > 0)
    {
        // The index must follow the last whole frame. Without the index, or where something is lost, the file keeps the
        // header of an unfinished one, which makes players search for the frames. When only the header could not be
        // written, some of it may be there already, so the index stays.
        bool indexed = false;
        complete = !m_flush_failed && (!damaged || truncateRecordingFile(m_segment_size)) && writeSegmentEnd(indexed);
        if (!indexed)
        {
            truncateRecordingFile(m_segment_size);
        }
    }
#endif
    complete = closeRecordingFile(m_avi_frame_count > 0) && complete;
    LOGI("stop record: reason:{} frames:{}{}", reason, m_avi_frame_count, complete ? "" : ", the file is not complete");
    return complete;
}

//===================================================================================
//===================================================================================
// Writes the index and then the header. "indexed": the index is on the storage.
bool RecordingsStorage::writeSegmentEnd(bool& indexed)
{
    finalizeAviIndex(static_cast<uint16_t>(m_avi_frame_count));
    constexpr size_t kWriteBlockSize = 8192;
    std::array<uint8_t, kWriteBlockSize> write_block = {};
    while (const size_t size = writeAviIndex(write_block.data(), write_block.size()))
    {
        if (!writeRecordingData(write_block.data(), size))
        {
            return false;
        }
    }

    // Force frames+idx out to storage before rewinding to overwrite the header.
    // On Android the recording FD is FUSE-backed; writeback errors only surface
    // here, and we want them visible before we trust the file is finalized.
    // Without the frames or the index the file keeps the header of an unfinished one.
    if (!flushRecordingFile(true))
    {
        return false;
    }
    indexed = true;
    buildAviHdr(m_avi_fps.rate, m_avi_fps.scale, m_avi_frame_width, m_avi_frame_height, static_cast<uint16_t>(m_avi_frame_count));
    return seekRecordingFile(0, SEEK_SET) && writeRecordingData(aviHeader, AVI_HEADER_LEN);
}

//===================================================================================
//===================================================================================
// Makes sure that a file is open with the format of the frame: the first one of a recording is open before its first
// frame, the others begin when the source, its dimensions or the frame rate change, or when the one before was full.
bool RecordingsStorage::followSource(int width, int height, const QueuedFrame& frame, bool source_changed)
{
    if (!m_segment_open)
    {
        return openSegment(width, height, frame, "auto_split_start");
    }
    if (!source_changed &&
        (width == m_avi_frame_width) &&
        (height == m_avi_frame_height) &&
        frameRateOf(width, height, frame) == m_avi_fps)
    {
        return true;
    }

    if (m_avi_frame_count == 0)
    {
        // A recording can start before the first JPEG has revealed its dimensions.
        // Keep the header-only file open and write its real dimensions now, instead of
        // creating an immediate duplicate. The header is all the file has so far: writing
        // it again leaves the position where the first frame goes.
        setSegmentFormat(width, height, frame);
        buildUnfinishedAviHdr(m_avi_fps.rate, m_avi_fps.scale, m_avi_frame_width, m_avi_frame_height);
        return seekRecordingFile(0, SEEK_SET) && writeRecordingData(aviHeader, AVI_HEADER_LEN);
    }

    return closeSegment("auto_restart_resolution_change_stop") &&
           openSegment(width, height, frame, "auto_restart_resolution_change_start");
}

//===================================================================================
//===================================================================================
// Writes one MJPEG frame chunk into the current AVI recording. False also when the recording should not go on after it.
bool RecordingsStorage::writeAviFrame(const std::vector<uint8_t>& frame)
{
    const uint32_t jpeg_size = static_cast<uint32_t>(frame.size());
    const uint32_t filler = (4U - (jpeg_size & 0x3U)) & 0x3U;
    const uint32_t padded_size = jpeg_size + filler;

    std::array<uint8_t, 8> header = {};
    std::memcpy(header.data(), dcBuf, 4);
    std::memcpy(header.data() + 4, &padded_size, sizeof(padded_size));
    const std::array<uint8_t, 4> padding = {};
    if (!writeRecordingData(header.data(), header.size()) ||
        !writeRecordingData(frame.data(), frame.size()) ||
        (filler != 0 && !writeRecordingData(padding.data(), filler)))
    {
        return false;
    }

    buildAviIdx(padded_size);
    ++m_avi_frame_count;
    ++m_unflushed_frames;
    m_segment_size += header.size() + padded_size;
    return flushSegment() && checkSpace(header.size() + padded_size);
}

//===================================================================================
//===================================================================================
// Looks at the free space after every few megabytes. False when there is not enough to go on.
bool RecordingsStorage::checkSpace(size_t written)
{
    m_unchecked_bytes += written;
    if (m_unchecked_bytes < kSpaceCheckBytes)
    {
        return true;
    }
    m_unchecked_bytes = 0;
    m_full = !hasRoomToContinue();
    return !m_full;
}

//===================================================================================
//===================================================================================
// Periodic fsync to bound the FUSE writeback queue on Android MediaStore-backed
// FDs. Without this, ::write() returns success but the kernel can silently drop
// pages once writeback pressure builds, leaving truncated files at stop. Elsewhere it limits what a power cut takes.
// What fails here can be any of the frames since the last flush, and a later flush that succeeds does not bring it back.
bool RecordingsStorage::flushSegment()
{
    if (m_unflushed_frames < kFlushFrames)
    {
        return true;
    }
    m_unflushed_frames = 0;
    m_flush_failed = !flushRecordingFile(false);
    return !m_flush_failed;
}

//===================================================================================
//===================================================================================
// Builds a timestamped recording path inside the platform-selected recordings directory.
std::string RecordingsStorage::buildRecordingPath(const char* extension) const
{
    // On Android the files are listed in another directory than the one they are named with.
    return buildTimePath(recordingDirectory(), recordingsListDirectory(), extension);
}

//===================================================================================
//===================================================================================
// Builds a timestamped path for raw samples.
std::string RecordingsStorage::buildSamplePath(const char* extension) const
{
    const std::string directory = sampleRecordingDirectory();
    return buildTimePath(directory, directory, extension);
}

//===================================================================================
//===================================================================================
// Names a new file by the time. list_directory is where files with such names already are.
// "_2", "_3" and so on follow a time that is taken: by a file split within the same second,
// or on a board without a clock battery by a recording of an earlier start.
std::string RecordingsStorage::buildTimePath(const std::string& directory, const std::string& list_directory, const char* extension)
{
    std::time_t timestamp = std::time(nullptr);
    char filename[] = "yyyy-mm-dd-hh-mm-ss.avi";
    std::strftime(filename, sizeof(filename), "%Y-%m-%d-%H-%M-%S", std::localtime(&timestamp));

    const auto pathIn = [&](std::string path, int number)
    {
        if (!path.empty() && path.back() != '/' && path.back() != '\\')
        {
            path += '/';
        }
        path += filename;
        if (number > 1)
        {
            path += "_" + std::to_string(number);
        }
        return path + "." + extension;
    };
    int number = 1;
    while (::access(pathIn(list_directory, number).c_str(), F_OK) == 0)
    {
        number++;
    }
    return pathIn(directory, number);
}

//===================================================================================
//===================================================================================
// Returns a sorted list of recording files found in the recordings directory.
std::vector<RecordingEntry> RecordingsStorage::listRecordings() const
{
    std::vector<RecordingEntry> entries;
    const std::string dir = recordingsListDirectory();

    DIR* dp = opendir(dir.c_str());
    if (!dp)
    {
        return entries;
    }

    struct dirent* de;
    while ((de = readdir(dp)) != nullptr)
    {
        const std::string filename = de->d_name;
        const size_t dot = filename.rfind('.');
        if (dot == std::string::npos)
        {
            continue;
        }

        const std::string ext = filename.substr(dot + 1);
        // mp4: OpenIPC recordings (H.264/H.265 as received, see components_gs/openipc).
        if (ext != "avi" && ext != "mjpeg" && ext != "mp4")
        {
            continue;
        }

        std::string filepath = dir;
        if (!filepath.empty() && filepath.back() != '/' && filepath.back() != '\\')
        {
            filepath += '/';
        }
        filepath += filename;

        struct stat st = {};
        if (stat(filepath.c_str(), &st) != 0)
        {
            continue;
        }

        RecordingEntry entry;
        entry.name = filename.substr(0, dot);
        entry.extension = ext;
        entry.path = filepath;
        entry.size_kb = static_cast<size_t>(st.st_size / 1024);
        entries.push_back(std::move(entry));
    }
    closedir(dp);

    std::sort(entries.begin(), entries.end(), [](const RecordingEntry& a, const RecordingEntry& b) {
        return a.name > b.name;
    });

    return entries;
}

//===================================================================================
//===================================================================================
// Deletes a recording file from disk and refreshes ground storage statistics.
bool RecordingsStorage::deleteRecording(const std::string& path)
{
    if (path.empty())
    {
        return false;
    }

    if (std::remove(path.c_str()) != 0)
    {
        LOGW("delete recording failed: {}", path);
        return false;
    }

    LOGI("deleted recording: {}", path);
    refreshGroundStorageStatus();
    return true;
}
