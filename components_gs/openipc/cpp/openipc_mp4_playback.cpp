#include "openipc_mp4_playback.h"

#include <fcntl.h>
#include <media/NdkMediaExtractor.h>
#include <media/NdkMediaFormat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <optional>
#include <thread>
#include <vector>

#include "Log.h"
#include "openipc_access_unit.h"
#include "openipc_fmp4_reader.h"
#include "openipc_h265_repair.h"
#include "openipc_mp4_recorder.h"
#include "openipc_playback_gate.h"
#include "openipc_sps.h"
#include "openipc_video_decoder.h"

namespace gs::openipc
{

namespace
{

constexpr auto kWindowWait = std::chrono::seconds(3);
constexpr int64_t kInputTimeoutUs = 20000;
constexpr auto kPollSlice = std::chrono::milliseconds(10);

//===================================================================================
//===================================================================================
// Steady clock in microseconds.
int64_t nowUs()
{
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

//===================================================================================
//===================================================================================
// Closes the file and releases the extractor and track format on every return path.
struct ExtractorResources
{
    int fd = -1;
    AMediaExtractor* extractor = nullptr;
    AMediaFormat* format = nullptr;

    ~ExtractorResources()
    {
        if (format != nullptr)
        {
            AMediaFormat_delete(format);
        }
        if (extractor != nullptr)
        {
            AMediaExtractor_delete(extractor);
        }
        if (fd >= 0)
        {
            ::close(fd);
        }
    }
};

}

//===================================================================================
//===================================================================================
// Play and seek on the external video surface. Only presented pictures advance the timeline.
std::string OpenIpcMp4Playback::playMp4(const std::string& path, const Mp4PlaybackControl& control)
{
    ExtractorResources res;
    res.fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (res.fd < 0)
    {
        return "open_failed";
    }
    const off_t file_size = ::lseek(res.fd, 0, SEEK_END);
    res.extractor = AMediaExtractor_new();
    if (res.extractor == nullptr || file_size <= 0 ||
        AMediaExtractor_setDataSourceFd(res.extractor, res.fd, 0, file_size) != AMEDIA_OK)
    {
        return "bad_file";
    }

    const size_t track_count = AMediaExtractor_getTrackCount(res.extractor);
    for (size_t track = 0; track < track_count && res.format == nullptr; track++)
    {
        AMediaFormat* format = AMediaExtractor_getTrackFormat(res.extractor, track);
        const char* mime = nullptr;
        if (format != nullptr && AMediaFormat_getString(format, AMEDIAFORMAT_KEY_MIME, &mime) && mime != nullptr &&
            std::strncmp(mime, "video/", 6) == 0)
        {
            AMediaExtractor_selectTrack(res.extractor, track);
            res.format = format;
        }
        else if (format != nullptr)
        {
            AMediaFormat_delete(format);
        }
    }
    if (res.format == nullptr)
    {
        return "no_video_track";
    }
    // Android 7's extractor needs ~70 ms per one-frame fragment on SD storage.
    // The block reader handles GS recordings. Other files use the extractor's sample table.
    const int fd = res.fd;
    FragmentedMp4Reader reader([fd](uint64_t offset, uint8_t* buffer, size_t size)
    {
        return static_cast<long>(pread(fd, buffer, size, static_cast<off_t>(offset)));
    }, static_cast<uint64_t>(file_size));
    const bool use_reader = reader.open() && reader.isFragmented();
    int64_t duration_us = 0;
    AMediaFormat_getInt64(res.format, AMEDIAFORMAT_KEY_DURATION, &duration_us);
    if (duration_us <= 0)
    {
        // Fragmented MP4: the recorder writes the length into mvhd when it stops.
        std::vector<uint8_t> header(4096);
        const ssize_t got = pread(res.fd, header.data(), header.size(), 0);
        if (got > 0)
        {
            duration_us = OpenIpcMp4Recorder::headerDurationUs(header.data(), static_cast<size_t>(got));
        }
    }
    if (duration_us <= 0 && use_reader)
    {
        duration_us = reader.scanDurationUs(*control.stop);
    }
    const uint32_t total_ms = static_cast<uint32_t>(std::max<int64_t>(0, duration_us / 1000));

    // Declared before the decoder so the decoder (and its output thread, which runs the
    // gate) is gone before it.
    PlaybackGate gate(control, total_ms);
    // The codec queues several pictures ahead of the display. These positions belong to
    // the output thread until reset() joins it, including while paused or at EOF.
    int64_t first_us = -1;
    int64_t shown_us = 0;
    int64_t target_us = -1;
    uint32_t seek_frame = 0;
    OpenIpcVideoDecoder decoder;
    decoder.setRenderGate([&](int64_t pts_us, const std::atomic<bool>& output_stop)
    {
        if (first_us < 0)
        {
            first_us = pts_us;
        }
        if (target_us >= 0)
        {
            // Decode from the previous sync picture without displaying the references.
            ++seek_frame;
            if (pts_us < target_us || output_stop.load() || control.stop->load() || control.seek_ms->load())
            {
                return false;
            }
            gate.jump(first_us, pts_us, seek_frame);
            target_us = -1;
        }
        else if (gate.drop(pts_us) || !gate.wait(pts_us, &output_stop))
        {
            return false;
        }
        shown_us = pts_us;
        return true;
    });
    decoder.attach();

    const auto window_deadline = std::chrono::steady_clock::now() + kWindowWait;
    while (!decoder.hasWindow())
    {
        if (control.stop->load())
        {
            decoder.detach();
            return {};
        }
        if (std::chrono::steady_clock::now() > window_deadline)
        {
            decoder.detach();
            return "no_video_surface";
        }
        std::this_thread::sleep_for(kPollSlice);
    }
    if (use_reader)
    {
        SpsPictureSize picture;
        AccessUnitAssembler parameters;
        parameters.pushAnnexB(reader.parameterSets().data(), reader.parameterSets().size(), reader.isH265());
        decoder.setSqueezed(readSpsPictureSize(parameters.sps().data(), parameters.sps().size(), reader.isH265(), picture) &&
                            picture.isSqueezed());
    }

    if (!decoder.configureFromFormat(res.format))
    {
        decoder.detach();
        return "decoder_failed";
    }
    LOGI("MP4 playback started: {} ({} ms)", path, total_ms);

    // Recordings of a link can have gaps in their pictures, where the decoder would stop for a while. New ones have
    // none, as the pictures are completed on reception. A picture that is missing completely has no time in the file, and the decoder does without it.
    std::optional<H265PictureRepair> repair;
    std::vector<uint8_t> repaired;
    const H265PictureRepair::Sink keep_repaired = [&repaired](const uint8_t* nal, size_t size)
    {
        repaired.insert(repaired.end(), {0, 0, 0, 1});
        repaired.insert(repaired.end(), nal, nal + size);
    };
    const auto beginStream = [&]()
    {
        if (use_reader && reader.isH265())
        {
            repair.emplace(false);
            repair->pushAnnexB(reader.parameterSets().data(), reader.parameterSets().size(), keep_repaired);
        }
    };
    beginStream();

    std::vector<uint8_t> sample(AccessUnitAssembler::kMaxAccessUnitBytes);
    FragmentedMp4Reader::Sample fragment_sample;
    bool input_done = false;
    uint32_t samples = 0;
    int64_t read_us = 0;
    int64_t input_wait_us = 0;
    uint32_t rejected = 0;
    const char* error = nullptr;
    const int64_t started_us = nowUs();
    // Pictures were left out before the decoder. When all of them are wanted again (slower, or paused for single steps)
    // the decoder starts again at the shown picture: it still holds keyframes that are far ahead of it.
    bool thinned = false;
    const auto leaveOut = [&]()
    {
        if (!thinned)
        {
            LOGI("MP4 playback: too slow for all pictures at {}x, only keyframes", control.speed());
        }
        thinned = true;
    };
    const auto needsAllAgain = [&]() { return thinned && !gate.keyframesOnly() && !decoder.reachedEndOfStream(); };
    while (!control.stop->load() && error == nullptr)
    {
        if (control.seek_ms->load() != 0 || needsAllAgain())
        {
            thinned = false;
            // Discard the codec's old reference chain and join the output thread before
            // taking the request. Otherwise a paused output can publish stale progress.
            decoder.reset();
            const int delta_ms = control.seek_ms->exchange(0);
            control.at_end(false);
            first_us = std::max<int64_t>(0, first_us);
            target_us = std::max(first_us, shown_us + int64_t{delta_ms} * 1000);
            if (use_reader)
            {
                if (!reader.seek(target_us))
                {
                    error = "missing_keyframe";
                    break;
                }
                seek_frame = reader.framesRead();
            }
            else
            {
                // Camera files have a sample table. Use its sync picture and timestamp.
                if (duration_us > 0)
                {
                    target_us = std::min(target_us, duration_us - 1);
                }
                if (AMediaExtractor_seekTo(res.extractor, target_us, AMEDIAEXTRACTOR_SEEK_PREVIOUS_SYNC) != AMEDIA_OK)
                {
                    error = "seek_failed";
                    break;
                }
                target_us = 0;
                seek_frame = 0;
            }
            beginStream();
            if (!decoder.configureFromFormat(res.format))
            {
                error = "decoder_failed";
                break;
            }
            input_done = false;
        }
        if (input_done)
        {
            if (decoder.codecFailed() || !decoder.hasCodec())
            {
                error = decoder.hasWindow() ? "decoder_failed" : "video_surface_lost";
                break;
            }
            if (decoder.reachedEndOfStream())
            {
                if (decoder.stats().decoded_frames == 0)
                {
                    break;
                }
                control.at_end(true);
                while (!control.stop->load() && !control.seek_ms->load())
                {
                    std::this_thread::sleep_for(kPollSlice);
                }
            }
            else
            {
                std::this_thread::sleep_for(kPollSlice);
            }
            continue;
        }
        const int64_t read_begin = nowUs();
        const uint8_t* data = nullptr;
        size_t size = 0;
        int64_t pts_us = 0;
        const bool keyframes_only = gate.keyframesOnly();
        if (use_reader)
        {
            input_done = !reader.next(fragment_sample);
            if (!input_done && keyframes_only && !fragment_sample.keyframe)
            {
                leaveOut();
                continue;
            }
            data = fragment_sample.data.data();
            size = fragment_sample.data.size();
            pts_us = fragment_sample.pts_us;
            if (repair && !input_done)
            {
                repaired.clear();
                repair->pushAnnexB(data, size, keep_repaired);
                repair->endPicture(keep_repaired);
                data = repaired.data();
                size = repaired.size();
            }
        }
        else
        {
            const ssize_t read = AMediaExtractor_readSampleData(res.extractor, sample.data(), sample.size());
            pts_us = AMediaExtractor_getSampleTime(res.extractor);
            input_done = read < 0;
            const bool keyframe = !input_done && (AMediaExtractor_getSampleFlags(res.extractor) & AMEDIAEXTRACTOR_SAMPLE_FLAG_SYNC) != 0;
            data = sample.data();
            size = input_done ? 0 : static_cast<size_t>(read);
            if (!input_done)
            {
                AMediaExtractor_advance(res.extractor);
                if (keyframes_only && !keyframe)
                {
                    leaveOut();
                    continue;
                }
            }
        }
        const int64_t read_end = nowUs();
        read_us += read_end - read_begin;
        // Waits for a free input buffer; the decoder holds them while playback is paused.
        OpenIpcVideoDecoder::SubmitResult result = OpenIpcVideoDecoder::SubmitResult::NoBuffer;
        while (!control.stop->load() && !control.seek_ms->load() && !needsAllAgain() &&
               result == OpenIpcVideoDecoder::SubmitResult::NoBuffer)
        {
            result = decoder.submitSample(data, input_done ? 0 : size, input_done ? 0 : pts_us, input_done, kInputTimeoutUs);
        }
        input_wait_us += nowUs() - read_end;
        if (result == OpenIpcVideoDecoder::SubmitResult::Rejected)
        {
            // Larger than the codec's input buffers: the picture is lost, the next
            // keyframe recovers.
            rejected++;
        }
        else if (result == OpenIpcVideoDecoder::SubmitResult::Failed)
        {
            // The surface went away (it took the codec with it) or the codec failed.
            error = decoder.hasWindow() ? "decoder_failed" : "video_surface_lost";
        }
        if (!input_done)
        {
            samples++;
        }
    }
    // A file without samples (a recording stopped before the first keyframe) or whose
    // samples the codec rejects (or cannot decode) shows nothing; that is a failed
    // playback, not a finished one.
    if (error == nullptr && !control.stop->load() && decoder.stats().decoded_frames == 0)
    {
        if (samples == 0)
        {
            error = "no_samples";
        }
        else
        {
            error = rejected == samples ? "samples_too_large" : "no_picture_decoded";
        }
    }
    decoder.detach();
    if (error != nullptr)
    {
        LOGE("MP4 playback of {} stopped: {} after {} samples", path, error, samples);
        return error;
    }
    LOGI("MP4 playback finished: {} ({} samples, {} rejected, {} slices replaced, in {} ms via {}: reading {} ms, decoder input wait {} ms)",
         path,
         samples,
         rejected,
         repair ? repair->replacedSlices() : 0,
         (nowUs() - started_us) / 1000,
         use_reader ? "fragment reader" : "extractor",
         read_us / 1000,
         input_wait_us / 1000);
    return {};
}

}
