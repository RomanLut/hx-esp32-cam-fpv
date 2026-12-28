#pragma once

#include <atomic>

namespace gs::display
{

inline std::atomic<double> s_camera_rate = {0.0};

// Pictures per second that the camera says it sends: written in its video stream, given by its video mode or by its TV
// standard. Never measured, unlike LiveVideoRate. Each mode sets it when it learns it and the render thread asks for it.
// 0 when the camera does not tell, and after a change of the mode until the new camera tells. It stays without reception.
inline void setCameraRate(double fps)
{
    s_camera_rate.store(fps, std::memory_order_relaxed);
}

inline double cameraRate()
{
    return s_camera_rate.load(std::memory_order_relaxed);
}

}
