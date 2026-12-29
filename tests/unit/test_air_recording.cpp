#include "test_framework.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <sys/resource.h>
#include <vector>

#include "avi.h"
#include "avi_buffers.h"
#include "avi_segment_writer.h"
#include "sd_frame_queue.h"
#include "sd_sessions.h"

namespace
{

constexpr AviSegmentWriter::Format kFormat = {30, 1, 640, 480};

//===================================================================================
//===================================================================================
// A file of the test, removed at its end.
struct TempFile
{
    std::string path = (std::filesystem::temp_directory_path() / ("gs_air_recording_" + std::to_string(getpid()) + ".avi")).string();

    ~TempFile() { std::filesystem::remove(path); }
    int open() const { return ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644); }
    std::vector<uint8_t> read() const
    {
        std::ifstream file(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    }
};

//===================================================================================
//===================================================================================
// Limits the size of the files of this process: writes beyond it take a part of the data, then fail. Like a full card.
struct SizeLimit
{
    explicit SizeLimit(size_t size)
    {
        std::signal(SIGXFSZ, SIG_IGN);
        getrlimit(RLIMIT_FSIZE, &m_before);
        rlimit limit = m_before;
        limit.rlim_cur = size;
        setrlimit(RLIMIT_FSIZE, &limit);
    }
    ~SizeLimit() { setrlimit(RLIMIT_FSIZE, &m_before); }

private:
    rlimit m_before = {};
};

//===================================================================================
//===================================================================================
// A picture whose size and bytes follow from its number.
std::vector<uint8_t> picture(int number)
{
    return std::vector<uint8_t>(static_cast<size_t>(700 + 13 * number), static_cast<uint8_t>(number + 1));
}

//===================================================================================
//===================================================================================
// Writes a picture as the task of the air unit does.
bool writePicture(AviSegmentWriter& writer, const std::vector<uint8_t>& data)
{
    writer.beginFrame(data.size());
    size_t done = 0;
    while (done < data.size())
    {
        size_t size = std::min<size_t>(data.size() - done, 300);
        uint8_t* const room = writer.room(size);
        std::memcpy(room, data.data() + done, size);
        done += size;
        writer.add(size);
    }
    return writer.endFrame();
}

//===================================================================================
//===================================================================================
// Checks header, frames and index of a complete file. "frames" gets their number.
void checkFile(const std::vector<uint8_t>& file, int& frames)
{
    frames = 0;
    REQUIRE(file.size() > AVI_HEADER_LEN);
    CHECK_EQ(readAviLe32(file.data() + 4), static_cast<uint32_t>(file.size() - 8));
    frames = static_cast<int>(readAviLe32(file.data() + 0x30));
    const size_t index = file.size() - static_cast<size_t>(frames) * 16 - 8;
    CHECK(std::memcmp(file.data() + index, "idx1", 4) == 0);
    size_t position = AVI_HEADER_LEN;
    for (int i = 0; i < frames; i++)
    {
        const uint8_t* const entry = file.data() + index + 8 + 16 * i;
        CHECK(std::memcmp(entry, "00dc", 4) == 0);
        CHECK_EQ(readAviLe32(entry + 4), 0x10u);
        // Counted from the word "movi".
        CHECK_EQ(readAviLe32(entry + 8) + AVI_HEADER_LEN - 4, position);
        CHECK(std::memcmp(file.data() + position, "00dc", 4) == 0);
        const uint32_t size = readAviLe32(file.data() + position + 4);
        CHECK_EQ(readAviLe32(entry + 12), size);
        const std::vector<uint8_t> wanted = picture(i);
        CHECK_EQ(size, static_cast<uint32_t>((wanted.size() + 3) / 4 * 4));
        CHECK(std::equal(wanted.begin(), wanted.end(), file.begin() + static_cast<std::ptrdiff_t>(position + 8)));
        position += 8 + size;
    }
    CHECK_EQ(position, index);
}

}

TEST(AirRecording, ASegmentIsComplete)
{
    prepareAviBuffersOnce();
    TempFile file;
    std::vector<uint8_t> block(4096);
    AviSegmentWriter writer;
    for (const int count : {1, 7, 60})
    {
        writer.begin(file.path.c_str(), file.open(), {60000, 1001, 640, 480}, block.data(), block.size());
        for (int i = 0; i < count; i++)
        {
            CHECK(writePicture(writer, picture(i)));
        }
        CHECK(writer.finish());
        CHECK(!writer.isOpen());
        const std::vector<uint8_t> bytes = file.read();
        int frames = 0;
        checkFile(bytes, frames);
        CHECK_EQ(frames, count);
        CHECK_EQ(readAviLe32(bytes.data() + 0x80), 1001u);
        CHECK_EQ(readAviLe32(bytes.data() + 0x84), 60000u);
        // finish() again does nothing.
        CHECK(!writer.finish());
    }
}

// Wherever the card gets full, the file ends with a whole picture and an index that fits to it.
TEST(AirRecording, AFullCardLeavesAFileThatIsRight)
{
    prepareAviBuffersOnce();
    TempFile file;
    std::vector<uint8_t> block(4096);
    for (size_t limit = 3000; limit < 40000; limit += 777)
    {
        AviSegmentWriter writer;
        bool complete = true;
        {
            const SizeLimit full(limit);
            writer.begin(file.path.c_str(), file.open(), kFormat, block.data(), block.size());
            for (int i = 0; i < 60 && complete; i++)
            {
                complete = writePicture(writer, picture(i));
            }
            CHECK(!complete);
            CHECK(!writer.finish());
        }
        if (!std::filesystem::exists(file.path))
        {
            // No picture fits.
            CHECK(limit < 6000);
            continue;
        }
        const std::vector<uint8_t> bytes = file.read();
        CHECK(bytes.size() <= limit);
        if (limit > 6000)
        {
            int frames = 0;
            checkFile(bytes, frames);
            CHECK(frames > 0);
            CHECK_EQ(static_cast<int>(writer.frames()), frames);
        }
    }
}

// A picture that lost a piece is left out as a whole, and the ones around it stay as they are.
TEST(AirRecording, DamagedPicturesAreLeftOut)
{
    std::vector<uint8_t> memory(2000);
    Circular_Buffer queue(memory.data(), memory.size());
    SdFrameSender sender(queue);
    SdFrameReceiver receiver(queue);
    std::vector<int> received;
    SdPictureInfo info;
    const auto drain = [&]()
    {
        while (true)
        {
            size_t size = 0;
            const SdFrameReceiver::Found found = receiver.find(queue.size(), size);
            if (found == SdFrameReceiver::Found::Nothing)
            {
                return;
            }
            if (found == SdFrameReceiver::Found::Garbage)
            {
                queue.skip(size);
                continue;
            }
            std::vector<uint8_t> data;
            size_t header = 0;
            size_t piece = 0;
            while (receiver.nextPiece(header, piece))
            {
                queue.skip(header);
                data.resize(data.size() + piece);
                queue.read(data.data() + data.size() - piece, piece);
            }
            queue.skip(header);
            CHECK_EQ(data.size(), size);
            CHECK(data == picture(data[0] - 1));
            received.push_back(data[0] - 1);
            // Each picture comes with its own information.
            CHECK_EQ(receiver.info().recording, static_cast<uint32_t>(data[0]));
            CHECK_EQ(receiver.info().height, uint16_t{480});
        }
    };
    const auto send = [&](int number, bool with_end = true)
    {
        const std::vector<uint8_t> data = picture(number);
        info.recording = static_cast<uint32_t>(number + 1);
        info.height = 480;
        bool sent = sender.begin(info);
        for (size_t done = 0; done < data.size(); done += 100)
        {
            sent = sender.add(data.data() + done, std::min<size_t>(100, data.size() - done)) && sent;
        }
        return with_end ? sender.end() && sent : sent;
    };
    CHECK(send(0));
    drain();
    // The second does not fit any more.
    CHECK(send(1));
    CHECK(send(2));
    CHECK(!send(3));
    drain();
    CHECK(send(4));
    drain();
    // The camera did not end it.
    send(5, false);
    CHECK(send(6));
    drain();
    send(7, false);
    sender.abandon();
    CHECK(!sender.add("x", 1));
    CHECK(send(8));
    drain();
    CHECK(received == std::vector<int>({0, 1, 2, 4, 6, 8}));
    CHECK_EQ(queue.size(), size_t{0});
}

// No file of an older recording is opened again.
TEST(AirRecording, SessionNumbers)
{
    SdSessions sessions;
    uint32_t session = 0;
    REQUIRE(sessions.take(session));
    CHECK_EQ(session, 0u);
    // The first segment was deleted, the case of the names is that of the card.
    for (const char* name : {"V007_003.AVI", "v005_000.avi", "vabc_000.avi", "photo.jpg", "v", "v12.avi", "v1000_000.avi"})
    {
        sessions.add(name);
    }
    REQUIRE(sessions.take(session));
    CHECK_EQ(session, 8u);
    REQUIRE(sessions.take(session));
    CHECK_EQ(session, 9u);
    // After the last number come the free ones.
    sessions.add("v999_000.avi");
    REQUIRE(sessions.take(session));
    CHECK_EQ(session, 1u);
    int left = 0;
    while (sessions.take(session))
    {
        left++;
    }
    CHECK_EQ(left, 1000 - 7);
}

// A chunk header that crosses the end of a block must not go beyond it.
TEST(AirRecording, AHeaderAtTheEndOfABlock)
{
    prepareAviBuffersOnce();
    TempFile file;
    constexpr size_t kBlock = 4096;
    constexpr size_t kGuard = 16;
    // The first picture ends 4 bytes before the end of the block.
    const size_t first = kBlock - 4 - AVI_HEADER_LEN - 8;
    std::vector<uint8_t> block(kBlock + kGuard, 0xEE);
    AviSegmentWriter writer;
    writer.begin(file.path.c_str(), file.open(), kFormat, block.data(), kBlock);
    CHECK(writePicture(writer, std::vector<uint8_t>(first, 1)));
    CHECK(writePicture(writer, std::vector<uint8_t>(100, 2)));
    CHECK(writer.finish());
    CHECK(std::all_of(block.begin() + kBlock, block.end(), [](uint8_t byte) { return byte == 0xEE; }));
    const std::vector<uint8_t> bytes = file.read();
    REQUIRE(bytes.size() > kBlock + 104);
    CHECK(std::memcmp(bytes.data() + kBlock - 4, "00dc", 4) == 0);
    CHECK_EQ(readAviLe32(bytes.data() + kBlock), 100u);
}

// After a disk error FatFs refuses every call on the descriptor. The file is completed through another one.
TEST(AirRecording, ADiskErrorLeavesAFileThatIsRight)
{
    prepareAviBuffersOnce();
    TempFile file;
    std::vector<uint8_t> block(4096);
    AviSegmentWriter writer;
    const int fd = file.open();
    writer.begin(file.path.c_str(), fd, kFormat, block.data(), block.size());
    for (int i = 0; i < 20; i++)
    {
        CHECK(writePicture(writer, picture(i)));
    }
    // The same number, but everything fails on it now.
    const int broken = ::open(file.path.c_str(), O_RDONLY);
    REQUIRE(::dup2(broken, fd) == fd);
    ::close(broken);
    bool stored = true;
    for (int i = 20; i < 40 && stored; i++)
    {
        stored = writePicture(writer, picture(i));
    }
    CHECK(!stored);
    CHECK(!writer.finish());
    CHECK(::fcntl(fd, F_GETFD) == -1);
    int frames = 0;
    checkFile(file.read(), frames);
    // All that are on the card: the one that crosses the last written block is not.
    CHECK(frames >= 15);
    CHECK(frames < 20);
}

// The index fails once, right behind a frame that fills the block. The card has room, so the frame stays.
TEST(AirRecording, AnErrorOfTheIndexKeepsAllFrames)
{
    prepareAviBuffersOnce();
    TempFile file;
    constexpr size_t kBlock = 4096;
    std::vector<uint8_t> block(kBlock);
    AviSegmentWriter writer;
    const int fd = file.open();
    writer.begin(file.path.c_str(), fd, kFormat, block.data(), kBlock);
    CHECK(writePicture(writer, std::vector<uint8_t>(kBlock - AVI_HEADER_LEN - 8, 1)));
    const int broken = ::open(file.path.c_str(), O_RDONLY);
    REQUIRE(::dup2(broken, fd) == fd);
    ::close(broken);
    CHECK(!writer.finish());
    CHECK_EQ(writer.frames(), 1u);
    const std::vector<uint8_t> bytes = file.read();
    REQUIRE(bytes.size() == kBlock + 24);
    CHECK_EQ(readAviLe32(bytes.data() + 0x30), 1u);
    CHECK(std::memcmp(bytes.data() + kBlock, "idx1", 4) == 0);
}

// No file with only a part of a picture, or without any.
TEST(AirRecording, AFileWithoutPicturesIsRemoved)
{
    prepareAviBuffersOnce();
    TempFile file;
    std::vector<uint8_t> block(4096);
    AviSegmentWriter writer;
    {
        const SizeLimit full(10000);
        writer.begin(file.path.c_str(), file.open(), kFormat, block.data(), block.size());
        CHECK(!writePicture(writer, std::vector<uint8_t>(60000, 1)));
        CHECK(!writer.finish());
    }
    CHECK(!std::filesystem::exists(file.path));
    writer.begin(file.path.c_str(), file.open(), kFormat, block.data(), block.size());
    CHECK(writer.finish());
    CHECK(!std::filesystem::exists(file.path));
}
