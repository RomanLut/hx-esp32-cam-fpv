#include "avi_segment_writer.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

#include "avi.h"

//===================================================================================
//===================================================================================
// A file that nobody finished stays as it is, but does not stay open: the card has only two descriptors.
AviSegmentWriter::~AviSegmentWriter()
{
    if (m_fd >= 0)
    {
        ::close(m_fd);
    }
}

//===================================================================================
//===================================================================================
// Starts the file with the header of an unfinished one.
void AviSegmentWriter::begin(const char* path, int fd, const Format& format, uint8_t* block, size_t block_size)
{
    m_path = path;
    m_fd = fd;
    m_format = format;
    m_block = block;
    m_block_size = block_size;
    m_written = 0;
    m_reported = 0;
    m_frames = 0;
    m_failed = false;
    buildUnfinishedAviHdr(format.rate, format.scale, format.width, format.height);
    std::memcpy(m_block, aviHeader, AVI_HEADER_LEN);
    m_filled = AVI_HEADER_LEN;
}

//===================================================================================
//===================================================================================
// Writes all of it: a full card may take a part of the data and report no error for that.
bool AviSegmentWriter::write(const void* data, size_t size)
{
    const uint8_t* from = static_cast<const uint8_t*>(data);
    while (size > 0)
    {
        const ssize_t written = ::write(m_fd, from, size);
        if (written < 0 && errno == EINTR)
        {
            continue;
        }
        if (written <= 0)
        {
            return false;
        }
        from += written;
        size -= static_cast<size_t>(written);
        m_written += static_cast<size_t>(written);
    }
    return true;
}

//===================================================================================
//===================================================================================
// The chunk header. Sizes in the file are multiples of four.
bool AviSegmentWriter::beginFrame(size_t size)
{
    m_padded_size = (size + 3) & ~static_cast<size_t>(3);
    uint8_t header[CHUNK_HDR];
    const uint32_t chunk_size = static_cast<uint32_t>(m_padded_size);
    std::memcpy(header, dcBuf, 4);
    std::memcpy(header + 4, &chunk_size, 4);
    return put(header, sizeof(header));
}

//===================================================================================
//===================================================================================
// The free part of the block.
uint8_t* AviSegmentWriter::room(size_t& size)
{
    size = std::min(size, m_block_size - m_filled);
    return m_block + m_filled;
}

//===================================================================================
//===================================================================================
// Counts bytes in the block and writes a full one. After an error everything is dropped until finish().
bool AviSegmentWriter::add(size_t size)
{
    m_filled += size;
    if (m_filled < m_block_size)
    {
        return !m_failed;
    }
    m_filled = 0;
    m_failed = m_failed || !write(m_block, m_block_size);
    return !m_failed;
}

//===================================================================================
//===================================================================================
// Copies a few bytes into the block.
bool AviSegmentWriter::put(const uint8_t* data, size_t size)
{
    while (size > 0)
    {
        size_t part = size;
        // Not as an argument of memcpy(): the compiler may read "part" before room() has made it smaller.
        uint8_t* const to = room(part);
        std::memcpy(to, data, part);
        data += part;
        size -= part;
        add(part);
    }
    return !m_failed;
}

//===================================================================================
//===================================================================================
// The filler and the index entry: from here on the frame belongs to the file.
bool AviSegmentWriter::endFrame()
{
    const uint8_t filler[4] = {};
    // The chunk began at a multiple of four, counted from the end of the header.
    if (!put(filler, (4 - (size() - AVI_HEADER_LEN) % 4) % 4) || m_frames >= DVR_MAX_FRAMES)
    {
        return false;
    }
    buildAviIdx(m_padded_size);
    m_frames++;
    return true;
}

//===================================================================================
//===================================================================================
// Index, then header: the header of a finished file promises that all the rest is there.
bool AviSegmentWriter::writeEnd()
{
    finalizeAviIndex(static_cast<uint16_t>(m_frames));
    while (true)
    {
        const size_t size = writeAviIndex(m_block + m_filled, m_block_size - m_filled);
        m_filled += size;
        if (m_filled == m_block_size || size == 0)
        {
            const size_t block = m_filled;
            m_filled = 0;
            if (!write(m_block, block))
            {
                return false;
            }
        }
        if (size == 0)
        {
            break;
        }
    }
    buildAviHdr(m_format.rate, m_format.scale, m_format.width, m_format.height, static_cast<uint16_t>(m_frames));
    if (::fsync(m_fd) != 0 || ::lseek(m_fd, 0, SEEK_SET) != 0)
    {
        return false;
    }
    const size_t end = m_written;
    const bool written = write(aviHeader, AVI_HEADER_LEN);
    m_written = end;
    return written && ::fsync(m_fd) == 0;
}

//===================================================================================
//===================================================================================
// Finishes the file after an error. "known_size" is what it reached. With "can_grow" all whole frames stay and the index
// follows; else the index takes the place of the last frames, as only that size is known to fit on the card. The file is
// opened again for this, because FatFs keeps a disk error with the descriptor and refuses every later call on it.
bool AviSegmentWriter::repair(size_t& known_size, bool can_grow)
{
    m_fd = ::open(m_path.c_str(), O_RDWR);
    if (m_fd < 0)
    {
        return false;
    }
    bool repaired = false;
    const off_t size = ::lseek(m_fd, 0, SEEK_END);
    if (size >= 0)
    {
        if (can_grow)
        {
            // Not later: the file becomes shorter here.
            known_size = std::min(known_size, static_cast<size_t>(size));
        }
        size_t end = 0;
        m_frames = fitAviFrames(static_cast<uint16_t>(m_frames), known_size, !can_grow, end);
        m_filled = 0;
        if (m_frames > 0 && ::ftruncate(m_fd, static_cast<off_t>(end)) == 0 &&
            ::lseek(m_fd, static_cast<off_t>(end), SEEK_SET) == static_cast<off_t>(end))
        {
            m_written = end;
            repaired = writeEnd();
        }
    }
    repaired = ::close(m_fd) == 0 && repaired;
    m_fd = -1;
    return repaired;
}

//===================================================================================
//===================================================================================
// The end of the file.
bool AviSegmentWriter::finish()
{
    if (m_fd < 0)
    {
        return false;
    }
    bool complete = !m_failed && (m_frames == 0 || writeEnd());
    complete = ::close(m_fd) == 0 && complete;
    m_fd = -1;
    m_failed = false;
    if (!complete && m_frames > 0)
    {
        size_t size = m_written;
        if (!repair(size, true) && m_frames > 0)
        {
            repair(size, false);
        }
    }
    if (m_frames == 0)
    {
        // Nothing but a header and perhaps a part of the first picture.
        ::unlink(m_path.c_str());
    }
    return complete;
}

//===================================================================================
//===================================================================================
// What went to the card since the last call.
size_t AviSegmentWriter::takeWritten()
{
    const size_t written = m_written > m_reported ? m_written - m_reported : 0;
    m_reported = m_written;
    return written;
}
