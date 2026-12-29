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
    bool canSeek() const override { return true; }
    std::string playMp4(const std::string& path, const Mp4PlaybackControl& control) override;
};

//===================================================================================
//===================================================================================
// Play and seek in a GS recording, keeping the final picture available for a backward jump.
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
    const int64_t header_us = got > 0 ? OpenIpcMp4Recorder::headerDurationUs(header.data(), static_cast<size_t>(got)) : 0;
    const int64_t duration_us = header_us > 0 ? header_us : reader.scanDurationUs(*control.stop);
    const uint32_t total_ms = duration_us > 0 ? static_cast<uint32_t>(duration_us / 1000) : 0;

    PlaybackGate gate(control, total_ms);
    OpenIpcVideoDecoder decoder;
    decoder.attach();
    AccessUnitAssembler assembler;
    bool preroll = false;
    assembler.on_access_unit = [&decoder, &assembler, &preroll](AccessUnit&& unit)
    {
        if (unit.has_vcl)
        {
            decoder.setPreroll(preroll);
            decoder.submitAccessUnit(unit, assembler);
        }
    };
    assembler.pushAnnexB(reader.parameterSets().data(), reader.parameterSets().size(), reader.isH265());
    SpsPictureSize picture;
    decoder.setSqueezed(readSpsPictureSize(assembler.sps().data(), assembler.sps().size(), reader.isH265(), picture) && picture.isSqueezed());
    LOGI("MP4 playback started: {} ({} ms, {})", path, total_ms, reader.isH265() ? "H.265" : "H.264");

    FragmentedMp4Reader::Sample sample;
    if (!reader.next(sample))
    {
        return "no_samples";
    }
    const int64_t first_us = sample.pts_us;
    int64_t current_us = first_us;
    const auto submit = [&](bool reference)
    {
        preroll = reference;
        assembler.pushAnnexB(sample.data.data(), sample.data.size(), reader.isH265());
        assembler.endAccessUnit();
    };
    while (!control.stop->load())
    {
        const int delta_ms = control.seek_ms->exchange(0);
        if (delta_ms != 0)
        {
            int64_t target_us = std::max(first_us, current_us + int64_t{delta_ms} * 1000);
            if (!reader.seek(target_us))
            {
                return "missing_keyframe";
            }
            // Drop old queued pictures and start a fresh reference chain at the indexed IDR.
            decoder.detach();
            decoder.attach();
            assembler.reset();
            assembler.pushAnnexB(reader.parameterSets().data(), reader.parameterSets().size(), reader.isH265());
            do
            {
                if (control.stop->load())
                {
                    return {};
                }
                if (!reader.next(sample))
                {
                    return "damaged_seek_target";
                }
                if (sample.pts_us < target_us)
                {
                    submit(true);
                }
            }
            while (sample.pts_us < target_us);
            gate.jump(first_us, sample.pts_us, reader.framesRead());
        }
        else if (!gate.wait(sample.pts_us))
        {
            continue;
        }
        current_us = sample.pts_us;
        submit(false);
        if (reader.next(sample))
        {
            continue;
        }
        // The hardware can still have the final picture queued. Leave the decoder
        // attached while paused so that frame can reach the display.
        if (!decoder.stats().configured)
        {
            return "no_picture_decoded";
        }
        control.at_end(true);
        while (!control.stop->load() && control.seek_ms->load() == 0)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        control.at_end(false);
    }
    const uint64_t decoded = decoder.stats().decoded_frames;
    decoder.detach();
    LOGI("MP4 playback stopped: {} ({} pictures decoded)", path, decoded);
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
