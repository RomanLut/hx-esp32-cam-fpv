#include "linux_dma_heap.h"

#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

#include "Log.h"

namespace gs
{

namespace
{

// linux/dma-heap.h, which the headers of Raspberry Pi OS Buster do not have.
struct DmaHeapAllocation
{
    uint64_t length;
    uint32_t fd;
    uint32_t fd_flags;
    uint64_t heap_flags;
};
constexpr unsigned long kDmaHeapAllocate = _IOWR('H', 0x0, DmaHeapAllocation);
// The heaps of physically contiguous memory.
constexpr const char* kHeaps[] = {"/dev/dma_heap/reserved", "/dev/dma_heap/linux,cma"};

}

//===================================================================================
//===================================================================================
// The display may still hold on to the memory.
DmaBuffer::~DmaBuffer()
{
    if (pixels != nullptr)
    {
        munmap(pixels, size);
    }
    if (fd >= 0)
    {
        close(fd);
    }
}

//===================================================================================
//===================================================================================
// Whole pages.
bool DmaBuffer::allocate(int heap, size_t bytes)
{
    const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    size = (bytes + page - 1) / page * page;
    DmaHeapAllocation allocation = {};
    allocation.length = size;
    allocation.fd_flags = O_RDWR | O_CLOEXEC;
    if (ioctl(heap, kDmaHeapAllocate, &allocation) != 0)
    {
        LOGE("Video decoder: no memory for a picture of {} bytes: {}", size, std::strerror(errno));
        return false;
    }
    fd = static_cast<int>(allocation.fd);
    struct stat status = {};
    id = fstat(fd, &status) == 0 ? static_cast<uint64_t>(status.st_ino) : 0;
    void* const address = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (address == MAP_FAILED)
    {
        LOGE("Video decoder: a buffer of {} bytes cannot be mapped: {}", size, std::strerror(errno));
        return false;
    }
    pixels = static_cast<uint8_t*>(address);
    return true;
}

//===================================================================================
//===================================================================================
int openDmaHeap()
{
    for (const char* heap : kHeaps)
    {
        const int fd = open(heap, O_RDWR | O_CLOEXEC);
        if (fd >= 0)
        {
            return fd;
        }
    }
    return -1;
}

}
