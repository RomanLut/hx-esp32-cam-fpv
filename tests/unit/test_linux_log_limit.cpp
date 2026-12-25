// The log file of the Linux GS, which must not fill /tmp.

#include "test_framework.h"

#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <sstream>
#include <string>
#include <unistd.h>

#include "gs_linux_log_limit.h"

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
