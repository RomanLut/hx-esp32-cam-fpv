#include "gs_picture_spacer.h"

#include <algorithm>

namespace gs::render
{

namespace
{
// Two pictures exactly one refresh apart could still come within the same refresh, as no thread wakes up exactly on time.
constexpr int64_t kMarginUs = 300;
}

//===================================================================================
//===================================================================================
// Holds a picture until a refresh after the one before. Not when
// - the video is about as fast as the display or faster: the delay would never go away again
// - the picture would become too old: after a longer gap several pictures come at once, and one of them is given up
int64_t PictureSpacer::releaseTime(int64_t started_us, int64_t now_us, int64_t refresh_us)
{
    const size_t place = m_pictures++ % kRemembered;
    const int64_t oldest_us = m_finished_us[place];
    m_finished_us[place] = now_us;
    m_decoding_us[place] = now_us - started_us;
    if (refresh_us <= 0 || m_pictures <= kRemembered)
    {
        return now_us;
    }
    const int64_t spacing_us = refresh_us + kMarginUs;
    const int64_t picture_us = (now_us - oldest_us) / static_cast<int64_t>(kRemembered);
    const int64_t due_us = m_last_release_us + spacing_us;
    if (due_us <= now_us || picture_us < spacing_us + spacing_us / 20)
    {
        return now_us;
    }
    // The fastest picture did not wait for anything.
    const int64_t fastest_us = *std::min_element(m_decoding_us.begin(), m_decoding_us.end());
    return due_us - started_us - fastest_us > refresh_us * 3 / 2 ? now_us : due_us;
}

//===================================================================================
//===================================================================================
// Notes when a picture was handed over.
void PictureSpacer::onReleased(int64_t now_us)
{
    m_last_release_us = now_us;
}

}
