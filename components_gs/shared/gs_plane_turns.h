#pragma once

namespace gs::display
{

//===================================================================================
//===================================================================================
// Decides which display planes change at a refresh, for a display that carries out one plane change per refresh.
//
// The closed firmware behind the Raspberry Pi's vc4-fkms-v3d driver is such a display. The planes of one commit
// are separate changes for it: with the OSD and the video in a commit, the second one waits for the next refresh.
// If that refresh brings a commit as well, its change waits too, and so on: a single commit with both planes makes
// the video a refresh late (16.7 ms at 60 Hz) until a refresh without any commit. With 60 fps video there is none.
// The driver reports all of it as shown in time; it was seen by reading the display lists of the HVS and with a
// light sensor.
class PlaneTurns
{
public:
    struct Planes
    {
        bool osd = true;
        bool video = true;
    };

    // Refreshes a new OSD waits for one without new video at most, then it takes one from the video. 50 fps video
    // on a 60 Hz display leaves every sixth refresh free, sometimes a bit later.
    static constexpr int kMaxOsdWait = 8;
    // The same while somebody uses the menu. With 50 fps video on a 50 Hz display no refresh is free, so every step in the
    // menu waited for all of the above, which is 160 ms. Not less than 1, or a menu that changes all the time stops the video.
    static constexpr int kMaxMenuWait = 1;

    // Once per refresh. False: commit nothing, the display still has a change to carry out.
    bool startRefresh()
    {
        const bool free = !m_change_left;
        m_change_left = false;
        return free;
    }

    // The planes for this refresh, never both. Neither, if nothing is new.
    Planes choose(bool new_osd, bool new_video, bool menu_in_use = false)
    {
        if (new_osd && new_video)
        {
            m_osd_waits++;
            if (m_osd_waits <= (menu_in_use ? kMaxMenuWait : kMaxOsdWait))
            {
                return {false, true};
            }
            new_video = false;
        }
        if (new_osd)
        {
            m_osd_waits = 0;
        }
        return {new_osd, new_video};
    }

    // After every successful commit. Some need both planes, for example the first one.
    void committed(const Planes& planes)
    {
        m_change_left = planes.osd && planes.video;
    }

private:
    int m_osd_waits = 0;
    bool m_change_left = false;
};

}
