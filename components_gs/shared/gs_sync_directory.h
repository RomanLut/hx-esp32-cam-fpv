#pragma once

#include <fcntl.h>
#include <string>
#include <unistd.h>

namespace gs
{

//===================================================================================
//===================================================================================
// Brings the name of a new file to the storage: syncing a file does not include its directory entry, and without that the
// file is gone after a power cut. Not every file system can do it, which is no error.
inline void syncDirectoryOf(const std::string& path)
{
    const size_t separator = path.find_last_of('/');
    const std::string directory = separator == std::string::npos ? "." : separator == 0 ? "/" : path.substr(0, separator);
    const int fd = ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0)
    {
        ::fsync(fd);
        ::close(fd);
    }
}

}
