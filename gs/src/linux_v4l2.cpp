#include "linux_v4l2.h"

#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cerrno>

#include "Log.h"

namespace gs::v4l2
{

namespace
{

// The driver numbers its devices from 0 on, the ones of the Raspberry Pi 4 are 10 to 16 and 18.
constexpr int kMaxDevices = 64;

//===================================================================================
//===================================================================================
// Reports whether the device offers a format on one of its two sides.
bool hasFormat(int fd, v4l2_buf_type side, uint32_t format)
{
    v4l2_fmtdesc description = {};
    description.type = side;
    while (control(fd, VIDIOC_ENUM_FMT, &description) == 0)
    {
        if (description.pixelformat == format)
        {
            return true;
        }
        description.index++;
    }
    return false;
}

}

//===================================================================================
//===================================================================================
int control(int fd, unsigned long request, void* argument)
{
    int result = 0;
    do
    {
        result = ioctl(fd, request, argument);
    } while (result < 0 && errno == EINTR);
    return result;
}

//===================================================================================
//===================================================================================
// Asks one device after the other.
std::string findCodec(uint32_t from, uint32_t to, const char* name)
{
    for (int i = 0; i < kMaxDevices; i++)
    {
        const std::string path = "/dev/video" + std::to_string(i);
        const int fd = open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
        {
            continue;
        }
        v4l2_capability capability = {};
        constexpr uint32_t kNeeded = V4L2_CAP_VIDEO_M2M_MPLANE | V4L2_CAP_STREAMING;
        const bool found = control(fd, VIDIOC_QUERYCAP, &capability) == 0 && (capability.device_caps & kNeeded) == kNeeded &&
                           hasFormat(fd, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, from) &&
                           hasFormat(fd, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, to);
        close(fd);
        if (found)
        {
            LOGI("{}: {} ({})", name, path, reinterpret_cast<const char*>(capability.card));
            return path;
        }
    }
    return {};
}

}
