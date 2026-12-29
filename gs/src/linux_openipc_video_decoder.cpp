#include "linux_openipc_video_decoder.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
}

#ifdef GS_HAVE_ROCKCHIP_MPP
#include <pthread.h>
#include <sched.h>
#include <sys/stat.h>
#include <rockchip/mpp_log.h>
#include <rockchip/rk_mpi.h>
#include <rga/im2d.h>
#include <rga/rga.h>
#endif

#include "gs_camera_calibration_shared.h"
#include "gs_latency_trace.h"
#include "gs_linux_dmabuf_frame.h"
#include "gs_linux_runtime.h"
#include "gs_nv12_picture.h"
#include "gs_video_rate.h"
#include "gs_video_stabilization_shared.h"
#include "gs_yuv_picture.h"
#include "linux_rpi_frame_buffers.h"
#include "openipc_sps.h"
#include "Log.h"

namespace gs::openipc
{
namespace
{
//===================================================================================
//===================================================================================
// The colours of a decoded picture. A stream without a description is taken for BT.709 from 720 rows on, by convention.
YuvMatrix yuvMatrix(const AVFrame& frame)
{
    switch (frame.colorspace)
    {
    case AVCOL_SPC_BT709: return YuvMatrix::Bt709;
    case AVCOL_SPC_BT470BG:
    case AVCOL_SPC_SMPTE170M:
    case AVCOL_SPC_FCC: return YuvMatrix::Bt601;
    case AVCOL_SPC_BT2020_NCL:
    case AVCOL_SPC_BT2020_CL: return YuvMatrix::Bt2020;
    default: return frame.height >= 720 ? YuvMatrix::Bt709 : YuvMatrix::Bt601;
    }
}

//===================================================================================
//===================================================================================
// The same from the matrix_coefficients of an H.264 stream.
LinuxDmabufFrame::ColorSpace colorSpace(const H264StreamInfo& stream)
{
    switch (stream.matrix)
    {
    case 1: return LinuxDmabufFrame::ColorSpace::Bt709;
    case 4:
    case 5:
    case 6: return LinuxDmabufFrame::ColorSpace::Bt601;
    case 9:
    case 10: return LinuxDmabufFrame::ColorSpace::Bt2020;
    default: return stream.size.height >= 720 ? LinuxDmabufFrame::ColorSpace::Bt709 : LinuxDmabufFrame::ColorSpace::Bt601;
    }
}

//===================================================================================
//===================================================================================
// Marks an access unit for the latency measurement. It is all there when the decoder gets it.
void markDecodeStart(uint32_t frame_id)
{
    const Clock::time_point start = Clock::now();
    gs::latency::markVideoPart(frame_id, start, start);
    gs::latency::markFrameComplete(frame_id, start);
    gs::latency::markDecodeStart(frame_id, start);
}

//===================================================================================
//===================================================================================
// Describes a picture of the software decoder and holds it. False for other formats than 8 bit 4:2:0.
bool describePicture(const AVFrame& frame, YuvPicture& picture)
{
    const bool full_range = frame.format == AV_PIX_FMT_YUVJ420P || frame.color_range == AVCOL_RANGE_JPEG;
    if ((frame.format != AV_PIX_FMT_YUV420P && frame.format != AV_PIX_FMT_YUVJ420P) || frame.width % 2 != 0 || frame.height % 2 != 0 ||
        frame.linesize[0] <= 0 || frame.linesize[1] <= 0 || frame.linesize[1] != frame.linesize[2])
    {
        return false;
    }
    picture.width = frame.width;
    picture.height = frame.height;
    picture.luma = frame.data[0];
    picture.luma_stride = static_cast<size_t>(frame.linesize[0]);
    picture.chroma = frame.data[1];
    picture.chroma_v = frame.data[2];
    picture.chroma_stride = static_cast<size_t>(frame.linesize[1]);
    picture.matrix = yuvMatrix(frame);
    picture.full_range = full_range;
    // Another reference to the same pixels: the decoder does not write to them while there is one.
    AVFrame* const held = av_frame_clone(&frame);
    if (held == nullptr)
    {
        return false;
    }
    picture.owner = std::shared_ptr<AVFrame>(held, [](AVFrame* last) { av_frame_free(&last); });
    return true;
}

// Width of the RGB copy the stabilizer analyses, about the esp32 frame sizes it is tuned
// for (Android's OpenIPC path analyses the same size).
constexpr int kStabilizationAnalysisWidth = 640;

//===================================================================================
//===================================================================================
// Size of the stabilizer's RGB copy of a width x height picture: same aspect ratio,
// even height.
void stabilizationAnalysisSize(int width, int height, int& analysis_width, int& analysis_height)
{
    analysis_width = std::min(kStabilizationAnalysisWidth, width);
    analysis_height = std::max(2, (height * analysis_width / width) & ~1);
}

//===================================================================================
//===================================================================================
// Estimates the stabilization of one picture from its downscaled RGB copy and returns
// the render transform for the full picture: with the same aspect ratio the linear part
// is scale-free and only the shift scales.
gs::stabilization::StabilizationTransform estimateStabilization(const std::vector<uint8_t>& analysis,
                                                                int analysis_width,
                                                                int analysis_height,
                                                                int width,
                                                                int height,
                                                                uint32_t frame_id)
{
    gs::stabilization::estimateFrame(analysis.data(), analysis.size(), analysis_width, analysis_height,
                                     analysis_width * 3, GS_VISION_IMAGE_FORMAT_RGB8, true, frame_id);
    gs::stabilization::StabilizationTransform transform =
        gs::stabilization::updateRenderTrajectoryStateForFrame(frame_id,
                                                               static_cast<uint32_t>(analysis_width),
                                                               static_cast<uint32_t>(analysis_height));
    transform.m02 *= static_cast<float>(width) / static_cast<float>(analysis_width);
    transform.m12 *= static_cast<float>(height) / static_cast<float>(analysis_height);
    transform.width = width;
    transform.height = height;
    return transform;
}

//===================================================================================
//===================================================================================
// Prepares the features of the next estimate after the picture was published, as the
// esp32 decoder does, so rendering can start first.
void prepareNextStabilization(const std::vector<uint8_t>& analysis, int analysis_width, int analysis_height)
{
    gs::stabilization::prepareFrameFeatures(analysis.data(), analysis.size(), analysis_width, analysis_height,
                                            analysis_width * 3, GS_VISION_IMAGE_FORMAT_RGB8);
}
}

#ifdef GS_HAVE_ROCKCHIP_MPP
namespace
{
// put_packet copies the access unit into MPP's stream buffer and returns at once
// unless every input slot is taken. Bound that wait so a stalled decoder cannot
// stop the session worker, which also carries telemetry and the WFB-ng uplink.
constexpr RK_S64 kMppInputTimeoutMs = 200;
// The output thread waits this long for a picture before it checks for shutdown.
constexpr RK_S64 kMppOutputTimeoutMs = 100;
// Real-time priorities of the way through the video chip, between the threads that decode the radio signal, which have none,
// and those of the display (20). They run for 1 ms per picture at most.
constexpr int kMppPriority = 10;
constexpr int kMppKernelPriority = 12;

//===================================================================================
//===================================================================================
// Gives the calling thread a real-time priority, and with it the threads that it starts.
void raiseToMppPriority()
{
    sched_param parameters = {};
    parameters.sched_priority = kMppPriority;
    if (const int error = pthread_setschedparam(pthread_self(), SCHED_FIFO, &parameters); error != 0)
    {
        LOGW("Rockchip MPP: no real-time priority ({})", std::strerror(error));
    }
}

//===================================================================================
//===================================================================================
// The kernel's MPP driver starts each picture on the video chip from a thread of its own, queue_work0 and so on, which has
// the normal priority. With all cores busy it waited for up to 113 ms on a Radxa ZERO 3 (kernel 5.10): about every 13th
// picture got stuck, those behind it came out in one burst, and the display dropped them. To raise only the threads of
// this process did not help. The priority stays until the next boot.
void raiseMppKernelThreads()
{
    std::error_code error;
    for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator("/proc", error))
    {
        const int pid = std::atoi(entry.path().filename().c_str());
        if (pid <= 0)
        {
            continue;
        }
        std::string name;
        std::string command_line;
        std::getline(std::ifstream(entry.path() / "comm"), name);
        if (name.rfind("queue_work", 0) != 0)
        {
            continue;
        }
        // Only the threads of the kernel have none.
        std::getline(std::ifstream(entry.path() / "cmdline"), command_line);
        sched_param parameters = {};
        parameters.sched_priority = kMppKernelPriority;
        if (command_line.empty() && sched_setscheduler(pid, SCHED_FIFO, &parameters) != 0)
        {
            LOGW("Rockchip MPP: no real-time priority for {} ({})", name, std::strerror(errno));
        }
    }
}
}

//===================================================================================
//===================================================================================
// Owns an MPP frame buffer group. Shared by the decoder and by every picture published
// to the renderer, so the group is released only after the last picture using one of
// its buffers is gone, which can be after the decoder itself (stream reconfigured).
struct MppGroupOwner
{
    MppBufferGroup group = nullptr;

    ~MppGroupOwner();
};

//===================================================================================
//===================================================================================
// Releases the buffer group once nothing references its buffers.
MppGroupOwner::~MppGroupOwner()
{
    if (group)
    {
        mpp_buffer_group_put(group);
    }
}

//===================================================================================
//===================================================================================
// One MPP decoder context with its frame buffer group and the thread draining it.
struct OpenIpcVideoDecoder::MppBackend
{
    MppCtx ctx = nullptr;
    MppApi* mpi = nullptr;
    std::shared_ptr<MppGroupOwner> group;
    bool initialized = false;
    std::thread thread;
    std::atomic<bool> stop = {false};
    std::vector<uint8_t> rgb;
    std::vector<uint8_t> analysis;
    uint64_t rga_failures = 0;
    uint64_t unsupported_frames = 0;

    ~MppBackend();
};

//===================================================================================
//===================================================================================
// Stops the output thread first: it holds frames from the group until it returns. The
// group itself goes with the last published picture (MppGroupOwner).
OpenIpcVideoDecoder::MppBackend::~MppBackend()
{
    stop.store(true);
    if (thread.joinable())
    {
        thread.join();
    }
    if (ctx)
    {
        if (initialized)
        {
            mpi->reset(ctx);
        }
        mpp_destroy(ctx);
    }
    group.reset();
}
#else
//===================================================================================
//===================================================================================
// Placeholder for builds without Rockchip MPP; never instantiated.
struct OpenIpcVideoDecoder::MppBackend
{
};
#endif

//===================================================================================
//===================================================================================
// Defined here, where MppBackend is complete, as the destructor is.
OpenIpcVideoDecoder::OpenIpcVideoDecoder() = default;

//===================================================================================
//===================================================================================
// Free decoder buffers after the last submission.
OpenIpcVideoDecoder::~OpenIpcVideoDecoder()
{
    detach();
}

//===================================================================================
//===================================================================================
// Accept live pictures when playback does not own the renderer.
void OpenIpcVideoDecoder::attach()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_attached.store(true);
}

//===================================================================================
//===================================================================================
// Stop publishing before handing the render queue to playback.
void OpenIpcVideoDecoder::detach()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_attached.store(false);
    releaseCodec();
}

//===================================================================================
//===================================================================================
// Release the current stream format while keeping cumulative frame statistics.
void OpenIpcVideoDecoder::releaseCodec()
{
    m_mpp.reset();
    // Its thread publishes pictures until then.
    if (m_in_video_chip)
    {
        m_video_chip->close();
        m_in_video_chip = false;
    }
    gs::rpi::closeHardwareDecoder(m_codec);
    avcodec_free_context(&m_codec);
    av_frame_free(&m_frame);
    sws_freeContext(m_scale);
    m_scale = nullptr;
    m_scaled_format = {};
    sws_freeContext(m_analysis_scale);
    m_analysis_scale = nullptr;
    m_hardware_pictures = false;
    std::lock_guard<std::mutex> lock(m_stats_mutex);
    m_stats.configured = false;
}

//===================================================================================
//===================================================================================
// Snapshot decoder statistics for the session and recorder.
OpenIpcVideoDecoder::Stats OpenIpcVideoDecoder::stats() const
{
    std::lock_guard<std::mutex> lock(m_stats_mutex);
    return m_stats;
}

//===================================================================================
//===================================================================================
// Starts at a complete keyframe (reopening the decoder when the codec or parameter
// sets change) and passes every following access unit to the active decoder.
void OpenIpcVideoDecoder::submitAccessUnit(const AccessUnit& unit, const AccessUnitAssembler& assembler)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_attached.load() || !unit.has_vcl)
    {
        return;
    }
    // Pictures of a recording have no RTP time.
    if (unit.has_rtp_timestamp)
    {
        gs::display::liveVideoRate().openIpcPicture(unit.rtp_timestamp, m_spaced);
    }
    const bool configured = m_mpp || m_in_video_chip || m_codec;
    bool first = false;
    if (unit.keyframe && assembler.hasParameterSets() &&
        (!configured || unit.h265 != stats().h265 || m_parameters != assembler.parameterSets()))
    {
        releaseCodec();
        m_parameters = assembler.parameterSets();
        if (!openMpp(unit.h265) && (unit.h265 || !openVideoChip(assembler.sps())) && !openFfmpeg(unit.h265))
        {
            return;
        }
        std::lock_guard<std::mutex> stats_lock(m_stats_mutex);
        m_stats.h265 = unit.h265;
        m_stats.configured = true;
        m_stats.backend = m_mpp ? std::string("Rockchip MPP") : m_in_video_chip ? std::string("Raspberry Pi H.264") : std::string("FFmpeg ") + m_codec->codec->name;
        first = true;
    }
    if ((!m_mpp && !m_in_video_chip && !m_codec) || stats().h265 != unit.h265)
    {
        return;
    }
    if (m_mpp)
    {
        decodeMpp(unit, first);
    }
    else if (m_in_video_chip)
    {
        if (!decodeInVideoChip(unit, first))
        {
            LOGW("OpenIPC H.264 is decoded on the CPU from the next keyframe on");
            m_video_chip_unavailable = true;
            releaseCodec();
        }
    }
    else
    {
        decodeFfmpeg(unit);
    }
}

//===================================================================================
//===================================================================================
// Opens FFmpeg's decoder with the stream's parameter sets as extradata. On a Raspberry Pi 4 it
// can use the hardware for H.265; whether it does shows with the first picture.
bool OpenIpcVideoDecoder::openFfmpeg(bool h265)
{
    const auto* codec = avcodec_find_decoder(h265 ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264);
    m_codec = avcodec_alloc_context3(codec);
    m_frame = av_frame_alloc();
    if (!codec || !m_codec || !m_frame)
    {
        releaseCodec();
        return false;
    }
    // Slice workers can cooperate on the current picture. Frame threading would
    // hold several complete pictures before returning the first live frame.
    // OpenIPC cameras send one slice per picture, so on a slow CPU this decoder
    // runs on one core: a Radxa ZERO 3 (Cortex-A55) decodes 1080p H.265 at ~11 fps.
    m_codec->thread_type = FF_THREAD_SLICE;
    m_codec->thread_count = 4;
    m_codec->flags |= AV_CODEC_FLAG_LOW_DELAY;
    m_codec->extradata = static_cast<uint8_t*>(av_mallocz(m_parameters.size() + AV_INPUT_BUFFER_PADDING_SIZE));
    if (!m_codec->extradata)
    {
        releaseCodec();
        return false;
    }
    std::memcpy(m_codec->extradata, m_parameters.data(), m_parameters.size());
    m_codec->extradata_size = static_cast<int>(m_parameters.size());
    const bool may_use_hardware = h265 && gs::rpi::useHardwareDecoder(m_codec);
    if (avcodec_open2(m_codec, codec, nullptr) < 0)
    {
        LOGE("Cannot initialize OpenIPC decoder {}", codec->name);
        releaseCodec();
        return false;
    }
    LOGI("OpenIPC video uses FFmpeg {} decoder {}", may_use_hardware ? "hardware" : "software", codec->name);
    return true;
}

//===================================================================================
//===================================================================================
// Decodes one access unit on the calling worker and publishes every finished picture,
// with its stabilization transform when image stabilization is on.
void OpenIpcVideoDecoder::decodeFfmpeg(const AccessUnit& unit)
{
    AVPacket* packet = av_packet_alloc();
    if (!packet || av_new_packet(packet, static_cast<int>(unit.data.size())) < 0)
    {
        av_packet_free(&packet);
        return;
    }
    std::memcpy(packet->data, unit.data.data(), unit.data.size());
    if (m_preroll)
    {
        packet->pts = 1;
    }
    const uint32_t frame_id = ++m_units;
    markDecodeStart(frame_id);
    const int result = avcodec_send_packet(m_codec, packet);
    av_packet_free(&packet);
    if (result < 0)
    {
        LOGW("OpenIPC decoder rejected access unit ({})", result);
        return;
    }
    while (avcodec_receive_frame(m_codec, m_frame) == 0)
    {
        if (m_frame->pts == 1)
        {
            continue;
        }
        const bool hardware = gs::rpi::isHardwareFrame(m_frame);
        if (hardware != m_hardware_pictures)
        {
            m_hardware_pictures = hardware;
            std::lock_guard<std::mutex> lock(m_stats_mutex);
            m_stats.backend = hardware ? "Raspberry Pi H.265" : std::string("FFmpeg ") + m_codec->codec->name;
        }
        if (hardware)
        {
            if (const std::shared_ptr<LinuxDmabufFrame> picture = gs::rpi::wrapFrame(m_frame))
            {
                publishHardwarePicture(picture, frame_id);
            }
            continue;
        }
        const int w = m_frame->width;
        const int h = m_frame->height;
        if (YuvPicture picture; describePicture(*m_frame, picture) && s_decoder.prefersYuv(picture.matrix, picture.full_range))
        {
            {
                std::lock_guard<std::mutex> lock(m_stats_mutex);
                m_stats.width = w;
                m_stats.height = h;
                m_stats.decoded_frames++;
            }
            gs::stabilization::resetRenderTrajectoryState();
            picture.squeezed = m_squeezed;
            s_decoder.publishYuv(picture, frame_id);
            continue;
        }
        m_scale = sws_getCachedContext(m_scale, w, h, static_cast<AVPixelFormat>(m_frame->format),
                                      w, h, AV_PIX_FMT_RGB24, SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
        if (!m_scale)
        {
            return;
        }
        setScaleColours();
        m_rgb.resize(static_cast<size_t>(w) * h * 3);
        uint8_t* dst[] = {m_rgb.data(), nullptr, nullptr, nullptr};
        const int stride[] = {w * 3, 0, 0, 0};
        if (sws_scale(m_scale, m_frame->data, m_frame->linesize, 0, h, dst, stride) == h)
        {
            {
                std::lock_guard<std::mutex> lock(m_stats_mutex);
                m_stats.width = w;
                m_stats.height = h;
                m_stats.decoded_frames++;
            }
            gs::stabilization::StabilizationTransform transform = {};
            int analysis_width = 0;
            int analysis_height = 0;
            bool analysed = false;
            if (gs::stabilization::isEnabled())
            {
                stabilizationAnalysisSize(w, h, analysis_width, analysis_height);
                m_analysis_scale = sws_getCachedContext(m_analysis_scale, w, h, static_cast<AVPixelFormat>(m_frame->format),
                                                        analysis_width, analysis_height, AV_PIX_FMT_RGB24,
                                                        SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
                m_analysis.resize(static_cast<size_t>(analysis_width) * analysis_height * 3);
                uint8_t* analysis_dst[] = {m_analysis.data(), nullptr, nullptr, nullptr};
                const int analysis_stride[] = {analysis_width * 3, 0, 0, 0};
                analysed = m_analysis_scale != nullptr &&
                           sws_scale(m_analysis_scale, m_frame->data, m_frame->linesize, 0, h,
                                     analysis_dst, analysis_stride) == analysis_height;
                if (analysed)
                {
                    transform = estimateStabilization(m_analysis, analysis_width, analysis_height, w, h, frame_id);
                }
            }
            else
            {
                gs::stabilization::resetRenderTrajectoryState();
            }
            gs::latency::markDecodeEnd(frame_id, Clock::now());
            s_decoder.publishRgb(m_rgb, w, h, m_squeezed, frame_id, transform);
            if (analysed)
            {
                prepareNextStabilization(m_analysis, analysis_width, analysis_height);
            }
        }
    }
}

//===================================================================================
//===================================================================================
// Tells m_scale the colours of m_frame. It takes BT.601 for every picture otherwise, and the colours of HD video would
// change whenever the display shows it without RGB. Setting them calculates tables, so only when something is new.
void OpenIpcVideoDecoder::setScaleColours()
{
    const ScaledFormat format = {m_frame->width, m_frame->height, m_frame->format, static_cast<int>(yuvMatrix(*m_frame)), m_frame->color_range};
    if (format == m_scaled_format)
    {
        return;
    }
    m_scaled_format = format;
    const YuvMatrix matrix = yuvMatrix(*m_frame);
    const int coefficients = matrix == YuvMatrix::Bt709 ? SWS_CS_ITU709 : matrix == YuvMatrix::Bt2020 ? SWS_CS_BT2020 : SWS_CS_ITU601;
    const bool full_range = m_frame->format == AV_PIX_FMT_YUVJ420P || m_frame->color_range == AVCOL_RANGE_JPEG;
    sws_setColorspaceDetails(m_scale, sws_getCoefficients(coefficients), full_range ? 1 : 0, sws_getCoefficients(SWS_CS_DEFAULT), 1, 0, 1 << 16, 1 << 16);
}

//===================================================================================
//===================================================================================
// Opens the H.264 decoder of a Raspberry Pi's video chip. False without one and for streams that it cannot decode.
bool OpenIpcVideoDecoder::openVideoChip(const std::vector<uint8_t>& sps)
{
    if (m_video_chip_unavailable)
    {
        return false;
    }
    if (m_video_chip == nullptr)
    {
        m_video_chip = createLinuxH264Decoder();
        m_video_chip_unavailable = m_video_chip == nullptr;
    }
    H264StreamInfo stream;
    if (m_video_chip == nullptr || !readH264StreamInfo(sps.data(), sps.size(), stream) || !stream.simple)
    {
        return false;
    }
    const bool reordered = m_parameters == m_reordered_parameters;
    m_reordering_known = stream.reordered || reordered;
    const int held_back = stream.reordered.value_or(reordered ? 16 : 0);
    const auto publish = [this, color_space = colorSpace(stream), full_range = stream.full_range](const std::shared_ptr<LinuxDmabufFrame>& picture, uint32_t id)
    {
        if (id == 0)
        {
            return;
        }
        picture->color_space = color_space;
        picture->full_range = full_range;
        publishHardwarePicture(picture, id);
    };
    if (!m_video_chip->open(stream.size.width, stream.size.height, held_back, publish))
    {
        return false;
    }
    m_in_video_chip = true;
    LOGI("OpenIPC video uses the Raspberry Pi's H.264 decoder: {}x{}, {} pictures held back", stream.size.width, stream.size.height, held_back);
    return true;
}

//===================================================================================
//===================================================================================
// Gives an access unit to the video chip. The first one gets the parameter sets in front, in case the keyframe has none.
//
// If the stream does not tell how many pictures are reordered, the chip holds back 5, which is 87 ms at 60 pictures a
// second. Cameras do not reorder, so the SPS is changed to say that. If there are B pictures after all, they are out of
// order until the next keyframe.
bool OpenIpcVideoDecoder::decodeInVideoChip(const AccessUnit& unit, bool first)
{
    // The chip returns this identifier with each decoded reference picture.
    const uint32_t frame_id = m_preroll ? 0 : ++m_units;
    markDecodeStart(frame_id);
    if (!m_reordering_known)
    {
        // Pictures between keyframes have next to nothing in front of their first slice.
        constexpr size_t kBeginning = 256;
        bool reordered = false;
        splitAnnexB(unit.data.data(), unit.keyframe ? 0 : std::min(unit.data.size(), kBeginning), [&reordered](const uint8_t* nalu, size_t size)
        {
            reordered = reordered || isH264BSlice(nalu, size);
        });
        if (reordered)
        {
            LOGW("OpenIPC H.264 has B pictures and does not tell it");
            m_reordered_parameters = m_parameters;
            m_parameters.clear();
            m_reordering_known = true;
        }
    }
    if (!unit.keyframe)
    {
        return m_video_chip->decode(unit.data.data(), unit.data.size(), false, frame_id);
    }
    std::vector<uint8_t> data;
    data.reserve(m_parameters.size() + unit.data.size() + 64);
    const auto add = [this, &data](const uint8_t* nalu, size_t size)
    {
        constexpr int kSps = 7;
        if (!m_reordering_known && AccessUnitAssembler::nalType(nalu, size, false) == kSps)
        {
            const std::vector<uint8_t> sps = withoutReordering(nalu, size);
            data.insert(data.end(), sps.begin(), sps.end());
            return;
        }
        data.insert(data.end(), nalu, nalu + size);
    };
    if (first)
    {
        splitAnnexB(m_parameters.data(), m_parameters.size(), add);
    }
    splitAnnexB(unit.data.data(), unit.data.size(), add);
    return m_video_chip->decode(data.data(), data.size(), true, frame_id);
}

//===================================================================================
//===================================================================================
// Publishes a picture in the buffer of a decoder of the Raspberry Pi without a copy: the display shows it, or the
// renderer makes RGB of it if the video layer is off. Runs on the thread of the video chip or, for H.265, on the
// session worker.
void OpenIpcVideoDecoder::publishHardwarePicture(const std::shared_ptr<LinuxDmabufFrame>& picture, uint32_t frame_id)
{
    picture->squeezed = m_squeezed;
    picture->steady = m_spaced;
    const int width = picture->width;
    const int height = picture->height;
    {
        std::lock_guard<std::mutex> lock(m_stats_mutex);
        m_stats.width = width;
        m_stats.height = height;
        m_stats.decoded_frames++;
    }
    gs::stabilization::StabilizationTransform transform = {};
    int analysis_width = 0;
    int analysis_height = 0;
    bool analysed = false;
    if (gs::stabilization::isEnabled())
    {
        const size_t luma_size = static_cast<size_t>(width) * height;
        m_rgb.resize(luma_size * 3 / 2);
        picture->beginCpuRead();
        copyLumaRows(picture->picture(), 0, height, m_rgb.data(), static_cast<size_t>(width));
        copyChromaRows(picture->picture(), 0, height / 2, m_rgb.data() + luma_size, static_cast<size_t>(width));
        picture->endCpuRead();
        stabilizationAnalysisSize(width, height, analysis_width, analysis_height);
        m_analysis_scale = sws_getCachedContext(m_analysis_scale, width, height, AV_PIX_FMT_NV12,
                                                analysis_width, analysis_height, AV_PIX_FMT_RGB24,
                                                SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
        m_analysis.resize(static_cast<size_t>(analysis_width) * analysis_height * 3);
        const uint8_t* const planes[] = {m_rgb.data(), m_rgb.data() + luma_size, nullptr, nullptr};
        const int strides[] = {width, width, 0, 0};
        uint8_t* const target[] = {m_analysis.data(), nullptr, nullptr, nullptr};
        const int target_strides[] = {analysis_width * 3, 0, 0, 0};
        analysed = m_analysis_scale != nullptr &&
                   sws_scale(m_analysis_scale, planes, strides, 0, height, target, target_strides) == analysis_height;
        if (analysed)
        {
            transform = estimateStabilization(m_analysis, analysis_width, analysis_height, width, height, frame_id);
        }
    }
    else
    {
        gs::stabilization::resetRenderTrajectoryState();
    }
    s_decoder.publishDmabuf(picture, frame_id, transform);
    if (analysed)
    {
        prepareNextStabilization(m_analysis, analysis_width, analysis_height);
    }
}

#ifdef GS_HAVE_ROCKCHIP_MPP
//===================================================================================
//===================================================================================
// Opens an MPP decoder for whole access units and starts its output thread. Returns
// false, and keeps returning false, when this board has no usable MPP device.
bool OpenIpcVideoDecoder::openMpp(bool h265)
{
    if (m_mpp_unavailable)
    {
        return false;
    }
    // MPP cannot read the SEI of a Walksnail VTX and reports it for each picture, although the picture is fine. It reports with
    // syslog(), and with the journal of the Radxa image switched off that writes to the text console: the kernel then
    // scrolls the invisible console in MPP's parser thread, which took 70 % of a core and stalled the video. What stays
    // are messages before an abort; failed calls are logged here.
    mpp_set_log_level(MPP_LOG_FATAL);
    raiseMppKernelThreads();
    auto mpp = std::make_unique<MppBackend>();
    // The session hands over complete access units, so MPP need not split the stream
    // itself (must be set before mpp_init).
    RK_U32 split = 0;
    MPP_RET created = MPP_NOK;
    MPP_RET initialized = MPP_NOK;
    // MPP's own threads get the priority of the one that calls mpp_init().
    std::thread([&]
    {
        raiseToMppPriority();
        created = mpp_create(&mpp->ctx, &mpp->mpi);
        if (created == MPP_OK)
        {
            mpp->mpi->control(mpp->ctx, MPP_DEC_SET_PARSER_SPLIT_MODE, &split);
            initialized = mpp_init(mpp->ctx, MPP_CTX_DEC, h265 ? MPP_VIDEO_CodingHEVC : MPP_VIDEO_CodingAVC);
        }
    }).join();
    if (created != MPP_OK)
    {
        mpp->ctx = nullptr;
        m_mpp_unavailable = true;
        LOGW("Rockchip MPP is unavailable; OpenIPC video falls back to FFmpeg");
        return false;
    }
    if (initialized != MPP_OK)
    {
        m_mpp_unavailable = true;
        LOGW("Rockchip MPP {} decoder init failed; OpenIPC video falls back to FFmpeg",
             h265 ? "H.265" : "H.264");
        return false;
    }
    mpp->initialized = true;
    // OpenIPC streams have no B-frames: output each picture as soon as it is decoded
    // instead of holding it for display reordering.
    RK_U32 immediate = 1;
    mpp->mpi->control(mpp->ctx, MPP_DEC_SET_IMMEDIATE_OUT, &immediate);
    RK_S64 input_timeout = kMppInputTimeoutMs;
    mpp->mpi->control(mpp->ctx, MPP_SET_INPUT_TIMEOUT, &input_timeout);
    RK_S64 output_timeout = kMppOutputTimeoutMs;
    mpp->mpi->control(mpp->ctx, MPP_SET_OUTPUT_TIMEOUT, &output_timeout);

    MppBackend& backend = *mpp;
    backend.thread = std::thread([this, &backend]() { runMppOutput(backend); });
    m_mpp = std::move(mpp);
    LOGI("OpenIPC video uses Rockchip MPP {} hardware decoder", h265 ? "H.265" : "H.264");
    return true;
}

//===================================================================================
//===================================================================================
// Queues one access unit in MPP; the first one after opening carries the parameter
// sets in front in case the keyframe did not repeat them in-band.
void OpenIpcVideoDecoder::decodeMpp(const AccessUnit& unit, bool first)
{
    std::vector<uint8_t> with_parameters;
    const uint8_t* data = unit.data.data();
    size_t size = unit.data.size();
    if (first)
    {
        with_parameters.reserve(m_parameters.size() + size);
        with_parameters.insert(with_parameters.end(), m_parameters.begin(), m_parameters.end());
        with_parameters.insert(with_parameters.end(), unit.data.begin(), unit.data.end());
        data = with_parameters.data();
        size = with_parameters.size();
    }
    MppPacket packet = nullptr;
    if (mpp_packet_init(&packet, const_cast<uint8_t*>(data), size) != MPP_OK)
    {
        return;
    }
    // The output thread can be several frames behind. Tag the packet itself so
    // pictures before the seek target never flash on screen as it catches up.
    mpp_packet_set_pts(packet, m_preroll ? 1 : 0);
    const MPP_RET result = m_mpp->mpi->decode_put_packet(m_mpp->ctx, packet);
    mpp_packet_deinit(&packet);
    if (result != MPP_OK)
    {
        LOGW("Rockchip MPP dropped an OpenIPC access unit ({})", static_cast<int>(result));
    }
}

//===================================================================================
//===================================================================================
// Output thread: takes decoded NV12 pictures from MPP and publishes their DMA buffers to
// the renderer, which samples them in place. RGA, working straight from the buffer, makes
// the small RGB copy image stabilization analyses and a full RGB frame for a lens
// calibration capture; it converts every picture to RGB only when the GPU cannot import
// the buffers.
void OpenIpcVideoDecoder::runMppOutput(MppBackend& mpp)
{
    raiseToMppPriority();
    while (!mpp.stop.load())
    {
        MppFrame frame = nullptr;
        const MPP_RET result = mpp.mpi->decode_get_frame(mpp.ctx, &frame);
        if (result != MPP_OK || !frame)
        {
            continue;
        }
        if (mpp_frame_get_info_change(frame))
        {
            // MPP reports the stream geometry before the first picture. Frame buffers
            // come from a group this decoder owns; DRM buffers can be passed to RGA and
            // to EGL by fd.
            if (!mpp.group)
            {
                mpp.group = std::make_shared<MppGroupOwner>();
                mpp_buffer_group_get_internal(&mpp.group->group, MPP_BUFFER_TYPE_DRM);
                mpp.mpi->control(mpp.ctx, MPP_DEC_SET_EXT_BUF_GROUP, mpp.group->group);
            }
            else
            {
                mpp_buffer_group_clear(mpp.group->group);
            }
            mpp.mpi->control(mpp.ctx, MPP_DEC_SET_INFO_CHANGE_READY, nullptr);
            LOGI("Rockchip MPP stream {}x{} (stride {}x{})",
                 mpp_frame_get_width(frame), mpp_frame_get_height(frame),
                 mpp_frame_get_hor_stride(frame), mpp_frame_get_ver_stride(frame));
            mpp_frame_deinit(&frame);
            continue;
        }
        MppBuffer buffer = mpp_frame_get_buffer(frame);
        const int width = static_cast<int>(mpp_frame_get_width(frame));
        const int height = static_cast<int>(mpp_frame_get_height(frame));
        const MppFrameFormat format =
            static_cast<MppFrameFormat>(mpp_frame_get_fmt(frame) & MPP_FRAME_FMT_MASK);
        if (!buffer || mpp_frame_get_discard(frame) || mpp_frame_get_pts(frame) == 1 ||
            !m_attached.load() || width <= 0 || height <= 0)
        {
            mpp_frame_deinit(&frame);
            continue;
        }
        if (format != MPP_FMT_YUV420SP)
        {
            // 10-bit and other layouts would need another EGL / RGA source format.
            if (mpp.unsupported_frames++ == 0)
            {
                LOGE("Rockchip MPP output format {:#x} is not supported", static_cast<unsigned>(format));
            }
            mpp_frame_deinit(&frame);
            continue;
        }
        // Pictures with decode errors (references lost on the radio link) are still
        // shown, as the FFmpeg path and Android's MediaCodec do: a damaged picture
        // tells the pilot more than a frozen one.
        const int fd = mpp_buffer_get_fd(buffer);
        const int hor_stride = static_cast<int>(mpp_frame_get_hor_stride(frame));
        const int ver_stride = static_cast<int>(mpp_frame_get_ver_stride(frame));
        const rga_buffer_t src = wrapbuffer_fd_t(fd, width, height, hor_stride, ver_stride, RK_FORMAT_YCbCr_420_SP);
        const auto rga_failed = [&mpp](IM_STATUS status, const char* what)
        {
            if (status == IM_STATUS_SUCCESS)
            {
                return false;
            }
            if (mpp.rga_failures++ == 0)
            {
                LOGE("RGA NV12 to RGB {} failed: {}", what, imStrError_t(status));
            }
            return true;
        };
        const auto convert_full = [&]()
        {
            mpp.rgb.resize(static_cast<size_t>(width) * height * 3);
            rga_buffer_t dst = wrapbuffer_virtualaddr_t(mpp.rgb.data(), width, height, width, height,
                                                        RK_FORMAT_RGB_888);
            return !rga_failed(imcvtcolor_t(src, dst, RK_FORMAT_YCbCr_420_SP, RK_FORMAT_RGB_888,
                                            IM_COLOR_SPACE_DEFAULT, 1),
                               "conversion");
        };

        uint64_t frame_id = 0;
        {
            std::lock_guard<std::mutex> lock(m_stats_mutex);
            m_stats.width = width;
            m_stats.height = height;
            frame_id = ++m_stats.decoded_frames;
        }

        gs::stabilization::StabilizationTransform transform = {};
        int analysis_width = 0;
        int analysis_height = 0;
        bool analysed = false;
        if (gs::stabilization::isEnabled())
        {
            stabilizationAnalysisSize(width, height, analysis_width, analysis_height);
            mpp.analysis.resize(static_cast<size_t>(analysis_width) * analysis_height * 3);
            rga_buffer_t dst = wrapbuffer_virtualaddr_t(mpp.analysis.data(), analysis_width, analysis_height,
                                                        analysis_width, analysis_height, RK_FORMAT_RGB_888);
            analysed = !rga_failed(imresize_t(src, dst, 0, 0, INTER_LINEAR, 1), "downscale");
            if (analysed)
            {
                transform = estimateStabilization(mpp.analysis, analysis_width, analysis_height, width, height,
                                                  static_cast<uint32_t>(frame_id));
            }
        }
        else
        {
            gs::stabilization::resetRenderTrajectoryState();
        }

        // A lens calibration capture needs the picture as RGB.
        bool rgb_ready = false;
        if (gs::calibration::isCaptureRequested() && convert_full())
        {
            rgb_ready = true;
            gs::calibration::captureReadyRgbFrame(mpp.rgb.data(), mpp.rgb.size(), width, height, width * 3);
        }

        if (s_decoder.dmabufImportAvailable())
        {
            auto picture = std::make_shared<LinuxDmabufFrame>();
            picture->fd = fd;
            struct stat buffer_stat = {};
            picture->buffer_id = fstat(fd, &buffer_stat) == 0 ? static_cast<uint64_t>(buffer_stat.st_ino) : 0;
            picture->drm_format = kDrmFormatNv12;
            picture->width = width;
            picture->height = height;
            picture->squeezed = m_squeezed;
            picture->steady = m_spaced;
            picture->plane_offsets[0] = 0;
            picture->plane_pitches[0] = static_cast<uint32_t>(hor_stride);
            picture->plane_offsets[1] = static_cast<uint32_t>(hor_stride) * static_cast<uint32_t>(ver_stride);
            picture->plane_pitches[1] = static_cast<uint32_t>(hor_stride);
            switch (mpp_frame_get_colorspace(frame))
            {
            case MPP_FRAME_SPC_BT709:
                picture->color_space = LinuxDmabufFrame::ColorSpace::Bt709;
                break;
            case MPP_FRAME_SPC_BT470BG:
            case MPP_FRAME_SPC_SMPTE170M:
            case MPP_FRAME_SPC_FCC:
                picture->color_space = LinuxDmabufFrame::ColorSpace::Bt601;
                break;
            case MPP_FRAME_SPC_BT2020_NCL:
            case MPP_FRAME_SPC_BT2020_CL:
                picture->color_space = LinuxDmabufFrame::ColorSpace::Bt2020;
                break;
            default:
                // No colour description in the stream: HD video is BT.709 by convention.
                picture->color_space = height >= 720 ? LinuxDmabufFrame::ColorSpace::Bt709
                                                     : LinuxDmabufFrame::ColorSpace::Bt601;
                break;
            }
            picture->full_range = mpp_frame_get_color_range(frame) == MPP_FRAME_RANGE_JPEG;
            // The picture holds the MPP frame (and with it the buffer) and the group;
            // the renderer drops it once the GPU no longer reads the buffer.
            std::shared_ptr<MppGroupOwner> group = mpp.group;
            picture->owner = std::shared_ptr<void>(frame, [group](void* held) mutable
            {
                MppFrame held_frame = static_cast<MppFrame>(held);
                mpp_frame_deinit(&held_frame);
                group.reset();
            });
            frame = nullptr;
            s_decoder.publishDmabuf(std::move(picture), static_cast<uint32_t>(frame_id), transform);
        }
        else
        {
            const bool converted = rgb_ready || convert_full();
            mpp_frame_deinit(&frame);
            if (converted)
            {
                s_decoder.publishRgb(mpp.rgb, width, height, m_squeezed, static_cast<uint32_t>(frame_id), transform);
            }
        }

        if (analysed)
        {
            prepareNextStabilization(mpp.analysis, analysis_width, analysis_height);
        }
    }
}
#else
//===================================================================================
//===================================================================================
// Builds without Rockchip MPP always decode with FFmpeg.
bool OpenIpcVideoDecoder::openMpp(bool)
{
    return false;
}

//===================================================================================
//===================================================================================
// Never called: openMpp() always fails in builds without Rockchip MPP.
void OpenIpcVideoDecoder::decodeMpp(const AccessUnit&, bool)
{
}

//===================================================================================
//===================================================================================
// Never called: openMpp() always fails in builds without Rockchip MPP.
void OpenIpcVideoDecoder::runMppOutput(MppBackend&)
{
}
#endif
}
