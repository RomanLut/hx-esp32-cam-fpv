#include "test_framework.h"

#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "avi.h"
#include "avi_buffers.h"
#include "gs_playback_manager.h"
#include "gs_recordings_storage.h"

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

    uint64_t free_space = uint64_t{1} << 40;
    bool writes_fail = false;
    bool flushes_fail = false;
    bool closes_fail = false;
    std::string last_path;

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
        return true;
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
        return !writes_fail && std::fwrite(data, 1, size, m_file) == size;
    }
    bool seekRecordingFile(long offset, int origin) override { return std::fseek(m_file, offset, origin) == 0; }
    bool flushRecordingFile() override { return std::fflush(m_file) == 0 && !flushes_fail; }
    bool closeRecordingFile() override
    {
        const bool closed = std::fclose(m_file) == 0;
        m_file = nullptr;
        return closed && !closes_fail;
    }

private:
    std::string m_directory;
    std::FILE* m_file = nullptr;
};

//===================================================================================
//===================================================================================
// Plays a file up to its last frame without decoding it, and keeps the frames.
class FrameCollector final : public PlaybackManager
{
public:
    std::vector<std::vector<uint8_t>> frames;

    bool startPlayback(const RecordingEntry& entry) override
    {
        runPlaybackFile(entry.path);
        return true;
    }
    void stopPlayback() override { m_stop_requested = true; }

private:
    void submitPlaybackFrame(const std::vector<uint8_t>& jpeg_frame, uint32_t current_frame) override
    {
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

TEST(Recordings, AFileCutOffByACrashHasItsOwnHeaderAndPlaysToItsEnd)
{
    prepareAviBuffersOnce();
    TempDirectory directory;
    LimitedStorage storage(directory.path.string());
    // An earlier recording, whose numbers must not show up in the next one.
    storage.toggleRecording(0, 0, "test");
    record(storage, 640, 480, 0, 20);
    storage.toggleRecording(0, 0, "test");
    checkFrames(storage.last_path, 640, 480, 20);
    CHECK_EQ(readAviLe32(headerOf(storage.last_path).data() + 0x30), 20u);

    // The crash comes in the middle of the 8th frame.
    storage.toggleRecording(0, 0, "test");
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
    storage.toggleRecording(0, 0, "test");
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
    storage.toggleRecording(0, 0, "test");
    record(storage, 640, 480, 0, 5);
    const std::string first = storage.last_path;
    const std::vector<uint8_t> frame = jpeg(800, 456, 0);
    storage.writeVideoFrame(frame.data(), frame.size(), 6, 60);
    CHECK(storage.last_path != first);
    const std::string cut = storage.cutOffCopy("cut.avi");
    CHECK_EQ(readAviLe32(headerOf(cut).data() + 0x40), 800u);
    CHECK_EQ(readAviLe32(headerOf(cut).data() + 0x44), 456u);
    checkFrames(cut, 800, 456, 1);
    checkFrames(first, 640, 480, 5);
    storage.toggleRecording(0, 0, "test");
}

TEST(Recordings, AFileWithoutAWholeFrameIsRefused)
{
    prepareAviBuffersOnce();
    TempDirectory directory;
    LimitedStorage storage(directory.path.string());
    storage.toggleRecording(0, 0, "test");
    RecordingEntry entry;
    entry.path = storage.cutOffCopy("cut.avi");
    FrameCollector player;
    player.startPlayback(entry);
    CHECK(player.status().broken);
    CHECK(player.frames.empty());
    storage.toggleRecording(0, 0, "test");
}

TEST(Recordings, AFullStorageIsReported)
{
    prepareAviBuffersOnce();
    TempDirectory directory;
    LimitedStorage storage(directory.path.string());
    // At the start.
    storage.free_space = 1024 * 1024;
    storage.toggleRecording(0, 0, "test");
    CHECK(!storage.isRecording());
    CHECK_EQ(storage.recordingAlert(), std::string("GS STORAGE FULL, NOT RECORDING!"));

    // A recording that runs takes the report away.
    storage.free_space = uint64_t{1} << 40;
    storage.toggleRecording(0, 0, "test");
    CHECK(storage.isRecording());
    CHECK(storage.recordingAlert().empty());

    // At the file split: 50 MB in frames of 1 MB.
    std::vector<uint8_t> large = jpeg(1280, 720, 1, 1000 * 1000);
    for (uint32_t i = 1; i <= 30; i++)
    {
        storage.writeVideoFrame(large.data(), large.size(), i, 60);
    }
    CHECK(storage.isRecording());
    storage.free_space = 1024 * 1024;
    for (uint32_t i = 31; i <= 60 && storage.isRecording(); i++)
    {
        storage.writeVideoFrame(large.data(), large.size(), i, 60);
    }
    CHECK(!storage.isRecording());
    CHECK_EQ(storage.recordingAlert(), std::string("GS STORAGE FULL, NOT RECORDING!"));
    // The full file is closed properly, and nothing starts again by itself.
    CHECK(readAviLe32(headerOf(storage.last_path).data() + 0x30) > 50);
    storage.free_space = uint64_t{1} << 40;
    storage.writeVideoFrame(large.data(), large.size(), 100, 60);
    CHECK(!storage.isRecording());
}

TEST(Recordings, AFailedWriteIsReported)
{
    prepareAviBuffersOnce();
    TempDirectory directory;
    LimitedStorage storage(directory.path.string());
    storage.toggleRecording(0, 0, "test");
    record(storage, 640, 480, 0, 5);
    CHECK(storage.recordingAlert().empty());
    storage.writes_fail = true;
    record(storage, 640, 480, 5, 1);
    CHECK(!storage.isRecording());
    // Not a matter of space here.
    CHECK_EQ(storage.recordingAlert(), std::string("GS NOT RECORDING!"));
    // Stopping by hand is no failure.
    storage.writes_fail = false;
    storage.toggleRecording(0, 0, "test");
    CHECK(storage.recordingAlert().empty());
    storage.toggleRecording(0, 0, "test");
    CHECK(!storage.isRecording());
    CHECK(storage.recordingAlert().empty());
}

TEST(Recordings, FilesOfTheSameSecondDoNotReplaceEachOther)
{
    prepareAviBuffersOnce();
    TempDirectory directory;
    LimitedStorage storage(directory.path.string());
    storage.toggleRecording(0, 0, "test");
    // Six files at once, in at most two different seconds.
    std::vector<std::string> paths;
    for (int i = 0; i < 6; i++)
    {
        const std::vector<uint8_t> frame = jpeg(i % 2 == 0 ? 640 : 800, 480, 0);
        storage.writeVideoFrame(frame.data(), frame.size(), static_cast<uint32_t>(i + 1), 60);
        REQUIRE(storage.isRecording());
        paths.push_back(storage.last_path);
    }
    storage.toggleRecording(0, 0, "test");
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
    storage.toggleRecording(0, 0, "test");
    const std::string first = storage.last_path;
    const std::vector<uint8_t> frame = jpeg(640, 480, 0, 20);
    const uint32_t nearly_full = DVR_MAX_FRAMES - 3;
    for (uint32_t i = 1; i <= nearly_full; i++)
    {
        storage.writeVideoFrame(frame.data(), frame.size(), i, 60);
    }
    CHECK(storage.last_path == first);
    // 30 frames are missing, and there is room for one of them and the new frame. The
    // address sanitizer watches the index.
    storage.writeVideoFrame(frame.data(), frame.size(), nearly_full + 31, 60);
    CHECK(storage.isRecording());
    CHECK(storage.last_path != first);
    CHECK_EQ(readAviLe32(headerOf(first).data() + 0x30), static_cast<uint32_t>(DVR_MAX_FRAMES - 1));
    storage.writeVideoFrame(frame.data(), frame.size(), nearly_full + 32, 60);
    storage.toggleRecording(0, 0, "test");
    CHECK_EQ(readAviLe32(headerOf(storage.last_path).data() + 0x30), 1u);
}

TEST(Recordings, AFailedFlushEndsTheRecording)
{
    prepareAviBuffersOnce();
    TempDirectory directory;
    LimitedStorage storage(directory.path.string());
    storage.toggleRecording(0, 0, "test");
    storage.flushes_fail = true;
    // The writes themselves succeed; every 30th frame is flushed.
    record(storage, 640, 480, 0, 29);
    CHECK(storage.isRecording());
    CHECK(storage.recordingAlert().empty());
    record(storage, 640, 480, 29, 1);
    CHECK(!storage.isRecording());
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
    storage.toggleRecording(0, 0, "test");
    record(storage, 640, 480, 0, 3);
    storage.closes_fail = true;
    storage.toggleRecording(0, 0, "test");
    CHECK(!storage.isRecording());
    CHECK_EQ(storage.recordingAlert(), std::string("GS NOT RECORDING!"));

    // When the resolution changes: the recording does not go on in another file.
    storage.closes_fail = false;
    storage.toggleRecording(0, 0, "test");
    CHECK(storage.recordingAlert().empty());
    record(storage, 640, 480, 0, 3);
    storage.closes_fail = true;
    record(storage, 1280, 720, 3, 1);
    CHECK(!storage.isRecording());
    CHECK_EQ(storage.recordingAlert(), std::string("GS NOT RECORDING!"));
    CHECK_EQ(storage.listRecordings().size(), size_t{2});
}

TEST(Recordings, ADamagedChunkSizeEndsTheFile)
{
    prepareAviBuffersOnce();
    TempDirectory directory;
    LimitedStorage storage(directory.path.string());
    storage.toggleRecording(0, 0, "test");
    record(storage, 640, 480, 0, 3);
    const std::string cut = storage.cutOffCopy("cut.avi");
    storage.toggleRecording(0, 0, "test");
    std::ofstream(cut, std::ios::binary | std::ios::app).write("00dc\xff\xff\xff\x7f....", 12);
    checkFrames(cut, 640, 480, 3);
}
