#include "gs_wifi_scan_screen.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <vector>

#include "core/osd_menu_imgui_shared.h"
#include "gs_runtime_menu_ui.h"
#include "gs_wifi_scan_model.h"
#include "imgui.h"
#include "wifi_channels.h"

namespace gs::imgui
{
namespace
{

// Sizes are in units of a 720 high screen; the width follows the screen.
constexpr float kDesignHeight = 720.0f;
constexpr float kMargin = 40.0f;
constexpr float kPadding = 16.0f;
constexpr float kTitleY = 32.0f;
constexpr float kTitleHeight = 38.0f;
constexpr float kChartsTop = 78.0f;
constexpr float kChartsBottom = 632.0f;
constexpr float kChartGap = 8.0f;
constexpr float kFooterY = 640.0f;
constexpr float kFooterHeight = 44.0f;
// Space inside a chart: scale numbers at the left, band name above, channel numbers below.
constexpr float kScaleRoom = 62.0f;
constexpr float kNameRoom = 44.0f;
constexpr float kNumberRoom = 40.0f;
constexpr float kNumberHeight = 27.0f;

constexpr float kTitleSize = 21.0f;
constexpr float kTextSize = 18.0f;
constexpr float kSmallSize = 16.0f;
constexpr float kNumberSize = 20.0f;

constexpr float kMaxBarWidth = 46.0f;
// Below this load a channel counts as silent: the smoothed load never gets back to zero.
constexpr float kSilentLoad = 0.0001f;
constexpr float kMinBarHeight = 2.0f;
// Bars follow a new measurement in about a third of a second.
constexpr float kBarSpeed = 7.0f;

constexpr ImU32 kColorTitle = IM_COL32(0, 0, 0, 224);
constexpr ImU32 kColorPanel = IM_COL32(16, 18, 20, 204);
constexpr ImU32 kColorBehindMenu = IM_COL32(10, 12, 14, 235);
constexpr ImU32 kColorText = IM_COL32(255, 255, 255, 255);
constexpr ImU32 kColorDim = IM_COL32(185, 190, 198, 255);
constexpr ImU32 kColorYellow = IM_COL32(255, 200, 58, 255);
constexpr ImU32 kColorYellowColumn = IM_COL32(255, 200, 58, 41);
constexpr ImU32 kColorOnYellow = IM_COL32(23, 18, 10, 255);
constexpr ImU32 kColorGrid = IM_COL32(255, 255, 255, 41);
constexpr ImU32 kColorBase = IM_COL32(255, 255, 255, 153);
constexpr ImU32 kColorPeak = IM_COL32(255, 255, 255, 191);
constexpr ImU32 kColorQuiet = IM_COL32(79, 195, 174, 255);
constexpr ImU32 kColorQuietField = IM_COL32(79, 195, 174, 87);
constexpr ImU32 kColorMedium = IM_COL32(240, 146, 60, 255);
constexpr ImU32 kColorBusy = IM_COL32(232, 80, 79, 255);

//===================================================================================
//===================================================================================
// Horizontal alignment of a text at its x.
enum class Align
{
    Left,
    Center,
    Right,
};

//===================================================================================
//===================================================================================
// Color of a bar: free, usable, busy.
ImU32 loadColor(float load)
{
    return load < 0.1f ? kColorQuiet : load < 0.3f ? kColorMedium : kColorBusy;
}

//===================================================================================
//===================================================================================
// Height of a load on the chart, 0..1. The square root keeps weak traffic visible.
float chartHeight(float load)
{
    return std::sqrt(std::clamp(load, 0.0f, 1.0f));
}

//===================================================================================
//===================================================================================
// Bar heights on their way to the measured loads. Used by the render thread only.
const std::vector<float>& animatedLoads(const gs::scan::WifiScanSnapshot& scan)
{
    static std::vector<float> s_loads;
    static int s_first_channel = 0;
    const int first_channel = scan.channels.empty() ? 0 : scan.channels.front().channel;
    if (s_loads.size() != scan.channels.size() || s_first_channel != first_channel)
    {
        s_loads.assign(scan.channels.size(), 0.0f);
        s_first_channel = first_channel;
    }
    const float step = std::min(1.0f, ImGui::GetIO().DeltaTime * kBarSpeed);
    for (size_t i = 0; i < s_loads.size(); ++i)
    {
        s_loads[i] += (scan.channels[i].load - s_loads[i]) * step;
    }
    return s_loads;
}

//===================================================================================
//===================================================================================
// Draws the scan screen in design units.
class ScanPainter
{
public:
    ScanPainter(ImDrawList& draw_list, float width, float height, const gs::scan::WifiScanSnapshot& scan)
        : m_draw_list(draw_list),
          m_scale(height / kDesignHeight),
          m_width(width / m_scale - 2.0f * kMargin),
          m_scan(scan),
          m_loads(animatedLoads(scan))
    {
    }

    void draw()
    {
        drawTitle();
        std::array<std::vector<size_t>, 2> bands;
        for (size_t i = 0; i < m_scan.channels.size(); ++i)
        {
            bands[m_scan.channels[i].channel <= MAX_WIFI_2D4GHZ_CHANNEL ? 0 : 1].push_back(i);
        }
        const int count = std::max(1, (bands[0].empty() ? 0 : 1) + (bands[1].empty() ? 0 : 1));
        const float height = (kChartsBottom - kChartsTop - kChartGap * (count - 1)) / count;
        float y = kChartsTop;
        for (size_t band = 0; band < bands.size(); ++band)
        {
            if (!bands[band].empty())
            {
                drawChart(band == 0 ? "2.4 GHz" : "5.8 GHz", bands[band], y, height);
                y += height + kChartGap;
            }
        }
        drawFooter();
    }

private:
    // Edges fall on whole pixels, so equal bars look equal and thin lines stay sharp.
    float pixel(float units) const
    {
        return std::round(units * m_scale);
    }

    void rect(float x, float y, float width, float height, ImU32 color)
    {
        const ImVec2 from(pixel(x), pixel(y));
        const ImVec2 to(std::max(from.x + 1.0f, pixel(x + width)), std::max(from.y + 1.0f, pixel(y + height)));
        m_draw_list.AddRectFilled(from, to, color);
    }

    float textWidth(const std::string& text, float size) const
    {
        return gs::menu::imgui::menuTextWidth(text, size * m_scale) / m_scale;
    }

    // y is the vertical middle of the text.
    void text(const std::string& value, float x, float y, float size, ImU32 color, Align align = Align::Left)
    {
        const float shift = align == Align::Left ? 0.0f : align == Align::Center ? 0.5f : 1.0f;
        gs::menu::imgui::drawMenuText(m_draw_list,
                                      std::round((x - textWidth(value, size) * shift) * m_scale),
                                      y * m_scale,
                                      value,
                                      size * m_scale,
                                      color);
    }

    int currentChannel() const
    {
        return m_scan.channels.empty() ? 0 : m_scan.channels[m_scan.current_index].channel;
    }

    void drawTitle()
    {
        const float middle = kTitleY + kTitleHeight * 0.5f;
        rect(kMargin, kTitleY, m_width, kTitleHeight, kColorTitle);
        text("Wi-Fi Channel Scan", kMargin + kPadding, middle, kTitleSize, kColorYellow);
        if (!m_scan.listening)
        {
            return;
        }
        // As wide as the longest number, so the caption beside it does not move.
        const float width = textWidth("165", kTitleSize) + 18.0f;
        const float x = kMargin + m_width - width - 6.0f;
        rect(x, kTitleY + 5.0f, width, kTitleHeight - 10.0f, kColorYellow);
        text(std::to_string(currentChannel()), x + width * 0.5f, middle, kTitleSize, kColorOnYellow, Align::Center);
        text("Listening", x - 12.0f, middle, kTextSize, kColorDim, Align::Right);
    }

    void drawChart(const char* name, const std::vector<size_t>& indexes, float y, float height)
    {
        const float left = kMargin + kScaleRoom;
        const float right = kMargin + m_width - kPadding;
        const float base = y + height - kNumberRoom;
        const float full = height - kNumberRoom - kNameRoom;
        const float step = (right - left) / static_cast<float>(indexes.size());

        rect(kMargin, y, m_width, height, kColorPanel);
        text(name, kMargin + kPadding, y + 21.0f, kTextSize, kColorDim);
        for (const int percent : {10, 50, 100})
        {
            const float line_y = base - chartHeight(static_cast<float>(percent) / 100.0f) * full;
            rect(left, line_y, right - left, 1.0f, kColorGrid);
            text(std::to_string(percent) + "%", left - 8.0f, line_y, kSmallSize, kColorDim, Align::Right);
        }

        // In one eye of the VR mode 25 numbers do not fit side by side. Then only every
        // second one is written, and a strip above the numbers marks the channels instead of
        // a field behind them.
        const float number_size = std::clamp(step * 0.5f, kSmallSize, kNumberSize);
        const std::string widest = std::to_string(m_scan.channels[indexes.back()].channel);
        const int label_step = static_cast<int>(std::ceil((textWidth(widest, number_size) + 3.0f) / step));
        const float bar_width = std::min(step * 0.66f, kMaxBarWidth);
        for (size_t n = 0; n < indexes.size(); ++n)
        {
            const size_t index = indexes[n];
            const gs::scan::WifiScanChannel& channel = m_scan.channels[index];
            const bool current = m_scan.listening && static_cast<int>(index) == m_scan.current_index;
            const float x = left + static_cast<float>(n) * step;
            const float middle = x + step * 0.5f;
            if (current)
            {
                rect(x, base - full, step, full, kColorYellowColumn);
            }
            if (current || channel.quiet)
            {
                rect(x + 1.0f,
                     base + (label_step == 1 ? 6.0f : 3.0f),
                     step - 2.0f,
                     label_step == 1 ? kNumberHeight : 5.0f,
                     current ? kColorYellow : label_step == 1 ? kColorQuietField : kColorQuiet);
            }
            if (m_loads[index] > kSilentLoad)
            {
                const float bar = std::max(kMinBarHeight, chartHeight(m_loads[index]) * full);
                rect(middle - bar_width * 0.5f, base - bar, bar_width, bar, loadColor(m_loads[index]));
            }
            if (channel.peak > 0.01f)
            {
                rect(middle - bar_width * 0.5f, base - chartHeight(channel.peak) * full - 3.0f, bar_width, 2.0f, kColorPeak);
            }
            if (n % static_cast<size_t>(label_step) == 0)
            {
                text(std::to_string(channel.channel),
                     middle,
                     base + 6.0f + kNumberHeight * 0.5f,
                     number_size,
                     current && label_step == 1 ? kColorOnYellow : kColorText,
                     Align::Center);
            }
        }
        rect(left, base, right - left, 2.0f, kColorBase);
    }

    void drawFooter()
    {
        const float middle = kFooterY + kFooterHeight * 0.5f;
        const float x = kMargin + kPadding;
        rect(kMargin, kFooterY, m_width, kFooterHeight, kColorPanel);
        const int total = static_cast<int>(m_scan.channels.size());
        if (!m_scan.listening)
        {
            text(m_scan.message.empty() ? "Waiting for the Wi-Fi adapter..." : m_scan.message,
                 x, middle, kTextSize, kColorYellow);
        }
        else if (m_scan.measured_channels < total)
        {
            text("First sweep: " + std::to_string(m_scan.measured_channels) + " of " + std::to_string(total) + " channels",
                 x, middle, kTextSize, kColorDim);
        }
        else
        {
            // Three channels per band, fewer on a narrow screen (one eye of the VR mode).
            size_t count = 3;
            while (count > 1 && drawQuietest(x, middle, count, false) > kMargin + m_width - kPadding)
            {
                --count;
            }
            drawQuietest(x, middle, count, true);
        }
    }

    // Draws, or only measures, the list of the quietest channels. Returns its right edge.
    float drawQuietest(float x, float middle, size_t count, bool visible)
    {
        const auto put = [&](const std::string& value, float size, ImU32 color)
        {
            if (visible)
            {
                text(value, x, middle, size, color);
            }
            x += textWidth(value, size);
        };
        if (visible)
        {
            const ImVec2 tick[] = {ImVec2((x + 1.5f) * m_scale, middle * m_scale),
                                   ImVec2((x + 7.0f) * m_scale, (middle + 5.7f) * m_scale),
                                   ImVec2((x + 17.0f) * m_scale, (middle - 6.3f) * m_scale)};
            m_draw_list.AddPolyline(tick, 3, kColorQuiet, 0, 4.0f * m_scale);
        }
        x += 28.0f;
        put("Quietest", kTextSize, kColorDim);
        for (const bool band_24 : {true, false})
        {
            const std::vector<int>& channels = band_24 ? m_scan.quietest_24 : m_scan.quietest_58;
            if (channels.empty())
            {
                continue;
            }
            x += 22.0f;
            put(band_24 ? "2.4 GHz" : "5.8 GHz", kTextSize, kColorDim);
            x += 12.0f;
            for (size_t i = 0; i < std::min(count, channels.size()); ++i)
            {
                const std::string number = std::to_string(channels[i]);
                const float width = textWidth(number, kNumberSize) + 18.0f;
                if (visible)
                {
                    rect(x, middle - 14.0f, width, 28.0f, kColorQuietField);
                    text(number, x + width * 0.5f, middle, kNumberSize, kColorText, Align::Center);
                }
                x += width + 7.0f;
            }
        }
        return x;
    }

    ImDrawList& m_draw_list;
    const float m_scale;
    // Width of the panels.
    const float m_width;
    const gs::scan::WifiScanSnapshot& m_scan;
    const std::vector<float>& m_loads;
};

} // namespace

//===================================================================================
//===================================================================================
// Draws the scan state last published by the transport: one bar chart per band and the
// quietest channels below.
void drawWifiScanScreen(ImDrawList& draw_list, float width, float height, bool dimmed)
{
    if (width <= 0.0f || height <= 0.0f)
    {
        return;
    }
    const gs::scan::WifiScanSnapshot scan = gs::scan::copyWifiScan();
    draw_list.PushClipRect(ImVec2(0.0f, 0.0f), ImVec2(width, height), true);
    ScanPainter(draw_list, width, height, scan).draw();
    if (dimmed)
    {
        const int alpha = static_cast<int>((1.0f - kRuntimeMenuImageBrightness) * 255.0f + 0.5f);
        draw_list.AddRectFilled(ImVec2(0.0f, 0.0f), ImVec2(width, height), IM_COL32(0, 0, 0, alpha));
        // Bars and channel numbers showing between and through the menu rows make them hard to
        // read, so the graph is nearly hidden behind the menu. It stays visible at the sides
        // for choosing a channel.
        const gs::menu::imgui::MenuFrameLayout menu = gs::menu::imgui::buildMenuFrameLayout(width, height);
        draw_list.AddRectFilled(ImVec2(menu.window_x, menu.window_y - menu.side_margin),
                                ImVec2(menu.window_x + menu.window_width, kChartsBottom * height / kDesignHeight),
                                kColorBehindMenu);
    }
    draw_list.PopClipRect();
}
}
