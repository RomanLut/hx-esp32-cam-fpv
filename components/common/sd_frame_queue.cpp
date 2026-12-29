#include "sd_frame_queue.h"

#include <cstring>

namespace
{

// Types of a piece, the first byte of its header. The second one is always the same, the others are the size.
constexpr uint8_t kBegin = 1;
constexpr uint8_t kData = 2;
constexpr uint8_t kEnd = 3;
constexpr uint8_t kMark = 0xA5;
// No picture of the cameras comes near this. A camera that never ends a picture must not fill the queue for ever.
constexpr size_t kLargestPicture = 1024 * 1024;

}

//===================================================================================
//===================================================================================
// Header and data, or nothing.
bool SdFrameSender::put(uint8_t type, const void* data, size_t size)
{
    // write() wants one byte more than it needs.
    if (m_queue.get_space_left() <= size + 4)
    {
        m_open = false;
        return false;
    }
    const uint8_t header[4] = {type, kMark, static_cast<uint8_t>(size), static_cast<uint8_t>(size >> 8)};
    m_queue.write(header, sizeof(header));
    if (size > 0)
    {
        m_queue.write(data, size);
    }
    return true;
}

//===================================================================================
//===================================================================================
// A new picture. One before that has no end is dropped by the other side.
bool SdFrameSender::begin(const SdPictureInfo& info)
{
    m_open = true;
    return put(kBegin, &info, sizeof(info));
}

//===================================================================================
//===================================================================================
// Some bytes of the picture.
bool SdFrameSender::add(const void* data, size_t size)
{
    return m_open && put(kData, data, size);
}

//===================================================================================
//===================================================================================
// The picture is complete.
bool SdFrameSender::end()
{
    const bool sent = m_open && put(kEnd, nullptr, 0);
    m_open = false;
    return sent;
}

//===================================================================================
//===================================================================================
// False when the piece is not in the queue as a whole: the task between the queues moves bytes, not pieces.
bool SdFrameReceiver::readHeader(size_t offset, size_t available, uint8_t& type, size_t& size)
{
    if (offset + kHeader > available)
    {
        return false;
    }
    type = m_queue.peek(offset);
    size = m_queue.peek(offset + 2) | (static_cast<size_t>(m_queue.peek(offset + 3)) << 8);
    return offset + kHeader + size <= available;
}

//===================================================================================
//===================================================================================
// Goes on where the last call stopped.
SdFrameReceiver::Found SdFrameReceiver::find(size_t available, size_t& size)
{
    uint8_t type = 0;
    size_t piece = 0;
    while (readHeader(m_offset, available, type, piece))
    {
        const size_t begin = m_offset;
        if (type == kBegin && begin > 0)
        {
            // What came before has no end.
            size = begin;
            m_offset = 0;
            m_open = false;
            return Found::Garbage;
        }
        m_offset += kHeader + piece;
        if (type == kBegin)
        {
            m_open = true;
            m_picture_size = 0;
            uint8_t info[sizeof(m_info)] = {};
            for (size_t i = 0; i < sizeof(info) && i < piece; i++)
            {
                info[i] = m_queue.peek(begin + kHeader + i);
            }
            std::memcpy(&m_info, info, sizeof(info));
        }
        else if (type == kData)
        {
            m_picture_size += piece;
        }
        if (m_open && type == kEnd && m_picture_size > 0)
        {
            size = m_picture_size;
            m_offset = 0;
            m_open = false;
            return Found::Picture;
        }
        if (!m_open || type == kEnd || m_picture_size > kLargestPicture)
        {
            // Without a beginning, empty, or too large.
            size = m_offset;
            m_offset = 0;
            m_open = false;
            return Found::Garbage;
        }
    }
    return Found::Nothing;
}

//===================================================================================
//===================================================================================
// find() has seen all pieces of the picture.
bool SdFrameReceiver::nextPiece(size_t& header, size_t& size)
{
    header = 0;
    while (true)
    {
        const uint8_t type = m_queue.peek(header);
        size = m_queue.peek(header + 2) | (static_cast<size_t>(m_queue.peek(header + 3)) << 8);
        header += kHeader;
        if (type == kData && size > 0)
        {
            return true;
        }
        if (type == kEnd)
        {
            size = 0;
            return false;
        }
        // The beginning, with its information.
        header += size;
    }
}
