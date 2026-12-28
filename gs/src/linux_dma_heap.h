#pragma once

#include <cstddef>
#include <cstdint>

namespace gs
{

//===================================================================================
//===================================================================================
// A buffer of physically contiguous memory from a DMA heap of the kernel, which video decoder and display can use
// directly. The CPU reads it through its cache, 5 times faster than the drivers' own buffers; see
// LinuxDmabufFrame::beginCpuRead().
struct DmaBuffer
{
    int fd = -1;
    // Its inode: tells it from another buffer that gets the same fd later.
    uint64_t id = 0;
    size_t size = 0;
    uint8_t* pixels = nullptr;

    DmaBuffer() = default;
    ~DmaBuffer();
    DmaBuffer(const DmaBuffer&) = delete;
    DmaBuffer& operator=(const DmaBuffer&) = delete;

    // Allocates at least that many bytes and maps them. False without memory.
    bool allocate(int heap, size_t bytes);
};

// File descriptor of the heap, or -1 when the kernel has none (before 5.6).
int openDmaHeap();

}
