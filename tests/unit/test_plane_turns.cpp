#include "test_framework.h"

#include "gs_plane_turns.h"

#include <deque>

namespace
{

//===================================================================================
//===================================================================================
// A display that carries out one plane change per refresh, in the order of the commits, and counts the video
// pictures that are shown later than the refresh they were committed for.
struct OneChangeDisplay
{
    std::deque<int> video_changes;  // refresh of the commit, -1 for an OSD change
    int refresh = 0;
    int pictures = 0;
    int late = 0;

    // One refresh with the planes of its commit. The driver passes the OSD to the display first.
    void show(bool osd, bool video)
    {
        if (osd)
        {
            video_changes.push_back(-1);
        }
        if (video)
        {
            video_changes.push_back(refresh);
        }
        if (!video_changes.empty())
        {
            const int committed = video_changes.front();
            video_changes.pop_front();
            pictures += committed >= 0;
            late += committed >= 0 && committed != refresh;
        }
        refresh++;
    }
};

//===================================================================================
//===================================================================================
// Runs the turns for so many refreshes: a new picture at every video_every-th, a new OSD at every osd_every-th.
OneChangeDisplay runTurns(int refreshes, int video_every, int osd_every, int& osds, bool menu_in_use = false)
{
    gs::display::PlaneTurns turns;
    OneChangeDisplay display;
    // The first commit has both planes.
    CHECK(turns.startRefresh());
    turns.committed({true, true});
    display.show(true, true);
    display.late = 0;
    bool new_osd = false;
    bool new_video = false;
    osds = 0;
    for (int i = 0; i < refreshes; i++)
    {
        new_video |= i % video_every == 0;
        new_osd |= i % osd_every == 0;
        if (!turns.startRefresh())
        {
            display.show(false, false);
            display.late = 0;  // the picture of the first commit
            continue;
        }
        const auto planes = turns.choose(new_osd, new_video, menu_in_use);
        CHECK(!(planes.osd && planes.video));
        display.show(planes.osd, planes.video);
        if (planes.osd || planes.video)
        {
            turns.committed(planes);
        }
        osds += planes.osd;
        new_osd &= !planes.osd;
        new_video &= !planes.video;
    }
    return display;
}

}

//===================================================================================
//===================================================================================
// Video at every refresh is never late, and a constantly changing OSD takes every ninth refresh.
TEST(PlaneTurns, VideoAtEveryRefreshIsShownInTime)
{
    int osds = 0;
    const OneChangeDisplay display = runTurns(900, 1, 1, osds);
    CHECK_EQ(display.late, 0);
    CHECK(osds >= 98 && osds <= 101);
    CHECK(display.pictures >= 795);
}

//===================================================================================
//===================================================================================
// Slower video leaves refreshes free: the OSD uses them and takes none from the video.
TEST(PlaneTurns, OsdUsesFreeRefreshes)
{
    int osds = 0;
    const OneChangeDisplay display = runTurns(900, 2, 1, osds);
    CHECK_EQ(display.late, 0);
    CHECK(display.pictures >= 448);
    CHECK(osds >= 440);
}

//===================================================================================
//===================================================================================
// While somebody uses the menu a step in it is on the screen two refreshes later, also with video at every refresh. A menu that
// changes all the time shares the refreshes with the video.
TEST(PlaneTurns, MenuDoesNotWaitForTheVideo)
{
    gs::display::PlaneTurns turns;
    CHECK(turns.startRefresh());
    turns.committed({true, false});
    CHECK(turns.startRefresh());
    CHECK(turns.choose(true, true, true).video);
    turns.committed({false, true});
    CHECK(turns.startRefresh());
    CHECK(turns.choose(true, true, true).osd);

    int osds = 0;
    const OneChangeDisplay display = runTurns(900, 1, 1, osds, true);
    CHECK_EQ(display.late, 0);
    CHECK(osds >= 445 && osds <= 455);
    CHECK(display.pictures >= 445);
}

//===================================================================================
//===================================================================================
// After a commit with both planes one refresh stays empty, and only one.
TEST(PlaneTurns, EmptyRefreshAfterBothPlanes)
{
    gs::display::PlaneTurns turns;
    CHECK(turns.startRefresh());
    turns.committed({true, true});
    CHECK(!turns.startRefresh());
    CHECK(turns.startRefresh());
    turns.committed({false, true});
    CHECK(turns.startRefresh());
}
