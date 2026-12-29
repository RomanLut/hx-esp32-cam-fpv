#pragma once

#include "packets.h"

//===================================================================================
//===================================================================================
// What decides, besides the settings, which frame rate a mode of an ESP32 camera has.
struct CameraHardware
{
    // The camera has told it.
    bool known = false;
    bool is_esp32 = false;
    bool is_ov5640 = false;
    bool is_ov3660 = false;

    static CameraHardware of(const AirStats& stats)
    {
        // captureFPS is 0 until the camera has told its sensor.
        return {stats.captureFPS != 0, stats.isEsp32 != 0, stats.isOV5640 != 0, stats.isOV3660 != 0};
    }
};
