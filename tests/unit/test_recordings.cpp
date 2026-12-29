#include "test_framework.h"

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "avi.h"
#include "avi_buffers.h"
#include "gs_analog_recorder.h"
#include "gs_playback_manager.h"
#include "gs_recordings_storage.h"
#include "jpeg_parser.h"
#include "openipc_fmp4_reader.h"
#include "openipc_picture_recorder.h"
#include "openipc_sps.h"

namespace
{

//===================================================================================
//===================================================================================
// A directory of the test, removed at its end.
struct TempDirectory
{
    std::filesystem::path path =
        std::filesystem::temp_directory_path() / ("gs_recordings_test_" + std::to_string(getpid()));

    TempDirectory()
    {
        std::filesystem::remove_all(path);
        std::filesystem::create_directories(path);
    }

    ~TempDirectory()
    {
        std::filesystem::remove_all(path);
    }
};

//===================================================================================
//===================================================================================
// Records into files, with a free space that the test sets.
class LimitedStorage final : public RecordingsStorage
{
public:
    explicit LimitedStorage(std::string directory) : m_directory(std::move(directory)) {}
    ~LimitedStorage() override { stopRecording("test"); }

    // The record key, and waits for the thread that writes.
    void toggle()
    {
        toggleRecording(0, 0, "test");
        if (isRecording())
        {
            waitUntilWritten();
        }
        else
        {
            stopRecording("test");
        }
    }

    uint64_t free_space = uint64_t{1} << 40;
    bool writes_fail = false;
    // The next write takes a part of the data and fails.
    bool next_write_fails = false;
    std::atomic<bool> stuck = {false};
    bool flushes_fail = false;
    bool next_flush_fails = false;
    // The next write to the beginning of the file, of the header, fails.
    bool header_fails = false;
    bool space_known = true;
    bool closes_fail = false;
    std::string last_path;
    std::string finished_path;

    // The file as a crash would leave it now.
    std::string cutOffCopy(const std::string& name)
    {
        std::fflush(m_file);
        const std::string copy = m_directory + "/" + name;
        std::filesystem::copy_file(last_path, copy);
        return copy;
    }

protected:
    bool queryGroundStorageStatus(GroundStorageStatus& status) const override
    {
        status.free_space_bytes = free_space;
        status.total_space_bytes = uint64_t{1} << 40;
        return space_known;
    }
    std::string recordingDirectory() const override { return m_directory; }
    bool openRecordingFile(const std::string& path) override
    {
        // As on Linux: the name as it comes, and never an existing file.
        last_path = path;
        m_file = std::fopen(path.c_str(), "wbx");
        return m_file != nullptr;
    }
    bool writeRecordingData(const void* data, size_t size) override
    {
        while (stuck)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (std::exchange(next_write_fails, false))
        {
            std::fwrite(data, 1, size / 2, m_file);
            return false;
        }
        return !writes_fail && std::fwrite(data, 1, size, m_file) == size;
    }
    bool seekRecordingFile(long offset, int origin) override
    {
        next_write_fails = next_write_fails || (header_fails && offset == 0 && origin == SEEK_SET);
        return std::fseek(m_file, offset, origin) == 0;
    }
    bool flushRecordingFile(bool) override { return std::fflush(m_file) == 0 && !std::exchange(next_flush_fails, false) && !flushes_fail; }
    bool truncateRecordingFile(uint64_t size) override
    {
        return std::fflush(m_file) == 0 && ftruncate(fileno(m_file), static_cast<off_t>(size)) == 0 && std::fseek(m_file, 0, SEEK_END) == 0;
    }
    bool closeRecordingFile(bool keep) override
    {
        const bool closed = std::fclose(m_file) == 0;
        m_file = nullptr;
        finished_path = last_path;
        return (keep || std::filesystem::remove(last_path)) && closed && !closes_fail;
    }

private:
    std::string m_directory;
    std::FILE* m_file = nullptr;
};

//===================================================================================
//===================================================================================
// Collect decoded frame inputs or drive a sequence of controls between AVI pictures.
class FrameCollector final : public PlaybackManager
{
public:
    std::vector<std::vector<uint8_t>> frames;
    std::function<void(uint32_t)> on_frame;

    bool startPlayback(const RecordingEntry& entry) override
    {
        runPlaybackFile(entry.path);
        return true;
    }
    void stopPlayback() override { m_stop_requested = true; }

private:
    void submitPlaybackFrame(const std::vector<uint8_t>& jpeg_frame, uint32_t current_frame) override
    {
        if (on_frame)
        {
            on_frame(current_frame);
            return;
        }
        // At its end the player stays paused at the last picture.
        if (current_frame < frames.size())
        {
            stopPlayback();
            return;
        }
        frames.push_back(jpeg_frame);
    }
};

//===================================================================================
//===================================================================================
// The start of a JPEG of the given size with a recognizable body; the recorder and the
// player look no further than its frame header.
std::vector<uint8_t> jpeg(int width, int height, uint8_t number, size_t body = 500)
{
    std::vector<uint8_t> data = {0xFF, 0xD8, 0xFF, 0xC0, 0x00, 0x11, 0x08,
                                 static_cast<uint8_t>(height >> 8), static_cast<uint8_t>(height),
                                 static_cast<uint8_t>(width >> 8), static_cast<uint8_t>(width), 0x03};
    data.resize(data.size() + body + number, static_cast<uint8_t>(number + 1));
    return data;
}

//===================================================================================
//===================================================================================
// Records frames [first, first + count) of a 60 fps source.
void record(RecordingsStorage& storage, int width, int height, int first, int count)
{
    for (int i = first; i < first + count; i++)
    {
        const std::vector<uint8_t> frame = jpeg(width, height, static_cast<uint8_t>(i));
        storage.writeVideoFrame(frame.data(), frame.size(), static_cast<uint32_t>(i + 1), 60);
    }
    storage.waitUntilWritten();
}

//===================================================================================
//===================================================================================
// The AVI header of a file.
std::vector<uint8_t> headerOf(const std::string& path)
{
    std::vector<uint8_t> header(AVI_HEADER_LEN);
    std::ifstream(path, std::ios::binary).read(reinterpret_cast<char*>(header.data()), AVI_HEADER_LEN);
    return header;
}

//===================================================================================
//===================================================================================
// Plays a file and checks that it has exactly the frames [0, count) that record() wrote.
void checkFrames(const std::string& path, int width, int height, int count)
{
    RecordingEntry entry;
    entry.path = path;
    FrameCollector player;
    player.startPlayback(entry);
    CHECK(!player.status().broken);
    CHECK_EQ(player.status().total_frames, static_cast<uint32_t>(count));
    REQUIRE(player.frames.size() == static_cast<size_t>(count));
    for (int i = 0; i < count; i++)
    {
        CHECK(player.frames[static_cast<size_t>(i)] == jpeg(width, height, static_cast<uint8_t>(i)));
    }
}

}

TEST(Recordings, PausedAviSeeksFromTheShownPictureAndKeepsAccurateTimeAt60Fps)
{
    prepareAviBuffersOnce();
    TempDirectory directory;
    LimitedStorage storage(directory.path.string());
    storage.toggle();
    record(storage, 640, 480, 0, 600);
    storage.toggle();

    RecordingEntry entry;
    entry.path = storage.last_path;
    FrameCollector player;
    player.togglePaused();
    std::vector<uint32_t> shown;
    player.on_frame = [&](uint32_t frame)
    {
        shown.push_back(frame);
        // The worker publishes the current status immediately after this callback.
        const auto status = player.status();
        switch (shown.size())
        {
        case 1:
            break;
        case 2:
        case 3:
            CHECK(player.seekRelative(5000));
            break;
        case 4:
            CHECK_EQ(status.total_ms, 10000u);
            CHECK_EQ(status.current_ms, 5016u);
            CHECK_EQ(status.progress(), 301.0f / 600.0f);
            break;
        case 5:
            CHECK(status.at_end);
            CHECK_EQ(status.progress(), 1.0f);
            CHECK(player.seekRelative(-5000));
            break;
        case 6:
            CHECK(player.seekRelative(-5000));
            break;
        default:
            CHECK(!status.at_end);
            CHECK_EQ(status.current_ms, 5000u);
            CHECK_EQ(status.speed_multiplier, 0);
            player.stopPlayback();
            break;
        }
    };
    player.startPlayback(entry);
    CHECK(shown == std::vector<uint32_t>({0, 0, 300, 599, 599, 299, 0}));
}

TEST(Recordings, AFileCutOffByACrashHasItsOwnHeaderAndPlaysToItsEnd)
{
    prepareAviBuffersOnce();
    TempDirectory directory;
    LimitedStorage storage(directory.path.string());
    // An earlier recording, whose numbers must not show up in the next one.
    storage.toggle();
    record(storage, 640, 480, 0, 20);
    storage.toggle();
    checkFrames(storage.last_path, 640, 480, 20);
    CHECK_EQ(readAviLe32(headerOf(storage.last_path).data() + 0x30), 20u);

    // The crash comes in the middle of the 8th frame.
    storage.toggle();
    record(storage, 1280, 720, 0, 8);
    const std::string cut = storage.cutOffCopy("cut.avi");
    std::filesystem::resize_file(cut, std::filesystem::file_size(cut) - 100);
    const std::vector<uint8_t> header = headerOf(cut);
    CHECK_EQ(readAviLe32(header.data() + 0x40), 1280u);
    CHECK_EQ(readAviLe32(header.data() + 0x44), 720u);
    CHECK_EQ(readAviLe32(header.data() + 0x84), 60u);
    CHECK_EQ(readAviLe32(header.data() + 0x30), 0u);
    checkFrames(cut, 1280, 720, 7);
    // For a look at the file with other players.
    if (const char* keep = std::getenv("GS_KEEP_RECORDINGS"))
    {
        std::filesystem::copy_file(cut, std::string(keep) + "/cut.avi", std::filesystem::copy_options::overwrite_existing);
    }

    // Files of older versions carry the frame count of another recording.
    for (const uint8_t stale : {uint8_t{3}, uint8_t{100}})
    {
        std::fstream file(cut, std::ios::binary | std::ios::in | std::ios::out);
        file.seekp(0x30);
        file.put(static_cast<char>(stale));
        file.close();
        checkFrames(cut, 1280, 720, 7);
    }

    // The recording that goes on is complete: header, frames and index.
    record(storage, 1280, 720, 8, 4);
    storage.toggle();
    checkFrames(storage.last_path, 1280, 720, 12);
    CHECK_EQ(readAviLe32(headerOf(storage.last_path).data() + 0x30), 12u);
    std::ifstream file(storage.last_path, std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    const size_t index = bytes.size() - 12 * 16 - 8;
    CHECK(bytes.compare(index, 4, "idx1") == 0);
    CHECK_EQ(readAviLe32(reinterpret_cast<const uint8_t*>(bytes.data()) + index + 4), 12u * 16u);
    CHECK(bytes.compare(index + 8, 4, "00dc") == 0);
}

TEST(Recordings, ANewFileAfterAResolutionChangeHasItsSizeFromTheStart)
{
    prepareAviBuffersOnce();
    TempDirectory directory;
    LimitedStorage storage(directory.path.string());
    storage.toggle();
    record(storage, 640, 480, 0, 5);
    const std::string first = storage.last_path;
    const std::vector<uint8_t> frame = jpeg(800, 456, 0);
    storage.writeVideoFrame(frame.data(), frame.size(), 6, 60);
    storage.waitUntilWritten();
    CHECK(storage.last_path != first);
    const std::string cut = storage.cutOffCopy("cut.avi");
    CHECK_EQ(readAviLe32(headerOf(cut).data() + 0x40), 800u);
    CHECK_EQ(readAviLe32(headerOf(cut).data() + 0x44), 456u);
    checkFrames(cut, 800, 456, 1);
    checkFrames(first, 640, 480, 5);
    storage.toggle();
}

TEST(Recordings, AFileWithoutAWholeFrameIsRefused)
{
    prepareAviBuffersOnce();
    TempDirectory directory;
    LimitedStorage storage(directory.path.string());
    storage.toggle();
    RecordingEntry entry;
    entry.path = storage.cutOffCopy("cut.avi");
    FrameCollector player;
    player.startPlayback(entry);
    CHECK(player.status().broken);
    CHECK(player.frames.empty());
    storage.toggle();
}

TEST(Recordings, AFullStorageIsReported)
{
    prepareAviBuffersOnce();
    TempDirectory directory;
    LimitedStorage storage(directory.path.string());
    // At the start.
    storage.free_space = 1024 * 1024;
    storage.toggle();
    CHECK(!storage.isRecording());
    CHECK_EQ(storage.recordingAlert(), std::string("GS STORAGE FULL, NOT RECORDING!"));

    // A recording that runs takes the report away.
    storage.free_space = uint64_t{1} << 40;
    storage.toggle();
    CHECK(storage.isRecording());
    CHECK(storage.recordingAlert().empty());

    // While it runs, after some megabytes and not only at the next file.
    std::vector<uint8_t> large = jpeg(1280, 720, 1, 1000 * 1000);
    for (uint32_t i = 1; i <= 30; i++)
    {
        storage.writeVideoFrame(large.data(), large.size(), i, 60);
        storage.waitUntilWritten();
    }
    CHECK(storage.isRecording());
    storage.free_space = 1024 * 1024;
    for (uint32_t i = 31; i <= 60 && storage.isRecording(); i++)
    {
        storage.writeVideoFrame(large.data(), large.size(), i, 60);
        storage.waitUntilWritten();
    }
    CHECK(!storage.isRecording());
    storage.stopRecording("test");
    CHECK_EQ(storage.recordingAlert(), std::string("GS STORAGE FULL, NOT RECORDING!"));
    // The full file is closed properly, and nothing starts again by itself.
    CHECK(readAviLe32(headerOf(storage.last_path).data() + 0x30) >= 30);
    CHECK(readAviLe32(headerOf(storage.last_path).data() + 0x30) <= 39);
    storage.free_space = uint64_t{1} << 40;
    storage.writeVideoFrame(large.data(), large.size(), 100, 60);
    CHECK(!storage.isRecording());
}

TEST(Recordings, AFailedWriteIsReported)
{
    prepareAviBuffersOnce();
    TempDirectory directory;
    LimitedStorage storage(directory.path.string());
    storage.toggle();
    record(storage, 640, 480, 0, 5);
    CHECK(storage.recordingAlert().empty());
    storage.writes_fail = true;
    record(storage, 640, 480, 5, 1);
    CHECK(!storage.isRecording());
    storage.stopRecording("test");
    checkFrames(storage.last_path, 640, 480, 5);
    // Not a matter of space here.
    CHECK_EQ(storage.recordingAlert(), std::string("GS NOT RECORDING!"));
    // Stopping by hand is no failure.
    storage.writes_fail = false;
    storage.toggle();
    CHECK(storage.recordingAlert().empty());
    storage.toggle();
    CHECK(!storage.isRecording());
    CHECK(storage.recordingAlert().empty());
}

TEST(Recordings, FilesOfTheSameSecondDoNotReplaceEachOther)
{
    prepareAviBuffersOnce();
    TempDirectory directory;
    LimitedStorage storage(directory.path.string());
    storage.toggle();
    // Six files at once, in at most two different seconds.
    std::vector<std::string> paths;
    for (int i = 0; i < 6; i++)
    {
        const std::vector<uint8_t> frame = jpeg(i % 2 == 0 ? 640 : 800, 480, 0);
        storage.writeVideoFrame(frame.data(), frame.size(), static_cast<uint32_t>(i + 1), 60);
        storage.waitUntilWritten();
        REQUIRE(storage.isRecording());
        paths.push_back(storage.last_path);
    }
    storage.toggle();
    CHECK_EQ(storage.listRecordings().size(), size_t{6});
    for (int i = 0; i < 6; i++)
    {
        checkFrames(paths[static_cast<size_t>(i)], i % 2 == 0 ? 640 : 800, 480, 1);
    }
}

TEST(Recordings, RepeatedFramesDoNotOverrunTheIndex)
{
    prepareAviBuffersOnce();
    TempDirectory directory;
    LimitedStorage storage(directory.path.string());
    storage.toggle();
    const std::string first = storage.last_path;
    const std::vector<uint8_t> frame = jpeg(640, 480, 0, 20);
    const uint32_t nearly_full = DVR_MAX_FRAMES - 3;
    for (uint32_t i = 1; i <= nearly_full; i++)
    {
        storage.writeVideoFrame(frame.data(), frame.size(), i, 60);
    }
    storage.waitUntilWritten();
    CHECK(storage.last_path == first);
    // 30 frames are missing, and there is room for one of them and the new frame. The
    // address sanitizer watches the index.
    storage.writeVideoFrame(frame.data(), frame.size(), nearly_full + 31, 60);
    storage.waitUntilWritten();
    CHECK(storage.isRecording());
    CHECK_EQ(readAviLe32(headerOf(first).data() + 0x30), static_cast<uint32_t>(DVR_MAX_FRAMES - 1));
    // The next file begins with its first frame.
    CHECK(storage.last_path == first);
    storage.writeVideoFrame(frame.data(), frame.size(), nearly_full + 32, 60);
    storage.toggle();
    CHECK(storage.last_path != first);
    CHECK_EQ(readAviLe32(headerOf(storage.last_path).data() + 0x30), 1u);
}

TEST(Recordings, AFailedFlushEndsTheRecording)
{
    prepareAviBuffersOnce();
    TempDirectory directory;
    LimitedStorage storage(directory.path.string());
    storage.toggle();
    storage.flushes_fail = true;
    // The writes themselves succeed; every 30th frame is flushed.
    record(storage, 640, 480, 0, 29);
    CHECK(storage.isRecording());
    CHECK(storage.recordingAlert().empty());
    record(storage, 640, 480, 29, 1);
    CHECK(!storage.isRecording());
    storage.stopRecording("test");
    CHECK_EQ(storage.recordingAlert(), std::string("GS NOT RECORDING!"));
    // The file keeps the header of an unfinished one, and its frames.
    CHECK_EQ(readAviLe32(headerOf(storage.last_path).data() + 0x30), 0u);
    checkFrames(storage.last_path, 640, 480, 30);
}

TEST(Recordings, AFileThatCannotBeFinishedIsReported)
{
    prepareAviBuffersOnce();
    TempDirectory directory;
    LimitedStorage storage(directory.path.string());
    // When the user stops.
    storage.toggle();
    record(storage, 640, 480, 0, 3);
    storage.closes_fail = true;
    storage.toggle();
    CHECK(!storage.isRecording());
    CHECK_EQ(storage.recordingAlert(), std::string("GS NOT RECORDING!"));

    // When the resolution changes: the recording does not go on in another file.
    storage.closes_fail = false;
    storage.toggle();
    CHECK(storage.recordingAlert().empty());
    record(storage, 640, 480, 0, 3);
    storage.closes_fail = true;
    record(storage, 1280, 720, 3, 1);
    CHECK(!storage.isRecording());
    storage.stopRecording("test");
    CHECK_EQ(storage.recordingAlert(), std::string("GS NOT RECORDING!"));
    CHECK_EQ(storage.listRecordings().size(), size_t{2});
}

// A part of a frame is cut off, and the file is complete up to there.
TEST(Recordings, AFrameThatIsOnlyPartlyWrittenIsCutOff)
{
    prepareAviBuffersOnce();
    TempDirectory directory;
    LimitedStorage storage(directory.path.string());
    storage.toggle();
    record(storage, 640, 480, 0, 5);
    storage.next_write_fails = true;
    record(storage, 640, 480, 5, 1);
    CHECK(!storage.isRecording());
    storage.stopRecording("test");
    CHECK_EQ(storage.recordingAlert(), std::string("GS NOT RECORDING!"));
    CHECK_EQ(readAviLe32(headerOf(storage.last_path).data() + 0x30), 5u);
    checkFrames(storage.last_path, 640, 480, 5);
}

// A flush that fails says that something is lost. Later ones that succeed do not change that.
TEST(Recordings, ASingleFailedFlushLeavesAnUnfinishedFile)
{
    prepareAviBuffersOnce();
    TempDirectory directory;
    LimitedStorage storage(directory.path.string());
    storage.toggle();
    storage.next_flush_fails = true;
    record(storage, 640, 480, 0, 30);
    CHECK(!storage.isRecording());
    storage.stopRecording("test");
    CHECK_EQ(readAviLe32(headerOf(storage.last_path).data() + 0x30), 0u);
    checkFrames(storage.last_path, 640, 480, 30);
}

// Only the header is missing: a part of the finished one may be there, so the index stays.
TEST(Recordings, AFileWhoseHeaderFailsKeepsItsIndex)
{
    prepareAviBuffersOnce();
    TempDirectory directory;
    LimitedStorage storage(directory.path.string());
    storage.toggle();
    record(storage, 640, 480, 0, 5);
    storage.header_fails = true;
    storage.toggle();
    CHECK_EQ(storage.recordingAlert(), std::string("GS NOT RECORDING!"));
    std::ifstream file(storage.last_path, std::ios::binary);
    const std::vector<char> data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    REQUIRE(data.size() > 5 * 16 + 8);
    CHECK(std::memcmp(data.data() + data.size() - 5 * 16 - 8, "idx1", 4) == 0);
}

// A storage that does not tell its free space is not a full one.
TEST(Recordings, UnknownFreeSpaceIsNoReason)
{
    prepareAviBuffersOnce();
    TempDirectory directory;
    LimitedStorage storage(directory.path.string());
    storage.space_known = false;
    storage.free_space = 0;
    storage.toggle();
    CHECK(storage.isRecording());
    record(storage, 640, 480, 0, 3);
    storage.toggle();
    CHECK(storage.recordingAlert().empty());
    checkFrames(storage.last_path, 640, 480, 3);
}

// One frame with many repeats before it can be more than what is left.
TEST(Recordings, RepeatedFramesLookAtTheSpace)
{
    prepareAviBuffersOnce();
    TempDirectory directory;
    LimitedStorage storage(directory.path.string());
    storage.toggle();
    const std::vector<uint8_t> large = jpeg(1280, 720, 1, 1000 * 1000);
    storage.writeVideoFrame(large.data(), large.size(), 1, 60);
    storage.waitUntilWritten();
    storage.free_space = 1024 * 1024;
    storage.writeVideoFrame(large.data(), large.size(), 41, 60);
    storage.waitUntilWritten();
    CHECK(!storage.isRecording());
    storage.stopRecording("test");
    CHECK_EQ(storage.recordingAlert(), std::string("GS STORAGE FULL, NOT RECORDING!"));
    CHECK(readAviLe32(headerOf(storage.last_path).data() + 0x30) <= 9);
}

// Pictures that end anywhere, or whose segments point anywhere.
TEST(Recordings, TheSizeOfADamagedPicture)
{
    const std::vector<uint8_t> whole = jpeg(1280, 720, 1);
    int width = 0;
    int height = 0;
    for (size_t size = 0; size <= 12; size++)
    {
        // Of its own, so that a read beyond it is found.
        const std::vector<uint8_t> part(whole.begin(), whole.begin() + static_cast<std::ptrdiff_t>(size));
        CHECK_EQ(getJPEGDimensions(part.data(), width, height, part.size()), size >= 11);
    }
    CHECK_EQ(width, 1280);
    CHECK_EQ(height, 720);
    const std::vector<uint8_t> far = {0xFF, 0xD8, 0xFF, 0xDB, 0xFF, 0xFF, 0x00};
    CHECK(!getJPEGDimensions(far.data(), width, height, far.size()));
}

// The compression of the analog pictures has a queue of its own. All that waits there at the stop belongs to the file, and
// nothing of it to the next one.
TEST(Recordings, AnalogPicturesStayInTheirRecording)
{
    prepareAviBuffersOnce();
    TempDirectory directory;
    LimitedStorage storage(directory.path.string());
    s_recordingsStorage = &storage;
    {
        gs::analog::AnalogRecorder recorder;
        recorder.start();
        uint32_t number = 0;
        const auto add = [&](int count)
        {
            const auto pixels = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(4 * 768 * 576), uint8_t{0x80});
            for (int i = 0; i < count; i++)
            {
                gs::IPictureRecorder::RecordedPicture picture;
                picture.pixels = pixels;
                picture.width = 768;
                picture.height = 576;
                recorder.add(picture, 50, ++number);
            }
        };
        // Nothing records yet.
        add(3);
        storage.toggleRecording(0, 0, "test");
        add(40);
        storage.toggleRecording(0, 0, "test");
        CHECK(!storage.isRecording());
        add(3);
        // Waits for the file before.
        storage.toggleRecording(0, 0, "test");
        const std::string first = storage.finished_path;
        add(7);
        // The mode ends.
        recorder.stop();
        CHECK(!storage.isRecording());
        CHECK_EQ(readAviLe32(headerOf(first).data() + 0x30), 40u);
        CHECK_EQ(readAviLe32(headerOf(storage.finished_path).data() + 0x30), 7u);
        CHECK(first != storage.finished_path);
    }
    s_recordingsStorage = nullptr;
}

// A recording without video leaves nothing behind.
TEST(Recordings, NoEmptyFiles)
{
    prepareAviBuffersOnce();
    TempDirectory directory;
    LimitedStorage storage(directory.path.string());
    storage.toggle();
    CHECK(std::filesystem::exists(storage.last_path));
    storage.toggle();
    CHECK(std::filesystem::is_empty(directory.path));
    CHECK(storage.recordingAlert().empty());
}

// The threads with the video must go on while the storage does nothing for a long time, and the memory has a limit.
TEST(Recordings, AStuckStorageHoldsNobody)
{
    prepareAviBuffersOnce();
    TempDirectory directory;
    LimitedStorage storage(directory.path.string());
    storage.toggle();
    storage.stuck = true;
    const std::vector<uint8_t> large = jpeg(1280, 720, 1, 1000 * 1000);
    const auto begin = std::chrono::steady_clock::now();
    for (uint32_t i = 1; i <= 40; i++)
    {
        storage.writeVideoFrame(large.data(), large.size(), i, 60);
        CHECK(storage.isRecording());
    }
    // The key.
    storage.toggleRecording(0, 0, "test");
    CHECK(!storage.isRecording());
    CHECK(std::chrono::steady_clock::now() - begin < std::chrono::seconds(2));
    storage.stuck = false;
    storage.stopRecording("test");
    CHECK_EQ(storage.recordingAlert(), std::string("GS STORAGE TOO SLOW, PICTURES MISSING!"));
    // 32 MB waited, and one frame was with the thread.
    const uint32_t frames = readAviLe32(headerOf(storage.last_path).data() + 0x30);
    CHECK(frames >= 32 && frames <= 34);
}

// What something else started ends with it, but not a recording that the user started meanwhile.
TEST(Recordings, OnlyTheOwnRecordingIsStopped)
{
    prepareAviBuffersOnce();
    TempDirectory directory;
    LimitedStorage storage(directory.path.string());
    const uint32_t own = storage.startIfIdle("samples");
    CHECK(own != 0);
    CHECK_EQ(storage.startIfIdle("samples"), 0u);
    storage.stopIfOwned(own, "samples");
    CHECK(!storage.isRecording());

    const uint32_t second = storage.startIfIdle("samples");
    storage.toggle();
    storage.toggle();
    CHECK(storage.isRecording());
    storage.stopIfOwned(second, "samples");
    storage.stopIfOwned(0, "samples");
    CHECK(storage.isRecording());
}

// NTSC has 60000 / 1001 fields per second, and players and the GS read both numbers.
TEST(Recordings, NtscKeepsItsTime)
{
    prepareAviBuffersOnce();
    TempDirectory directory;
    LimitedStorage storage(directory.path.string());
    storage.toggle();
    for (uint32_t i = 1; i <= 600; i++)
    {
        const std::vector<uint8_t> frame = jpeg(320, 240, 1);
        storage.writeVideoFrame(frame.data(), frame.size(), i, gs::kNtscFields);
    }
    storage.toggle();
    const std::vector<uint8_t> header = headerOf(storage.last_path);
    CHECK_EQ(readAviLe32(header.data() + 0x80), 1001u);
    CHECK_EQ(readAviLe32(header.data() + 0x84), 60000u);
    RecordingEntry entry;
    entry.path = storage.last_path;
    FrameCollector player;
    player.on_frame = [&](uint32_t frame)
    {
        if (frame == 1)
        {
            CHECK_EQ(player.status().total_ms, 10010u);
            player.stopPlayback();
        }
    };
    player.startPlayback(entry);
    CHECK(!player.status().broken);
}

TEST(Recordings, ADamagedChunkSizeEndsTheFile)
{
    prepareAviBuffersOnce();
    TempDirectory directory;
    LimitedStorage storage(directory.path.string());
    storage.toggle();
    record(storage, 640, 480, 0, 3);
    const std::string cut = storage.cutOffCopy("cut.avi");
    storage.toggle();
    std::ofstream(cut, std::ios::binary | std::ios::app).write("00dc\xff\xff\xff\x7f....", 12);
    checkFrames(cut, 640, 480, 3);
}

namespace
{

//===================================================================================
//===================================================================================
// What a test sees and changes of the encoder, which belongs to the recorder.
struct EncoderControl
{
    bool open_fails = false;
    int fails_at_picture = -1;
    int pictures = 0;
    int in_planes = 0;
    // The processor has no time for the encoder.
    std::atomic<bool> stuck = {false};
    bool finish_fails = false;
    std::vector<gs::IVideoEncoder::Format> streams;
};

//===================================================================================
//===================================================================================
// Makes a NAL unit of a picture with its first pixel in it. Like the real one it gives out a picture some pictures
// later, the last ones at the end, and the parameter sets in a buffer of their own.
class FakeEncoder final : public gs::IVideoEncoder
{
public:
    explicit FakeEncoder(std::shared_ptr<EncoderControl> control) : m_control(std::move(control)) {}

    bool open(const Format& format, Output output) override
    {
        CHECK(!m_output);
        if (m_control->open_fails)
        {
            return false;
        }
        m_control->streams.push_back(format);
        m_output = std::move(output);
        const std::vector<uint8_t> sets = {0, 0, 0, 1, 0x67, 0x64, static_cast<uint8_t>(format.width >> 8), static_cast<uint8_t>(format.width),
                                           0, 0, 0, 1, 0x68, 0xEE, 0x3C, 0x80};
        // A real SPS for the pictures whose pixels are not square.
        const std::vector<uint8_t> sets_768 = {0, 0, 0, 1, 0x67, 0x42, 0x00, 0x1e, 0xf4, 0x06, 0x00, 0x93, 0x20,
                                               0, 0, 0, 1, 0x68, 0xEE, 0x3C, 0x80};
        const std::vector<uint8_t>& used = format.width == 768 ? sets_768 : sets;
        m_output(used.data(), used.size(), 0);
        m_first = true;
        return true;
    }

    bool encode(const std::shared_ptr<std::vector<uint8_t>>& pixels, bool planes, uint32_t time_90k) override
    {
        CHECK(m_output != nullptr);
        CHECK_EQ(pixels->size(), static_cast<size_t>(m_control->streams.back().width * m_control->streams.back().height) * (planes ? 3 : 8) / 2);
        m_control->in_planes += planes ? 1 : 0;
        while (m_control->stuck)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (m_control->pictures++ == m_control->fails_at_picture)
        {
            return false;
        }
        const uint8_t header = std::exchange(m_first, false) ? 0x65 : 0x41;
        m_inside.push_back({{0, 0, 0, 1, header, 0x88, (*pixels)[0]}, time_90k});
        giveOut(2);
        return true;
    }

    bool finish() override
    {
        if (m_output)
        {
            giveOut(0);
        }
        m_output = nullptr;
        return !m_control->finish_fails;
    }

private:
    void giveOut(size_t left)
    {
        while (m_inside.size() > left)
        {
            m_output(m_inside.front().first.data(), m_inside.front().first.size(), m_inside.front().second);
            m_inside.erase(m_inside.begin());
        }
    }

    std::shared_ptr<EncoderControl> m_control;
    Output m_output;
    bool m_first = false;
    std::vector<std::pair<std::vector<uint8_t>, uint32_t>> m_inside;
};

//===================================================================================
//===================================================================================
// The pictures of an MP4 file: their first pixels and times in milliseconds. "sets" gets its parameter sets.
std::vector<std::pair<int, int>> readPictures(const std::string& path, std::vector<uint8_t>* sets = nullptr, size_t number_from_end = 1)
{
    std::ifstream file(path, std::ios::binary);
    const std::vector<char> data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    const auto read = [&data](uint64_t offset, uint8_t* buffer, size_t size)
    {
        const size_t count = offset < data.size() ? std::min(size, data.size() - static_cast<size_t>(offset)) : 0;
        std::copy_n(data.begin() + static_cast<std::ptrdiff_t>(count > 0 ? offset : 0), count, buffer);
        return static_cast<long>(count);
    };
    gs::openipc::FragmentedMp4Reader reader(read, data.size());
    std::vector<std::pair<int, int>> pictures;
    if (!reader.open())
    {
        return pictures;
    }
    if (sets != nullptr)
    {
        *sets = reader.parameterSets();
    }
    gs::openipc::FragmentedMp4Reader::Sample sample;
    while (reader.next(sample))
    {
        pictures.push_back({sample.data[sample.data.size() - number_from_end], static_cast<int>((sample.pts_us + 500) / 1000)});
    }
    return pictures;
}

//===================================================================================
//===================================================================================
// A recorder with the fake encoder in a storage, as the GS has them in the Analog mode.
struct PictureRecording
{
    TempDirectory directory;
    LimitedStorage storage{directory.path.string()};
    std::shared_ptr<EncoderControl> encoder = std::make_shared<EncoderControl>();
    gs::openipc::PictureMp4Recorder recorder{std::make_unique<FakeEncoder>(encoder)};
    uint32_t number = 100;
    uint8_t value = 1;

    PictureRecording()
    {
        s_recordingsStorage = &storage;
        recorder.start();
    }

    ~PictureRecording()
    {
        recorder.stop();
        s_recordingsStorage = nullptr;
    }

    // Pictures with the values 1, 2, 3...
    void add(int count, int width = 384, int height = 288, gs::FrameRate fps = 50, bool squeezed = false, bool planes = false)
    {
        for (int i = 0; i < count; i++)
        {
            const size_t size = static_cast<size_t>(width) * height * (planes ? 3 : 8) / 2;
            recorder.add({std::make_shared<std::vector<uint8_t>>(size, value++), width, height, squeezed, planes}, fps, number++);
        }
    }

    std::vector<std::string> files() const
    {
        std::vector<std::string> found;
        for (const auto& entry : std::filesystem::directory_iterator(directory.path))
        {
            found.push_back(entry.path().string());
        }
        // "_2" comes after the first file.
        std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return std::pair{a.size(), a} < std::pair{b.size(), b}; });
        return found;
    }
};

}

// Every picture is in the file, at its time. Lost ones leave the picture before for longer, another size begins the next file.
TEST(Recordings, PicturesFromAnEncoder)
{
    PictureRecording recording;
    // Nothing is encoded without a recording.
    recording.add(5);
    recording.value = 1;
    recording.storage.toggleRecording(0, 0, "test");
    CHECK(recording.storage.isRecording());
    recording.add(10);
    recording.number += 3;
    recording.add(10);
    recording.add(10, 426, 240, 60);
    // The key: the last pictures are still in the encoder.
    recording.storage.toggleRecording(0, 0, "test");
    CHECK(!recording.storage.isRecording());
    // At once the next one, which must wait for the end of the first.
    recording.storage.toggleRecording(0, 0, "test");
    CHECK(recording.storage.isRecording());
    recording.add(4);
    recording.recorder.stop();
    CHECK(!recording.storage.isRecording());
    CHECK(recording.storage.recordingAlert().empty());

    CHECK_EQ(recording.encoder->pictures, 34);
    REQUIRE(recording.encoder->streams.size() == 3);
    CHECK(recording.encoder->streams[0] == (gs::IVideoEncoder::Format{384, 288, 50}));
    CHECK(recording.encoder->streams[1] == (gs::IVideoEncoder::Format{426, 240, 60}));
    const std::vector<std::string> files = recording.files();
    REQUIRE(files.size() == 3);
    std::vector<std::vector<std::pair<int, int>>> pictures;
    for (const std::string& file : files)
    {
        CHECK(std::filesystem::path(file).extension() == ".mp4");
        pictures.push_back(readPictures(file));
    }
    // By the first picture of each.
    std::sort(pictures.begin(), pictures.end());
    REQUIRE(pictures[0].size() == 20 && pictures[1].size() == 10 && pictures[2].size() == 4);
    for (int i = 0; i < 20; i++)
    {
        CHECK_EQ(pictures[0][i].first, 1 + i);
        CHECK_EQ(pictures[0][i].second, 20 * (i < 10 ? i : i + 3));
    }
    for (int i = 0; i < 10; i++)
    {
        CHECK_EQ(pictures[1][i].first, 21 + i);
        CHECK_EQ(pictures[1][i].second, (i * 100 + 3) / 6);
    }
    CHECK_EQ(pictures[2][0].first, 31);
}

// Pictures in planes and in RGBA are the same stream: they change when somebody switches the stabilization on.
TEST(Recordings, PicturesInPlanesFromAnEncoder)
{
    PictureRecording recording;
    recording.storage.toggleRecording(0, 0, "test");
    for (const bool planes : {true, false, true})
    {
        recording.add(5, 384, 288, 50, false, planes);
    }
    recording.recorder.stop();
    CHECK_EQ(recording.encoder->in_planes, 10);
    CHECK_EQ(recording.encoder->streams.size(), size_t{1});
    REQUIRE(recording.files().size() == 1);
    CHECK_EQ(readPictures(recording.files()[0]).size(), size_t{15});
}

// 16:9 pictures that nobody stretched: the file says it, and another aspect begins the next file.
TEST(Recordings, SqueezedPicturesFromAnEncoder)
{
    PictureRecording recording;
    recording.storage.toggleRecording(0, 0, "test");
    recording.add(5, 768, 576);
    recording.add(5, 768, 576, 50, true);
    recording.recorder.stop();
    REQUIRE(recording.encoder->streams.size() == 2);
    CHECK(!recording.encoder->streams[0].squeezed);
    CHECK(recording.encoder->streams[1].squeezed);
    const std::vector<std::string> files = recording.files();
    REQUIRE(files.size() == 2);
    for (const std::string& file : files)
    {
        std::vector<uint8_t> found;
        const std::vector<std::pair<int, int>> pictures = readPictures(file, &found);
        REQUIRE(pictures.size() == 5);
        gs::openipc::AccessUnitAssembler sets;
        sets.pushAnnexB(found.data(), found.size(), false);
        gs::openipc::SpsPictureSize size;
        REQUIRE(gs::openipc::readSpsPictureSize(sets.sps().data(), sets.sps().size(), false, size));
        CHECK_EQ(size.width, 768);
        CHECK_EQ(size.height, 576);
        CHECK_EQ(size.isSqueezed(), pictures[0].first == 6);
    }
}

// The user is told when the encoder fails, and can start again. A recording that something else started ends with it.
TEST(Recordings, PicturesFromAnEncoderThatFails)
{
    PictureRecording recording;
    const auto waitUntilOff = [&]()
    {
        for (int i = 0; i < 500 && recording.storage.isRecording(); i++)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        const bool off = !recording.storage.isRecording();
        // For the end of the file.
        recording.storage.stopRecording("test");
        return off;
    };
    recording.encoder->open_fails = true;
    recording.storage.toggleRecording(0, 0, "test");
    recording.add(3);
    CHECK(waitUntilOff());
    CHECK(!recording.storage.recordingAlert().empty());

    recording.encoder->open_fails = false;
    recording.encoder->fails_at_picture = 5;
    recording.storage.toggleRecording(0, 0, "test");
    CHECK(recording.storage.recordingAlert().empty());
    recording.value = 1;
    recording.add(10);
    CHECK(waitUntilOff());
    CHECK(!recording.storage.recordingAlert().empty());
    // What came before is kept.
    size_t most = 0;
    for (const std::string& file : recording.files())
    {
        most = std::max(most, readPictures(file).size());
    }
    CHECK_EQ(most, size_t{5});

    recording.encoder->fails_at_picture = -1;
    recording.storage.toggleRecording(0, 0, "test");
    recording.add(3);
    recording.storage.stopRecording("test");
    CHECK(!recording.storage.isRecording());
    recording.storage.stopRecording("test");
    CHECK(recording.storage.recordingAlert().empty());
}

// The last pictures are still in the encoder when the user stops.
TEST(Recordings, AnEncoderThatLosesTheLastPictures)
{
    PictureRecording recording;
    recording.storage.toggleRecording(0, 0, "test");
    recording.add(5);
    recording.encoder->finish_fails = true;
    recording.storage.stopRecording("test");
    CHECK_EQ(recording.storage.recordingAlert(), std::string("GS NOT RECORDING!"));
    recording.encoder->finish_fails = false;
}

// An hour of NTSC is not 3.6 seconds shorter in the file. The steps of the clock do not add up to an error.
TEST(Recordings, NtscFromAnEncoder)
{
    PictureRecording recording;
    recording.storage.toggleRecording(0, 0, "test");
    // Every 59th of five minutes, as only the time matters here.
    for (int i = 0; i < 300; i++)
    {
        recording.add(1, 32, 16, gs::kNtscFields);
        recording.number += 58;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    recording.recorder.stop();
    REQUIRE(recording.files().size() == 1);
    const std::vector<std::pair<int, int>> pictures = readPictures(recording.files()[0]);
    REQUIRE(pictures.size() == 300);
    // 299 * 59 fields of 1001 / 60000 s. At 60 fields/s it would be 294017.
    CHECK_EQ(pictures.back().second, 294311);
}

// A processor that is too slow: every second picture for a while, still at the right times.
TEST(Recordings, PicturesFromAnEncoderThatIsTooSlow)
{
    PictureRecording recording;
    recording.storage.toggleRecording(0, 0, "test");
    recording.encoder->stuck = true;
    // One is with the encoder at most, 40 wait, then every second one.
    recording.add(61, 32, 16);
    recording.encoder->stuck = false;
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    // The rest of 500, then all again.
    for (int i = 0; i < 30; i++)
    {
        recording.add(20, 32, 16);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    recording.recorder.stop();
    const std::vector<std::string> files = recording.files();
    REQUIRE(files.size() == 1);
    const std::vector<std::pair<int, int>> pictures = readPictures(files[0]);
    int late = 0;
    int single = 0;
    int twice = 0;
    for (size_t i = 0; i < pictures.size(); i++)
    {
        late += pictures[i].second % 20 != 0;
        CHECK_EQ(pictures[i].first, (1 + pictures[i].second / 20) % 256);
        if (i > 0)
        {
            const int step = pictures[i].second - pictures[i - 1].second;
            single += step == 20;
            twice += step == 40;
        }
    }
    CHECK_EQ(late, 0);
    CHECK_EQ(single + twice, static_cast<int>(pictures.size()) - 1);
    CHECK(twice >= 249 && twice <= 251);
    CHECK_EQ(pictures.back().second, 660 * 20);
}

namespace
{

//===================================================================================
//===================================================================================
// A received stream for the stream recorder. Each picture has its number in its last byte but one. A stream does not end
// with a zero, so the last byte is always the same.
struct ReceivedStream
{
    gs::openipc::StreamRecorder& recorder;
    gs::openipc::AccessUnitAssembler assembler;
    uint32_t number = 0;
    uint8_t stream = 1;
    size_t extra_parameter_bytes = 0;

    explicit ReceivedStream(gs::openipc::StreamRecorder& target) : recorder(target)
    {
        assembler.on_access_unit = [this](gs::openipc::AccessUnit&& unit) { recorder.add(std::move(unit), assembler, 1280, 720); };
    }

    void add(bool keyframe, size_t size = 100)
    {
        assembler.setRtpTimestamp(number * 1500);
        std::vector<uint8_t> sps = {0, 0, 0, 1, 0x67, 0x64, 0x05, stream};
        std::vector<uint8_t> pps = {0, 0, 0, 1, 0x68, 0xEE, 0x3C, 0x80};
        sps.resize(sps.size() + extra_parameter_bytes, 0x55);
        pps.resize(pps.size() + extra_parameter_bytes, 0x55);
        if (keyframe)
        {
            assembler.pushNalu(sps.data(), sps.size(), false);
            assembler.pushNalu(pps.data(), pps.size(), false);
        }
        std::vector<uint8_t> slice = {0, 0, 0, 1, static_cast<uint8_t>(keyframe ? 0x65 : 0x41), 0x88};
        slice.resize(slice.size() + size, 0x55);
        slice.push_back(static_cast<uint8_t>(++number));
        slice.push_back(0x55);
        assembler.pushNalu(slice.data(), slice.size(), false);
        assembler.endAccessUnit();
    }
};

}

// The user stops just when the camera has changed the resolution: no picture is lost.
TEST(Recordings, StreamStoppedDuringAChange)
{
    TempDirectory directory;
    LimitedStorage storage(directory.path.string());
    s_recordingsStorage = &storage;
    int keyframes_wanted = 0;
    {
        gs::openipc::StreamRecorder recorder([&]() { keyframes_wanted++; });
        ReceivedStream stream(recorder);
        const std::string path = (directory.path / "a.mp4").string();
        recorder.start(path);
        CHECK_EQ(keyframes_wanted, 1);
        CHECK(recorder.isRecording());
        // Before the first keyframe nothing can be decoded.
        stream.add(false);
        for (int i = 0; i < 9; i++)
        {
            stream.add(i == 0);
        }
        stream.stream = 2;
        for (int i = 0; i < 6; i++)
        {
            stream.add(i == 0);
        }
        recorder.stop();
        CHECK(!recorder.isRecording());
        recorder.wait();
        CHECK_EQ(readPictures(path).size(), size_t{9});
        const std::vector<std::pair<int, int>> second = readPictures((directory.path / "a_2.mp4").string(), nullptr, 2);
        REQUIRE(second.size() == 6);
        CHECK_EQ(second.front().first, 11);
        CHECK_EQ(second.back().first, 16);

        // Without a keyframe there is nothing to keep.
        recorder.start((directory.path / "b.mp4").string());
        stream.add(false);
        recorder.stop();
        recorder.wait();
        CHECK(!std::filesystem::exists(directory.path / "b.mp4"));
        CHECK(storage.recordingAlert().empty());

        // The file exists already.
        recorder.start(path);
        recorder.wait();
        CHECK(!recorder.isRecording());
        CHECK_EQ(storage.recordingAlert(), std::string("GS NOT RECORDING!"));
        CHECK_EQ(readPictures(path).size(), size_t{9});

        // Only the second one exists, from a recording with the same time in its name: it stays, and another takes over.
        std::filesystem::remove(path);
        recorder.start(path);
        stream.stream = 3;
        stream.add(true);
        stream.stream = 4;
        stream.add(true);
        stream.add(false);
        recorder.stop();
        recorder.wait();
        CHECK_EQ(readPictures(path).size(), size_t{1});
        CHECK_EQ(readPictures((directory.path / "a_2.mp4").string()).size(), size_t{6});
        CHECK_EQ(readPictures((directory.path / "a_3.mp4").string()).size(), size_t{2});
    }
    s_recordingsStorage = nullptr;
}

// The parameter sets may be large; the header with the duration behind them is still found.
TEST(Recordings, StreamWithLargeParameterSets)
{
    TempDirectory directory;
    LimitedStorage storage(directory.path.string());
    s_recordingsStorage = &storage;
    {
        gs::openipc::StreamRecorder recorder;
        ReceivedStream stream(recorder);
        stream.extra_parameter_bytes = 4000;
        const std::string path = (directory.path / "a.mp4").string();
        recorder.start(path);
        for (int i = 0; i < 10; i++)
        {
            stream.add(i == 0);
        }
        recorder.stop();
        recorder.wait();
        CHECK(storage.recordingAlert().empty());
        CHECK_EQ(readPictures(path).size(), size_t{10});
        std::ifstream file(path, std::ios::binary);
        const std::vector<uint8_t> data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        CHECK(gs::openipc::OpenIpcMp4Recorder::headerDurationUs(data.data(), data.size()) > 0);
    }
    s_recordingsStorage = nullptr;
}

// More than the storage takes: the recording goes on with a keyframe, and the pictures in between are missing as a whole.
TEST(Recordings, StreamThatIsTooFastForTheStorage)
{
    TempDirectory directory;
    LimitedStorage storage(directory.path.string());
    s_recordingsStorage = &storage;
    {
        gs::openipc::StreamRecorder recorder;
        ReceivedStream stream(recorder);
        const std::string path = (directory.path / "a.mp4").string();
        recorder.start(path);
        // The alert goes away by itself.
        bool told = false;
        // 400 MB as fast as this processor can copy them, a keyframe at every 8th picture.
        for (int i = 0; i < 400; i++)
        {
            stream.add(i % 8 == 0, 1000 * 1000);
            told = told || !storage.recordingAlert().empty();
        }
        recorder.stop();
        recorder.wait();
        const std::vector<std::pair<int, int>> pictures = readPictures(path, nullptr, 2);
        REQUIRE(pictures.size() >= 20);
        int gaps = 0;
        for (size_t i = 1; i < pictures.size(); i++)
        {
            const int step = (pictures[i].first - pictures[i - 1].first + 256) % 256;
            if (step != 1)
            {
                gaps++;
                // It goes on with a keyframe.
                CHECK_EQ(pictures[i].first % 8, 1);
            }
        }
        std::printf("  %zu of 400 pictures, %d gaps\n", pictures.size(), gaps);
        CHECK_EQ(pictures.size() < 400, told || !storage.recordingAlert().empty());
    }
    s_recordingsStorage = nullptr;
}

//===================================================================================
//===================================================================================
// The limit of the red storage lines in the menu.
TEST(Recordings, StorageIsLowBelowFivePercent)
{
    constexpr uint64_t kGb = 1024ull * 1024 * 1024;
    CHECK(isStorageLow(0, 32 * kGb));
    CHECK(isStorageLow(32 * kGb / 20 - 1, 32 * kGb));
    CHECK(!isStorageLow(32 * kGb / 20 + 1, 32 * kGb));
    CHECK(!isStorageLow(0, 0));
    // Sixteenths of a GB, as the camera tells them.
    CHECK(isStorageLow(25, 512));
    CHECK(!isStorageLow(26, 512));
}
