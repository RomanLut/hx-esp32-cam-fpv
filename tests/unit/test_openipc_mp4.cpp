#include "test_framework.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <tuple>
#include <vector>

#include "openipc_access_unit.h"
#include "openipc_fmp4_reader.h"
#include "openipc_h265_repair.h"
#include "openipc_mp4_recorder.h"
#include "openipc_sps.h"

using namespace gs::openipc;

namespace
{

// Parameter sets of a real OpenIPC H.265 1920x1080 stream (from a recording's hvcC).
const std::vector<uint8_t> kVps = {0x40, 0x01, 0x0c, 0x01, 0xff, 0xff, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00,
                                   0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x96, 0xac, 0x09};
const std::vector<uint8_t> kSps = {0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00,
                                   0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x96, 0xa0, 0x03, 0xc0, 0x80, 0x10,
                                   0xe5, 0x8d, 0xae, 0x49, 0x32, 0x6b, 0x96, 0x70, 0x08, 0x00, 0x00, 0x1f,
                                   0x48, 0x00, 0x07, 0x54, 0xe0, 0x40};
const std::vector<uint8_t> kPps = {0x44, 0x01, 0xe0, 0x76, 0xb0, 0x26, 0x40};

// The recorder's sample duration (90 kHz units) when frames arrive faster than its lower
// bound, as the test pushes them back to back: its initial 3000 (30 fps).
constexpr int64_t kDefaultFrameDuration90k = 3000;

//===================================================================================
//===================================================================================
// Microseconds of a 90 kHz time, truncated like the reader and headerDurationUs.
int64_t usOf90k(int64_t time_90k)
{
    return time_90k * 1000000 / 90000;
}

//===================================================================================
//===================================================================================
// A temporary file removed when the test ends.
struct TempFile
{
    std::string path;
    int fd = -1;

    TempFile()
    {
        const char* dir = std::getenv("TMPDIR");
        path = std::string(dir != nullptr ? dir : "/tmp") + "/openipc_mp4_test_XXXXXX";
        fd = mkstemp(path.data());
    }

    ~TempFile()
    {
        if (fd >= 0)
        {
            close(fd);
        }
        unlink(path.c_str());
    }

    // Hands a duplicate descriptor to the recorder (which closes its own).
    int dupForRecorder() const
    {
        return dup(fd);
    }

    uint64_t size() const
    {
        struct stat st = {};
        fstat(fd, &st);
        return static_cast<uint64_t>(st.st_size);
    }

    std::vector<uint8_t> head(size_t bytes) const
    {
        std::vector<uint8_t> data(bytes);
        const ssize_t got = pread(fd, data.data(), data.size(), 0);
        data.resize(got > 0 ? static_cast<size_t>(got) : 0);
        return data;
    }
};

//===================================================================================
//===================================================================================
// Annex-B NAL unit: 4-byte start code + bytes.
std::vector<uint8_t> annexB(const std::vector<uint8_t>& nal)
{
    std::vector<uint8_t> out = {0, 0, 0, 1};
    out.insert(out.end(), nal.begin(), nal.end());
    return out;
}

//===================================================================================
//===================================================================================
// A slice NAL unit of the given H.265 type with a recognizable body (first slice flag
// set, no emulation-prevention-sensitive zero runs).
std::vector<uint8_t> slice(int type, uint8_t fill, size_t body)
{
    std::vector<uint8_t> nal = {static_cast<uint8_t>(type << 1), 0x01, 0x80};
    nal.resize(3 + body, fill);
    return nal;
}

//===================================================================================
//===================================================================================
// Feeds the assembler one H.265 picture (with parameter sets before a keyframe) and
// returns the access unit it produced; rtp_timestamp >= 0 sets the packet timestamp.
AccessUnit picture(AccessUnitAssembler& assembler,
                   bool keyframe,
                   uint8_t fill,
                   int64_t rtp_timestamp = -1,
                   const std::vector<uint8_t>& sps = kSps)
{
    if (rtp_timestamp >= 0)
    {
        assembler.setRtpTimestamp(static_cast<uint32_t>(rtp_timestamp));
    }
    AccessUnit result;
    assembler.on_access_unit = [&result](AccessUnit&& unit)
    {
        result = std::move(unit);
    };
    const auto push = [&assembler](const std::vector<uint8_t>& nal)
    {
        const std::vector<uint8_t> data = annexB(nal);
        assembler.pushNalu(data.data(), data.size(), true);
    };
    if (keyframe)
    {
        push(kVps);
        push(sps);
        push(kPps);
    }
    push(slice(keyframe ? 19 : 1, fill, 200 + fill));
    assembler.endAccessUnit();
    return result;
}

//===================================================================================
//===================================================================================
// Opens a reader on a file descriptor.
FragmentedMp4Reader readerFor(const TempFile& file)
{
    const int fd = file.fd;
    return FragmentedMp4Reader(
        [fd](uint64_t offset, uint8_t* buffer, size_t size)
        {
            return static_cast<long>(pread(fd, buffer, size, static_cast<off_t>(offset)));
        },
        file.size());
}

}

TEST(OpenIpcMp4, AnnexBToLengthPrefixedDropsParameterSets)
{
    std::vector<uint8_t> au;
    for (const std::vector<uint8_t>& nal : {kVps, kSps, kPps, slice(19, 0x11, 5)})
    {
        const std::vector<uint8_t> data = annexB(nal);
        au.insert(au.end(), data.begin(), data.end());
    }
    // A 3-byte start code and trailing zero bytes are handled too.
    au.insert(au.end(), {0, 0, 1, 0x02, 0x01, 0x80, 0x22, 0, 0});
    const std::vector<uint8_t> out = OpenIpcMp4Recorder::annexBToLengthPrefixed(au.data(), au.size(), true);
    const std::vector<uint8_t> expected = {0, 0, 0, 8, 0x26, 0x01, 0x80, 0x11, 0x11, 0x11, 0x11, 0x11,
                                           0, 0, 0, 4, 0x02, 0x01, 0x80, 0x22};
    CHECK(out == expected);
}

TEST(OpenIpcMp4, AnnexBToLengthPrefixedH264)
{
    const std::vector<uint8_t> au = {0, 0, 0, 1, 0x09, 0xf0,             // AUD
                                     0, 0, 0, 1, 0x67, 0x42, 0x00,       // SPS
                                     0, 0, 0, 1, 0x68, 0xce,             // PPS
                                     0, 0, 0, 1, 0x65, 0x88, 0x84};      // IDR
    const std::vector<uint8_t> out = OpenIpcMp4Recorder::annexBToLengthPrefixed(au.data(), au.size(), false);
    const std::vector<uint8_t> expected = {0, 0, 0, 3, 0x65, 0x88, 0x84};
    CHECK(out == expected);
}

TEST(OpenIpcMp4, RecorderStartsAtKeyframeAndReaderReturnsEverySample)
{
    TempFile file;
    REQUIRE(file.fd >= 0);
    AccessUnitAssembler assembler;
    OpenIpcMp4Recorder recorder;
    REQUIRE(recorder.start(file.dupForRecorder(), file.path));
    CHECK(recorder.isRecording());

    // A delta frame before the first keyframe is not recorded.
    recorder.writeAccessUnit(picture(assembler, false, 1), assembler, 1920, 1080);
    std::vector<std::vector<uint8_t>> expected;
    constexpr int kFrames = 12;
    for (int i = 0; i < kFrames; i++)
    {
        const bool keyframe = i % 5 == 0;
        const uint8_t fill = static_cast<uint8_t>(0x10 + i);
        const AccessUnit unit = picture(assembler, keyframe, fill);
        REQUIRE(unit.has_vcl);
        CHECK_EQ(unit.keyframe, keyframe);
        recorder.writeAccessUnit(unit, assembler, 1920, 1080);
        expected.push_back(annexB(slice(keyframe ? 19 : 1, fill, 200 + fill)));
    }
    recorder.stop();
    CHECK(!recorder.isRecording());
    CHECK_EQ(recorder.samplesWritten(), static_cast<uint64_t>(kFrames));

    // minimp4 leaves the fragmented header's durations 0; the recorder patches them.
    const std::vector<uint8_t> header = file.head(4096);
    CHECK_EQ(OpenIpcMp4Recorder::headerDurationUs(header.data(), header.size()), usOf90k(kFrames * kDefaultFrameDuration90k));

    FragmentedMp4Reader reader = readerFor(file);
    REQUIRE(reader.open());
    REQUIRE(reader.isFragmented());
    CHECK_EQ(reader.timescale(), 90000u);
    // The samples have no parameter sets, so a decoder needs those of the header.
    CHECK(reader.isH265());
    std::vector<uint8_t> parameter_sets;
    for (const std::vector<uint8_t>& nal : {kVps, kSps, kPps})
    {
        const std::vector<uint8_t> unit = annexB(nal);
        parameter_sets.insert(parameter_sets.end(), unit.begin(), unit.end());
    }
    CHECK(reader.parameterSets() == parameter_sets);
    FragmentedMp4Reader::Sample sample;
    int index = 0;
    while (reader.next(sample))
    {
        REQUIRE(index < kFrames);
        CHECK(sample.data == expected[index]);
        CHECK_EQ(sample.keyframe, index % 5 == 0);
        CHECK_EQ(sample.pts_us, usOf90k(index * kDefaultFrameDuration90k));
        index++;
    }
    CHECK_EQ(index, kFrames);

    // Seek on a freshly opened file, then reuse the index in both directions and after EOF.
    FragmentedMp4Reader seeker = readerFor(file);
    REQUIRE(seeker.open());
    for (int target : {8, 2, 5, 100, 0, 11})
    {
        const int frame = std::min(target, kFrames - 1);
        int64_t time = usOf90k(target * kDefaultFrameDuration90k);
        REQUIRE(seeker.seek(time));
        CHECK_EQ(time, usOf90k(frame * kDefaultFrameDuration90k));
        CHECK_EQ(seeker.framesRead(), static_cast<uint32_t>(frame / 5 * 5));
        REQUIRE(seeker.next(sample));
        CHECK(sample.keyframe);
        while (sample.pts_us < time)
        {
            REQUIRE(seeker.next(sample));
        }
        CHECK(sample.data == expected[frame]);
        CHECK_EQ(seeker.framesRead(), static_cast<uint32_t>(frame + 1));
    }
}

TEST(OpenIpcMp4, SamplesAreTimedByRtpTimestamps)
{
    TempFile file;
    REQUIRE(file.fd >= 0);
    AccessUnitAssembler assembler;
    OpenIpcMp4Recorder recorder;
    REQUIRE(recorder.start(file.dupForRecorder(), file.path));
    // 60 fps (1500 ticks) with two frames lost after the third, delivered back to back
    // as after FEC recovery; the RTP clock wraps in between.
    const uint32_t base = 0xFFFFF000u;
    const std::vector<uint32_t> times = {base, base + 1500, base + 3000, base + 7500, base + 9000};
    for (size_t i = 0; i < times.size(); i++)
    {
        recorder.writeAccessUnit(picture(assembler, i == 0, static_cast<uint8_t>(0x30 + i), times[i]), assembler, 1920, 1080);
    }
    recorder.stop();

    FragmentedMp4Reader reader = readerFor(file);
    REQUIRE(reader.open());
    FragmentedMp4Reader::Sample sample;
    std::vector<int64_t> pts;
    while (reader.next(sample))
    {
        pts.push_back(sample.pts_us);
    }
    REQUIRE(pts.size() == times.size());
    std::atomic<bool> stop = false;
    CHECK_EQ(reader.scanDurationUs(stop), usOf90k(10500));
    CHECK(!reader.next(sample));
    stop = true;
    CHECK_EQ(reader.scanDurationUs(stop), 0);
    for (size_t i = 0; i < times.size(); i++)
    {
        CHECK_EQ(pts[i], usOf90k(static_cast<uint32_t>(times[i] - base)));
    }
    // The last sample repeats the previous duration; mvhd keeps whole milliseconds
    // (minimp4's movie timescale).
    const std::vector<uint8_t> header = file.head(4096);
    CHECK_EQ(OpenIpcMp4Recorder::headerDurationUs(header.data(), header.size()), (9000 + 1500) * 1000 / 90000 * 1000);
}

TEST(OpenIpcMp4, ReaderGivesTheParameterSetsOfH264)
{
    TempFile file;
    REQUIRE(file.fd >= 0);
    const std::vector<uint8_t> sps = {0x67, 0x42, 0xc0, 0x1f, 0xda, 0x01, 0x40, 0x16, 0xe4};
    const std::vector<uint8_t> pps = {0x68, 0xce, 0x3c, 0x80};
    AccessUnitAssembler assembler;
    AccessUnit unit;
    assembler.on_access_unit = [&unit](AccessUnit&& done) { unit = std::move(done); };
    for (const std::vector<uint8_t>& nal : {sps, pps, std::vector<uint8_t>{0x65, 0x88, 0x84, 0x21}})
    {
        const std::vector<uint8_t> data = annexB(nal);
        assembler.pushNalu(data.data(), data.size(), false);
    }
    assembler.endAccessUnit();
    OpenIpcMp4Recorder recorder;
    REQUIRE(recorder.start(file.dupForRecorder(), file.path));
    recorder.writeAccessUnit(unit, assembler, 1280, 720);
    recorder.stop();

    FragmentedMp4Reader reader = readerFor(file);
    REQUIRE(reader.open());
    CHECK(!reader.isH265());
    std::vector<uint8_t> expected = annexB(sps);
    const std::vector<uint8_t> second = annexB(pps);
    expected.insert(expected.end(), second.begin(), second.end());
    CHECK(reader.parameterSets() == expected);
}

TEST(OpenIpcMp4, ReaderStopsAtATruncatedFragment)
{
    TempFile file;
    REQUIRE(file.fd >= 0);
    AccessUnitAssembler assembler;
    OpenIpcMp4Recorder recorder;
    REQUIRE(recorder.start(file.dupForRecorder(), file.path));
    for (int i = 0; i < 6; i++)
    {
        recorder.writeAccessUnit(picture(assembler, i == 0, static_cast<uint8_t>(0x20 + i)), assembler, 1920, 1080);
    }
    recorder.stop();
    // A crash mid-write: the last fragment is cut short.
    const uint64_t size = file.size();
    REQUIRE(ftruncate(file.fd, static_cast<off_t>(size - 50)) == 0);

    FragmentedMp4Reader reader = readerFor(file);
    REQUIRE(reader.open());
    FragmentedMp4Reader::Sample sample;
    int count = 0;
    while (reader.next(sample))
    {
        count++;
    }
    CHECK_EQ(count, 5);
}

TEST(OpenIpcMp4, ReaderRejectsAFileWithoutMovieHeader)
{
    TempFile file;
    REQUIRE(file.fd >= 0);
    const uint8_t junk[64] = {0, 0, 0, 16, 'f', 't', 'y', 'p', 'i', 's', 'o', 'm'};
    REQUIRE(pwrite(file.fd, junk, sizeof(junk), 0) == static_cast<ssize_t>(sizeof(junk)));
    FragmentedMp4Reader reader = readerFor(file);
    CHECK(!reader.open());
}

TEST(OpenIpcMp4, PatchHeaderDurationVersion0And1)
{
    // ftyp, then moov with mvhd (v0, timescale 1000) and one trak: tkhd (v1) and
    // mdia/mdhd (v0, timescale 90000).
    std::vector<uint8_t> h;
    const auto u32 = [&h](uint32_t v)
    {
        h.push_back(static_cast<uint8_t>(v >> 24));
        h.push_back(static_cast<uint8_t>(v >> 16));
        h.push_back(static_cast<uint8_t>(v >> 8));
        h.push_back(static_cast<uint8_t>(v));
    };
    const auto box = [&](const char* type, uint32_t size)
    {
        u32(size);
        h.insert(h.end(), type, type + 4);
    };
    box("ftyp", 16);
    h.insert(h.end(), {'i', 's', 'o', 'm', 0, 0, 0, 1});
    const uint32_t mvhd_size = 8 + 4 + 8 + 4 + 4 + 80;
    const uint32_t tkhd_size = 8 + 4 + 16 + 4 + 4 + 8 + 60;
    const uint32_t mdhd_size = 8 + 4 + 8 + 4 + 4 + 4;
    const uint32_t mdia_size = 8 + mdhd_size;
    const uint32_t trak_size = 8 + tkhd_size + mdia_size;
    box("moov", 8 + mvhd_size + trak_size);
    box("mvhd", mvhd_size);
    u32(0);         // version 0, flags
    u32(0);         // creation
    u32(0);         // modification
    u32(1000);      // timescale
    u32(0);         // duration
    h.resize(h.size() + 80, 0);
    box("trak", trak_size);
    box("tkhd", tkhd_size);
    u32(0x01000003);  // version 1
    h.resize(h.size() + 16, 0);
    u32(1);           // track id
    u32(0);           // reserved
    u32(0);           // duration (64-bit)
    u32(0);
    h.resize(h.size() + 60, 0);
    box("mdia", mdia_size);
    box("mdhd", mdhd_size);
    u32(0);
    u32(0);
    u32(0);
    u32(90000);
    u32(0);
    u32(0);

    // 2.5 s at 90 kHz.
    REQUIRE(OpenIpcMp4Recorder::patchHeaderDuration(h.data(), h.size(), 225000));
    CHECK_EQ(OpenIpcMp4Recorder::headerDurationUs(h.data(), h.size()), 2500000);
    const size_t mvhd = 16 + 8;
    const size_t tkhd_duration = mvhd + mvhd_size + 8 + 8 + 4 + 16 + 8;
    const size_t mdhd_duration = mvhd + mvhd_size + 8 + tkhd_size + 8 + 8 + 4 + 8 + 4;
    const auto read32 = [&h](size_t at)
    {
        return (static_cast<uint32_t>(h[at]) << 24) | (static_cast<uint32_t>(h[at + 1]) << 16) |
               (static_cast<uint32_t>(h[at + 2]) << 8) | h[at + 3];
    };
    CHECK_EQ(read32(tkhd_duration), 0u);
    CHECK_EQ(read32(tkhd_duration + 4), 2500u);
    CHECK_EQ(read32(mdhd_duration), 225000u);

    // No moov: nothing to patch, no duration.
    std::vector<uint8_t> ftyp_only(h.begin(), h.begin() + 16);
    CHECK(!OpenIpcMp4Recorder::patchHeaderDuration(ftyp_only.data(), ftyp_only.size(), 1000));
    CHECK_EQ(OpenIpcMp4Recorder::headerDurationUs(ftyp_only.data(), ftyp_only.size()), 0);
}

TEST(OpenIpcMp4, PatchHeaderDurationRejectsBoxesTooShortForTheirVersion)
{
    std::vector<uint8_t> h;
    const auto u32 = [&h](uint32_t v)
    {
        h.push_back(static_cast<uint8_t>(v >> 24));
        h.push_back(static_cast<uint8_t>(v >> 16));
        h.push_back(static_cast<uint8_t>(v >> 8));
        h.push_back(static_cast<uint8_t>(v));
    };
    const auto box = [&](const char* type, uint32_t size)
    {
        u32(size);
        h.insert(h.end(), type, type + 4);
    };
    // A version 1 mvhd needs 40 bytes; this one has 36 and is followed by a free box
    // whose bytes a patch past the mvhd would overwrite.
    box("moov", 8 + 36 + 16);
    box("mvhd", 36);
    u32(0x01000000);
    u32(0);
    u32(0);
    u32(0);
    u32(0);
    u32(1000);
    u32(0);
    box("free", 16);
    u32(0xA5A5A5A5u);
    u32(0xA5A5A5A5u);
    const std::vector<uint8_t> before = h;
    CHECK(!OpenIpcMp4Recorder::patchHeaderDuration(h.data(), h.size(), 90000));
    CHECK(h == before);
    CHECK_EQ(OpenIpcMp4Recorder::headerDurationUs(h.data(), h.size()), 0);

    // A valid mvhd, then a trak whose version 1 tkhd has only the version 0 size (32).
    h.clear();
    box("moov", 8 + 28 + 8 + 32 + 16);
    box("mvhd", 28);
    u32(0);
    u32(0);
    u32(0);
    u32(1000);
    u32(0);
    box("trak", 8 + 32 + 16);
    box("tkhd", 32);
    u32(0x01000003);
    h.resize(h.size() + 20, 0);
    box("free", 16);
    u32(0xA5A5A5A5u);
    u32(0xA5A5A5A5u);
    // The valid mvhd before it is not patched either: the header stays as it was.
    std::vector<uint8_t> unchanged = h;
    CHECK(!OpenIpcMp4Recorder::patchHeaderDuration(h.data(), h.size(), 90000));
    CHECK(h == unchanged);

    // A version 0 mdhd one byte short of its duration field.
    h.clear();
    box("moov", 8 + 28 + 8 + 8 + 27);
    box("mvhd", 28);
    u32(0);
    u32(0);
    u32(0);
    u32(1000);
    u32(0);
    box("trak", 8 + 8 + 27);
    box("mdia", 8 + 27);
    box("mdhd", 27);
    u32(0);
    u32(0);
    u32(0);
    u32(90000);
    h.resize(h.size() + 3, 0);
    unchanged = h;
    CHECK(!OpenIpcMp4Recorder::patchHeaderDuration(h.data(), h.size(), 90000));
    CHECK(h == unchanged);
}

TEST(OpenIpcMp4, EachRecordingMeasuresItsOwnFrameInterval)
{
    AccessUnitAssembler assembler;
    OpenIpcMp4Recorder recorder;
    {
        // First recording: 60 fps camera time (1500 ticks per picture).
        TempFile file;
        REQUIRE(file.fd >= 0);
        REQUIRE(recorder.start(file.dupForRecorder(), file.path));
        for (uint32_t i = 0; i < 4; i++)
        {
            recorder.writeAccessUnit(picture(assembler, i == 0, static_cast<uint8_t>(0x40 + i), 1000 + i * 1500), assembler, 1920, 1080);
        }
        recorder.stop();
    }
    // Second recording: one picture. Its duration is the fallback, which must be this
    // recording's default and not the 1500 measured in the previous file.
    TempFile file;
    REQUIRE(file.fd >= 0);
    REQUIRE(recorder.start(file.dupForRecorder(), file.path));
    recorder.writeAccessUnit(picture(assembler, true, 0x50, 50000), assembler, 1920, 1080);
    recorder.stop();
    CHECK_EQ(recorder.samplesWritten(), 1u);
    // mvhd keeps whole milliseconds (minimp4's movie timescale).
    const std::vector<uint8_t> header = file.head(4096);
    CHECK_EQ(OpenIpcMp4Recorder::headerDurationUs(header.data(), header.size()), kDefaultFrameDuration90k * 1000 / 90000 * 1000);
}

namespace
{

//===================================================================================
//===================================================================================
// Records a three-picture file and returns the file offset of the first trun box's
// body (version/flags), or 0 when there is none.
uint64_t recordAndFindTrun(TempFile& file)
{
    AccessUnitAssembler assembler;
    OpenIpcMp4Recorder recorder;
    if (!recorder.start(file.dupForRecorder(), file.path))
    {
        return 0;
    }
    for (int i = 0; i < 3; i++)
    {
        recorder.writeAccessUnit(picture(assembler, i == 0, static_cast<uint8_t>(0x30 + i)), assembler, 1920, 1080);
    }
    recorder.stop();
    std::vector<uint8_t> bytes(static_cast<size_t>(file.size()));
    if (pread(file.fd, bytes.data(), bytes.size(), 0) != static_cast<ssize_t>(bytes.size()))
    {
        return 0;
    }
    for (size_t i = 0; i + 8 < bytes.size(); i++)
    {
        if (std::memcmp(bytes.data() + i, "trun", 4) == 0)
        {
            return i + 4;
        }
    }
    return 0;
}

//===================================================================================
//===================================================================================
// Writes a big-endian 32-bit value into the file.
void writeBe32(const TempFile& file, uint64_t offset, uint32_t value)
{
    const uint8_t bytes[4] = {static_cast<uint8_t>(value >> 24), static_cast<uint8_t>(value >> 16),
                              static_cast<uint8_t>(value >> 8), static_cast<uint8_t>(value)};
    REQUIRE(pwrite(file.fd, bytes, 4, static_cast<off_t>(offset)) == 4);
}

}

TEST(OpenIpcMp4, ReaderRejectsAHugeDefaultOnlySampleCount)
{
    TempFile file;
    REQUIRE(file.fd >= 0);
    const uint64_t trun = recordAndFindTrun(file);
    REQUIRE(trun != 0);
    // Only a data offset, every sample field from the defaults, 4 billion samples.
    writeBe32(file, trun, 0x000001);
    writeBe32(file, trun + 4, 0xFFFFFFFFu);
    FragmentedMp4Reader reader = readerFor(file);
    REQUIRE(reader.open());
    FragmentedMp4Reader::Sample sample;
    CHECK(!reader.next(sample));
}

TEST(OpenIpcMp4, ReaderRejectsADataOffsetBeforeTheFile)
{
    TempFile file;
    REQUIRE(file.fd >= 0);
    const uint64_t trun = recordAndFindTrun(file);
    REQUIRE(trun != 0);
    uint8_t flags[4] = {};
    REQUIRE(pread(file.fd, flags, 4, static_cast<off_t>(trun)) == 4);
    REQUIRE((flags[3] & 0x1u) != 0);
    // data_offset follows version/flags and the sample count.
    writeBe32(file, trun + 8, 0x80000000u);
    FragmentedMp4Reader reader = readerFor(file);
    REQUIRE(reader.open());
    FragmentedMp4Reader::Sample sample;
    CHECK(!reader.next(sample));
}

TEST(OpenIpcMp4, ReaderRejectsADataOffsetPastTheFile)
{
    TempFile file;
    REQUIRE(file.fd >= 0);
    const uint64_t trun = recordAndFindTrun(file);
    REQUIRE(trun != 0);
    writeBe32(file, trun + 8, 0x7FFFFFF0u);
    FragmentedMp4Reader reader = readerFor(file);
    REQUIRE(reader.open());
    FragmentedMp4Reader::Sample sample;
    CHECK(!reader.next(sample));
}

TEST(OpenIpcMp4, ReaderStopsAtAWrappingBoxSize)
{
    // ftyp, then a box whose 64-bit size wraps the offset back into the file: a walk
    // that adds without an overflow check would loop over the same boxes forever.
    TempFile file;
    REQUIRE(file.fd >= 0);
    const uint8_t bytes[] = {0, 0, 0, 16, 'f', 't', 'y', 'p', 'i', 's', 'o', 'm', 0, 0, 0, 1,
                             0, 0, 0, 1, 'f', 'r', 'e', 'e', 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xF8,
                             0, 0, 0, 8, 'f', 'r', 'e', 'e'};
    REQUIRE(pwrite(file.fd, bytes, sizeof(bytes), 0) == static_cast<ssize_t>(sizeof(bytes)));
    FragmentedMp4Reader reader = readerFor(file);
    CHECK(!reader.open());
}

TEST(OpenIpcMp4, RecordingEndsWhenWritingFails)
{
    // /dev/full accepts the descriptor but every write fails with ENOSPC.
    const int fd = open("/dev/full", O_WRONLY);
    REQUIRE(fd >= 0);
    AccessUnitAssembler assembler;
    OpenIpcMp4Recorder recorder;
    REQUIRE(recorder.start(fd, "/dev/full"));
    for (int i = 0; i < 4; i++)
    {
        recorder.writeAccessUnit(picture(assembler, i == 0, static_cast<uint8_t>(0x40 + i)), assembler, 1920, 1080);
    }
    // The recorder closed the file instead of reporting a recording that writes nothing.
    CHECK(!recorder.isRecording());
    recorder.stop();
}

namespace
{

//===================================================================================
//===================================================================================
// Writes the bits of a parameter set.
class BitWriter
{
public:
    void bits(uint32_t value, int count)
    {
        for (int i = count - 1; i >= 0; i--)
        {
            if (m_used % 8 == 0)
            {
                m_data.push_back(0);
            }
            m_data.back() |= static_cast<uint8_t>(((value >> i) & 1) << (7 - m_used % 8));
            m_used++;
        }
    }

    void ue(uint32_t value)
    {
        int length = 0;
        while (((value + 1) >> (length + 1)) != 0)
        {
            length++;
        }
        bits(0, length);
        bits(value + 1, length + 1);
    }

    const std::vector<uint8_t>& data() const
    {
        return m_data;
    }

private:
    std::vector<uint8_t> m_data;
    int m_used = 0;
};

//===================================================================================
//===================================================================================
// An H.265 SPS of the given size (4:2:0, one layer), cut after the conformance window:
// enough for the recorder, which stores it as it is.
std::vector<uint8_t> h265Sps(uint32_t width, uint32_t height)
{
    BitWriter w;
    w.bits(0x4201, 16);  // NAL header, type 33
    w.bits(0x01, 8);     // VPS id 0, one sub-layer, nesting
    for (int i = 0; i < 12; i++)
    {
        w.bits(0x55, 8);  // profile and level, without zero runs that need escaping
    }
    w.ue(0);  // SPS id
    w.ue(1);  // 4:2:0
    w.ue(width);
    w.ue(height);
    w.bits(0, 1);  // no conformance window
    w.bits(1, 1);
    return w.data();
}

//===================================================================================
//===================================================================================
// Width and height of the video sample entry (hvc1) in the file header.
SpsPictureSize trackSize(const TempFile& file)
{
    const std::vector<uint8_t> header = file.head(4096);
    for (size_t i = 0; i + 32 <= header.size(); i++)
    {
        if (std::memcmp(header.data() + i, "hvc1", 4) == 0 || std::memcmp(header.data() + i, "hev1", 4) == 0)
        {
            // Type, then 24 bytes of reserved fields and the data reference index.
            const uint8_t* p = header.data() + i + 28;
            return {(p[0] << 8) | p[1], (p[2] << 8) | p[3]};
        }
    }
    return {};
}

//===================================================================================
//===================================================================================
// Every sample of a file; the first one must be a keyframe at time 0.
std::vector<std::vector<uint8_t>> samplesOf(const TempFile& file)
{
    std::vector<std::vector<uint8_t>> samples;
    FragmentedMp4Reader reader = readerFor(file);
    if (!reader.open())
    {
        return samples;
    }
    FragmentedMp4Reader::Sample sample;
    while (reader.next(sample))
    {
        if (samples.empty())
        {
            CHECK(sample.keyframe);
            CHECK_EQ(sample.pts_us, 0);
        }
        samples.push_back(sample.data);
    }
    return samples;
}

}

TEST(OpenIpcMp4, ReadsThePictureSizeFromTheSps)
{
    SpsPictureSize size;
    // A real camera SPS, also behind a start code.
    REQUIRE(readSpsPictureSize(kSps.data(), kSps.size(), true, size));
    CHECK_EQ(size.width, 1920);
    CHECK_EQ(size.height, 1080);
    const std::vector<uint8_t> prefixed = annexB(kSps);
    size = {};
    REQUIRE(readSpsPictureSize(prefixed.data(), prefixed.size(), true, size));
    CHECK_EQ(size.width, 1920);
    CHECK_EQ(size.height, 1080);

    // x264, High profile: 1280x720, and 1920x1080 cropped from 1088 lines.
    const std::vector<uint8_t> h264_720 = {0x67, 0x64, 0x00, 0x1f, 0xac, 0xd9, 0x40, 0x50, 0x05, 0xbb, 0x01, 0x10,
                                           0x00, 0x00, 0x03, 0x00, 0x10, 0x00, 0x00, 0x03, 0x03, 0xc0, 0xf1, 0x83,
                                           0x19, 0x60};
    REQUIRE(readSpsPictureSize(h264_720.data(), h264_720.size(), false, size));
    CHECK_EQ(size.width, 1280);
    CHECK_EQ(size.height, 720);
    const std::vector<uint8_t> h264_1080 = {0x67, 0x64, 0x00, 0x28, 0xac, 0xd9, 0x40, 0x78, 0x02, 0x27, 0xe5, 0xc0,
                                            0x44, 0x00, 0x00, 0x03, 0x00, 0x04, 0x00, 0x00, 0x03, 0x00, 0xf0, 0x3c,
                                            0x60, 0xc6, 0x58};
    REQUIRE(readSpsPictureSize(h264_1080.data(), h264_1080.size(), false, size));
    CHECK_EQ(size.width, 1920);
    CHECK_EQ(size.height, 1080);

    // Cut before the size, or empty: refused, and no read past the end.
    for (size_t length = 0; length < 18; length++)
    {
        CHECK(!readSpsPictureSize(kSps.data(), length, true, size));
    }
    for (size_t length = 0; length < 8; length++)
    {
        CHECK(!readSpsPictureSize(h264_720.data(), length, false, size));
    }
}

// The camera writes its pictures per second into the stream.
TEST(OpenIpcMp4, ReadsTheFrameRateFromTheSps)
{
    const std::vector<std::pair<double, std::vector<uint8_t>>> h265 = {
        // Walksnail Avatar.
        {60.0, {0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00,
                0x96, 0xa0, 0x03, 0xc0, 0x80, 0x10, 0xe5, 0x96, 0xb9, 0x24, 0xc9, 0xae, 0x59, 0xcd, 0x40, 0x40, 0x40, 0x41,
                0x00, 0x00, 0x03, 0x00, 0x0a, 0x00, 0x00, 0x03, 0x02, 0x58, 0x08}},
        // An OpenIPC camera.
        {60.0, {0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00,
                0x96, 0xa0, 0x03, 0xc0, 0x80, 0x10, 0xe5, 0x8d, 0xae, 0x49, 0x32, 0x6b, 0x96, 0x70, 0x08, 0x00, 0x00, 0x1f,
                0x48, 0x00, 0x07, 0x54, 0xe0, 0x40}},
        // The same at 1280x720.
        {120.0, {0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00,
                 0x96, 0xa0, 0x02, 0x80, 0x80, 0x2d, 0x16, 0x36, 0xb9, 0x24, 0xc9, 0xae, 0x59, 0xc0, 0x20, 0x00, 0x00, 0x7d,
                 0x20, 0x00, 0x3a, 0xa7, 0x01}},
        // x265 with sub-layers and 4:4:4.
        {30.0 / 1.001, {0x42, 0x01, 0x04, 0x04, 0x08, 0x00, 0x00, 0x03, 0x00, 0x9e, 0x08, 0x00, 0x00, 0x03, 0x00, 0x00, 0x5d, 0x00,
                        0x00, 0x90, 0x00, 0x50, 0x10, 0x05, 0xa2, 0xcb, 0x2b, 0x29, 0x59, 0x4a, 0xcb, 0x24, 0x99, 0x5e, 0x02, 0xdc,
                        0x08, 0x08, 0x00, 0x10, 0x00, 0x00, 0x3e, 0x90, 0x00, 0x07, 0x53, 0x00, 0x80}},
        // x265 with scaling lists.
        {50.0, {0x42, 0x01, 0x01, 0x04, 0x08, 0x00, 0x00, 0x03, 0x00, 0x9e, 0x08, 0x00, 0x00, 0x03, 0x00, 0x00, 0x78, 0x90,
                0x00, 0x50, 0x10, 0x05, 0xa2, 0xcb, 0x33, 0x34, 0x92, 0x72, 0xbc, 0x05, 0xb8, 0x10, 0x10, 0x00, 0x20, 0x00,
                0x00, 0x03, 0x00, 0x20, 0x00, 0x00, 0x06, 0x41}},
    };
    for (const auto& [fps, sps] : h265)
    {
        CHECK_NEAR(readSpsFrameRate(sps.data(), sps.size(), true), fps, 0.001);
        // Cut anywhere: nothing is told, and no read past the end.
        for (size_t length = 0; length + 5 < sps.size(); length++)
        {
            const std::vector<uint8_t> cut(sps.begin(), sps.begin() + static_cast<std::ptrdiff_t>(length));
            CHECK_EQ(readSpsFrameRate(cut.data(), cut.size(), true), 0.0);
        }
    }

    // x264 at 30, and one without VUI parameters.
    const std::vector<uint8_t> h264 = {0x67, 0x64, 0x00, 0x1f, 0xac, 0xd9, 0x40, 0x50, 0x05, 0xbb, 0x01, 0x10,
                                       0x00, 0x00, 0x03, 0x00, 0x10, 0x00, 0x00, 0x03, 0x03, 0xc0, 0xf1, 0x83,
                                       0x19, 0x60};
    CHECK_NEAR(readSpsFrameRate(h264.data(), h264.size(), false), 30.0, 0.001);
    const std::vector<uint8_t> silent = {0x67, 0x42, 0x00, 0x1e, 0xf4, 0x06, 0x00, 0x93, 0x20};
    CHECK_EQ(readSpsFrameRate(silent.data(), silent.size(), false), 0.0);
}

// What the hardware decoder of the Raspberry Pi 4 has to be told about a stream.
TEST(OpenIpcMp4, ReadsAndChangesTheReorderingInTheSps)
{
    // x264: 2 reordered pictures, 4 stored ones and limited range. 720p of it is above.
    const std::vector<uint8_t> tells = {0x67, 0x64, 0x00, 0x1f, 0xac, 0xd9, 0x40, 0x50, 0x05, 0xbb, 0x01, 0x10,
                                        0x00, 0x00, 0x03, 0x00, 0x10, 0x00, 0x00, 0x03, 0x03, 0xc0, 0xf1, 0x83,
                                        0x19, 0x60};
    H264StreamInfo info;
    REQUIRE(readH264StreamInfo(tells.data(), tells.size(), info));
    CHECK_EQ(info.size.width, 1280);
    CHECK_EQ(info.size.height, 720);
    CHECK(info.simple);
    CHECK_EQ(info.matrix, 2);
    REQUIRE(info.reordered.has_value());
    CHECK_EQ(*info.reordered, 2);
    CHECK_EQ(info.reference_pictures, 4);
    CHECK(withoutReordering(tells.data(), tells.size()) == tells);

    // 768x576 without VUI parameters, and with the pixel shape as the only one.
    const std::vector<uint8_t> silent = {0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0x00, 0x1e, 0xf4, 0x06, 0x00, 0x93, 0x20};
    for (const std::vector<uint8_t>& sps : {silent, withWidePixels(silent.data(), silent.size())})
    {
        H264StreamInfo before;
        REQUIRE(readH264StreamInfo(sps.data(), sps.size(), before));
        CHECK(!before.reordered.has_value());
        const std::vector<uint8_t> changed = withoutReordering(sps.data(), sps.size());
        CHECK(changed.size() > sps.size());
        CHECK(std::equal(silent.begin(), silent.begin() + 8, changed.begin()));
        H264StreamInfo after;
        REQUIRE(readH264StreamInfo(changed.data(), changed.size(), after));
        REQUIRE(after.reordered.has_value());
        CHECK_EQ(*after.reordered, 0);
        CHECK_EQ(after.reference_pictures, before.reference_pictures);
        CHECK_EQ(after.size.width, 768);
        CHECK_EQ(after.size.height, 576);
        CHECK_EQ(after.size.pixel_width, before.size.pixel_width);
        CHECK_EQ(after.simple, before.simple);
        CHECK(withoutReordering(changed.data(), changed.size()) == changed);
    }

    // Cut anywhere: no read past the end, and never changed.
    for (size_t length = 0; length < 13; length++)
    {
        const std::vector<uint8_t> cut(silent.begin(), silent.begin() + static_cast<std::ptrdiff_t>(length));
        CHECK(!readH264StreamInfo(cut.data(), cut.size(), info) || length == 12);
    }
    CHECK(withoutReordering(silent.data(), 8) == std::vector<uint8_t>(silent.begin(), silent.begin() + 8));

    // first_mb_in_slice 0 and slice_type: 5 (P), 6 (B), 1 (B), 7 (I).
    const auto isB = [](std::vector<uint8_t> slice) { return isH264BSlice(slice.data(), slice.size()); };
    CHECK(!isB({0, 0, 1, 0x41, 0x9a, 0x24, 0x6c}));
    CHECK(isB({0, 0, 1, 0x01, 0x9e, 0x41, 0x78}));
    CHECK(isB({0, 0, 0, 1, 0x01, 0xa8, 0x41, 0x78}));
    CHECK(!isB({0, 0, 1, 0x65, 0x88, 0x84, 0x00}));
    CHECK(!isB({0, 0, 1, 0x67, 0x9e, 0x41, 0x78}));
    CHECK(!isB({0, 0, 1, 0x01}));
}

// A recording of the Analog mode tells the players that its pixels are 4:3. The other parameters stay.
TEST(OpenIpcMp4, WritesThePixelShapeIntoTheSps)
{
    // 1280x720 with other VUI parameters and emulation prevention bytes, and 768x576 without VUI parameters.
    const std::vector<uint8_t> with_vui = {0x67, 0x64, 0x00, 0x1f, 0xac, 0xd9, 0x40, 0x50, 0x05, 0xbb, 0x01, 0x10,
                                           0x00, 0x00, 0x03, 0x00, 0x10, 0x00, 0x00, 0x03, 0x03, 0xc0, 0xf1, 0x83,
                                           0x19, 0x60};
    const std::vector<uint8_t> without_vui = {0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0x00, 0x1e, 0xf4, 0x06, 0x00, 0x93, 0x20};
    for (const auto& [sps, width, height] : {std::tuple{with_vui, 1280, 720}, std::tuple{without_vui, 768, 576}})
    {
        SpsPictureSize size;
        REQUIRE(readSpsPictureSize(sps.data(), sps.size(), false, size));
        CHECK_EQ(size.pixel_width, size.pixel_height);
        CHECK(!size.isSqueezed());
        const std::vector<uint8_t> wide = withWidePixels(sps.data(), sps.size());
        REQUIRE(readSpsPictureSize(wide.data(), wide.size(), false, size));
        CHECK_EQ(size.width, width);
        CHECK_EQ(size.height, height);
        CHECK_EQ(size.pixel_width, 4);
        CHECK_EQ(size.pixel_height, 3);
        CHECK_EQ(size.isSqueezed(), width == 768);
        CHECK(wide.back() != 0);
        // A second time changes nothing.
        CHECK(withWidePixels(wide.data(), wide.size()) == wide);
        // No start code within the NAL unit.
        for (size_t i = 4; i + 2 < wide.size(); i++)
        {
            CHECK(!(wide[i] == 0 && wide[i + 1] == 0 && wide[i + 2] < 3));
        }
    }
    // The timing of the picture is behind the pixel shape. It moves by no bit, as this SPS has a shape already.
    const std::vector<uint8_t> wide = withWidePixels(with_vui.data(), with_vui.size());
    CHECK_EQ(wide.size(), with_vui.size());
    CHECK(std::equal(wide.end() - 8, wide.end(), with_vui.end() - 8));

    SpsPictureSize largest;
    largest.width = 12288;
    largest.height = 16384;
    largest.pixel_width = 65535;
    CHECK(largest.isSqueezed());

    for (size_t length = 0; length < 12; length++)
    {
        CHECK(withWidePixels(without_vui.data(), length).empty());
    }
}

TEST(OpenIpcMp4, AResolutionChangeContinuesInANewFile)
{
    TempFile first;
    TempFile second;
    REQUIRE(first.fd >= 0 && second.fd >= 0);
    const std::vector<uint8_t> sps_720 = h265Sps(1280, 720);
    AccessUnitAssembler assembler;
    OpenIpcMp4Recorder recorder;
    REQUIRE(recorder.start(first.dupForRecorder(), first.path));
    // Repeated parameter sets at every keyframe are not a change.
    for (int i = 0; i < 6; i++)
    {
        recorder.writeAccessUnit(picture(assembler, i % 3 == 0, static_cast<uint8_t>(0x10 + i), i * 1500), assembler, 1920, 1080);
    }
    CHECK(!recorder.needsNextFile());

    // The camera restarts at 1280x720; the decoder still reports the old size.
    recorder.writeAccessUnit(picture(assembler, true, 0x20, 900000, sps_720), assembler, 1920, 1080);
    CHECK(recorder.needsNextFile());
    CHECK(recorder.isRecording());
    CHECK_EQ(recorder.samplesWritten(), 6u);
    // The first file is already complete.
    CHECK_EQ(samplesOf(first).size(), 6u);
    recorder.writeAccessUnit(picture(assembler, false, 0x21, 901500), assembler, 1920, 1080);

    REQUIRE(recorder.continueInto(second.dupForRecorder(), second.path));
    CHECK(!recorder.needsNextFile());
    recorder.writeAccessUnit(picture(assembler, false, 0x22, 903000), assembler, 1280, 720);
    recorder.writeAccessUnit(picture(assembler, true, 0x23, 904500, sps_720), assembler, 1280, 720);
    CHECK(!recorder.needsNextFile());
    recorder.stop();
    CHECK(!recorder.isRecording());

    // Nothing is missing, and each header has the size of its own pictures.
    const std::vector<std::vector<uint8_t>> old_samples = samplesOf(first);
    REQUIRE(old_samples.size() == 6);
    CHECK(old_samples.back() == annexB(slice(1, 0x15, 200 + 0x15)));
    const std::vector<std::vector<uint8_t>> new_samples = samplesOf(second);
    REQUIRE(new_samples.size() == 4);
    for (int i = 0; i < 4; i++)
    {
        const uint8_t fill = static_cast<uint8_t>(0x20 + i);
        CHECK(new_samples[static_cast<size_t>(i)] == annexB(slice(i == 0 || i == 3 ? 19 : 1, fill, 200 + fill)));
    }
    CHECK_EQ(trackSize(first).width, 1920);
    CHECK_EQ(trackSize(first).height, 1080);
    CHECK_EQ(trackSize(second).width, 1280);
    CHECK_EQ(trackSize(second).height, 720);
    // The pause of the camera's restart is in neither file.
    const std::vector<uint8_t> header = second.head(4096);
    CHECK_EQ(OpenIpcMp4Recorder::headerDurationUs(header.data(), header.size()), 6000 * 1000 / 90000 * 1000);
}

TEST(OpenIpcMp4, HeldPicturesStartOverWhenTheResolutionChangesAgain)
{
    TempFile first;
    TempFile second;
    REQUIRE(first.fd >= 0 && second.fd >= 0);
    AccessUnitAssembler assembler;
    OpenIpcMp4Recorder recorder;
    REQUIRE(recorder.start(first.dupForRecorder(), first.path));
    recorder.writeAccessUnit(picture(assembler, true, 0x10), assembler, 1920, 1080);
    recorder.writeAccessUnit(picture(assembler, true, 0x20, -1, h265Sps(1280, 720)), assembler, 1920, 1080);
    recorder.writeAccessUnit(picture(assembler, true, 0x30, -1, h265Sps(960, 540)), assembler, 1920, 1080);
    recorder.writeAccessUnit(picture(assembler, false, 0x31), assembler, 1920, 1080);
    REQUIRE(recorder.continueInto(second.dupForRecorder(), second.path));
    recorder.stop();
    CHECK_EQ(samplesOf(first).size(), 1u);
    CHECK_EQ(samplesOf(second).size(), 2u);
    CHECK_EQ(trackSize(second).width, 960);
    CHECK_EQ(trackSize(second).height, 540);
}

TEST(OpenIpcMp4, HeldPicturesAreLimited)
{
    TempFile first;
    TempFile second;
    REQUIRE(first.fd >= 0 && second.fd >= 0);
    AccessUnitAssembler assembler;
    OpenIpcMp4Recorder recorder;
    REQUIRE(recorder.start(first.dupForRecorder(), first.path));
    recorder.writeAccessUnit(picture(assembler, true, 0x10), assembler, 1920, 1080);
    const AccessUnit changed = picture(assembler, true, 0x20, -1, h265Sps(1280, 720));
    AccessUnit large = changed;
    large.keyframe = false;
    large.data.resize(1024 * 1024, 0x55);
    recorder.writeAccessUnit(changed, assembler, 1920, 1080);
    // The file does not come: past the limit everything held is dropped, and pictures
    // that cannot be decoded without it are not kept.
    for (int i = 0; i < 12; i++)
    {
        recorder.writeAccessUnit(large, assembler, 1920, 1080);
    }
    recorder.writeAccessUnit(changed, assembler, 1920, 1080);
    REQUIRE(recorder.continueInto(second.dupForRecorder(), second.path));
    recorder.stop();
    CHECK_EQ(samplesOf(second).size(), 1u);
}

TEST(OpenIpcMp4, StoppingWhileWaitingForTheNextFileEndsTheRecording)
{
    TempFile first;
    TempFile second;
    REQUIRE(first.fd >= 0 && second.fd >= 0);
    AccessUnitAssembler assembler;
    OpenIpcMp4Recorder recorder;
    REQUIRE(recorder.start(first.dupForRecorder(), first.path));
    recorder.writeAccessUnit(picture(assembler, true, 0x10), assembler, 1920, 1080);
    recorder.writeAccessUnit(picture(assembler, true, 0x20, -1, h265Sps(1280, 720)), assembler, 1920, 1080);
    REQUIRE(recorder.needsNextFile());
    recorder.stop();
    CHECK(!recorder.isRecording());
    CHECK(!recorder.needsNextFile());
    CHECK(!recorder.continueInto(second.dupForRecorder(), second.path));
    CHECK(!recorder.isRecording());
    CHECK_EQ(second.size(), 0u);
    CHECK_EQ(samplesOf(first).size(), 1u);
}

namespace
{

//===================================================================================
//===================================================================================
// A keyframe of an H.264 camera.
AccessUnit h264Keyframe(AccessUnitAssembler& assembler)
{
    AccessUnit result;
    assembler.on_access_unit = [&result](AccessUnit&& unit)
    {
        result = std::move(unit);
    };
    for (const std::vector<uint8_t>& nal : {std::vector<uint8_t>{0x67, 0x64, 0x00, 0x1f, 0xac, 0xd9, 0x40, 0x50, 0x05, 0xbb, 0x01, 0x10},
                                            std::vector<uint8_t>{0x68, 0xee, 0x3c, 0x80},
                                            std::vector<uint8_t>{0x65, 0x88, 0x84, 0x55}})
    {
        const std::vector<uint8_t> data = annexB(nal);
        assembler.pushNalu(data.data(), data.size(), false);
    }
    assembler.endAccessUnit();
    return result;
}

//===================================================================================
//===================================================================================
// While it exists, files cannot grow past the given size: like a storage that is full.
class FileSizeLimit
{
public:
    explicit FileSizeLimit(uint64_t bytes)
    {
        m_old_handler = signal(SIGXFSZ, SIG_IGN);
        getrlimit(RLIMIT_FSIZE, &m_old_limit);
        rlimit limit = m_old_limit;
        limit.rlim_cur = bytes;
        setrlimit(RLIMIT_FSIZE, &limit);
    }

    ~FileSizeLimit()
    {
        setrlimit(RLIMIT_FSIZE, &m_old_limit);
        signal(SIGXFSZ, m_old_handler);
    }

private:
    rlimit m_old_limit = {};
    sighandler_t m_old_handler = SIG_DFL;
};

}

TEST(OpenIpcMp4, AFailedLastPictureEndsTheRecordingInsteadOfANewFile)
{
    TempFile file;
    REQUIRE(file.fd >= 0);
    AccessUnitAssembler assembler;
    OpenIpcMp4Recorder recorder;
    REQUIRE(recorder.start(file.dupForRecorder(), file.path));
    recorder.writeAccessUnit(picture(assembler, true, 0x10), assembler, 1920, 1080);
    recorder.writeAccessUnit(picture(assembler, false, 0x11), assembler, 1920, 1080);
    {
        const FileSizeLimit full(file.size());
        recorder.writeAccessUnit(picture(assembler, true, 0x20, -1, h265Sps(1280, 720)), assembler, 1920, 1080);
    }
    CHECK(!recorder.needsNextFile());
    CHECK(!recorder.isRecording());
    CHECK_EQ(samplesOf(file).size(), 1u);
}

// The muxer has a fixed room for the VPS and wrote a longer one past its end, which the address sanitizer sees.
TEST(OpenIpcMp4, AVpsThatIsTooLongEndsTheRecording)
{
    for (const size_t size : {size_t{100}, size_t{101}, size_t{1024}, size_t{70000}})
    {
        TempFile file;
        REQUIRE(file.fd >= 0);
        AccessUnitAssembler assembler;
        const AccessUnit unit = picture(assembler, true, 0x10);
        OpenIpcMp4Recorder::ParameterSets parameters = OpenIpcMp4Recorder::ParameterSets::of(assembler);
        parameters.vps.resize(4 + size, 0x55);
        OpenIpcMp4Recorder recorder;
        REQUIRE(recorder.start(file.dupForRecorder(), file.path));
        recorder.writeAccessUnit(unit, parameters, 1920, 1080);
        CHECK_EQ(recorder.isRecording(), size == 100);
        recorder.writeAccessUnit(unit, parameters, 1920, 1080);
        CHECK(recorder.stop());
        CHECK_EQ(samplesOf(file).size(), size_t{size == 100 ? 2u : 0u});
    }
}

TEST(OpenIpcMp4, StoppingTellsWhetherTheFileIsComplete)
{
    TempFile good;
    TempFile bad;
    REQUIRE(good.fd >= 0 && bad.fd >= 0);
    AccessUnitAssembler assembler;
    OpenIpcMp4Recorder recorder;
    REQUIRE(recorder.start(good.dupForRecorder(), good.path));
    recorder.writeAccessUnit(picture(assembler, true, 0x10), assembler, 1920, 1080);
    CHECK(recorder.stop());
    // Nothing open: nothing is missing.
    CHECK(recorder.stop());

    REQUIRE(recorder.start(bad.dupForRecorder(), bad.path));
    recorder.writeAccessUnit(picture(assembler, true, 0x10), assembler, 1920, 1080);
    recorder.writeAccessUnit(picture(assembler, false, 0x11), assembler, 1920, 1080);
    const FileSizeLimit full(bad.size());
    CHECK(!recorder.stop());
    CHECK(!recorder.isRecording());
}

TEST(OpenIpcMp4, ACodecChangeEndsTheRecordingBetweenTwoFilesToo)
{
    // While the next file is awaited.
    {
        TempFile first;
        REQUIRE(first.fd >= 0);
        AccessUnitAssembler assembler;
        OpenIpcMp4Recorder recorder;
        REQUIRE(recorder.start(first.dupForRecorder(), first.path));
        recorder.writeAccessUnit(picture(assembler, true, 0x10), assembler, 1920, 1080);
        recorder.writeAccessUnit(picture(assembler, true, 0x20, -1, h265Sps(1280, 720)), assembler, 1920, 1080);
        REQUIRE(recorder.needsNextFile());
        recorder.writeAccessUnit(h264Keyframe(assembler), assembler, 1920, 1080);
        CHECK(!recorder.needsNextFile());
        CHECK(!recorder.isRecording());
        CHECK_EQ(samplesOf(first).size(), 1u);
    }
    // In a next file that has no picture yet.
    TempFile first;
    TempFile second;
    TempFile third;
    REQUIRE(first.fd >= 0 && second.fd >= 0 && third.fd >= 0);
    AccessUnitAssembler assembler;
    OpenIpcMp4Recorder recorder;
    REQUIRE(recorder.start(first.dupForRecorder(), first.path));
    recorder.writeAccessUnit(picture(assembler, true, 0x10), assembler, 1920, 1080);
    // The new keyframe is lost: its parameters arrive, and a picture that needs it.
    picture(assembler, true, 0x20, -1, h265Sps(1280, 720));
    recorder.writeAccessUnit(picture(assembler, false, 0x21), assembler, 1920, 1080);
    REQUIRE(recorder.needsNextFile());
    REQUIRE(recorder.continueInto(second.dupForRecorder(), second.path));
    CHECK(recorder.isRecording());
    recorder.writeAccessUnit(h264Keyframe(assembler), assembler, 1920, 1080);
    CHECK(!recorder.isRecording());
    // A new recording takes the codec it gets.
    REQUIRE(recorder.start(third.dupForRecorder(), third.path));
    recorder.writeAccessUnit(h264Keyframe(assembler), assembler, 1280, 720);
    CHECK(recorder.stop());
    CHECK_EQ(recorder.samplesWritten(), 1u);
}

//===================================================================================
//===================================================================================
// The parameter sets of a Walksnail Avatar VTX.
const std::vector<uint8_t> kAvatarSps = {0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00,
    0x03, 0x00, 0x96, 0xa0, 0x03, 0xc0, 0x80, 0x10, 0xe5, 0x96, 0xb9, 0x24, 0xc9, 0xae, 0x59, 0xcd,
    0x40, 0x40, 0x40, 0x41, 0x00, 0x00, 0x03, 0x00, 0x0a, 0x00, 0x00, 0x03, 0x02, 0x58, 0x08};
const std::vector<uint8_t> kAvatarPps = {0x44, 0x01, 0xe0, 0x7e, 0xb0, 0x26, 0x40};

//===================================================================================
//===================================================================================
// The start of the slices of a Walksnail Avatar VTX: a keyframe and two pictures after it, 1st, 2nd, 9th and 17th slice.
TEST(OpenIpcMp4, LeavesOutSlicesWithoutTheirPicture)
{
    const std::vector<uint8_t> message = {0x4e, 0x01, 0x05, 0x19};
    using Picture = std::vector<std::vector<uint8_t>>;
    const Picture key = {
        {0x26, 0x01, 0xaf, 0x0e, 0x60, 0xfd, 0x96, 0x68},
        {0x26, 0x01, 0x20, 0xf3, 0xc3, 0x98, 0xfd, 0x96},
        {0x26, 0x01, 0x27, 0x83, 0xc3, 0x98, 0xfd, 0x51},
        {0x26, 0x01, 0x2f, 0x03, 0xc3, 0x98, 0xfb, 0x63}};
    const Picture second = {
        {0x02, 0x01, 0xd0, 0x0d, 0xc4, 0x0e, 0x60, 0xfe},
        {0x02, 0x01, 0x41, 0xe4, 0x03, 0x71, 0x03, 0x98},
        {0x02, 0x01, 0x4f, 0x04, 0x03, 0x71, 0x03, 0x98},
        {0x02, 0x01, 0x5e, 0x04, 0x03, 0x71, 0x03, 0x98}};
    const Picture third = {
        {0x02, 0x01, 0xd0, 0x15, 0xc4, 0x0a, 0x60, 0xfe},
        {0x02, 0x01, 0x41, 0xe4, 0x05, 0x71, 0x02, 0x98},
        {0x02, 0x01, 0x4f, 0x04, 0x05, 0x71, 0x02, 0x98},
        {0x02, 0x01, 0x5e, 0x04, 0x05, 0x71, 0x02, 0x98}};
    H265PictureRepair repair;
    const auto keeps = [&repair](const std::vector<uint8_t>& nal)
    {
        std::vector<std::vector<uint8_t>> out;
        repair.push(nal.data(), nal.size(), [&out](const uint8_t* data, size_t size) { out.emplace_back(data, data + size); });
        CHECK(out.empty() || (out.size() == 1 && out[0] == nal));
        return !out.empty();
    };

    // Without the parameter sets nothing is known.
    CHECK(keeps(second[1]));
    CHECK(keeps(kAvatarSps));
    CHECK(keeps(kAvatarPps));
    // The stream starts in the middle of a picture.
    CHECK(!keeps(second[2]));
    for (const Picture& picture : {key, second, third})
    {
        for (const std::vector<uint8_t>& slice : picture)
        {
            CHECK(keeps(slice));
        }
        CHECK(keeps(message));
    }
    // Slices are missing, but not the first one.
    CHECK(keeps(second[0]));
    CHECK(keeps(second[3]));
    // The end of a picture and the start of the next one are missing.
    CHECK(keeps(key[0]));
    CHECK(keeps(key[1]));
    CHECK(!keeps(second[2]));
    CHECK(!keeps(second[3]));
    CHECK(keeps(third[0]));
    CHECK(!keeps(second[3]));
    CHECK(keeps(third[3]));
    // Too short.
    CHECK(!keeps({third[0].begin(), third[0].begin() + 2}));
    CHECK(!keeps({third[0].begin(), third[0].begin() + 3}));
}

//===================================================================================
//===================================================================================
// The start of a slice of the same VTX: 17 slices, one per row of 30 blocks. Picture 0 is the keyframe.
std::vector<uint8_t> avatarSlice(int picture, int row)
{
    const int block = row * 30;
    if (picture == 0)
    {
        // 011 for an I slice after the number of the first block, then the filters and the quantizer. Two coded bytes.
        if (row == 0)
        {
            return {0x26, 0x01, 0xaf, 0x15, 0x80, 0xa1, 0x6b};
        }
        return {0x26, 0x01, static_cast<uint8_t>(0x20 | (block >> 5)), static_cast<uint8_t>((block & 31) << 3 | 3), 0xc5, 0x60, 0xad, 0xf8};
    }
    const auto address = static_cast<uint8_t>(block >> 4);
    const auto low = static_cast<uint8_t>((block & 15) << 4);
    // The number has 8 bits, after 010 for a P slice; then 1 for the set of reference pictures of the SPS, 0 for the first
    // one, 1 for motion of the picture before.
    if (row == 0)
    {
        return {0x02, 0x01, static_cast<uint8_t>(0xd0 | (picture >> 5)), static_cast<uint8_t>((picture << 3) | 5), 0xc4, 0x11, 0x80};
    }
    return {0x02, 0x01, static_cast<uint8_t>(0x40 | address), static_cast<uint8_t>(low | 4), static_cast<uint8_t>((picture << 1) | 1), 0x71, 0x04, 0x60};
}

//===================================================================================
//===================================================================================
// Slices and pictures that a link has lost are replaced. A decoder (ffmpeg) showed the expected ones as exact copies of the
// picture before.
TEST(OpenIpcMp4, ReplacesLostSlices)
{
    using Slices = std::vector<std::vector<uint8_t>>;
    constexpr int kRows = 17;
    H265PictureRepair repair;
    Slices out;
    const H265PictureRepair::Sink sink = [&out](const uint8_t* data, size_t size) { out.emplace_back(data, data + size); };
    const auto push = [&](const std::vector<uint8_t>& nal) { repair.push(nal.data(), nal.size(), sink); };
    const auto pushPicture = [&](int picture, const std::vector<int>& lost)
    {
        for (int row = 0; row < kRows; row++)
        {
            if (std::find(lost.begin(), lost.end(), row) == lost.end())
            {
                push(avatarSlice(picture, row));
            }
        }
    };
    push(kAvatarSps);
    push(kAvatarPps);
    // Nothing tells yet that there is one slice per row.
    pushPicture(0, {5});
    pushPicture(1, {3});
    pushPicture(2, {});
    CHECK_EQ(repair.replacedSlices(), 0u);

    // In the middle, then the last one: noticed at the next picture.
    out.clear();
    pushPicture(3, {3, 16});
    pushPicture(4, {});
    CHECK_EQ(repair.replacedSlices(), 2u);
    REQUIRE(out.size() == 2 * kRows);
    CHECK(out[2] == avatarSlice(3, 2));
    CHECK(out[3] == (std::vector<uint8_t>{0x02, 0x01, 0x45, 0xa4, 0x07, 0x41, 0x38, 0xc1, 0x80, 0x00, 0xc9, 0x80}));
    CHECK(out[4] == avatarSlice(3, 4));
    // Lower than the others.
    CHECK(out[16] == (std::vector<uint8_t>{0x02, 0x01, 0x5e, 0x04, 0x07, 0x41, 0x38, 0xc1, 0x80, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x4a, 0xc0}));
    CHECK(out[17] == avatarSlice(4, 0));

    // The first ones. A message after the picture comes after what is missing at its end.
    out.clear();
    pushPicture(5, {0, 1, 15, 16});
    const std::vector<uint8_t> message = {0x50, 0x01, 0x05, 0x11};
    push(message);
    REQUIRE(out.size() == kRows + 1);
    CHECK(out[0] == (std::vector<uint8_t>{0x02, 0x01, 0xd0, 0x2d, 0x04, 0xe0, 0xc1, 0x80, 0x00, 0xc9, 0x80}));
    CHECK(out[2] == avatarSlice(5, 2));
    CHECK(out[17] == message);

    // A whole picture.
    out.clear();
    pushPicture(7, {});
    REQUIRE(out.size() == 2 * kRows);
    CHECK(out[17] == avatarSlice(7, 0));
    // The one after the keyframe, which stays as it is.
    out.clear();
    pushPicture(0, {});
    pushPicture(2, {});
    REQUIRE(out.size() == 3 * kRows);
    CHECK(out[0] == avatarSlice(0, 0));
    CHECK(out[16] == avatarSlice(0, 16));
    CHECK(out[34] == avatarSlice(2, 0));

    // A damaged keyframe becomes picture 3, and the ones after it go on from there.
    out.clear();
    pushPicture(0, {4});
    pushPicture(1, {});
    REQUIRE(out.size() == 2 * kRows);
    CHECK(out[0] == (std::vector<uint8_t>{0x02, 0x01, 0xd8, 0x1c, 0xc5, 0x60, 0xa1, 0x6b}));
    CHECK(out[4] == (std::vector<uint8_t>{0x02, 0x01, 0x47, 0x84, 0x07, 0x01, 0x38, 0xc1, 0x80, 0x00, 0xc9, 0x80}));
    CHECK(out[17] == avatarSlice(4, 0));
    CHECK(out[33] == avatarSlice(4, 16));
    // A missing one becomes a copy, and so does the next picture.
    out.clear();
    pushPicture(2, {});
    REQUIRE(out.size() == kRows);
    CHECK(out[0] == avatarSlice(5, 0));
    out.clear();
    pushPicture(1, {});
    REQUIRE(out.size() == 2 * kRows);
    CHECK(out[17] == avatarSlice(7, 0));
    // The next good one ends that.
    out.clear();
    pushPicture(0, {});
    pushPicture(1, {});
    REQUIRE(out.size() == 2 * kRows);
    CHECK(out[0] == avatarSlice(0, 0));
    CHECK(out[17] == avatarSlice(1, 0));

    // Not after a longer gap: that is another part of the stream.
    out.clear();
    pushPicture(40, {});
    CHECK(out.size() == kRows);
    // A slice that comes twice.
    push(avatarSlice(40, 7));
    CHECK(out.size() == kRows);

    // Without whole pictures, for a file.
    H265PictureRepair slices_only(false);
    out.clear();
    for (const auto& nal : {kAvatarSps, kAvatarPps})
    {
        slices_only.push(nal.data(), nal.size(), sink);
    }
    for (const int picture : {0, 1, 3})
    {
        for (int row = 0; row < kRows; row++)
        {
            const std::vector<uint8_t> nal = avatarSlice(picture, row);
            slices_only.push(nal.data(), nal.size(), sink);
        }
        slices_only.endPicture(sink);
    }
    CHECK(out.size() == 2 + 3 * kRows);
}
