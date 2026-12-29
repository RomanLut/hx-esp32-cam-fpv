#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

//===================================================================================
//===================================================================================
// Writes one AVI file of the air unit from its first to its last byte, in blocks of a fixed size as the SD card needs
// them for its speed. It owns the file: finish() closes it exactly once, whatever happened before.
//
// The index is the one of avi.h, so there is one file at a time.
class AviSegmentWriter
{
public:
    struct Format
    {
        // rate / scale frames per second.
        uint32_t rate = 0;
        uint32_t scale = 1;
        int width = 0;
        int height = 0;
    };

    ~AviSegmentWriter();

    // Takes over the open, empty file with this path. The block belongs to the caller; the first one begins with the
    // header of an unfinished file, so a player finds the frames when the end is never written.
    void begin(const char* path, int fd, const Format& format, uint8_t* block, size_t block_size);

    // A frame: its size, its bytes in any pieces, its end. They return false when the card did not take the data; the
    // file is to be finished then.
    bool beginFrame(size_t size);
    // Room for the next bytes in the block, at most "size" of them. add() counts what was put there.
    uint8_t* room(size_t& size);
    bool add(size_t size);
    bool endFrame();

    // Writes index and header and closes the file. False when the recording is not complete. After an error the file
    // ends with its last whole frame, on a full card with the last one that fits into it together with the index. A file without any frame is removed.
    bool finish();

    bool isOpen() const { return m_fd >= 0; }
    bool failed() const { return m_failed; }
    uint32_t frames() const { return m_frames; }
    // The bytes for the card so far, also those that still wait in the block.
    size_t size() const { return m_written + m_filled; }
    // The bytes of the last flushed blocks since the last call, for the statistics.
    size_t takeWritten();

private:
    bool write(const void* data, size_t size);
    bool writeEnd();
    bool repair(size_t& known_size, bool can_grow);
    bool put(const uint8_t* data, size_t size);

    std::string m_path;
    int m_fd = -1;
    Format m_format;
    uint8_t* m_block = nullptr;
    size_t m_block_size = 0;
    size_t m_filled = 0;
    size_t m_written = 0;
    size_t m_reported = 0;
    uint32_t m_frames = 0;
    size_t m_padded_size = 0;
    bool m_failed = false;
};
