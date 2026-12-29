#pragma once

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include "linux_h264_decoder.h"
#include "openipc_access_unit.h"

struct AVCodecContext;
struct AVFrame;
struct SwsContext;

namespace gs::openipc
{
//===================================================================================
//===================================================================================
// Decodes live Annex B access units and publishes pictures to Linux GS. Rockchip builds
// (GS_HAVE_ROCKCHIP_MPP) decode in the MPP hardware decoder and hand its NV12 DMA buffers
// to the renderer, which samples them in place; RGA makes the small RGB copies image
// stabilization and lens calibration need (or full RGB frames when the GPU cannot import
// the buffers). A Raspberry Pi 4 decodes H.264 in its video chip (IH264Decoder) and H.265 in
// other hardware behind FFmpeg, both into buffers the display can show. Everything else is
// decoded with FFmpeg on the CPU, on the session worker, and published as planes or RGB.
class OpenIpcVideoDecoder
{
public:
    //===================================================================================
    //===================================================================================
    // Decoder measurements consumed by the OpenIPC session.
    struct Stats
    {
        uint64_t decoded_frames = 0;
        int width = 0;
        int height = 0;
        bool configured = false;
        bool h265 = false;
        // Decoder in use, for the Statistics overlay ("Rockchip MPP", "Raspberry Pi H.264", "FFmpeg hevc").
        std::string backend;
    };

    OpenIpcVideoDecoder();
    ~OpenIpcVideoDecoder();
    void attach();
    void detach();
    Stats stats() const;
    // Whether the pictures to come have 4:3 pixels and are to be shown as 16:9, as in recordings of the Analog mode.
    void setSqueezed(bool squeezed) { m_squeezed = squeezed; }
    // The camera keeps its rate exactly, as a Walksnail Avatar VTX does. The Android decoder spaces the pictures then,
    // here the display is kept in step with them.
    void setSpaced(bool spaced) { m_spaced = spaced; }
    // Called on the submitting thread while decoding references before a seek target.
    void setPreroll(bool preroll) { m_preroll = preroll; }
    void submitAccessUnit(const AccessUnit& unit, const AccessUnitAssembler& assembler);

private:
    struct MppBackend;

    void releaseCodec();
    bool openFfmpeg(bool h265);
    void decodeFfmpeg(const AccessUnit& unit);
    void setScaleColours();
    bool openVideoChip(const std::vector<uint8_t>& sps);
    bool decodeInVideoChip(const AccessUnit& unit, bool first);
    void publishHardwarePicture(const std::shared_ptr<LinuxDmabufFrame>& picture, uint32_t frame_id);
    bool openMpp(bool h265);
    void decodeMpp(const AccessUnit& unit, bool first);
    void runMppOutput(MppBackend& mpp);

    // m_mutex serializes submissions with attach/detach and owns the decoder objects.
    // The MPP output thread never takes it, so detach can join that thread under it.
    std::mutex m_mutex;
    mutable std::mutex m_stats_mutex;
    std::atomic<bool> m_attached = {false};
    std::atomic<bool> m_squeezed = {false};
    std::atomic<bool> m_spaced = {false};
    bool m_preroll = false;
    Stats m_stats;
    std::vector<uint8_t> m_parameters;
    bool m_mpp_unavailable = false;
    std::unique_ptr<MppBackend> m_mpp;
    // The H.264 decoder of a Raspberry Pi, from the first H.264 stream on.
    std::unique_ptr<IH264Decoder> m_video_chip;
    bool m_video_chip_unavailable = false;
    // It has the stream that is decoded now.
    bool m_in_video_chip = false;
    // The stream tells how many of its pictures are reordered, or has been seen to do it.
    bool m_reordering_known = false;
    // Parameter sets of a stream with reordered pictures that does not tell that it has them.
    std::vector<uint8_t> m_reordered_parameters;
    AVCodecContext* m_codec = nullptr;
    AVFrame* m_frame = nullptr;
    SwsContext* m_scale = nullptr;
    // Of the pictures whose colours it knows: width, height, pixel format, matrix and range.
    using ScaledFormat = std::array<int, 5>;
    ScaledFormat m_scaled_format = {};
    // Counts the access units given to FFmpeg and the video chip, as the ids of their pictures.
    uint32_t m_units = 0;
    // The hardware behind FFmpeg makes the pictures.
    bool m_hardware_pictures = false;
    // Downscaled RGB copy for image stabilization (FFmpeg path).
    SwsContext* m_analysis_scale = nullptr;
    // A picture as RGB, or the planes of a hardware picture for the stabilization.
    std::vector<uint8_t> m_rgb;
    std::vector<uint8_t> m_analysis;
};
}
