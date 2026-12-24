#include "gs_analog_search_screen.h"

#include <algorithm>
#include <cmath>
#include <string>

#include "gs_analog_radio.h"
#include "gs_analog_search.h"
#include "gs_screen_painter.h"
#include "imgui.h"

namespace gs::imgui
{
namespace
{

constexpr float kPanelY = 594.0f;
constexpr float kPanelHeight = 98.0f;
constexpr float kBaseY = 666.0f;
constexpr float kLabelY = 680.0f;
constexpr float kNameY = 608.0f;
constexpr float kNameSize = 20.0f;
constexpr float kLabelSize = 17.0f;
constexpr float kBarWidth = 6.0f;
constexpr float kBarHighest = 44.0f;
constexpr float kBarPerDb = 1.15f;
constexpr float kTagHeight = 30.0f;
constexpr float kTagY = 580.0f;
constexpr float kNeedleWidth = 4.0f;
// Names of cameras this close to the needle would touch its tag.
constexpr float kNeedleRoom = 50.0f;
constexpr float kMessageY = 530.0f;
constexpr float kMessageWidth = 300.0f;
constexpr float kMessageHeight = 38.0f;
constexpr float kScaleInset = 30.0f;
constexpr float kFromMhz = 5345.0f;
constexpr float kToMhz = 5960.0f;

constexpr ImU32 kColorScale = IM_COL32(16, 18, 20, 209);
constexpr ImU32 kColorStrong = IM_COL32(159, 220, 255, 255);
constexpr ImU32 kColorWeak = IM_COL32(185, 190, 198, 166);
constexpr ImU32 kColorLimit = IM_COL32(255, 255, 255, 102);
constexpr ImU32 kColorMessage = IM_COL32(138, 44, 44, 242);

//===================================================================================
//===================================================================================
// The tuner scale: a bar for every channel, the limit a camera must reach, the names of the cameras
// and a needle.
class SearchPainter : public ScreenPainter
{
public:
    using ScreenPainter::ScreenPainter;

    void draw(const gs::analog::SearchView& view)
    {
        rect(kMargin, kPanelY, m_width, kPanelHeight, kColorScale);
        drawFrequencies();
        const float limit = kBaseY - gs::analog::kStrongDb * kBarPerDb;
        for (float dash = kMargin + kPadding; dash < kMargin + m_width - kPadding; dash += 12.0f)
        {
            rect(dash, limit, 6.0f, 1.5f, kColorLimit);
        }
        const gs::analog::Channel& channel = gs::analog::channels()[static_cast<size_t>(view.channel)];
        for (const gs::analog::SearchView::Bar& bar : view.bars)
        {
            if (bar.level_db >= 0.0f)
            {
                const float height = std::clamp(bar.level_db * kBarPerDb, 2.0f, kBarHighest);
                const bool strong = bar.level_db >= gs::analog::kStrongDb;
                rect(place(bar.mhz) - kBarWidth / 2, kBaseY - height, kBarWidth, height, strong ? kColorStrong : kColorWeak);
            }
        }
        for (const gs::analog::SearchView::Bar& bar : view.bars)
        {
            if (bar.camera && std::fabs(place(bar.mhz) - place(channel.mhz)) > kNeedleRoom)
            {
                const int named = gs::analog::closestChannel(static_cast<float>(bar.mhz));
                text(gs::analog::channels()[static_cast<size_t>(named)].name, place(bar.mhz), kNameY, kNameSize, kColorText, Align::Center);
            }
        }
        rect(place(channel.mhz) - kNeedleWidth / 2, kTagY + kTagHeight, kNeedleWidth, kBaseY - kTagY - kTagHeight, kColorYellow);
        drawTag(place(channel.mhz), view.running ? std::to_string(channel.mhz) : channel.name);
        if (!view.message.empty())
        {
            const float middle = kMargin + m_width / 2;
            rect(middle - kMessageWidth / 2, kMessageY, kMessageWidth, kMessageHeight, kColorMessage);
            text(view.message, middle, kMessageY + kMessageHeight / 2, kNameSize, kColorText, Align::Center);
        }
    }

private:
    float place(int mhz) const
    {
        return kMargin + kScaleInset + (m_width - 2 * kScaleInset) * (static_cast<float>(mhz) - kFromMhz) / (kToMhz - kFromMhz);
    }

    void drawFrequencies()
    {
        rect(kMargin + kPadding, kBaseY, m_width - 2 * kPadding, 1.0f, kColorBase);
        for (int mhz = 5400; mhz <= 5900; mhz += 100)
        {
            text(std::to_string(mhz), place(mhz), kLabelY, kLabelSize, kColorDim, Align::Center);
        }
        text("MHz", kMargin + m_width - kPadding, kLabelY, kLabelSize, kColorDim, Align::Right);
    }

    // On top of the needle, but within the panel.
    void drawTag(float x, const std::string& value)
    {
        const float width = textWidth(value, kNameSize) + 2 * 10.0f;
        const float middle = std::clamp(x, kMargin + width / 2, kMargin + m_width - width / 2);
        rect(middle - width / 2, kTagY, width, kTagHeight, kColorYellow);
        text(value, middle, kTagY + kTagHeight / 2, kNameSize, kColorOnYellow, Align::Center);
    }
};

} // namespace

//===================================================================================
//===================================================================================
// Draws the scale if there is one to show.
void drawAnalogSearch(ImDrawList& draw_list, float width, float height)
{
    const gs::analog::SearchView view = gs::analog::searchView();
    if (view.visible)
    {
        SearchPainter(draw_list, width, height).draw(view);
    }
}

} // namespace gs::imgui
