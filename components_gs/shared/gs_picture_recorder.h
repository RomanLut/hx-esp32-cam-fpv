#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "gs_frame_rate.h"

namespace gs
{

//===================================================================================
//===================================================================================
// Records pictures that the ground station decoded or drew itself, on a thread of its own: the decoder must not wait
// for the storage, or samples get lost. The GS record key starts and stops the recording, see RecordingsStorage.
class IPictureRecorder
{
public:
    using Pixels = std::shared_ptr<std::vector<uint8_t>>;

    struct RecordedPicture
    {
        // RGBA, or with "planes" as planesPicture() in gs_yuv_picture.h describes them. Not changed any more while the
        // recorder has them.
        Pixels pixels;
        int width = 0;
        int height = 0;
        // The pixels are 4:3 and the picture is to be shown as 16:9.
        bool squeezed = false;
        bool planes = false;
    };

    virtual ~IPictureRecorder() = default;

    // The mode with the pictures begins.
    virtual void start() = 0;
    // It ends: writes what still waits and ends a running recording.
    virtual void stop() = 0;
    // The next picture. fps is the rate of the camera, number counts with this rate: the picture before stays longer in
    // the file for missing numbers, so its time stays right.
    virtual void add(const RecordedPicture& picture, FrameRate fps, uint32_t number) = 0;
};

}
