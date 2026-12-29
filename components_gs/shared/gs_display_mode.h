#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <vector>

//===================================================================================
//===================================================================================
// An output mode of the display: size in pixels and refresh rate in Hz. As a wish, the refresh rate can also be one of the
// Autos (kRefreshAuto...).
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

//===================================================================================
//===================================================================================
// Whether a display of this rate shows every picture of a camera equally long, or every second, third... of a faster one.
inline bool showsEvenly(double refresh_hz, double fps, double tolerance)
{
    if (refresh_hz <= 0.0 || fps <= 0.0)
    {
        return false;
    }
    const double ratio = std::max(refresh_hz, fps) / std::min(refresh_hz, fps);
    return std::fabs(ratio / std::round(ratio) - 1.0) < tolerance;
}

//===================================================================================
//===================================================================================
// The refresh rate Auto for a camera: index of the fastest mode of this size that shows its pictures evenly, or -1.
// 60 Hz for 30 pictures per second, not 30 Hz: a picture takes twice as long to the screen there.
inline int pickModeForVideo(const std::vector<DisplayVideoMode>& modes, int width, int height, double fps)
{
    constexpr int kSlowest = 50;
    // Cameras do not keep their rate exactly, and it is measured on a radio link.
    constexpr double kTolerance = 0.03;
    // Below this every display would be even.
    constexpr double kFewestPictures = 20.0;
    int best = -1;
    for (size_t i = 0; i < modes.size() && fps >= kFewestPictures; i++)
    {
        const DisplayVideoMode& mode = modes[i];
        if (mode.width == width && mode.height == height && mode.refresh_hz >= kSlowest &&
            showsEvenly(mode.refresh_hz, fps, kTolerance) &&
            (best < 0 || mode.refresh_hz > modes[static_cast<size_t>(best)].refresh_hz))
        {
            best = static_cast<int>(i);
        }
    }
    return best;
}

//===================================================================================
//===================================================================================
// How much faster (in millionths) a display has to run to show every picture of the camera equally long, or every second,
// third... of a faster one. 59.94 Hz have to be 1001 millionths faster for a camera with 60 pictures per second.
inline double ppmToShowEvenly(double refresh_hz, double fps)
{
    if (refresh_hz <= 0.0 || fps <= 0.0)
    {
        return 0.0;
    }
    const double wanted_hz = refresh_hz >= fps ? fps * std::round(refresh_hz / fps) : fps / std::round(fps / refresh_hz);
    return (wanted_hz / refresh_hz - 1.0) * 1e6;
}

// Settings of the refresh rate that are not a rate in Hz.
// The live video is seen as soon as possible: headsets run at their fastest rate, and Linux displays only show the newest
// picture.
constexpr int kRefreshAutoMinLatency = 0;
// Every picture stays equally long. They have to wait for their turn, see PictureSpacer (headsets) and SpareDelay (Linux).
constexpr int kRefreshAutoEvenMotion = -1;

//===================================================================================
//===================================================================================
inline bool isAutoRefresh(int setting_hz)
{
    return setting_hz <= 0;
}

//===================================================================================
//===================================================================================
// The refresh rate of a headset display, of those it offers: the one nearest to the setting. Auto is the fastest one, or
// with even motion the fastest that is a multiple of the camera's pictures per second, or else shows every second,
// third... of them: at 72 Hz every fifth of 60 pictures per second stays twice as long. The fastest again without such a
// rate, or when camera_fps is not known (0). While the user looks at recordings both suit those with 60 and 30.
inline float headsetRefreshRate(const float* rates_hz, int count, int setting_hz, double camera_fps, bool recordings)
{
    // 29 pictures per second (OV3660 at 1280x720) count as 30.
    constexpr double kTolerance = 0.035;
    constexpr double kRecordings = 60.0;
    const double fps = recordings ? kRecordings : setting_hz == kRefreshAutoEvenMotion ? camera_fps : 0.0;
    float best = 0.0f;
    bool best_even = false;
    for (int i = 0; i < count; i++)
    {
        const float rate = rates_hz[i];
        const float wanted = static_cast<float>(setting_hz);
        const bool even = showsEvenly(rate, fps, kTolerance);
        const bool better = setting_hz > 0 ? std::fabs(rate - wanted) < std::fabs(best - wanted)
                                           : even != best_even ? even : rate > best;
        if (i == 0 || better)
        {
            best = rate;
            best_even = even;
        }
    }
    return best;
}

}
