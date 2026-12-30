#include "gs_linux_log_writer.h"
#include "gs_linux_log_limit.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <unistd.h>
#include <utility>

namespace
{

// Never destroyed: other threads may print until the process is gone.
LogWriter* s_writer = nullptr;

//===================================================================================
//===================================================================================
// What stdio calls instead of write().
ssize_t takeOutput(void*, const char* text, size_t size)
{
    s_writer->add(text, size);
    return static_cast<ssize_t>(size);
}

} // namespace

//===================================================================================
//===================================================================================
// Starts the thread.
LogWriter::LogWriter(int fd, size_t limit) : m_fd(fd), m_limit(limit), m_thread([this] { run(); }) {}

//===================================================================================
//===================================================================================
// Writes the rest.
LogWriter::~LogWriter()
{
    finish();
}

//===================================================================================
//===================================================================================
// Only copies the text. The lock is never held while the file is written.
void LogWriter::add(const char* text, size_t size)
{
    std::unique_lock<std::mutex> lock(m_mutex);
    if (m_finished)
    {
        lock.unlock();
        write(std::string(text, size));
        return;
    }
    if (m_waiting.size() + size > kMostWaiting)
    {
        m_left_out += size;
        return;
    }
    m_waiting.append(text, size);
    lock.unlock();
    m_added.notify_one();
}

//===================================================================================
//===================================================================================
// May be called more than once, also from two threads.
void LogWriter::finish()
{
    const std::lock_guard<std::mutex> only_one(m_finish_mutex);
    if (!m_thread.joinable())
    {
        return;
    }
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_finished = true;
    }
    m_added.notify_one();
    m_thread.join();
}

//===================================================================================
//===================================================================================
// The thread: writes what has come in the meantime, in one piece.
void LogWriter::run()
{
    std::string text;
    while (true)
    {
        size_t left_out = 0;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_added.wait(lock, [this] { return m_finished || !m_waiting.empty() || m_left_out > 0; });
            if (m_waiting.empty() && m_left_out == 0)
            {
                return;
            }
            text.clear();
            std::swap(text, m_waiting);
            left_out = std::exchange(m_left_out, 0);
        }
        if (left_out > 0)
        {
            text += "... " + std::to_string(left_out) + " bytes of this log are missing here, the file was too slow ...\n";
        }
        write(text);
        if (m_limit > 0)
        {
            shortenLogFile(m_fd, m_limit);
        }
    }
}

//===================================================================================
//===================================================================================
// Gives up on an error, as with a full disk: there is no other place to tell it.
void LogWriter::write(const std::string& text) const
{
    size_t done = 0;
    while (done < text.size())
    {
        const ssize_t n = ::write(m_fd, text.data() + done, text.size() - done);
        if (n < 0 && errno == EINTR)
        {
            continue;
        }
        if (n <= 0)
        {
            return;
        }
        done += static_cast<size_t>(n);
    }
}

//===================================================================================
//===================================================================================
// boot_selection.sh sends the output to a file in /tmp. That is memory on the RubyFPV image of the Raspberry Pi 4, 10 MB and full
// after about 1.5 hours, and the SD card on the Radxa. The script gives the limit in the environment, so that a log which somebody
// writes on purpose stays complete.
//
// Only stdout of this process is changed and not the descriptor behind it: the programs that it starts go on writing to the file.
void startLinuxLogWriter()
{
    if (s_writer != nullptr)
    {
        return;
    }
    std::fflush(stdout);
    cookie_io_functions_t functions = {};
    functions.write = takeOutput;
    std::FILE* const stream = fopencookie(nullptr, "w", functions);
    if (stream == nullptr)
    {
        return;
    }
    // A library may print a line without fflush().
    std::setvbuf(stream, nullptr, _IOLBF, BUFSIZ);
    const char* const kilobytes = std::getenv("ESP32CAMFPV_LOG_LIMIT_KB");
    s_writer = new LogWriter(STDOUT_FILENO, kilobytes != nullptr ? std::strtoul(kilobytes, nullptr, 10) * 1024 : 0);
    stdout = stream;
    std::atexit(finishLinuxLog);
}

//===================================================================================
//===================================================================================
// The log is complete after that.
void finishLinuxLog()
{
    if (s_writer != nullptr)
    {
        std::fflush(stdout);
        s_writer->finish();
    }
}
