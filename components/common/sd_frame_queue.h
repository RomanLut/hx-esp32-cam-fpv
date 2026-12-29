#pragma once

#include <cstddef>
#include <cstdint>

#include "circular_buffer.h"

//===================================================================================
//===================================================================================
// The camera pictures on their way to the SD card. In the byte queues between the camera and the card every piece has a
// small header, and it goes in with it or not at all. A picture that lost a piece is known to be damaged, so it can
// neither be cut short in the file nor grow together with the next one.

//===================================================================================
//===================================================================================
// Where a picture belongs. It travels with the picture, so the writer finds the end of a recording and a change of the
// format exactly between the right two pictures, however late it gets to them.
struct SdPictureInfo
{
    // Different for every recording and for every change of the camera settings.
    uint32_t recording = 0;
    uint32_t format_id = 0;
    // rate / scale pictures per second.
    uint16_t rate = 0;
    uint16_t scale = 1;
    uint16_t width = 0;
    uint16_t height = 0;

    bool sameFile(const SdPictureInfo& other) const
    {
        return recording == other.recording && format_id == other.format_id;
    }
};

//===================================================================================
//===================================================================================
// The side of the camera. Called from the camera task, so it only copies.
class SdFrameSender
{
public:
    explicit SdFrameSender(Circular_Buffer& queue) : m_queue(queue) {}

    // They return false when the piece found no room, or belongs to a picture that lost one before.
    IRAM_ATTR bool begin(const SdPictureInfo& info);
    IRAM_ATTR bool add(const void* data, size_t size);
    IRAM_ATTR bool end();
    // The picture is damaged, or its end will not come: what follows must not go to it.
    void abandon() { m_open = false; }

private:
    IRAM_ATTR bool put(uint8_t type, const void* data, size_t size);

    Circular_Buffer& m_queue;
    bool m_open = false;
};

//===================================================================================
//===================================================================================
// The side of the card. It alone takes bytes out of the queue. The caller holds the lock of the queue for size(), read()
// and skip(), but not while it looks at bytes that are already there.
class SdFrameReceiver
{
public:
    explicit SdFrameReceiver(Circular_Buffer& queue) : m_queue(queue) {}

    enum class Found
    {
        // Wait for more.
        Nothing,
        // skip() this many bytes, they belong to a damaged picture, and look again.
        Garbage,
        // Take this picture with nextPiece() until it is empty.
        Picture,
    };
    // "available" is the size of the queue. "size" gets the number of bytes to skip, or of the picture.
    Found find(size_t available, size_t& size);
    // Of the picture that find() has found.
    const SdPictureInfo& info() const { return m_info; }
    // The next piece of the picture: skip "header" bytes, then read "size" bytes. False at the end of the picture, whose
    // last "header" bytes are to be skipped too.
    bool nextPiece(size_t& header, size_t& size);

private:
    static constexpr size_t kHeader = 4;

    bool readHeader(size_t offset, size_t available, uint8_t& type, size_t& size);

    Circular_Buffer& m_queue;
    // How far find() has looked, and what it knows of the picture that begins with the queue.
    size_t m_offset = 0;
    bool m_open = false;
    size_t m_picture_size = 0;
    SdPictureInfo m_info;
};
