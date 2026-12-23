#include "test_framework.h"

#include <cstdlib>

namespace
{

int s_failures_in_test = 0;
int s_total_failures = 0;

}

namespace test
{

//===================================================================================
//===================================================================================
// Returns the process-wide list of registered test cases.
std::vector<TestCase>& registry()
{
    static std::vector<TestCase> cases;
    return cases;
}

//===================================================================================
//===================================================================================
// Prints one failed check and counts it against the running test.
void reportFailure(const char* file, int line, const std::string& message)
{
    std::printf("    FAIL %s:%d: %s\n", file, line, message.c_str());
    s_failures_in_test++;
    s_total_failures++;
}

}

//===================================================================================
//===================================================================================
// Runs every registered test, or only those whose "suite.name" contains argv[1]. Exit code
// 2 when none matches: run_host_tests.sh passes one filter to several test programs.
int main(int argc, char** argv)
{
    const char* filter = argc > 1 ? argv[1] : nullptr;
    int run = 0;
    int failed = 0;
    for (const test::TestCase& test_case : test::registry())
    {
        const std::string full_name = std::string(test_case.suite) + "." + test_case.name;
        if (filter != nullptr && full_name.find(filter) == std::string::npos)
        {
            continue;
        }
        s_failures_in_test = 0;
        test_case.body();
        run++;
        if (s_failures_in_test > 0)
        {
            failed++;
            std::printf("[FAIL] %s\n", full_name.c_str());
        }
        else
        {
            std::printf("[ OK ] %s\n", full_name.c_str());
        }
    }
    std::printf("\n%d tests, %d failed, %d failed checks\n", run, failed, s_total_failures);
    if (run == 0)
    {
        return 2;
    }
    return failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
