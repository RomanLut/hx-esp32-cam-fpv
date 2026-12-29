#include "openipc_wfb_key.h"

#include <cstdlib>
#include <filesystem>
#include <mntent.h>
#include <sys/mount.h>
#include <unistd.h>

namespace gs::openipc
{
namespace
{
namespace fs = std::filesystem;

//===================================================================================
//===================================================================================
// Reuse an existing mount. Headless images may have no desktop automounter, so mount
// FAT and exFAT volumes read-only just for this import, in a private empty directory.
WfbKeyInput readVolume(const std::string& device)
{
    FILE* mounts = setmntent("/proc/self/mounts", "r");
    if (!mounts)
    {
        return {{}, "Cannot check USB mounts"};
    }
    char buffer[8192];
    struct mntent entry{};
    while (getmntent_r(mounts, &entry, buffer, sizeof(buffer)))
    {
        std::error_code ec;
        if (device == entry.mnt_fsname ||
            (entry.mnt_fsname[0] == '/' && fs::equivalent(device, entry.mnt_fsname, ec)))
        {
            endmntent(mounts);
            return readUsbKey(entry.mnt_dir);
        }
    }
    endmntent(mounts);

    char directory[] = "/tmp/gs-key-XXXXXX";
    if (!mkdtemp(directory))
    {
        return {{}, "Cannot create USB mount point"};
    }
    WfbKeyInput result;
    for (const char* type : {"vfat", "exfat"})
    {
        if (mount(device.c_str(), directory, type, MS_RDONLY | MS_NODEV | MS_NOSUID | MS_NOEXEC, nullptr) == 0)
        {
            result = readUsbKey(directory);
            if (umount2(directory, MNT_DETACH) != 0)
            {
                return {{}, "Cannot unmount USB drive"};
            }
            break;
        }
    }
    rmdir(directory);
    return result;
}

//===================================================================================
//===================================================================================
// Only USB block devices qualify. Never silently choose between two different keys.
WfbKeyInput findUsbKey()
{
    WfbKeyInput result;
    std::error_code ec;
    for (fs::directory_iterator it("/sys/class/block", ec), end; !ec && it != end; it.increment(ec))
    {
        const auto& path = it->path();
        const std::string name = path.filename().string();
        std::error_code error;
        if (name.rfind("sd", 0) != 0 || fs::canonical(path, error).string().find("/usb") == std::string::npos)
        {
            continue;
        }
        // Skip a partitioned disk itself, but support a filesystem on a bare USB stick.
        if (!fs::exists(path / "partition", error) && fs::exists(path / (name + "1"), error))
        {
            continue;
        }
        auto input = readVolume("/dev/" + name);
        if (!input.error.empty())
        {
            return input;
        }
        if (!input.bytes.empty())
        {
            if (!result.bytes.empty() && result.bytes != input.bytes)
            {
                return {{}, "Connect only one drive with gs.key"};
            }
            result = std::move(input);
        }
    }
    if (result.bytes.empty())
    {
        result.error = "No gs.key found on USB";
    }
    return result;
}
}

//===================================================================================
//===================================================================================
// Keep filesystem probes and removable storage I/O off the renderer thread.
std::future<WfbKeyInput> pickWfbKey()
{
    return std::async(std::launch::async, findUsbKey);
}
}
