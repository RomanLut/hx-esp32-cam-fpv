#include "gs_linux_startup.h"

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>

#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../../components/common/Clock.h"
#include "util.h"
#include "utils.h"

//===================================================================================
//===================================================================================
// Returns the single-instance pid file path shared by all launch contexts.
// Using one canonical path avoids split-brain instance tracking between tty autostart,
// SSH launches, and privilege changes that may alter XDG_RUNTIME_DIR.
static std::string gsLinuxInstancePidPath()
{
    return std::string("/tmp/esp32_cam_fpv_gs.pid");
}

//===================================================================================
//===================================================================================
// Removes PID file from previous application run
void cleanupLinuxSingleInstancePidFile()
{
    unlink(gsLinuxInstancePidPath().c_str());
}

//===================================================================================
//===================================================================================
// Reads PID of running GS instance from file
static pid_t readRunningInstancePid()
{
    const std::string path = gsLinuxInstancePidPath();
    std::ifstream pid_file(path);
    pid_t pid = 0;
    pid_file >> pid;
    return pid;
}

//===================================================================================
//===================================================================================
// Waits for process with given PID to exit within specified timeout
static bool waitForProcessExit(pid_t pid, std::chrono::milliseconds timeout)
{
    const auto deadline = Clock::now() + timeout;

    while (Clock::now() < deadline)
    {
        if (kill(pid, 0) != 0)
        {
            return errno == ESRCH;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    return kill(pid, 0) != 0 && errno == ESRCH;
}

//===================================================================================
//===================================================================================
// Ensures only one GS instance is running on the system
bool ensureLinuxSingleInstance()
{
    const pid_t current_pid = getpid();
    const pid_t existing_pid = readRunningInstancePid();

    if (existing_pid > 0 && existing_pid != current_pid)
    {
        if (kill(existing_pid, 0) == 0 || errno == EPERM)
        {
            printf("Existing gs instance detected with pid %d. Sending SIGTERM...\n", (int)existing_pid);
            kill(existing_pid, SIGTERM);

            if (!waitForProcessExit(existing_pid, std::chrono::seconds(5)))
            {
                printf("Existing gs instance did not exit after SIGTERM.\n");
                return false;
            }
        }
        else if (errno == ESRCH)
        {
            cleanupLinuxSingleInstancePidFile();
        }
    }

    const std::string pid_path = gsLinuxInstancePidPath();
    std::ofstream pid_file(pid_path, std::ios::trunc);
    if (!pid_file.is_open())
    {
        printf("Can not open pid file %s\n", pid_path.c_str());
        return false;
    }

    pid_file << current_pid;
    pid_file.close();
    return true;
}

//===================================================================================
//===================================================================================
// Generates a stable nonzero device identifier from the Linux machine ID.
uint16_t generateLinuxDeviceId()
{
    std::ifstream file("/etc/machine-id");
    std::string machine_id;

    if (file.is_open())
    {
        std::getline(file, machine_id);
        file.close();
    }

    if (machine_id.empty())
    {
        std::random_device rd;
        std::mt19937 gen(rd());
        std::uniform_int_distribution<uint16_t> dist(1, 0xFFFF);
        return dist(gen);
    }

    uint32_t hash = 2166136261u;
    for (const unsigned char value : machine_id)
    {
        hash ^= value;
        hash *= 16777619u;
    }

    const uint16_t device_id = static_cast<uint16_t>((hash >> 16u) ^ hash);
    return device_id == 0 ? 1 : device_id;
}
