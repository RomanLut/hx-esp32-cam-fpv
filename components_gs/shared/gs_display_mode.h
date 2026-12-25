#pragma once

#include <cstddef>
#include <cstdlib>
#include <vector>

//===================================================================================
//===================================================================================
// An output mode of the display: size in pixels and refresh rate in Hz.
struct DisplayVideoMode
{
    int width = 0;
    int height = 0;
    int refresh_hz = 0;

    bool operator==(const DisplayVideoMode& other) const
    {
        return width == other.width && height == other.height && refresh_hz == other.refresh_hz;
    }
};

namespace gs::display
{

//===================================================================================
//===================================================================================
// Whether a refresh rate suits the wanted one better than the best one so far: the nearest
// rate wins, the higher of two equally near ones. Without a wanted rate (0) the highest wins.
inline bool isBetterRefreshRate(int candidate_hz, int best_hz, int wanted_hz)
{
    if (wanted_hz <= 0)
    {
        return candidate_hz > best_hz;
    }
    const int candidate_distance = std::abs(candidate_hz - wanted_hz);
    const int best_distance = std::abs(best_hz - wanted_hz);
    return candidate_distance < best_distance ||
           (candidate_distance == best_distance && candidate_hz > best_hz);
}

//===================================================================================
//===================================================================================
// Index of the mode of this size whose refresh rate suits best, or -1 without such a size.
inline int pickDisplayMode(const std::vector<DisplayVideoMode>& modes, int width, int height, int wanted_hz)
{
    int best = -1;
    for (size_t i = 0; i < modes.size(); i++)
    {
        if (modes[i].width != width || modes[i].height != height)
        {
            continue;
        }
        if (best < 0 || isBetterRefreshRate(modes[i].refresh_hz, modes[static_cast<size_t>(best)].refresh_hz, wanted_hz))
        {
            best = static_cast<int>(i);
        }
    }
    return best;
}

}
