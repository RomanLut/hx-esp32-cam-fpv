#include "gs_picture_spacer.h"

#include <algorithm>

namespace gs::render
{

namespace
{
// Two pictures exactly one refresh apart could still come within the same refresh, as no thread wakes up exactly on time.
constexpr int64_t kMarginUs = 300;
// How long before the compositor takes a picture it is handed over: the time until it is in the compositor's hands, and
// for a thread that wakes up late.
constexpr int64_t kLeadUs = 4500;
// A picture is only given up when all of the last ones were held for this much longer than a refresh.
constexpr int64_t kSpareUs = 2500;
}

//===================================================================================
//===================================================================================
// Not held is a picture that would become too old: after a longer gap several pictures come at once, and one of them is
// given up. Neither when the video is faster than the display, as the delay would never go away again.
int64_t PictureSpacer::releaseTime(int64_t started_us, int64_t now_us, const DisplayRefresh& refresh)
{
    const size_t place = m_pictures++ % kRemembered;
    const int64_t oldest_us = m_finished_us[place];
    m_finished_us[place] = now_us;
    m_decoding_us[place] = now_us - started_us;
    // Pictures stay in their order.
    const int64_t soonest_us = std::max(now_us, m_last_release_us);
    int64_t release_us = soonest_us;
    if (refresh.period_us > 0 && m_pictures > kRemembered)
    {
        const int64_t spacing_us = refresh.period_us + kMarginUs;
        const int64_t picture_us = (now_us - oldest_us) / static_cast<int64_t>(kRemembered);
        const bool same_rate = picture_us > refresh.period_us * 9 / 10 && picture_us < refresh.period_us * 11 / 10;
        if (same_rate && refresh.taken_us != 0)
        {
            release_us = inOwnRefresh(now_us, refresh);
        }
        else if (picture_us >= spacing_us + spacing_us / 20)
        {
            const int64_t due_us = m_last_release_us + spacing_us;
            // The fastest picture did not wait for anything.
            const int64_t fastest_us = *std::min_element(m_decoding_us.begin(), m_decoding_us.end());
            const bool too_old = due_us - started_us - fastest_us > refresh.period_us * 3 / 2;
            release_us = too_old ? soonest_us : std::max(now_us, due_us);
        }
    }
    m_last_release_us = release_us;
    return release_us;
}

//===================================================================================
//===================================================================================
// The first moment kLeadUs before a refresh that is not the last picture's. The last picture's again if it is not over and
// this one is to replace that picture.
int64_t PictureSpacer::inOwnRefresh(int64_t now_us, const DisplayRefresh& refresh)
{
    // The first of these moments at or after a time.
    const auto next = [&refresh](int64_t time_us)
    {
        const int64_t behind_us = (time_us - (refresh.taken_us - kLeadUs)) % refresh.period_us;
        return behind_us > 0 ? time_us + refresh.period_us - behind_us : time_us - behind_us;
    };
    // Half a refresh: the moments of two calls differ a little.
    const int64_t own_us = std::max(next(now_us), next(m_last_release_us + refresh.period_us / 2));
    const int64_t hold_us = own_us - now_us;
    m_holds_us[m_held++ % kHolds] = hold_us;
    const bool all_held = m_held >= kHolds && *std::min_element(m_holds_us.begin(), m_holds_us.end()) > refresh.period_us + kSpareUs;
    if (all_held || hold_us > refresh.period_us * 3 / 2)
    {
        m_held = 0;
        return std::max(now_us, m_last_release_us);
    }
    return own_us;
}

}
