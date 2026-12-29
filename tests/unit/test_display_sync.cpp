#include "test_framework.h"

#include "gs_display_sync.h"

#include <random>

namespace
{

// A camera and a display as on the Radxa: pictures finish up to 1.6 ms late, and the display takes them
// 2 ms before its refresh.
struct Simulation
{
    static constexpr double kPeriod = 1001.0 / 60.0;
    static constexpr double kLead = 2.0;

    gs::display::DisplaySync sync = {-126.0, 2000.0, kPeriod, 2.2};
    std::mt19937 random{1};
    double camera_ppm = 0.0;
    double finished = 0.0;
    double refresh = 0.0;
    double longest = 0.0;
    int late = 0;

    // Shows the pictures of so many seconds; longest and late are of this time only.
    void run(double seconds)
    {
        longest = 0.0;
        late = 0;
        std::uniform_real_distribution<double> jitter(0.0, 1.64);
        for (int n = 0; n < static_cast<int>(seconds * 1000.0 / kPeriod); n++)
        {
            finished += kPeriod * (1.0 - camera_ppm * 1e-6);
            const double period = kPeriod / (1.0 + sync.ppm() * 1e-6);
            refresh += period;
            const double done = finished + jitter(random);
            double wait = refresh - done;
            while (wait < kLead)
            {
                wait += period;
            }
            while (wait >= kLead + period)
            {
                wait -= period;
            }
            late += wait > 10.0 ? 1 : 0;
            longest = std::max(longest, wait);
            sync.finished(wait);
        }
    }
};

}

TEST(DisplaySync, ComesIntoStepFromEveryStart)
{
    for (int start = 0; start < 17; start++)
    {
        Simulation simulation;
        simulation.camera_ppm = start % 2 == 0 ? 60.0 : -60.0;
        simulation.refresh = start;
        simulation.run(20.0);
        simulation.run(60.0);
        CHECK_EQ(simulation.late, 0);
        CHECK(simulation.longest < 6.0);
    }
}

TEST(DisplaySync, SpareDelayIsGivenUpOnlyWhenNoPictureNeedsIt)
{
    constexpr double kPeriod = 1000.0 / 60.0;
    // Every 50th picture is 12 ms late: the others have to go on waiting for a whole refresh more.
    gs::display::SpareDelay needed;
    // Now they all come early enough.
    gs::display::SpareDelay spare;
    int given_up_needed = 0;
    int given_up_spare = 0;
    for (int n = 0; n < 360; n++)
    {
        given_up_needed += needed.taken(kPeriod + 6.0 - (n % 50 == 49 ? 12.0 : 0.0), kPeriod) ? 1 : 0;
        given_up_spare += spare.taken(kPeriod + 6.0, kPeriod) ? 1 : 0;
    }
    CHECK_EQ(given_up_needed, 0);
    CHECK_EQ(given_up_spare, 2);
}

TEST(DisplaySync, FollowsACameraThatStartsAgain)
{
    Simulation simulation;
    simulation.run(30.0);
    simulation.finished += 7.0;
    simulation.run(20.0);
    simulation.run(30.0);
    CHECK_EQ(simulation.late, 0);
    CHECK(simulation.longest < 6.0);
}

TEST(DisplaySync, StaysWithinTheRangeOfTheClock)
{
    Simulation simulation;
    simulation.camera_ppm = -100.0;
    for (int n = 0; n < 600; n++)
    {
        simulation.run(0.1);
        CHECK(simulation.sync.ppm() >= -126.0 && simulation.sync.ppm() <= 2000.0);
    }
    simulation.sync.stopped();
    CHECK(std::fabs(simulation.sync.ppm() + 100.0) < 40.0);
}

TEST(DisplaySync, KeepsAPalCameraInStepAt50Hz)
{
    // The Raspberry Pi 4: 50 Hz, committed 4.5 ms before the refresh, a clock that goes both ways.
    constexpr double kPeriod = 20.0;
    constexpr double kLead = 4.5;
    for (int start = 0; start < 20; start++)
    {
        gs::display::DisplaySync sync(-2000.0, 2000.0, kPeriod, kLead + 0.2);
        std::mt19937 random(1);
        std::uniform_real_distribution<double> jitter(0.0, 1.0);
        double finished = 0.0;
        double refresh = start;
        double longest = 0.0;
        for (int n = 0; n < 4000; n++)
        {
            finished += kPeriod * (1.0 + 80e-6);
            const double period = kPeriod / (1.0 + sync.ppm() * 1e-6);
            refresh += period;
            const double done = finished + jitter(random);
            double wait = refresh - done;
            wait += period * std::ceil((kLead - wait) / period);
            sync.finished(wait);
            if (n > 1500)
            {
                longest = std::max(longest, wait);
            }
        }
        CHECK(longest < 8.0);
    }
}

//===================================================================================
//===================================================================================
// A Walksnail Avatar VTX on the Raspberry Pi 4: the pictures come unevenly, and a late one is replaced by the next one
// before it is shown. Such pictures count as well.
TEST(DisplaySync, LeavesEnoughDistanceForUnevenPictures)
{
    constexpr double kPeriod = 1000.0 / 60.0;
    constexpr double kLead = 4.5;
    double replaced_with[2] = {};
    for (const bool all : {false, true})
    {
        gs::display::DisplaySync sync(-2000.0, 2000.0, kPeriod, kLead + 0.2);
        std::mt19937 random(7);
        std::normal_distribution<double> jitter(0.0, 2.0);
        double refresh = 5.0;
        double wait_sum = 0.0;
        int shown = 0;
        int replaced = 0;
        double waiting = -1.0;
        constexpr int kPictures = 60 * 120;
        int n = 0;
        double done = jitter(random) + 100.0;
        while (n < kPictures)
        {
            // The pictures until the next commit; only the last one is shown.
            refresh += kPeriod / (1.0 + sync.ppm() * 1e-6);
            std::vector<double> finished;
            while (n < kPictures && done <= refresh - kLead)
            {
                if (waiting >= 0.0)
                {
                    finished.push_back(waiting);
                }
                waiting = done;
                n++;
                done = 100.0 + n * kPeriod * (1.0 + 40e-6) + jitter(random);
            }
            if (waiting < 0.0)
            {
                continue;
            }
            if (n > kPictures / 4)
            {
                replaced += static_cast<int>(finished.size());
                wait_sum += refresh - waiting;
                shown++;
            }
            if (all)
            {
                for (const double time : finished)
                {
                    sync.finished(refresh - time);
                }
            }
            sync.finished(refresh - waiting);
            waiting = -1.0;
        }
        replaced_with[all ? 1 : 0] = static_cast<double>(replaced) / (shown + replaced);
        CHECK(wait_sum / shown < 11.0);
    }
    CHECK(replaced_with[1] < 0.01);
    CHECK(replaced_with[1] < 0.7 * replaced_with[0]);
}
