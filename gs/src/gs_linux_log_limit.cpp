#include "gs_linux_log_limit.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace
{

//===================================================================================
//===================================================================================
// Reads size bytes of a file from offset on; false when they cannot be read.
bool readPart(int fd, off_t offset, size_t size, std::string& part)
{
    part.assign(size, '\0');
    size_t done = 0;
    while (done < size)
    {
        const ssize_t n = pread(fd, &part[done], size - done, offset + static_cast<off_t>(done));
        if (n < 0 && errno == EINTR)
        {
            continue;
        }
        if (n <= 0)
        {
            return false;
        }
        done += static_cast<size_t>(n);
    }
    return true;
}

} // namespace

//===================================================================================
//===================================================================================
// Keeps the first and the last quarter of the limit, in whole lines, and says so in between:
// the start of a session tells which radios, screen and settings it began with, the end what
// happened last.
//
// The file is shortened in place, because the shell opened it for everything the GS and its
// tools print. That works only with a descriptor in append mode (">>"): each writer then goes on
// at the new end. With ">" the next line would land at the old position, behind a hole.
// A line that another process writes during these few milliseconds may be lost.
bool shortenLogFile(int fd, size_t limit)
{
    struct stat status = {};
    const int flags = fcntl(fd, F_GETFL);
    if (fstat(fd, &status) != 0 || !S_ISREG(status.st_mode) || static_cast<size_t>(status.st_size) <= limit ||
        flags < 0 || (flags & O_APPEND) == 0)
    {
        return false;
    }
    // The descriptor itself is write-only.
    const std::string path = "/proc/self/fd/" + std::to_string(fd);
    const int in = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (in < 0)
    {
        return false;
    }
    const size_t quarter = limit / 4;
    std::string head;
    std::string tail;
    const bool complete = readPart(in, 0, quarter, head) &&
                          readPart(in, status.st_size - static_cast<off_t>(quarter), quarter, tail);
    close(in);
    if (!complete)
    {
        return false;
    }
    head.resize(head.rfind('\n') + 1);
    // Without a line end the tail is the middle of one very long line.
    const size_t first_line_end = tail.find('\n');
    tail.erase(0, first_line_end == std::string::npos ? tail.size() : first_line_end + 1);
    if (ftruncate(fd, static_cast<off_t>(head.size())) != 0)
    {
        return false;
    }
    const std::string text = "... older lines were removed to limit the size of this log ...\n" + tail;
    size_t done = 0;
    while (done < text.size())
    {
        const ssize_t n = write(fd, text.data() + done, text.size() - done);
        if (n < 0 && errno == EINTR)
        {
            continue;
        }
        if (n <= 0)
        {
            return false;
        }
        done += static_cast<size_t>(n);
    }
    return true;
}

//===================================================================================
//===================================================================================
// boot_selection.sh sends the output to a file in /tmp, which is memory: 10 MB on the RubyFPV
// image of the Raspberry Pi 4, full after about 1.5 hours. The script gives the limit in the
// environment, so that a log which somebody writes on purpose stays complete.
void limitLinuxLogSize()
{
    static const size_t limit = []() -> size_t
    {
        const char* const kilobytes = std::getenv("ESP32CAMFPV_LOG_LIMIT_KB");
        return kilobytes != nullptr ? std::strtoul(kilobytes, nullptr, 10) * 1024 : 0;
    }();
    if (limit == 0)
    {
        return;
    }
    // LOGx prints with stdio: holding its lock keeps the lines of other threads out of the
    // moment between reading the end and writing it back.
    flockfile(stdout);
    std::fflush(stdout);
    shortenLogFile(STDOUT_FILENO, limit);
    funlockfile(stdout);
}
