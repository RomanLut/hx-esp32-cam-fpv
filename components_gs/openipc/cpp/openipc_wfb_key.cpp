#include "openipc_wfb_key.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <mutex>
#include <sys/stat.h>
#include <unistd.h>

namespace gs::openipc
{
namespace
{
// wfb-ng stores the local secret key followed by the remote public key, both 32 bytes.
constexpr size_t kKeySize = 64;

//===================================================================================
//===================================================================================
// Reject obvious corruption. Only authenticated radio traffic can confirm the pairing.
bool validKey(const std::string& bytes)
{
    return bytes.size() == kKeySize &&
           bytes.find_first_not_of('\0') < 32 &&
           bytes.find_first_not_of('\0', 32) != std::string::npos;
}

//===================================================================================
//===================================================================================
// Read a regular file only, including on removable media controlled by the user.
std::string readKey(const std::string& path)
{
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
    {
        return {};
    }
    struct stat info{};
    char data[kKeySize];
    const bool ok = fstat(fd, &info) == 0 && S_ISREG(info.st_mode) &&
                    info.st_size == sizeof(data) && read(fd, data, sizeof(data)) == sizeof(data);
    close(fd);
    return ok ? std::string(data, sizeof(data)) : std::string();
}
}

//===================================================================================
//===================================================================================
// Preserve existing manual keys, even when unreadable, so errors remain visible.
std::string WfbKeyFiles::activePath() const
{
    struct stat info{};
    if (lstat(custom.c_str(), &info) == 0 || errno != ENOENT)
    {
        return custom;
    }
    return bundled;
}

//===================================================================================
//===================================================================================
// Older Android builds also copied the default into the override location.
bool WfbKeyFiles::usesCustomKey() const
{
    if (activePath() != custom)
    {
        return false;
    }
    const auto key = readKey(custom);
    return key.empty() || key != readKey(bundled);
}

//===================================================================================
//===================================================================================
// Atomically publish a complete private key without truncating the working key on error.
std::string WfbKeyFiles::install(const std::string& bytes) const
{
    if (!validKey(bytes))
    {
        return "Invalid key. Choose a 64-byte gs.key";
    }
    std::string temp = custom + ".XXXXXX";
    const int fd = mkstemp(temp.data());
    if (fd < 0)
    {
        return "Cannot create key file";
    }
    const bool saved = write(fd, bytes.data(), bytes.size()) == static_cast<ssize_t>(bytes.size()) &&
                       fsync(fd) == 0;
    const bool closed = close(fd) == 0;
    if (!saved || !closed || rename(temp.c_str(), custom.c_str()) != 0)
    {
        unlink(temp.c_str());
        return "Cannot save gs.key";
    }
    return {};
}

//===================================================================================
//===================================================================================
// Remove the override only when the bundled key is available.
std::string WfbKeyFiles::restore() const
{
    if (!validKey(readKey(bundled)))
    {
        return "Default key unavailable";
    }
    if (unlink(custom.c_str()) != 0 && errno != ENOENT)
    {
        return "Cannot remove custom key";
    }
    return {};
}

#ifdef __ANDROID__
namespace
{
std::mutex s_pickerMutex;
std::promise<WfbKeyInput> s_picker;
bool s_requested = false;
bool s_pending = false;
}

//===================================================================================
//===================================================================================
// Hand off to the activity without retaining a native transport across the system picker.
std::future<WfbKeyInput> pickWfbKey()
{
    std::lock_guard<std::mutex> lock(s_pickerMutex);
    if (s_pending)
    {
        // A previous activity can still own the system picker after a mode switch.
        // Its result must never complete a different import.
        std::promise<WfbKeyInput> busy;
        busy.set_value({{}, "Another import is in progress"});
        return busy.get_future();
    }
    s_picker = {};
    s_requested = true;
    s_pending = true;
    return s_picker.get_future();
}

//===================================================================================
//===================================================================================
// The Android state sync launches the picker once on the main thread.
bool consumeWfbKeyRequest()
{
    std::lock_guard<std::mutex> lock(s_pickerMutex);
    const bool requested = s_requested;
    s_requested = false;
    return requested;
}

//===================================================================================
//===================================================================================
// Return the selection to the transport thread, including cancellation and read errors.
void finishWfbKeyRequest(WfbKeyInput input)
{
    std::lock_guard<std::mutex> lock(s_pickerMutex);
    if (s_pending)
    {
        s_pending = false;
        s_picker.set_value(std::move(input));
    }
}
#else
//===================================================================================
//===================================================================================
// Distinguish a missing key (try other drives) from an invalid key.
WfbKeyInput readUsbKey(const std::string& directory)
{
    const std::string path = directory + "/gs.key";
    struct stat info{};
    if (lstat(path.c_str(), &info) != 0 && errno == ENOENT)
    {
        return {};
    }
    auto bytes = readKey(path);
    if (!validKey(bytes))
    {
        return {{}, "Invalid or unreadable gs.key"};
    }
    return {std::move(bytes), {}};
}
#endif
}
