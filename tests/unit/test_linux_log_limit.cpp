// The log file of the Linux GS, which must not fill /tmp.

#include "test_framework.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

#include "gs_linux_log_limit.h"
#include "gs_linux_log_writer.h"

namespace
{

//===================================================================================
//===================================================================================
// A log file with numbered lines of 10 bytes, opened like the shell's ">>" or ">".
struct LogFile
{
    char path[32] = "/tmp/gs_log_test_XXXXXX";
    int fd = -1;

    explicit LogFile(int mode)
    {
        close(mkstemp(path));
        fd = open(path, O_WRONLY | mode);
    }

    ~LogFile()
    {
        close(fd);
        unlink(path);
    }

    void addLines(int first, int count)
    {
        for (int i = first; i < first + count; i++)
        {
            char line[16];
            std::snprintf(line, sizeof(line), "%09d\n", i);
            CHECK_EQ(write(fd, line, 10), 10);
        }
    }

    std::string text() const
    {
        std::ostringstream all;
        all << std::ifstream(path).rdbuf();
        return all.str();
    }
};

} // namespace

//===================================================================================
//===================================================================================
// The start and the end stay, in whole lines, and what is written next follows directly.
TEST(LinuxLogLimit, KeepsTheStartAndTheEnd)
{
    LogFile log(O_APPEND);
    log.addLines(0, 100);
    CHECK(!shortenLogFile(log.fd, 1000));
    log.addLines(100, 1);
    CHECK(shortenLogFile(log.fd, 1000));
    log.addLines(101, 1);

    std::istringstream lines(log.text());
    std::string line;
    int numbered = 0;
    int notes = 0;
    int last = -1;
    while (std::getline(lines, line))
    {
        if (line.rfind("...", 0) == 0)
        {
            notes++;
            CHECK_EQ(last, 24);
            continue;
        }
        CHECK_EQ(line.size(), 9u);
        last = std::atoi(line.c_str());
        numbered++;
    }
    CHECK_EQ(notes, 1);
    CHECK_EQ(last, 101);
    CHECK(numbered >= 25 + 24 + 1 && numbered <= 25 + 25 + 1);
}

//===================================================================================
//===================================================================================
// A GS that prints for days: the file stays below the limit and keeps the first lines.
TEST(LinuxLogLimit, StaysBelowTheLimit)
{
    LogFile log(O_APPEND);
    for (int i = 0; i < 200; i++)
    {
        log.addLines(i * 50, 50);
        shortenLogFile(log.fd, 4000);
        CHECK(log.text().size() <= 4000u);
    }
    CHECK_EQ(log.text().compare(0, 10, "000000000\n"), 0);
    CHECK(log.text().find("000009999\n") != std::string::npos);
}

//===================================================================================
//===================================================================================
// One endless line at the end: its middle is not kept as if it were a line.
TEST(LinuxLogLimit, DropsPartOfAVeryLongLine)
{
    LogFile log(O_APPEND);
    log.addLines(0, 20);
    const std::string endless(2000, 'x');
    CHECK_EQ(write(log.fd, endless.data(), endless.size()), 2000);
    CHECK(shortenLogFile(log.fd, 1000));
    log.addLines(20, 1);
    CHECK(log.text().find('x') == std::string::npos);
    CHECK_EQ(log.text().compare(log.text().size() - 10, 10, "000000020\n"), 0);
}

//===================================================================================
//===================================================================================
// Without append mode the next line would land behind a hole: such a file stays as it is.
TEST(LinuxLogLimit, LeavesAFileThatIsNotAppended)
{
    LogFile log(0);
    log.addLines(0, 200);
    CHECK(!shortenLogFile(log.fd, 1000));
    CHECK_EQ(log.text().size(), 2000u);
}

//===================================================================================
//===================================================================================
// All that comes out of a pipe until its other end is closed.
static std::string readAll(int fd)
{
    std::string text;
    char part[4096];
    for (ssize_t n = 0; (n = read(fd, part, sizeof(part))) > 0;)
    {
        text.append(part, static_cast<size_t>(n));
    }
    return text;
}

//===================================================================================
//===================================================================================
// A file that takes nothing for a while, like the SD card under a recording: nobody who prints waits for it, and nothing is lost.
TEST(LinuxLogWriter, NobodyWaitsForTheFile)
{
    int ends[2] = {};
    REQUIRE(pipe(ends) == 0);
    std::string expected;
    std::chrono::steady_clock::duration longest = {};
    {
        LogWriter writer(ends[1], 0);
        // More than the pipe holds, 64 KB.
        for (int n = 0; n < 5000; n++)
        {
            char line[64];
            const int size = std::snprintf(line, sizeof(line), "line %06d of a display that must not wait\n", n);
            const auto before = std::chrono::steady_clock::now();
            writer.add(line, static_cast<size_t>(size));
            longest = std::max(longest, std::chrono::steady_clock::now() - before);
            expected.append(line, static_cast<size_t>(size));
        }
        CHECK(longest < std::chrono::milliseconds(200));
        std::string got;
        std::thread reader([&] { got = readAll(ends[0]); });
        writer.finish();
        // After the end it goes out at once.
        writer.add("last\n", 5);
        close(ends[1]);
        reader.join();
        CHECK(got == expected + "last\n");
    }
    close(ends[0]);
}

//===================================================================================
//===================================================================================
// The memory has an end: the log says what is missing, and goes on after that.
TEST(LinuxLogWriter, SaysWhatIsMissing)
{
    int ends[2] = {};
    REQUIRE(pipe(ends) == 0);
    std::string got;
    {
        LogWriter writer(ends[1], 0);
        const std::string line = std::string(999, 'x') + "\n";
        for (size_t n = 0; n < 4 * LogWriter::kMostWaiting / line.size(); n++)
        {
            writer.add(line.data(), line.size());
        }
        std::thread reader([&] { got = readAll(ends[0]); });
        writer.finish();
        close(ends[1]);
        reader.join();
    }
    close(ends[0]);
    // One part may already be on its way to the file while the memory fills up again.
    CHECK(got.size() < 2 * LogWriter::kMostWaiting + 1000);
    CHECK(got.find("bytes of this log are missing here") != std::string::npos);
    CHECK_EQ(got.find("bytes of this log"), got.rfind("bytes of this log"));
}

//===================================================================================
//===================================================================================
// The writer keeps the file below the limit.
TEST(LinuxLogWriter, ShortensTheFile)
{
    LogFile log(O_APPEND);
    LogWriter writer(log.fd, 4000);
    for (int n = 0; n < 1000; n++)
    {
        char line[16];
        std::snprintf(line, sizeof(line), "%09d\n", n);
        writer.add(line, 10);
        if (n % 50 == 49)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    writer.finish();
    CHECK(log.text().size() <= 4000u);
    CHECK_EQ(log.text().compare(0, 10, "000000000\n"), 0);
    CHECK_EQ(log.text().compare(log.text().size() - 10, 10, "000000999\n"), 0);
}

//===================================================================================
//===================================================================================
// What printf() leaves in a process that ends with _Exit() is in the file. In a process of its own, as stdout stays changed.
TEST(LinuxLogWriter, TakesStdoutUntilTheEnd)
{
    LogFile log(O_APPEND);
    std::fflush(stdout);
    const pid_t child = fork();
    if (child == 0)
    {
        dup2(log.fd, STDOUT_FILENO);
        startLinuxLogWriter();
        std::printf("first\n");
        // Programs that it starts write as before.
        const int result = std::system("echo from a program");
        std::printf("last without an end of line");
        finishLinuxLog();
        std::_Exit(result);
    }
    int status = -1;
    REQUIRE(waitpid(child, &status, 0) == child);
    CHECK_EQ(status, 0);
    CHECK(log.text().find("first\n") != std::string::npos);
    CHECK(log.text().find("from a program\n") != std::string::npos);
    CHECK(log.text().find("last without an end of line") != std::string::npos);
}
