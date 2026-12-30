#pragma once

#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <string>
#include <thread>

//===================================================================================
//===================================================================================
// Writes the log on a thread of its own, so that nobody who prints has to wait for the file.
//
// The log of the Radxa lies on its SD card. While much is written to the card, for example a recording, the file system held up
// the next line of the log for up to three seconds. It came from the thread of the display: the picture stood still as long.
class LogWriter
{
public:
    // A log file larger than limit bytes is shortened, see shortenLogFile(). 0 for no limit.
    LogWriter(int fd, size_t limit);
    ~LogWriter();
    LogWriter(const LogWriter&) = delete;
    LogWriter& operator=(const LogWriter&) = delete;

    // Never waits for the file until finish() was called. What does not fit into the memory any more is left out, and the log says so.
    void add(const char* text, size_t size);
    // Returns when all is written. What comes later is written at once.
    void finish();

    // At about 1 KB per second enough for a quarter of an hour.
    static constexpr size_t kMostWaiting = 1024 * 1024;

private:
    void run();
    void write(const std::string& text) const;

    const int m_fd;
    const size_t m_limit;
    std::mutex m_mutex;
    std::condition_variable m_added;
    std::string m_waiting;
    size_t m_left_out = 0;
    bool m_finished = false;
    std::mutex m_finish_mutex;
    std::thread m_thread;
};

// From now on all that is printed with stdio goes through a LogWriter, also from libraries. Messages to stderr are still written
// at once: the last ones before a crash come that way.
void startLinuxLogWriter();
// For the ends of the process that run no exit handlers: _Exit() and exec.
void finishLinuxLog();
