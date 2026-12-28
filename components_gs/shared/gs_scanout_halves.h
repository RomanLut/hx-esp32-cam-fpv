#pragma once

#include <algorithm>
#include <cmath>

namespace gs::display
{

//===================================================================================
//===================================================================================
// Tells when a half of a picture that is on the screen can be changed without a visible cut: while the display reads
// the other half. It reads a picture once per refresh, from top to bottom.
struct ScanoutHalves
{
    enum class Half
    {
        Upper,
        Lower
    };

    // Parts of a refresh, from one vblank to the next. The vblank itself takes about 0.04, and the time that the driver
    // reports for it is not exact. The display reads the changed half from "end" on.
    static constexpr double kUpperFrom = 0.56;
    static constexpr double kUpperEnd = 1.0;
    static constexpr double kLowerFrom = 0.04;
    static constexpr double kLowerEnd = 0.48;
    // A change that takes too long still gets a moment to begin: then the cut is at the far end of the half.
    static constexpr double kLeast = 0.04;

    // How long to wait before this half can be changed, 0: now. "takes" is the time of the change. All in parts of a
    // refresh, now is counted from a vblank.
    static double waitFor(Half half, double now, double takes)
    {
        const double from = half == Half::Upper ? kUpperFrom : kLowerFrom;
        const double to = std::max(from + kLeast, (half == Half::Upper ? kUpperEnd : kLowerEnd) - takes);
        const double position = now - std::floor(now);
        if (position >= from && position <= to)
        {
            return 0.0;
        }
        const double wait = from - position;
        return wait >= 0.0 ? wait : wait + 1.0;
    }

    // The half that comes first.
    static Half next(double now, double takes)
    {
        return waitFor(Half::Upper, now, takes) <= waitFor(Half::Lower, now, takes) ? Half::Upper : Half::Lower;
    }
};

}
