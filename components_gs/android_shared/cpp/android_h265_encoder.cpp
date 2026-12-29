#include "android_h265_encoder.h"

#include <algorithm>
#include <chrono>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <utility>

#include "Log.h"
#include "gs_analog_decoder.h"
#include "gs_yuv_picture.h"

namespace gs
{
namespace
{

constexpr int kI420 = 19;
constexpr int kNv12 = 21;
constexpr int64_t kPollUs = 5000;
constexpr auto kCodecWait = std::chrono::seconds(2);

//===================================================================================
//===================================================================================
// Feed the Android hardware codec on the existing recorder worker. No camera or
// renderer thread waits for an input buffer, output picture or MP4 write.
class AndroidH265Encoder final : public IVideoEncoder
{
public:
    AndroidH265Encoder(std::string name, bool planar) : m_name(std::move(name)), m_planar(planar)
    {
    }

    ~AndroidH265Encoder() override
    {
        close();
    }

    bool isH265() const override { return true; }
    bool open(const Format& format, Output output) override;
    bool encode(const std::shared_ptr<std::vector<uint8_t>>& pixels, bool planes, uint32_t time_90k) override;
    bool finish() override;

private:
    ssize_t takeInput();
    bool drain(int64_t wait_us);
    void close();

    const std::string m_name;
    const bool m_planar;
    AMediaCodec* m_codec = nullptr;
    Format m_format;
    int m_width = 0;
    Output m_output;
    std::vector<uint8_t> m_wide;
    std::vector<uint8_t> m_uv;
    bool m_eos = false;
};

//===================================================================================
//===================================================================================
// Configure HEVC Main with frequent random access pictures and no frame reordering.
bool AndroidH265Encoder::open(const Format& format, Output output)
{
    m_format = format;
    m_width = format.squeezed ? analog::wideWidth(format.height) : format.width;
    m_output = std::move(output);
    m_eos = false;
    m_codec = AMediaCodec_createCodecByName(m_name.c_str());
    if (!m_codec)
    {
        LOGE("Cannot create analog encoder {}", m_name);
        return false;
    }
    AMediaFormat* video = AMediaFormat_new();
    AMediaFormat_setString(video, AMEDIAFORMAT_KEY_MIME, "video/hevc");
    AMediaFormat_setInt32(video, AMEDIAFORMAT_KEY_WIDTH, m_width);
    AMediaFormat_setInt32(video, AMEDIAFORMAT_KEY_HEIGHT, format.height);
    AMediaFormat_setInt32(video, AMEDIAFORMAT_KEY_COLOR_FORMAT, m_planar ? kI420 : kNv12);
    AMediaFormat_setInt32(video, AMEDIAFORMAT_KEY_FRAME_RATE, format.fps.rounded());
    AMediaFormat_setInt32(video, AMEDIAFORMAT_KEY_BIT_RATE, std::clamp(m_width * format.height * format.fps.rounded() / 5, 1200000, 6000000));
    AMediaFormat_setInt32(video, AMEDIAFORMAT_KEY_I_FRAME_INTERVAL, 1);
    AMediaFormat_setInt32(video, "max-bframes", 0);
    AMediaFormat_setInt32(video, "color-range", 2);    // Limited range.
    AMediaFormat_setInt32(video, "color-standard", 4); // BT.601 NTSC.
    media_status_t status = AMediaCodec_configure(m_codec, video, nullptr, nullptr, AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
    AMediaFormat_delete(video);
    if (status == AMEDIA_OK)
    {
        status = AMediaCodec_start(m_codec);
    }
    if (status != AMEDIA_OK)
    {
        LOGE("Cannot start {} at {}x{} {:.2f} fps: {}", m_name, m_width, format.height, format.fps.perSecond(), static_cast<int>(status));
        AMediaCodec_delete(m_codec);
        m_codec = nullptr;
        return false;
    }
    LOGI("Analog recording uses {} H.265 {}x{} at {:.2f} fps", m_name, m_width, format.height, format.fps.perSecond());
    return true;
}

//===================================================================================
//===================================================================================
// Release encoded pictures while waiting, since a full output queue stalls codec input.
ssize_t AndroidH265Encoder::takeInput()
{
    const auto deadline = std::chrono::steady_clock::now() + kCodecWait;
    while (std::chrono::steady_clock::now() < deadline)
    {
        if (!drain(0))
        {
            return -1;
        }
        const ssize_t index = AMediaCodec_dequeueInputBuffer(m_codec, kPollUs);
        if (index != AMEDIACODEC_INFO_TRY_AGAIN_LATER)
        {
            return index;
        }
    }
    return -1;
}

//===================================================================================
//===================================================================================
// Convert the analog picture directly into the codec buffer, widening 16:9 recordings
// to square pixels so players do not need an aspect ratio override.
bool AndroidH265Encoder::encode(const std::shared_ptr<std::vector<uint8_t>>& pixels, bool planes, uint32_t time_90k)
{
    const ssize_t index = takeInput();
    if (index < 0)
    {
        return false;
    }
    const int height = m_format.height;
    const size_t area = static_cast<size_t>(m_width) * height;
    const size_t size = area * 3 / 2;
    size_t capacity = 0;
    uint8_t* y = AMediaCodec_getInputBuffer(m_codec, index, &capacity);
    if (!y || capacity < size)
    {
        LOGE("HEVC input buffer has {} bytes, expected {}", capacity, size);
        return false;
    }
    if (m_planar)
    {
        m_uv.resize(area / 2);
    }
    uint8_t* uv = m_planar ? m_uv.data() : y + area;
    if (planes && !m_format.squeezed)
    {
        copyYuvRows(planesPicture(pixels, m_width, height), 0, height, YuvChange::toLimitedRange(), y, uv, m_width);
    }
    else
    {
        const uint8_t* rgba = pixels->data();
        if (m_format.squeezed)
        {
            std::vector<uint8_t> converted;
            if (planes)
            {
                converted.resize(static_cast<size_t>(m_format.width) * height * 4);
                convertYuvRows(planesPicture(pixels, m_format.width, height), 0, height, {}, true, converted.data());
                rgba = converted.data();
            }
            m_wide.resize(area * 4);
            analog::widenPicture(rgba, m_format.width, height, m_wide.data());
            rgba = m_wide.data();
        }
        convertRgbaToNv12(rgba, m_width, height, y, uv, m_width);
    }
    if (m_planar)
    {
        for (size_t i = 0; i < area / 4; ++i)
        {
            y[area + i] = uv[2 * i];
            y[area + area / 4 + i] = uv[2 * i + 1];
        }
    }
    const uint64_t pts_us = (uint64_t{time_90k} * 100 + 4) / 9;
    return AMediaCodec_queueInputBuffer(m_codec, index, 0, size, pts_us, 0) == AMEDIA_OK && drain(0);
}

//===================================================================================
//===================================================================================
// Pass both the Annex-B codec configuration and complete pictures to the GS muxer.
bool AndroidH265Encoder::drain(int64_t wait_us)
{
    while (!m_eos)
    {
        AMediaCodecBufferInfo info = {};
        const ssize_t index = AMediaCodec_dequeueOutputBuffer(m_codec, &info, wait_us);
        if (index == AMEDIACODEC_INFO_TRY_AGAIN_LATER)
        {
            return true;
        }
        if (index == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED || index == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED)
        {
            continue;
        }
        if (index < 0)
        {
            return false;
        }
        size_t capacity = 0;
        const uint8_t* data = AMediaCodec_getOutputBuffer(m_codec, index, &capacity);
        const bool valid = info.size == 0 || (data && info.offset >= 0 && info.size > 0 &&
                                             static_cast<size_t>(info.offset) + info.size <= capacity);
        if (valid && info.size > 0)
        {
            const uint32_t time_90k = static_cast<uint32_t>((info.presentationTimeUs * 9 + 50) / 100);
            m_output(data + info.offset, info.size, time_90k);
        }
        m_eos = (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0;
        if (AMediaCodec_releaseOutputBuffer(m_codec, index, false) != AMEDIA_OK || !valid)
        {
            return false;
        }
        wait_us = 0;
    }
    return true;
}

//===================================================================================
//===================================================================================
// Flush delayed frames before the recorder patches the MP4 duration and closes the file.
bool AndroidH265Encoder::finish()
{
    if (!m_codec)
    {
        return true;
    }
    const ssize_t index = takeInput();
    const auto deadline = std::chrono::steady_clock::now() + kCodecWait;
    if (index >= 0 && AMediaCodec_queueInputBuffer(m_codec, index, 0, 0, 0, AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) == AMEDIA_OK)
    {
        while (!m_eos && std::chrono::steady_clock::now() < deadline && drain(kPollUs))
        {
        }
    }
    close();
    return m_eos;
}

//===================================================================================
//===================================================================================
// Release the hardware instance on stop, mode change or error.
void AndroidH265Encoder::close()
{
    if (m_codec)
    {
        AMediaCodec_stop(m_codec);
        AMediaCodec_delete(m_codec);
        m_codec = nullptr;
    }
}

}

//===================================================================================
//===================================================================================
// Defer opening the hardware until the first recorded picture supplies its format.
std::unique_ptr<IVideoEncoder> createAndroidH265Encoder(const std::string& name, bool planar)
{
    return std::make_unique<AndroidH265Encoder>(name, planar);
}

}
