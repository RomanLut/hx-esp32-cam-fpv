#include "gs_linux_clocks.h"

#include <algorithm>
#include <dirent.h>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "Log.h"

namespace gs::linux_clocks
{
namespace
{

//===================================================================================
//===================================================================================
// A clock that was locked. Restored on exit is the lowest available frequency (the boot default), not the value read at
// startup, which is already the locked one after a GS crash.
struct LockedClock
{
    std::string directory;
    std::string lowest;
};

std::vector<LockedClock> g_locked;

//===================================================================================
//===================================================================================
// Reads a small sysfs text file (empty on failure).
std::string readText(const std::string& path)
{
    std::ifstream file(path);
    std::stringstream text;
    text << file.rdbuf();
    std::string value = text.str();
    while (!value.empty() && (value.back() == '\n' || value.back() == '\0' || value.back() == ' '))
    {
        value.pop_back();
    }
    return value;
}

//===================================================================================
//===================================================================================
// Writes a sysfs value; returns false when the kernel rejects it.
bool writeText(const std::string& path, const std::string& value)
{
    std::ofstream file(path);
    file << value;
    file.flush();
    return static_cast<bool>(file);
}

//===================================================================================
//===================================================================================
// Finds the devfreq nodes of the GPU (a Mali compatible string or "gpu" in the name) and of the memory controller, which is
// called dmc on Rockchip boards.
std::vector<std::string> findClocks()
{
    const std::string base = "/sys/class/devfreq";
    std::vector<std::string> found;
    DIR* dir = opendir(base.c_str());
    if (dir == nullptr)
    {
        return found;
    }
    while (dirent* entry = readdir(dir))
    {
        const std::string name = entry->d_name;
        if (name == "." || name == "..")
        {
            continue;
        }
        const std::string path = base + "/" + name;
        const std::string compatible = readText(path + "/device/of_node/compatible");
        if (name == "dmc" || compatible.find("mali") != std::string::npos || name.find("gpu") != std::string::npos)
        {
            found.push_back(path);
        }
    }
    closedir(dir);
    return found;
}

//===================================================================================
//===================================================================================
// Raises the minimum of one clock to its highest available frequency.
void lock(const std::string& directory)
{
    std::istringstream frequencies(readText(directory + "/available_frequencies"));
    unsigned long long highest = 0;
    unsigned long long lowest = 0;
    unsigned long long value = 0;
    while (frequencies >> value)
    {
        highest = std::max(highest, value);
        lowest = lowest == 0 ? value : std::min(lowest, value);
    }
    if (highest == 0)
    {
        LOGW("Clock lock: no available frequencies in {}", directory);
        return;
    }
    const std::string previous = readText(directory + "/min_freq");
    if (!writeText(directory + "/min_freq", std::to_string(highest)))
    {
        LOGW("Clock lock: cannot write {}/min_freq (not root?)", directory);
        return;
    }
    g_locked.push_back({directory, std::to_string(lowest)});
    LOGI("Clock lock: {} min_freq {} -> {} (max_freq {})", directory, previous, highest, readText(directory + "/max_freq"));
}

} // namespace

//===================================================================================
//===================================================================================
// Raises the minimum of the GPU and memory clocks to their highest available frequencies.
void lockToMaximum()
{
    const std::vector<std::string> clocks = findClocks();
    if (clocks.empty())
    {
        LOGI("Clock lock: no devfreq node of a GPU or memory, left as is");
    }
    for (const std::string& directory : clocks)
    {
        lock(directory);
    }
}

//===================================================================================
//===================================================================================
// Returns the minimum of the locked clocks to the lowest available frequency.
void restore()
{
    for (const LockedClock& clock : g_locked)
    {
        writeText(clock.directory + "/min_freq", clock.lowest);
    }
    g_locked.clear();
}

} // namespace gs::linux_clocks
