#include "gs_spectrum_screen.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <GLES2/gl2.h>

#include "gs_screen_painter.h"
#include "gs_shared_state.h"
#include "gs_spectrum_model.h"
#include "gs_spectrum_still.h"
#include "imgui.h"

namespace gs::imgui
{
namespace
{

using gs::spectrum::Band;
using gs::spectrum::ChannelRow;
using gs::spectrum::ChannelState;
using gs::spectrum::Signal;
using gs::spectrum::SignalKind;
using gs::spectrum::SpectrumSnapshot;

constexpr float kPanelTop = 78.0f;
constexpr float kPanelBottom = 632.0f;
constexpr float kScaleRoom = 62.0f;
constexpr float kNamesY = 100.0f;
constexpr float kNameHeight = 27.0f;
constexpr float kCurveTop = 128.0f;
constexpr float kCurveHeight = 124.0f;
constexpr float kCurveRangeDb = 42.0f;
constexpr float kWaterfallTop = 258.0f;
constexpr float kRowHeight = 27.0f;
constexpr float kCellHeight = 25.0f;
constexpr float kCellSize = 17.0f;
// Below the waterfall: the frequencies, the channel rows and a margin.
constexpr float kFrequencyRoom = 25.0f;
constexpr float kBelowRows = 6.0f;

constexpr float kCardWidth = 340.0f;
constexpr float kCardHeight = 250.0f;
constexpr float kPictureWidth = 256.0f;
constexpr float kPictureHeight = 192.0f;

constexpr ImU32 kColorCurveField = IM_COL32(79, 195, 174, 102);
constexpr ImU32 kColorHold = IM_COL32(255, 255, 255, 140);
// A warm brown gray: the noise in the waterfall is nearly black and teal.
constexpr ImU32 kColorCard = IM_COL32(84, 74, 58, 255);
constexpr ImU32 kColorChip = IM_COL32(255, 255, 255, 36);
constexpr ImU32 kColorTakenField = IM_COL32(232, 80, 79, 153);
constexpr ImU32 kColorNearField = IM_COL32(240, 146, 60, 115);

//===================================================================================
//===================================================================================
// A picture made from measurements, renewed when the measurements change.
struct DataTexture
{
    GLuint id = 0;
    uint32_t revision = 0;
    std::vector<uint8_t> rgba;

    void upload(int width, int height)
    {
        GLint bound = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
        const bool created = id == 0;
        if (created)
        {
            glGenTextures(1, &id);
        }
        glBindTexture(GL_TEXTURE_2D, id);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        if (created)
        {
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
        }
        else
        {
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
        }
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(bound));
    }

    ImTextureID imguiId() const
    {
        return reinterpret_cast<ImTextureID>(static_cast<intptr_t>(id));
    }
};

// Used by the render thread only.
DataTexture s_waterfall;
DataTexture s_still;

//===================================================================================
//===================================================================================
// Colors of the waterfall for every level byte: noise nearly black, then teal, orange, red
// and white for the strongest.
const std::array<std::array<uint8_t, 4>, 256>& waterfallColors()
{
    static const auto s_colors = []()
    {
        constexpr std::array<std::array<float, 3>, 6> kStops = {{
            {9, 13, 17}, {14, 52, 60}, {79, 195, 174}, {240, 170, 70}, {232, 80, 79}, {255, 235, 215}}};
        constexpr float kFromDb = 3.0f;
        constexpr float kToDb = 40.0f;
        std::array<std::array<uint8_t, 4>, 256> colors;
        for (int byte = 0; byte < 256; byte++)
        {
            const float db = static_cast<float>(byte) / gs::spectrum::kLevelsPerDb;
            const float place = std::clamp((db - kFromDb) / (kToDb - kFromDb), 0.0f, 0.999f) * (kStops.size() - 1);
            const size_t stop = static_cast<size_t>(place);
            const float part = place - static_cast<float>(stop);
            for (size_t n = 0; n < 3; n++)
            {
                colors[byte][n] = static_cast<uint8_t>(kStops[stop][n] * (1.0f - part) + kStops[stop + 1][n] * part);
            }
            colors[byte][3] = 255;
        }
        return colors;
    }();
    return s_colors;
}

//===================================================================================
//===================================================================================
// Draws the spectrum screen in design units.
class SpectrumPainter : private ScreenPainter
{
public:
    SpectrumPainter(ImDrawList& draw_list, float width, float height, const SpectrumSnapshot& state)
        : ScreenPainter(draw_list, width, height),
          m_state(state),
          m_from(gs::spectrum::bandInfo(state.band).from_mhz),
          m_to(gs::spectrum::bandInfo(state.band).to_mhz),
          m_left(kMargin + kScaleRoom),
          m_plot(m_width - kScaleRoom - kPadding)
    {
        if (state.target >= 0 && state.target < static_cast<int>(state.signals.size()))
        {
            m_target = &state.signals[static_cast<size_t>(state.target)];
        }
    }

    void draw()
    {
        drawTitle();
        rect(kMargin, kPanelTop, m_width, kPanelBottom - kPanelTop, kColorPanel);
        const std::vector<ChannelRow>& rows = gs::spectrum::channelRows(m_state.band);
        const float rows_top = kPanelBottom - kBelowRows - kRowHeight * static_cast<float>(rows.size());
        const float waterfall_height = rows_top - kFrequencyRoom - kWaterfallTop;
        drawScale();
        drawWaterfall(waterfall_height);
        drawTargetColumn();
        drawCurves();
        if (m_target != nullptr)
        {
            frame(edge(*m_target, -1), kWaterfallTop, edge(*m_target, 1) - edge(*m_target, -1), waterfall_height);
        }
        drawSignalNames();
        drawFrequencies(rows_top - kFrequencyRoom * 0.5f);
        for (size_t n = 0; n < rows.size(); n++)
        {
            drawChannelRow(rows[n], rows_top + kRowHeight * static_cast<float>(n));
        }
        drawFooter();
        if (m_target != nullptr && m_target->kind == SignalKind::Analog)
        {
            drawCard();
        }
    }

private:
    float x(float mhz) const
    {
        return m_left + (mhz - m_from) / (m_to - m_from) * m_plot;
    }

    // Left (-1) or right (1) edge of the frame around a signal.
    float edge(const Signal& signal, int side) const
    {
        const float place = x(signal.mhz + static_cast<float>(side) * signal.width_mhz * 0.5f) + 4.0f * static_cast<float>(side);
        return std::clamp(place, m_left, m_left + m_plot);
    }

    void frame(float left, float top, float width, float height)
    {
        constexpr float kLine = 3.0f;
        rect(left, top, width, kLine, kColorYellow);
        rect(left, top + height - kLine, width, kLine, kColorYellow);
        rect(left, top, kLine, height, kColorYellow);
        rect(left + width - kLine, top, kLine, height, kColorYellow);
    }

    // A key and what it does, for the title bar.
    struct KeyHint
    {
        // Name of the key, or directions of its arrow icons: u, d, l, r.
        std::string key;
        bool arrows;
        std::string action;
    };

    std::vector<KeyHint> keyHints() const
    {
        // In the order of their importance: the last ones are left out where they do not fit.
        std::vector<KeyHint> hints;
#if defined(GS_VOLUME_BUTTONS)
        hints.push_back({"Vol-", false, "menu"});
        if (m_state.bands.size() > 1)
        {
            hints.push_back({"Vol+", false, "band"});
        }
        hints.push_back({"hold Vol+", false, "next signal"});
        hints.push_back({"hold Vol-", false, "previous signal"});
#else
        hints.push_back({"u", true, "menu"});
        if (m_state.bands.size() > 1)
        {
            hints.push_back({"d", true, "band"});
        }
        hints.push_back({"lr", true, "signal"});
#endif
        return hints;
    }

    static constexpr float kArrowSize = 12.0f;
    static constexpr float kArrowGap = 4.0f;

    float keyWidth(const KeyHint& hint) const
    {
        const float arrows = static_cast<float>(hint.key.size());
        return hint.arrows ? arrows * kArrowSize + (arrows - 1.0f) * kArrowGap : textWidth(hint.key, kTextSize);
    }

    float hintWidth(const KeyHint& hint) const
    {
        return keyWidth(hint) + 7.0f + textWidth(hint.action, kTextSize);
    }

    // A filled triangle in a square of kArrowSize.
    void drawArrow(char direction, float left, float middle)
    {
        const float dx = direction == 'l' ? -1.0f : direction == 'r' ? 1.0f : 0.0f;
        const float dy = direction == 'u' ? -1.0f : direction == 'd' ? 1.0f : 0.0f;
        constexpr float kHalf = kArrowSize * 0.5f;
        const float x = left + kHalf;
        const auto point = [&](float along, float across)
        {
            return ImVec2((x + dx * along - dy * across) * m_scale, (middle + dy * along + dx * across) * m_scale);
        };
        m_draw_list.AddTriangleFilled(point(kHalf - 1.0f, 0.0f),
                                      point(1.0f - kHalf, kHalf),
                                      point(1.0f - kHalf, -kHalf),
                                      kColorYellow);
    }

    // Name of the screen, the keys and the bands.
    void drawTitle()
    {
        const float middle = kTitleY + kTitleHeight * 0.5f;
        rect(kMargin, kTitleY, m_width, kTitleHeight, kColorTitle);
        text("Spectrum", kMargin + kPadding, middle, kTitleSize, kColorYellow);

        float right = kMargin + m_width - 6.0f;
        for (size_t n = m_state.bands.size(); n-- > 0;)
        {
            const bool shown = m_state.bands[n] == m_state.band;
            const std::string name = gs::spectrum::bandInfo(m_state.bands[n]).name;
            const float width = textWidth(name, kTextSize) + 20.0f;
            right -= width;
            rect(right, kTitleY + 5.0f, width, kTitleHeight - 10.0f, shown ? kColorYellow : kColorChip);
            text(name, right + width * 0.5f, middle, kTextSize, shown ? kColorOnYellow : kColorText, Align::Center);
            right -= 8.0f;
        }

        constexpr float kHintGap = 22.0f;
        const float room = right - 14.0f - (kMargin + kPadding + textWidth("Spectrum", kTitleSize) + 20.0f);
        std::vector<KeyHint> hints = keyHints();
        const auto total = [&]()
        {
            float width = -kHintGap;
            for (const KeyHint& hint : hints)
            {
                width += hintWidth(hint) + kHintGap;
            }
            return width;
        };
        while (!hints.empty() && total() > room)
        {
            hints.pop_back();
        }
        float left = right - 14.0f - total();
        for (const KeyHint& hint : hints)
        {
            if (hint.arrows)
            {
                for (size_t n = 0; n < hint.key.size(); n++)
                {
                    drawArrow(hint.key[n], left + static_cast<float>(n) * (kArrowSize + kArrowGap), middle);
                }
            }
            else
            {
                text(hint.key, left, middle, kTextSize, kColorYellow);
            }
            text(hint.action, left + keyWidth(hint) + 7.0f, middle, kTextSize, kColorDim);
            left += hintWidth(hint) + kHintGap;
        }
    }

    void drawScale()
    {
        for (const int db : {10, 20, 30, 40})
        {
            const float y = kCurveTop + kCurveHeight * (1.0f - static_cast<float>(db) / kCurveRangeDb);
            rect(m_left, y, m_plot, 1.0f, kColorGrid);
            text(std::to_string(db) + " dB", m_left - 8.0f, y, kSmallSize, kColorDim, Align::Right);
        }
        rect(m_left, kCurveTop + kCurveHeight, m_plot, 2.0f, kColorBase);
    }

    void drawTargetColumn()
    {
        if (m_target != nullptr)
        {
            const float left = edge(*m_target, -1);
            rect(left, kNamesY + 12.0f, edge(*m_target, 1) - left, kPanelBottom - kNamesY - 16.0f, kColorYellowColumn);
        }
    }

    // The mean level as a filled curve, the highest recent one as a thin line above.
    void drawCurves()
    {
        const int count = static_cast<int>(m_state.average.size());
        if (count < 2 || m_state.peak.size() != m_state.average.size())
        {
            return;
        }
        const float base = pixel(kCurveTop + kCurveHeight);
        const auto point = [&](const std::vector<float>& levels, int n)
        {
            const float level = (levels[std::max(n - 1, 0)] + levels[n] + levels[std::min(n + 1, count - 1)]) / 3.0f;
            return ImVec2((m_left + m_plot * (static_cast<float>(n) + 0.5f) / static_cast<float>(count)) * m_scale,
                          (kCurveTop + kCurveHeight * (1.0f - std::clamp(level / kCurveRangeDb, 0.0f, 1.0f))) * m_scale);
        };
        std::vector<ImVec2> mean(static_cast<size_t>(count));
        std::vector<ImVec2> peak(static_cast<size_t>(count));
        for (int n = 0; n < count; n++)
        {
            mean[static_cast<size_t>(n)] = point(m_state.average, n);
            peak[static_cast<size_t>(n)] = point(m_state.peak, n);
        }

        m_draw_list.PrimReserve((count - 1) * 6, count * 2);
        const ImVec2 white = ImGui::GetFontTexUvWhitePixel();
        const unsigned int first = m_draw_list._VtxCurrentIdx;
        for (const ImVec2& place : mean)
        {
            m_draw_list.PrimWriteVtx(place, white, kColorCurveField);
            m_draw_list.PrimWriteVtx(ImVec2(place.x, base), white, kColorCurveField);
        }
        for (int n = 0; n + 1 < count; n++)
        {
            const unsigned int corner = first + static_cast<unsigned int>(n) * 2;
            for (const unsigned int offset : {0u, 1u, 2u, 2u, 1u, 3u})
            {
                m_draw_list.PrimWriteIdx(static_cast<ImDrawIdx>(corner + offset));
            }
        }
        m_draw_list.AddPolyline(peak.data(), count, kColorHold, 0, 1.5f * m_scale);
        m_draw_list.AddPolyline(mean.data(), count, kColorQuiet, 0, 2.5f * m_scale);
    }

    void drawWaterfall(float height)
    {
        text("now", m_left - 8.0f, kWaterfallTop + 10.0f, kSmallSize, kColorDim, Align::Right);
        text("1 min", m_left - 8.0f, kWaterfallTop + height - 10.0f, kSmallSize, kColorDim, Align::Right);
        if (m_state.waterfall.size() != static_cast<size_t>(gs::spectrum::kColumns) * gs::spectrum::kRows)
        {
            return;
        }
        if (s_waterfall.id == 0 || s_waterfall.revision != m_state.revision)
        {
            const auto& colors = waterfallColors();
            s_waterfall.rgba.resize(m_state.waterfall.size() * 4);
            for (size_t n = 0; n < m_state.waterfall.size(); n++)
            {
                std::copy_n(colors[m_state.waterfall[n]].begin(), 4, s_waterfall.rgba.begin() + n * 4);
            }
            s_waterfall.upload(gs::spectrum::kColumns, gs::spectrum::kRows);
            s_waterfall.revision = m_state.revision;
        }
        m_draw_list.AddImage(s_waterfall.imguiId(),
                             ImVec2(pixel(m_left), pixel(kWaterfallTop)),
                             ImVec2(pixel(m_left + m_plot), pixel(kWaterfallTop + height)));
    }

    // The names of close signals would overlap: the target's comes first, then those of video
    // systems, then the strongest. A name that does not fit moves aside a little or is left out.
    void drawSignalNames()
    {
        std::vector<const Signal*> order;
        for (const Signal& signal : m_state.signals)
        {
            order.push_back(&signal);
        }
        std::sort(order.begin(),
                  order.end(),
                  [this](const Signal* a, const Signal* b)
                  {
                      const auto rank = [this](const Signal* signal)
                      {
                          const bool video = signal->kind == SignalKind::Analog || signal->kind == SignalKind::Avatar ||
                                             signal->kind == SignalKind::Dji || signal->kind == SignalKind::HdZero ||
                                             signal->kind == SignalKind::Esp32 || signal->kind == SignalKind::OpenIpc;
                          return signal == m_target ? 0 : video ? 1 : 2;
                      };
                      return rank(a) != rank(b) ? rank(a) < rank(b) : a->level_db > b->level_db;
                  });
        std::vector<ImVec2> taken;
        for (const Signal* signal : order)
        {
            const std::string name = gs::spectrum::signalKindName(signal->kind);
            const float width = textWidth(name, kTextSize) + 16.0f;
            const float wanted = std::clamp(x(signal->mhz) - width * 0.5f, kMargin, kMargin + m_width - width);
            std::vector<float> places = {wanted};
            for (const ImVec2& other : taken)
            {
                places.push_back(other.x - width);
                places.push_back(other.y);
            }
            std::optional<float> best;
            for (const float place : places)
            {
                const bool fits = std::abs(place - wanted) <= width * 0.6f && place >= kMargin &&
                                  place + width <= kMargin + m_width &&
                                  std::none_of(taken.begin(),
                                               taken.end(),
                                               [&](const ImVec2& other)
                                               {
                                                   return place < other.y && place + width > other.x;
                                               });
                if (fits && (!best || std::abs(place - wanted) < std::abs(*best - wanted)))
                {
                    best = place;
                }
            }
            if (!best)
            {
                continue;
            }
            const float left = *best;
            taken.push_back(ImVec2(left, left + width));
            const bool target = signal == m_target;
            if (target)
            {
                rect(left, kNamesY - kNameHeight * 0.5f, width, kNameHeight, kColorYellow);
            }
            text(name, left + width * 0.5f, kNamesY, kTextSize, target ? kColorOnYellow : kColorText, Align::Center);
        }
    }

    void drawFrequencies(float y)
    {
        text("MHz", m_left - 8.0f, y, kSmallSize, kColorDim, Align::Right);
        const float width = textWidth("5650", kSmallSize) + 12.0f;
        float step = 10.0f;
        for (const float wider : {20.0f, 50.0f, 100.0f, 200.0f})
        {
            if (step / (m_to - m_from) * m_plot < width)
            {
                step = wider;
            }
        }
        for (float mhz = std::ceil(m_from / step) * step; mhz <= m_to; mhz += step)
        {
            if (x(mhz) - width * 0.5f > m_left - 8.0f && x(mhz) + width * 0.5f < kMargin + m_width)
            {
                text(std::to_string(static_cast<int>(mhz)), x(mhz), y, kSmallSize, kColorDim, Align::Center);
            }
        }
    }

    // Channels at their frequencies, colored by whether they are free, gray when nothing is
    // measured. Where a name does not fit, the color alone remains.
    void drawChannelRow(const ChannelRow& row, float y)
    {
        const float middle = y + kCellHeight * 0.5f;
        text(row.name, m_left - 8.0f, middle, kCellSize, kColorText, Align::Right);
        float gap = m_to - m_from;
        for (size_t n = 0; n + 1 < row.channels.size(); n++)
        {
            gap = std::min(gap, std::abs(row.channels[n + 1].mhz - row.channels[n].mhz));
        }
        const float half = std::min(row.wifi ? 35.0f : 24.0f, gap / (m_to - m_from) * m_plot * 0.5f - 1.5f);
        for (const ChannelRow::Channel& channel : row.channels)
        {
            const float left = std::max(x(channel.mhz) - half, m_left);
            const float right = std::min(x(channel.mhz) + half, m_left + m_plot);
            const bool target = m_target != nullptr && usesChannel(*m_target, row, channel);
            const ChannelState state = gs::spectrum::channelState(channel.mhz, row.wifi, m_state.signals);
            const ImU32 color = !m_state.listening              ? kColorChip
                                : target                        ? kColorYellow
                                : state == ChannelState::Taken ? kColorTakenField
                                : state == ChannelState::Near  ? kColorNearField
                                                               : kColorQuietField;
            rect(left, y, right - left, kCellHeight, color);
            if (textWidth(channel.name, kCellSize) <= right - left)
            {
                text(channel.name,
                     (left + right) * 0.5f,
                     middle,
                     kCellSize,
                     target ? kColorOnYellow : kColorText,
                     Align::Center);
            }
        }
    }

    static bool usesChannel(const Signal& signal, const ChannelRow& row, const ChannelRow::Channel& channel)
    {
        return signal.channel == (row.wifi ? "Wi-Fi " + channel.name : channel.name);
    }

    static std::string whole(float value)
    {
        return std::to_string(static_cast<int>(std::lround(value)));
    }

    static std::string receptionText(const Signal& signal)
    {
        switch (signal.reception)
        {
        case gs::spectrum::Reception::Good:
            return "good reception";
        case gs::spectrum::Reception::Weak:
            return "weak reception";
        case gs::spectrum::Reception::Unknown:
            break;
        }
        return {};
    }

    static const char* standard(const Signal& signal)
    {
        return signal.pal ? "PAL" : "NTSC";
    }

    void drawFooter()
    {
        const float middle = kFooterY + kFooterHeight * 0.5f;
        float left = kMargin + kPadding;
        rect(kMargin, kFooterY, m_width, kFooterHeight, kColorPanel);
        if (!m_state.listening)
        {
            text(m_state.message.empty() ? "Waiting for the Wi-Fi adapter..." : m_state.message,
                 left, middle, kTextSize, kColorYellow);
            return;
        }
        if (m_target == nullptr)
        {
            text("No signals found in this band", left, middle, kTextSize, kColorDim);
            return;
        }
        const std::string name = gs::spectrum::signalKindName(m_target->kind);
        text(name, left, middle, 20.0f, kColorYellow);
        left += textWidth(name, 20.0f) + 20.0f;
        const bool analog = m_target->kind == SignalKind::Analog;
        const std::vector<std::string> details = {m_target->channel,
                                                  whole(m_target->mhz) + " MHz",
                                                  analog ? standard(*m_target) : whole(m_target->width_mhz) + " MHz wide",
                                                  whole(m_target->level_db) + " dB",
                                                  receptionText(*m_target)};
        for (const std::string& detail : details)
        {
            const float width = textWidth(detail, kTextSize);
            if (detail.empty() || left + width > kMargin + m_width - kPadding)
            {
                continue;
            }
            text(detail, left, middle, kTextSize, kColorText);
            left += width + 16.0f;
        }
    }

    // Picture of the analog signal, on the side away from it. It starts below the level graph,
    // which stays visible, and covers the waterfall and most channel rows.
    void drawCard()
    {
        const bool target_right = x(m_target->mhz) > m_left + m_plot * 0.5f;
        const float left = target_right ? m_left + 8.0f : m_left + m_plot - 8.0f - kCardWidth;
        const float top = kWaterfallTop + 8.0f + 3.0f * kRowHeight;
        rect(left, top, kCardWidth, kCardHeight, kColorCard);
        const float picture_x = left + 10.0f;
        const float picture_y = top + 10.0f;
        constexpr size_t kPixels = static_cast<size_t>(gs::spectrum::kStillWidth) * gs::spectrum::kStillHeight;
        const bool ready = m_state.still.size() == kPixels * 3;
        if (ready)
        {
            if (s_still.id == 0 || s_still.revision != m_state.revision)
            {
                s_still.rgba.resize(kPixels * 4);
                for (size_t n = 0; n < kPixels; n++)
                {
                    std::copy_n(m_state.still.begin() + n * 3, 3, s_still.rgba.begin() + n * 4);
                    s_still.rgba[n * 4 + 3] = 255;
                }
                s_still.upload(gs::spectrum::kStillWidth, gs::spectrum::kStillHeight);
                s_still.revision = m_state.revision;
            }
            m_draw_list.AddImage(s_still.imguiId(),
                                 ImVec2(pixel(picture_x), pixel(picture_y)),
                                 ImVec2(pixel(picture_x + kPictureWidth), pixel(picture_y + kPictureHeight)));
        }
        if (m_state.still_progress < 0.9f)
        {
            std::string progress = "Collecting lines";
            if (m_state.still_progress > 0.0f)
            {
                progress += " " + whole(m_state.still_progress * 100.0f) + "%";
            }
            const float width = textWidth(progress, kSmallSize) + 20.0f;
            const float middle_x = picture_x + kPictureWidth * 0.5f;
            const float middle_y = picture_y + kPictureHeight * 0.5f;
            rect(middle_x - width * 0.5f, middle_y - 16.0f, width, 32.0f, kColorTitle);
            text(progress, middle_x, middle_y, kSmallSize, kColorYellow, Align::Center);
        }
        const float side = picture_x + kPictureWidth + 10.0f;
        const bool long_name = m_target->channel.size() > 5;
        if (!long_name)
        {
            text(m_target->channel, side, top + 26.0f, kTitleSize, kColorYellow);
        }
        text(whole(m_target->level_db) + " dB", side, top + 56.0f, kTextSize, kColorText);
        text(standard(*m_target), side, top + 84.0f, kTextSize, kColorText);
        text("Analog  " + whole(m_target->mhz) + " MHz" + (long_name ? "  " + m_target->channel : ""),
             picture_x, top + 226.0f, 20.0f, kColorYellow);
    }

    const SpectrumSnapshot& m_state;
    const float m_from;
    const float m_to;
    // The plot area.
    const float m_left;
    const float m_plot;
    const Signal* m_target = nullptr;
};

} // namespace

//===================================================================================
//===================================================================================
// Draws the state last published by the transport: levels, waterfall, channels and, for an
// analog signal under the target, its picture.
void drawSpectrumScreen(ImDrawList& draw_list, float width, float height, bool dimmed)
{
    if (width <= 0.0f || height <= 0.0f)
    {
        return;
    }
    gs::spectrum::allowSpectrumBands(s_groundstation_config.wifiBand);
    const std::shared_ptr<const SpectrumSnapshot> state = gs::spectrum::currentSpectrum();
    draw_list.PushClipRect(ImVec2(0.0f, 0.0f), ImVec2(width, height), true);
    SpectrumPainter(draw_list, width, height, *state).draw();
    if (dimmed)
    {
        dimScreenUnderMenu(draw_list, width, height, kPanelBottom);
    }
    draw_list.PopClipRect();
}

//===================================================================================
//===================================================================================
// Called when the graphics context and with it the textures are gone.
void forgetSpectrumTextures()
{
    s_waterfall.id = 0;
    s_still.id = 0;
}

//===================================================================================
//===================================================================================
// Takes the arrow keys while the menu is closed. Returns false when there was none for it.
bool handleSpectrumKeysFromImGui()
{
    // The band list goes round, so one key is enough, and up stays free to open the menu: a
    // headset may have nothing but its two volume buttons, which act as the arrow keys.
    if (ImGui::IsKeyPressed(ImGuiKey_DownArrow, false))
    {
        gs::spectrum::stepSpectrumBand(1);
        return true;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow, false))
    {
        gs::spectrum::stepSpectrumTarget(-1);
        return true;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_RightArrow, false))
    {
        gs::spectrum::stepSpectrumTarget(1);
        return true;
    }
    return false;
}

} // namespace gs::imgui
