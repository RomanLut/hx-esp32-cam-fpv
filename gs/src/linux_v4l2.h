#pragma once

#include <cstdint>
#include <string>

// What the users of the kernel's video codecs (V4L2 memory-to-memory devices) share. The "output" side of such a device
// takes the data in, its "capture" side gives the result.
namespace gs::v4l2
{

// ioctl that goes on after a signal.
int control(int fd, unsigned long request, void* argument);

// Path of a device that makes one format of the other, both as V4L2_PIX_FMT_*. Empty without one.
std::string findCodec(uint32_t from, uint32_t to, const char* name);

}
