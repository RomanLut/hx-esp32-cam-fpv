#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include "packets.h"

namespace gs::core
{

//===================================================================================
//===================================================================================
// Assembles video frames from a stream of incoming video packets,
// handling multi-part frames, FEC restoration tracking, and buffer pool management.
class VideoFrameAssembler
{
public:
    struct FrameBuffer
    {
        std::vector<uint8_t> data;
    };

    using FrameBufferPtr = std::shared_ptr<FrameBuffer>;

    struct Stats
    {
        uint32_t discarded_frames = 0;
    };

    struct Result
    {
        bool lostPartialFrame = false;
        uint8_t lostPartialParts = 0;
        int lostWholeFrames = 0;
        bool abandonedOnNewFrameWhileWaitingNextPart = false;

        bool completedFrame = false;
        bool completedRestoredByFec = false;
        uint8_t completedPartIndex = 0;
        uint32_t completedFrameIndex = 0;
        FrameBufferPtr frameData;

        // Set when this packet's payload was appended to the frame in order, so a streaming
        // consumer (the JPEG decoder) can follow the frame while it is still arriving.
        // appendedData points into the caller's payload and is valid only during the call
        // chain that passed it to pushPacket().
        bool appendedPart = false;
        bool appendedLastPart = false;
        uint8_t appendedPartIndex = 0;
        uint32_t appendedFrameIndex = 0;
        const uint8_t* appendedData = nullptr;
        size_t appendedSize = 0;
    };

    VideoFrameAssembler();

    uint32_t currentFrameIndex() const;

    Result pushPacket(const Air2Ground_Video_Packet& packet,
                      const uint8_t* payload,
                      size_t payloadSize,
                      bool restoredByFec);
    Stats consumeStats();

private:
    struct FrameBufferPoolState
    {
        explicit FrameBufferPoolState(size_t count);

        std::mutex mutex;
        std::vector<std::unique_ptr<FrameBuffer>> free_buffers;
    };

    FrameBufferPtr acquireFrameBuffer();

    std::shared_ptr<FrameBufferPoolState> m_frameBufferPool;
    FrameBufferPtr m_currentFrame;
    uint32_t m_frameIndex = 0;
    uint8_t m_nextPartIndex = 0;
    bool m_restoredByFec = false;
    bool m_discardCurrentFrame = false;
    uint32_t m_discardedFrames = 0;
};

}
