#include "test_framework.h"

#include "gs_video_rate.h"

#include <random>

namespace
{

// An ESP32 camera on a radio link: packets come up to 40 ms late, and whole pictures are lost.
struct Esp32Camera
{
    gs::display::DigitalRate& rate;
    double time = 0.0;
    uint32_t number = 0;
    std::mt19937 random{1};

    void run(double fps, double seconds, double lost)
    {
        std::uniform_real_distribution<double> part(0.0, 1.0);
        for (int n = 0; n < static_cast<int>(fps * seconds); n++)
        {
            time += 1000.0 / fps;
            number++;
            const double late = 40.0 * part(random) * part(random);
            if (part(random) >= lost)
            {
                rate.numbered(number, time + late);
                rate.numbered(number, time + late + 0.5);
            }
        }
    }
};

bool near(double value, double wanted, double tolerance)
{
    return std::fabs(value - wanted) < tolerance;
}

}

TEST(CameraRate, TellsPalFromNtsc)
{
    gs::display::CameraRate rate;
    double time = 0.0;
    const auto send = [&](double hz, double seconds, int missing_every)
    {
        for (int n = 0; n < static_cast<int>(hz * seconds); n++)
        {
            time += 1000.0 / hz;
            if (missing_every == 0 || n % missing_every != 0)
            {
                rate.finished(time, hz < 55.0 ? 288 : 480);
            }
        }
    };
    send(50.0, 1.5, 0);
    CHECK_EQ(rate.hz(), 0);
    send(50.0, 3.0, 0);
    CHECK_EQ(rate.hz(), 50);
    send(60000.0 / 1001.0, 6.0, 0);
    CHECK_EQ(rate.hz(), 60);
    // Every sixth picture missing: 50 per second, but still NTSC.
    send(60000.0 / 1001.0, 6.0, 6);
    CHECK_EQ(rate.hz(), 60);
    send(50.0, 6.0, 0);
    CHECK_EQ(rate.hz(), 50);
    // No reception for a while.
    time += 5000.0;
    send(60000.0 / 1001.0, 1.5, 0);
    CHECK_EQ(rate.hz(), 50);
    send(60000.0 / 1001.0, 3.0, 0);
    CHECK_EQ(rate.hz(), 60);
    rate.forget();
    CHECK_EQ(rate.hz(), 0);
}

TEST(DigitalRate, Esp32CameraWithLostPictures)
{
    for (const double lost : {0.0, 0.3, 0.8})
    {
        gs::display::DigitalRate rate;
        Esp32Camera camera{rate};
        camera.run(50.0, 3.0, lost);
        CHECK_EQ(rate.fps(), 0.0);
        camera.run(50.0, 7.0, lost);
        CHECK(near(rate.fps(), 50.0, 1.2));
        camera.run(30.0, 9.0, lost);
        CHECK(near(rate.fps(), 30.0, 0.8));
    }
}

TEST(DigitalRate, KeepsTheRateWithoutReception)
{
    gs::display::DigitalRate rate;
    Esp32Camera camera{rate};
    camera.run(50.0, 8.0, 0.0);
    camera.time += 60000.0;
    camera.number += 3000;
    camera.run(50.0, 1.0, 0.0);
    CHECK(near(rate.fps(), 50.0, 1.2));
    // The camera started again.
    camera.number = 0;
    camera.run(50.0, 1.0, 0.0);
    CHECK(near(rate.fps(), 50.0, 1.2));
    camera.run(30.0, 8.0, 0.0);
    CHECK(near(rate.fps(), 30.0, 0.8));
}

TEST(DigitalRate, OpenIpcCameraWithLostPictures)
{
    for (const int fps : {30, 50, 60, 90, 120})
    {
        gs::display::DigitalRate rate;
        // Also over the end of the counter.
        uint32_t stamp = 0xffff0000u;
        for (int n = 0; n < 6 * fps; n++)
        {
            stamp += 90000u / static_cast<uint32_t>(fps);
            if (n % 3 != 0)
            {
                rate.stamped(stamp);
            }
        }
        CHECK(near(rate.fps(), fps, 0.1));
    }
}

TEST(LiveVideoRate, SteadyCameraHasARoundRate)
{
    gs::display::LiveVideoRate live;
    uint32_t stamp = 0;
    for (int n = 0; n < 400; n++)
    {
        // As the picture clock of the Avatar mode makes them: not exactly 1500.
        stamp += 1500 + (n % 5 - 2) * 8;
        live.openIpcPicture(stamp, true);
    }
    CHECK(live.rate().steady);
    CHECK(!live.rate().analog);
    CHECK_EQ(live.rate().fps, 60.0);
    live.openIpcPicture(stamp += 1500, false);
    CHECK(!live.rate().steady);
    live.forget();
    CHECK(!live.rate().steady);
}

TEST(LiveVideoRate, AnalogUntilTheModeChanges)
{
    gs::display::LiveVideoRate live;
    CHECK_EQ(live.rate().fps, 0.0);
    double time = 0.0;
    for (int n = 0; n < 200; n++)
    {
        time += 1001.0 / 60.0;
        live.analogPicture(time, 480);
    }
    CHECK(live.rate().analog);
    CHECK(near(live.rate().fps, 59.94, 0.001));
    live.forget();
    CHECK(!live.rate().analog);
    CHECK_EQ(live.rate().fps, 0.0);
    for (uint32_t n = 0; n < 200; n++)
    {
        live.esp32Packet(n, 1000.0 * n / 30.0);
    }
    CHECK(!live.rate().analog);
    CHECK(near(live.rate().fps, 30.0, 0.1));
}
