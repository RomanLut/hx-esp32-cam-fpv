#include "openipc_mp4_playback.h"

#include <fcntl.h>
#include <media/NdkMediaExtractor.h>
#include <media/NdkMediaFormat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "Log.h"
#include "openipc_access_unit.h"
#include "openipc_fmp4_reader.h"
#include "openipc_mp4_recorder.h"
#include "openipc_playback_pacing.h"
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
// Pacing state shared by the playback thread and the decoder output thread.
struct Pacing
{
    std::mutex mutex;
    int64_t first_pts_us = -1;
    int64_t base_pts_us = -1;
    int64_t base_wall_us = 0;
    int speed = 1;
    uint32_t frames = 0;
};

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
// Plays one MP4 file into the external video surface.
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
    const uint32_t total_ms = static_cast<uint32_t>(std::max<int64_t>(0, duration_us / 1000));

    // Declared before the decoder so the decoder (and its output thread, which runs the
    // gate) is gone before the pacing state it references.
    Pacing pacing;
    OpenIpcVideoDecoder decoder;
    decoder.setRenderGate([&pacing, &control, total_ms](int64_t pts_us, const std::atomic<bool>& output_stop)
    {
        for (;;)
        {
            if (output_stop.load() || control.stop->load())
            {
                return false;
            }
            const int speed = control.speed();
            std::unique_lock<std::mutex> lock(pacing.mutex);
            if (pacing.first_pts_us < 0)
            {
                pacing.first_pts_us = pts_us;
            }
            if (speed == 0)
            {
                // Paused: each step request shows one more picture.
                pacing.base_pts_us = -1;
                if (control.take_steps() > 0)
                {
                    pacing.frames++;
                    const uint32_t current_ms = static_cast<uint32_t>((pts_us - pacing.first_pts_us) / 1000);
                    const uint32_t frames = pacing.frames;
                    lock.unlock();
                    control.progress(current_ms, total_ms, frames, 0);
                    return true;
                }
                lock.unlock();
                std::this_thread::sleep_for(kPollSlice);
                continue;
            }
            const int64_t now = nowUs();
            if (pacing.base_pts_us < 0 || speed != pacing.speed)
            {
                // Start, resume or speed change: this picture becomes the new time base.
                pacing.base_pts_us = pts_us;
                pacing.base_wall_us = now;
                pacing.speed = speed;
            }
            const int64_t delay_us = playbackPacingDelayUs(pts_us, pacing.base_pts_us, pacing.base_wall_us, now, speed);
            if (delay_us > 0)
            {
                lock.unlock();
                // Sleep in slices so pause, speed changes and stop apply immediately.
                std::this_thread::sleep_for(std::min<std::chrono::microseconds>(
                    std::chrono::microseconds(delay_us), kPollSlice));
                continue;
            }
            pacing.frames++;
            const uint32_t current_ms = static_cast<uint32_t>((pts_us - pacing.first_pts_us) / 1000);
            const uint32_t frames = pacing.frames;
            lock.unlock();
            control.progress(current_ms, total_ms, frames, speed);
            return true;
        }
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
    if (!decoder.configureFromFormat(res.format))
    {
        decoder.detach();
        return "decoder_failed";
    }
    LOGI("MP4 playback started: {} ({} ms)", path, total_ms);

    // The recorder's fragmented files are read with FragmentedMp4Reader: Android 7's
    // extractor needs ~70 ms per one-frame fragment on the sdcard. Other files go
    // through the extractor (fast for files with a sample table).
    const int fd = res.fd;
    FragmentedMp4Reader reader([fd](uint64_t offset, uint8_t* buffer, size_t size)
    {
        return static_cast<long>(pread(fd, buffer, size, static_cast<off_t>(offset)));
    }, static_cast<uint64_t>(file_size));
    const bool use_reader = reader.open() && reader.isFragmented();

    std::vector<uint8_t> sample(AccessUnitAssembler::kMaxAccessUnitBytes);
    FragmentedMp4Reader::Sample fragment_sample;
    bool input_done = false;
    uint32_t samples = 0;
    int64_t read_us = 0;
    int64_t input_wait_us = 0;
    uint32_t rejected = 0;
    const char* error = nullptr;
    const int64_t started_us = nowUs();
    while (!control.stop->load() && !input_done && error == nullptr)
    {
        const int64_t read_begin = nowUs();
        const uint8_t* data = nullptr;
        size_t size = 0;
        int64_t pts_us = 0;
        if (use_reader)
        {
            input_done = !reader.next(fragment_sample);
            data = fragment_sample.data.data();
            size = fragment_sample.data.size();
            pts_us = fragment_sample.pts_us;
        }
        else
        {
            const ssize_t read = AMediaExtractor_readSampleData(res.extractor, sample.data(), sample.size());
            pts_us = AMediaExtractor_getSampleTime(res.extractor);
            input_done = read < 0;
            data = sample.data();
            size = input_done ? 0 : static_cast<size_t>(read);
            if (!input_done)
            {
                AMediaExtractor_advance(res.extractor);
            }
        }
        const int64_t read_end = nowUs();
        read_us += read_end - read_begin;
        // Waits for a free input buffer; the decoder holds them while playback is paused.
        OpenIpcVideoDecoder::SubmitResult result = OpenIpcVideoDecoder::SubmitResult::NoBuffer;
        while (!control.stop->load() && result == OpenIpcVideoDecoder::SubmitResult::NoBuffer)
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
    while (!control.stop->load() && error == nullptr && !decoder.reachedEndOfStream())
    {
        if (decoder.codecFailed() || !decoder.hasCodec())
        {
            error = decoder.hasWindow() ? "decoder_failed" : "video_surface_lost";
            break;
        }
        std::this_thread::sleep_for(kPollSlice);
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
    LOGI("MP4 playback finished: {} ({} samples, {} rejected, in {} ms via {}: reading {} ms, decoder input wait {} ms)",
         path,
         samples,
         rejected,
         (nowUs() - started_us) / 1000,
         use_reader ? "fragment reader" : "extractor",
         read_us / 1000,
         input_wait_us / 1000);
    return {};
}

}
