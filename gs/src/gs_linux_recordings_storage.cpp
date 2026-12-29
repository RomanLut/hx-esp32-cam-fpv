#include "gs_linux_recordings_storage.h"

#include <fcntl.h>
#include <limits.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <string>

#include "Log.h"
#include "gs_sync_directory.h"

namespace
{

// A power cut takes at most what came after the last sync.
constexpr auto kSyncPeriod = std::chrono::seconds(2);
// With a 32-bit off_t, the default on 32-bit Linux, a recording ends at 2 GB.
static_assert(sizeof(off_t) >= 8, "build with _FILE_OFFSET_BITS=64");

//===================================================================================
//===================================================================================
// Returns the directory that contains the running Linux GS executable.
std::string getExecutableDirectory()
{
    char path[PATH_MAX] = {};
    const ssize_t length = readlink("/proc/self/exe", path, sizeof(path) - 1);
    if (length <= 0)
    {
        return ".";
    }

    path[length] = '\0';
    std::string executable_path(path);
    const size_t separator = executable_path.find_last_of('/');
    if (separator == std::string::npos)
    {
        return ".";
    }
    if (separator == 0)
    {
        return "/";
    }
    return executable_path.substr(0, separator);
}

//===================================================================================
//===================================================================================
// Owns the Linux recordings storage instance for explicit shared binding.
LinuxRecordingsStorage s_linux_recordings_storage;

} // namespace

//===================================================================================
//===================================================================================
// Returns the shared Linux recordings storage instance for explicit binding.
RecordingsStorage& getLinuxRecordingsStorage()
{
    return s_linux_recordings_storage;
}

//===================================================================================
//===================================================================================
// Queries free space in the Linux GS recordings directory.
bool LinuxRecordingsStorage::queryGroundStorageStatus(GroundStorageStatus& status) const
{
    struct statvfs fs = {};
    const std::string directory = recordingDirectory();
    if (statvfs(directory.c_str(), &fs) != 0)
    {
        status = {};
        return false;
    }

    status.free_space_bytes = static_cast<uint64_t>(fs.f_bavail) * static_cast<uint64_t>(fs.f_frsize);
    status.total_space_bytes = static_cast<uint64_t>(fs.f_blocks) * static_cast<uint64_t>(fs.f_frsize);
    return true;
}

//===================================================================================
//===================================================================================
// Returns the Linux GS directory where recording files are written.
std::string LinuxRecordingsStorage::recordingDirectory() const
{
    return getExecutableDirectory();
}

//===================================================================================
//===================================================================================
// The writing thread calls the methods below, so it has to end first.
LinuxRecordingsStorage::~LinuxRecordingsStorage()
{
    stopRecording("exit");
}

//===================================================================================
//===================================================================================
// Creates a Linux recording file for shared recording output. Never opens an existing one:
// it would be emptied.
bool LinuxRecordingsStorage::openRecordingFile(const std::string& path)
{
    m_record_fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (m_record_fd < 0)
    {
        LOGW("recording open failed errno={} ({})", errno, std::strerror(errno));
        return false;
    }
    m_record_path = path;
    m_synced = std::chrono::steady_clock::now();
    gs::syncDirectoryOf(path);
    return true;
}

//===================================================================================
//===================================================================================
// Writes raw recording bytes into the current Linux recording file. The system can take a part of them only.
bool LinuxRecordingsStorage::writeRecordingData(const void* data, size_t size)
{
    const uint8_t* cursor = static_cast<const uint8_t*>(data);
    while (m_record_fd >= 0 && size > 0)
    {
        const ssize_t written = ::write(m_record_fd, cursor, size);
        if (written < 0 && errno == EINTR)
        {
            continue;
        }
        if (written <= 0)
        {
            LOGW("recording write failed errno={} ({})", errno, std::strerror(errno));
            return false;
        }
        cursor += written;
        size -= static_cast<size_t>(written);
    }
    return m_record_fd >= 0;
}

//===================================================================================
//===================================================================================
// Repositions the current Linux recording file cursor.
bool LinuxRecordingsStorage::seekRecordingFile(long offset, int origin)
{
    return m_record_fd >= 0 && ::lseek(m_record_fd, offset, origin) != static_cast<off_t>(-1);
}

//===================================================================================
//===================================================================================
// Cuts the file off and goes on there.
bool LinuxRecordingsStorage::truncateRecordingFile(uint64_t size)
{
    const off_t end = static_cast<off_t>(size);
    if (m_record_fd < 0 || ::ftruncate(m_record_fd, end) != 0 || ::lseek(m_record_fd, end, SEEK_SET) != end)
    {
        LOGW("recording truncate failed errno={} ({})", errno, std::strerror(errno));
        return false;
    }
    return true;
}

//===================================================================================
//===================================================================================
// Without "now" from time to time only: it makes a card busy, and the shared logic asks at every few frames.
bool LinuxRecordingsStorage::flushRecordingFile(bool now)
{
    if (m_record_fd < 0)
    {
        return false;
    }
    return (!now && std::chrono::steady_clock::now() - m_synced < kSyncPeriod) || syncRecordingFile();
}

//===================================================================================
//===================================================================================
// Brings the data to the storage. The system reports there that it could not write data it had accepted.
bool LinuxRecordingsStorage::syncRecordingFile()
{
    int result = 0;
    do
    {
        result = ::fdatasync(m_record_fd);
    } while (result != 0 && errno == EINTR);
    m_synced = std::chrono::steady_clock::now();
    // EINVAL: the file system has no sync, which says nothing about the data.
    if (result != 0 && errno != EINVAL)
    {
        LOGW("recording sync failed errno={} ({})", errno, std::strerror(errno));
        return false;
    }
    return true;
}

//===================================================================================
//===================================================================================
// Closes the active Linux recording file, or deletes it.
bool LinuxRecordingsStorage::closeRecordingFile(bool keep)
{
    if (m_record_fd < 0)
    {
        return true;
    }
    bool complete = !keep || syncRecordingFile();
    if (::close(m_record_fd) != 0)
    {
        LOGW("recording close failed errno={} ({})", errno, std::strerror(errno));
        complete = false;
    }
    m_record_fd = -1;
    if (!keep && ::unlink(m_record_path.c_str()) != 0)
    {
        LOGW("recording delete failed errno={} ({})", errno, std::strerror(errno));
        complete = false;
    }
    return complete;
}
