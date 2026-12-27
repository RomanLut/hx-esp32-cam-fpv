#pragma once

#include <cstdint>
#include <memory>
#include <vector>

namespace gs
{

//===================================================================================
//===================================================================================
// Records pictures that the ground station decoded or drew itself, on a thread of its own: the decoder must not wait
// for the storage, or samples get lost. The GS record key starts and stops the recording, see RecordingsStorage.
class IPictureRecorder
{
public:
    // An RGBA picture, not changed any more while the recorder has it.
    using Pixels = std::shared_ptr<std::vector<uint8_t>>;

    virtual ~IPictureRecorder() = default;

    // The mode with the pictures begins.
    virtual void start() = 0;
    // It ends: writes what still waits and ends a running recording.
    virtual void stop() = 0;
    // The next picture. squeezed: its pixels are 4:3 and it is to be shown as 16:9. fps is the rate of the camera, number counts with this rate: the picture before stays longer in
    // the file for missing numbers, so its time stays right.
    virtual void add(const Pixels& pixels, int width, int height, bool squeezed, uint8_t fps, uint32_t number) = 0;
};

}
