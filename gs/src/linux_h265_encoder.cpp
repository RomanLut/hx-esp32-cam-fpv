#include "linux_h264_encoder.h"

#include <algorithm>
#include <utility>
#include <unistd.h>
#include <rockchip/rk_mpi.h>
#include <rockchip/rk_venc_cfg.h>

extern "C"
{
#include <libswscale/swscale.h>
}

#include "Log.h"
#include "gs_analog_decoder.h"
#include "gs_yuv_picture.h"

namespace gs
{
namespace
{

//===================================================================================
//===================================================================================
// Rockchip HEVC encoder. One input picture and one output packet at a time on the recorder thread.
class RockchipH265Encoder final : public IVideoEncoder
{
public:
    ~RockchipH265Encoder() override;
    bool isH265() const override { return true; }
    bool open(const Format& format, Output output) override;
    bool encode(const std::shared_ptr<std::vector<uint8_t>>& pixels, bool planes, uint32_t time_90k) override;
    bool finish() override;

private:
    bool configure();
    MppCtx m_ctx = nullptr;
    MppApi* m_api = nullptr;
    MppBuffer m_buffer = nullptr;
    MppFrame m_frame = nullptr;
    SwsContext* m_scale = nullptr;
    std::vector<uint8_t> m_narrow;
    Format m_format;
    int m_width = 0;
    int m_stride = 0;
    int m_rows = 0;
    Output m_output;
};

//===================================================================================
//===================================================================================
// Release resources even when opening the encoder failed partway through.
RockchipH265Encoder::~RockchipH265Encoder()
{
    finish();
}

//===================================================================================
//===================================================================================
// Create an encoder and an aligned NV12 input surface for the current video standard.
bool RockchipH265Encoder::open(const Format& format, Output output)
{
    finish();
    m_format = format;
    m_output = std::move(output);
    // GS reads anamorphic pixel shape only from AVC. Encode wide HEVC as square pixels
    // so the GS player and external players show the same 16:9 picture.
    m_width = format.squeezed ? analog::wideWidth(format.height) : format.width;
    m_stride = (m_width + 15) & ~15;
    m_rows = (format.height + 15) & ~15;
    if (m_width != format.width)
    {
        m_narrow.resize(planesSize(format.width, format.height));
        m_scale = sws_getContext(format.width, format.height, AV_PIX_FMT_NV12, m_width, format.height,
                                 AV_PIX_FMT_NV12, SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (!m_scale)
        {
            return false;
        }
    }
    // Without a limit a hanging encoder would hold the recorder, and with it the end of the mode, for ever. A picture takes
    // some milliseconds. MPP wants the limits before mpp_init(), in milliseconds.
    RK_S64 limit = 2000;
    if (mpp_create(&m_ctx, &m_api) != MPP_OK || m_api->control(m_ctx, MPP_SET_INPUT_TIMEOUT, &limit) != MPP_OK ||
        m_api->control(m_ctx, MPP_SET_OUTPUT_TIMEOUT, &limit) != MPP_OK || mpp_init(m_ctx, MPP_CTX_ENC, MPP_VIDEO_CodingHEVC) != MPP_OK ||
        !configure() || mpp_buffer_get(nullptr, &m_buffer, m_stride * m_rows * 3 / 2) != MPP_OK ||
        mpp_frame_init(&m_frame) != MPP_OK)
    {
        LOGE("Cannot initialize the Rockchip H.265 encoder");
        finish();
        return false;
    }
    mpp_frame_set_width(m_frame, m_width);
    mpp_frame_set_height(m_frame, format.height);
    mpp_frame_set_hor_stride(m_frame, m_stride);
    mpp_frame_set_ver_stride(m_frame, m_rows);
    mpp_frame_set_fmt(m_frame, MPP_FMT_YUV420SP);
    mpp_frame_set_buffer(m_frame, m_buffer);
    LOGI("Analog recording uses Rockchip MPP H.265 {}x{} at {:.2f} fps", m_width, format.height, format.fps.perSecond());
    return true;
}

//===================================================================================
//===================================================================================
// Use MPP's default IP reference structure and a random access picture every half second.
bool RockchipH265Encoder::configure()
{
    MppEncCfg cfg = nullptr;
    if (mpp_enc_cfg_init(&cfg) != MPP_OK)
    {
        return false;
    }
    bool ok = m_api->control(m_ctx, MPP_ENC_GET_CFG, cfg) == MPP_OK;
    const auto set = [&](const char* name, int value)
    {
        if (mpp_enc_cfg_set_s32(cfg, name, value) != MPP_OK)
        {
            LOGE("MPP H.265 rejected {}", name);
            ok = false;
        }
    };
    set("prep:width", m_width);
    set("prep:height", m_format.height);
    set("prep:hor_stride", m_stride);
    set("prep:ver_stride", m_rows);
    set("prep:format", MPP_FMT_YUV420SP);
    set("rc:mode", MPP_ENC_RC_MODE_CBR);
    set("rc:fps_in_flex", 0);
    set("rc:fps_in_num", static_cast<int>(m_format.fps.rate));
    set("rc:fps_in_denorm", static_cast<int>(m_format.fps.scale));
    set("rc:fps_out_flex", 0);
    set("rc:fps_out_num", static_cast<int>(m_format.fps.rate));
    set("rc:fps_out_denorm", static_cast<int>(m_format.fps.scale));
    set("rc:gop", std::max(1, m_format.fps.rounded() / 2));
    set("rc:drop_mode", MPP_ENC_RC_DROP_FRM_DISABLED);
    const int bitrate = std::clamp(m_width * m_format.height * m_format.fps.rounded() / 5, 1200000, 6000000);
    set("rc:bps_target", bitrate);
    set("rc:bps_min", bitrate * 15 / 16);
    set("rc:bps_max", bitrate * 17 / 16);
    ok = ok && m_api->control(m_ctx, MPP_ENC_SET_CFG, cfg) == MPP_OK;
    mpp_enc_cfg_deinit(cfg);
    MppEncHeaderMode headers = MPP_ENC_HEADER_MODE_EACH_IDR;
    return ok && m_api->control(m_ctx, MPP_ENC_SET_HEADER_MODE, &headers) == MPP_OK;
}

//===================================================================================
//===================================================================================
// Copy the picture into MPP memory and hand one complete Annex B access unit to the muxer.
bool RockchipH265Encoder::encode(const std::shared_ptr<std::vector<uint8_t>>& pixels, bool planes, uint32_t time_90k)
{
    auto* y = static_cast<uint8_t*>(mpp_buffer_get_ptr(m_buffer));
    auto* uv = y + m_stride * m_rows;
    const int width = m_format.width;
    const int height = m_format.height;
    // Radxa's swscale cannot set the YUV range for NV12 scaling. Convert to
    // limited range first, with the same conversion used for 4:3 recordings.
    auto* luma = m_scale ? m_narrow.data() : y;
    auto* chroma = m_scale ? luma + width * height : uv;
    const int stride = m_scale ? width : m_stride;
    if (planes)
    {
        copyYuvRows(planesPicture(pixels, width, height), 0, height, YuvChange::toLimitedRange(), luma, chroma, stride);
    }
    else
    {
        convertRgbaToNv12(pixels->data(), width, height, luma, chroma, stride);
    }
    if (m_scale)
    {
        const uint8_t* src[4] = {luma, chroma};
        const int pitch[4] = {width, width};
        uint8_t* dst[4] = {y, uv};
        const int out_pitch[4] = {m_stride, m_stride};
        if (sws_scale(m_scale, src, pitch, 0, height, dst, out_pitch) != height)
        {
            LOGE("Cannot widen the NV12 recording");
            return false;
        }
    }
    mpp_frame_set_pts(m_frame, time_90k);
    if (m_api->encode_put_frame(m_ctx, m_frame) != MPP_OK)
    {
        return false;
    }
    MppPacket packet = nullptr;
    const MPP_RET result = m_api->encode_get_packet(m_ctx, &packet);
    const bool ok = result == MPP_OK && packet && mpp_packet_get_length(packet) > 0;
    if (ok)
    {
        m_output(static_cast<const uint8_t*>(mpp_packet_get_pos(packet)), mpp_packet_get_length(packet), time_90k);
    }
    if (packet)
    {
        mpp_packet_deinit(&packet);
    }
    return ok;
}

//===================================================================================
//===================================================================================
// Each encode call consumes its packet before returning, so there are no delayed B pictures.
bool RockchipH265Encoder::finish()
{
    if (m_ctx)
    {
        mpp_destroy(m_ctx);
        m_ctx = nullptr;
    }
    if (m_frame)
    {
        mpp_frame_deinit(&m_frame);
    }
    if (m_buffer)
    {
        mpp_buffer_put(m_buffer);
        m_buffer = nullptr;
    }
    sws_freeContext(m_scale);
    m_scale = nullptr;
    m_output = {};
    return true;
}

}

//===================================================================================
//===================================================================================
// Leave the existing V4L2 and JPEG choices available on systems without an MPP encoder.
std::unique_ptr<IVideoEncoder> createRockchipH265Encoder()
{
    if (access("/dev/mpp_service", R_OK | W_OK) != 0 || mpp_check_support_format(MPP_CTX_ENC, MPP_VIDEO_CodingHEVC) != MPP_OK)
    {
        return nullptr;
    }
    return std::make_unique<RockchipH265Encoder>();
}

}
