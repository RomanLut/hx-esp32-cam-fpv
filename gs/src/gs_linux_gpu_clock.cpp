#include "gs_linux_gpu_clock.h"

#include <algorithm>
#include <dirent.h>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "Log.h"

namespace gs::linux_gpu_clock
{
namespace
{

std::string g_devfreq_dir;
// Restored on exit: the lowest available frequency (the boot default), not the value read
// at startup, which is already the locked one after a GS crash.
std::string g_restore_min_freq;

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
// Finds the GPU devfreq node: a Mali compatible string or "gpu" in the device name.
std::string findGpuDevfreq()
{
    const std::string base = "/sys/class/devfreq";
    DIR* dir = opendir(base.c_str());
    if (dir == nullptr)
    {
        return {};
    }
    std::string found;
    while (dirent* entry = readdir(dir))
    {
        const std::string name = entry->d_name;
        if (name == "." || name == "..")
        {
            continue;
        }
        const std::string path = base + "/" + name;
        const std::string compatible = readText(path + "/device/of_node/compatible");
        if (compatible.find("mali") != std::string::npos || name.find("gpu") != std::string::npos)
        {
            found = path;
            break;
        }
    }
    closedir(dir);
    return found;
}

}

//===================================================================================
//===================================================================================
// Raises the GPU devfreq minimum to the highest available frequency.
void lockToMaximum()
{
    g_devfreq_dir = findGpuDevfreq();
    if (g_devfreq_dir.empty())
    {
        LOGI("GPU clock lock: no GPU devfreq node, left as is");
        return;
    }
    std::istringstream frequencies(readText(g_devfreq_dir + "/available_frequencies"));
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
        LOGW("GPU clock lock: no available frequencies in {}", g_devfreq_dir);
        g_devfreq_dir.clear();
        return;
    }
    const std::string previous_min_freq = readText(g_devfreq_dir + "/min_freq");
    g_restore_min_freq = std::to_string(lowest);
    if (!writeText(g_devfreq_dir + "/min_freq", std::to_string(highest)))
    {
        LOGW("GPU clock lock: cannot write {}/min_freq (not root?)", g_devfreq_dir);
        g_devfreq_dir.clear();
        return;
    }
    LOGI("GPU clock lock: {} min_freq {} -> {} (max_freq {})",
         g_devfreq_dir,
         previous_min_freq,
         highest,
         readText(g_devfreq_dir + "/max_freq"));
}

//===================================================================================
//===================================================================================
// Returns the GPU devfreq minimum to the lowest available frequency.
void restore()
{
    if (g_devfreq_dir.empty() || g_restore_min_freq.empty())
    {
        return;
    }
    writeText(g_devfreq_dir + "/min_freq", g_restore_min_freq);
    g_devfreq_dir.clear();
}

}
