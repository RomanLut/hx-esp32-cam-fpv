#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "android_external_video.h"
#include "openipc_access_unit.h"

struct AMediaCodec;
struct AMediaFormat;

namespace gs::openipc
{

//===================================================================================
//===================================================================================
// H.264/H.265 MediaCodec decoder rendering into the GS renderer's external video
// surface (android_external_video.h), so GS postprocessing and lens correction apply.
// Replaces PixelPilot's VideoDecoder, whose teardown deleted the codec while its output
// thread still used it: here the output thread is always joined before the codec is
// stopped and deleted, and every codec call's status is checked.
//
// Threads: submit*/configure* from one input thread (live: OpenIpcSession worker,
// playback: the MP4 playback thread); onExternalVideoWindow from the renderer thread;
// the output thread is internal. The output thread never takes m_mutex.
class OpenIpcVideoDecoder final : public gs::video::IExternalVideoConsumer
{
public:
    //===================================================================================
    //===================================================================================
    // Decoder counters for the stats overlay and tests.
    struct Stats
    {
        uint64_t access_units = 0;
        uint64_t decoded_frames = 0;
        uint64_t dropped_waiting_keyframe = 0;
        uint64_t dropped_no_input_buffer = 0;
        uint64_t codec_errors = 0;
        int width = 0;
        int height = 0;
        bool configured = false;
        bool h265 = false;
        // Decoder in use, for the Statistics overlay.
        std::string backend = "MediaCodec";
    };

    // Result of queueing one input buffer.
    enum class SubmitResult
    {
        Queued,
        // No input buffer became free within the timeout (the codec holds them).
        NoBuffer,
        // The buffer was refused (larger than the codec's input buffers); skip it.
        Rejected,
        // No codec (surface gone, not configured) or the codec failed for good.
        Failed,
    };

    // Called on the output thread before a decoded picture is shown; returns false to
    // drop it. Used by MP4 playback for pacing and pause; may block until stop is set.
    using RenderGate = std::function<bool(int64_t pts_us, const std::atomic<bool>& stop)>;

    OpenIpcVideoDecoder();
    ~OpenIpcVideoDecoder() override;

    // Attaches to / detaches from the renderer's external video surface.
    void attach();
    void detach();

    // Live stream: one access unit; the codec is (re)configured at a keyframe from the
    // assembler's parameter sets.
    void submitAccessUnit(const AccessUnit& unit, const AccessUnitAssembler& assembler);
    // Drops the codec; the next keyframe configures a new one.
    void reset();

    // Playback: configure from a container track format (csd buffers included).
    bool configureFromFormat(AMediaFormat* format);
    // Queues one sample.
    SubmitResult submitSample(const uint8_t* data, size_t size, int64_t pts_us, bool end_of_stream, int64_t timeout_us);
    bool hasCodec() const;
    // True after the running codec reported a fatal error (its output thread ended).
    bool codecFailed() const
    {
        return m_codec_failed.load();
    }
    bool hasWindow() const;
    void setRenderGate(RenderGate gate);
    // Whether the pictures to come have 4:3 pixels and are to be shown as 16:9, as in recordings of the Analog mode. Before
    // the codec is configured.
    void setSqueezed(bool squeezed) { m_squeezed = squeezed; }
    // Hands live pictures to a compositor's own window with at least one display refresh between them, see PictureSpacer.
    void setSpaced(bool spaced) { m_spaced = spaced; }
    // Only MP4 playback installs a render gate.
    bool isLiveVideo() const override
    {
        return !m_has_render_gate.load();
    }
    // True once the output thread saw the end-of-stream flag.
    bool reachedEndOfStream() const
    {
        return m_end_of_stream.load();
    }

    // Never waits: it is asked for while a picture is drawn and by threads that must not be late.
    Stats stats() const;

    void onExternalVideoWindow(ANativeWindow* window) override;

private:
    bool configureLiveLocked(const AccessUnitAssembler& assembler, bool h265);
    bool startCodecLocked(AMediaCodec* codec, AMediaFormat* format);
    void stopCodecLocked();
    SubmitResult queueInputLocked(const uint8_t* data, size_t size, int64_t pts_us, uint32_t flags, int64_t timeout_us);
    void runOutput(AMediaCodec* codec, RenderGate gate);

    mutable std::mutex m_mutex;
    ANativeWindow* m_window = nullptr;
    AMediaCodec* m_codec = nullptr;
    std::thread m_output_thread;
    std::atomic<bool> m_output_stop = {false};
    std::atomic<bool> m_end_of_stream = {false};
    std::atomic<bool> m_codec_failed = {false};
    bool m_attached = false;
    std::atomic<bool> m_h265 = {false};
    // Whether there is a codec, for those without m_mutex.
    std::atomic<bool> m_configured = {false};
    std::vector<uint8_t> m_configured_parameter_sets;
    int64_t m_retry_after_us = 0;
    RenderGate m_render_gate;
    std::atomic<bool> m_has_render_gate = {false};
    std::atomic<bool> m_squeezed = {false};
    std::atomic<bool> m_spaced = {false};

    std::atomic<uint64_t> m_access_units = {0};
    std::atomic<uint64_t> m_decoded_frames = {0};
    std::atomic<uint64_t> m_dropped_waiting_keyframe = {0};
    std::atomic<uint64_t> m_dropped_no_input_buffer = {0};
    std::atomic<uint64_t> m_codec_errors = {0};
    std::atomic<int> m_width = {0};
    std::atomic<int> m_height = {0};
};

}
