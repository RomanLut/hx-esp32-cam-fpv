#include "linux_openipc_mp4_playback.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include "Log.h"
#include "gs_mp4_playback.h"
#include "linux_openipc_video_decoder.h"
#include "openipc_access_unit.h"
#include "openipc_fmp4_reader.h"
#include "openipc_mp4_recorder.h"
#include "openipc_playback_gate.h"
#include "openipc_sps.h"

namespace gs::openipc
{

namespace
{

//===================================================================================
//===================================================================================
// Closes the file on every way out.
struct OpenFile
{
    int fd = -1;

    ~OpenFile()
    {
        if (fd >= 0)
        {
            ::close(fd);
        }
    }
};

//===================================================================================
//===================================================================================
// Player for the recorder's MP4 files. The pictures take the way of the live ones: the same decoder, the same
// layers of the display. The live decoder is detached meanwhile (OpenIpcSession::setLiveVideoSuspended()).
class LinuxMp4Playback final : public IMp4PlaybackBackend
{
public:
    std::string playMp4(const std::string& path, const Mp4PlaybackControl& control) override;
};

//===================================================================================
//===================================================================================
// Plays one file; returns at its end or when it is stopped.
std::string LinuxMp4Playback::playMp4(const std::string& path, const Mp4PlaybackControl& control)
{
    OpenFile file;
    file.fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    struct stat info = {};
    if (file.fd < 0 || fstat(file.fd, &info) != 0)
    {
        return "open_failed";
    }
    const auto read = [&file](uint64_t offset, uint8_t* buffer, size_t size)
    {
        return static_cast<long>(pread(file.fd, buffer, size, static_cast<off_t>(offset)));
    };
    FragmentedMp4Reader reader(read, static_cast<uint64_t>(info.st_size));
    if (!reader.open())
    {
        return "bad_file";
    }
    if (!reader.isFragmented())
    {
        // Not from this recorder, for example a file from the SD card of the camera.
        return "mp4_not_from_gs";
    }
    std::vector<uint8_t> header(4096);
    const long got = read(0, header.data(), header.size());
    const int64_t duration_us = got > 0 ? OpenIpcMp4Recorder::headerDurationUs(header.data(), static_cast<size_t>(got)) : 0;
    const uint32_t total_ms = duration_us > 0 ? static_cast<uint32_t>(duration_us / 1000) : 0;

    PlaybackGate gate(control, total_ms);
    OpenIpcVideoDecoder decoder;
    decoder.attach();
    AccessUnitAssembler assembler;
    uint64_t submitted = 0;
    assembler.on_access_unit = [&decoder, &assembler, &submitted](AccessUnit&& unit)
    {
        if (unit.has_vcl)
        {
            decoder.submitAccessUnit(unit, assembler);
            submitted++;
        }
    };
    assembler.pushAnnexB(reader.parameterSets().data(), reader.parameterSets().size(), reader.isH265());
    SpsPictureSize picture;
    decoder.setSqueezed(readSpsPictureSize(assembler.sps().data(), assembler.sps().size(), reader.isH265(), picture) && picture.isSqueezed());
    LOGI("MP4 playback started: {} ({} ms, {})", path, total_ms, reader.isH265() ? "H.265" : "H.264");

    // A picture is decoded when its time has come, so the one on the screen in a pause is the last one given
    // to the decoder. The camera's streams have no pictures that wait for later ones.
    FragmentedMp4Reader::Sample sample;
    while (!control.stop->load() && reader.next(sample) && gate.wait(sample.pts_us))
    {
        assembler.pushAnnexB(sample.data.data(), sample.data.size(), reader.isH265());
        assembler.endAccessUnit();
    }

    // The Rockchip decoder works on: the last picture is still on its way.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
    while (!control.stop->load() && decoder.stats().decoded_frames < submitted && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const uint64_t decoded = decoder.stats().decoded_frames;
    const bool stopped = control.stop->load();
    decoder.detach();
    LOGI("MP4 playback {}: {} ({} pictures, {} decoded)", stopped ? "stopped" : "finished", path, submitted, decoded);
    if (!stopped && decoded == 0)
    {
        return submitted == 0 ? "no_samples" : "no_picture_decoded";
    }
    return {};
}

}

}

//===================================================================================
//===================================================================================
// The only instance: it keeps nothing between two files.
IMp4PlaybackBackend& getLinuxMp4Playback()
{
    static gs::openipc::LinuxMp4Playback s_playback;
    return s_playback;
}
