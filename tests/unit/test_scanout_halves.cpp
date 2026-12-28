#include "test_framework.h"

#include "gs_scanout_halves.h"

using gs::display::ScanoutHalves;

TEST(ScanoutHalves, ChangesOnlyWhatTheDisplayIsNotReading)
{
    // The display reads the row at this part of the picture, the vblank is the first 4 %.
    const auto row = [](double now) { return (now - std::floor(now) - 0.04) / 0.96; };
    // 0.18 is the time of a copy at 1280x720 on the Raspberry Pi 4.
    for (int start = 0; start < 3000; start++)
    {
        const double now = 7.0 + start / 1000.0;
        const double takes = start < 1000 ? 0.05 : start < 2000 ? 0.18 : 0.38;
        for (const ScanoutHalves::Half half : {ScanoutHalves::Half::Upper, ScanoutHalves::Half::Lower})
        {
            const double wait = ScanoutHalves::waitFor(half, now, takes);
            CHECK(wait >= 0.0);
            CHECK(wait < 1.0);
            for (double after = 0.0; after <= takes; after += 0.01)
            {
                const double read = row(now + wait + 1e-9 + after);
                CHECK(half == ScanoutHalves::Half::Upper ? read > 0.5 || read < 0.0 : read < 0.5);
            }
        }
    }
}

TEST(ScanoutHalves, BothHalvesWithinTwoRefreshes)
{
    for (int start = 0; start < 1000; start++)
    {
        const double begin = start / 1000.0;
        const ScanoutHalves::Half first = ScanoutHalves::next(begin, 0.18);
        const ScanoutHalves::Half second = first == ScanoutHalves::Half::Upper ? ScanoutHalves::Half::Lower : ScanoutHalves::Half::Upper;
        double now = begin + ScanoutHalves::waitFor(first, begin, 0.18) + 0.18;
        now += ScanoutHalves::waitFor(second, now, 0.18) + 0.18;
        CHECK(now - begin < 1.7);
    }
}
