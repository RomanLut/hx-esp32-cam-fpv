#pragma once

// Minimal self-contained unit test framework for the GS / shared code tests.
// No external dependency, so the same tests build on the host (WSL g++) and with the
// Android NDK for running on a headset over adb.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <sstream>
#include <string>
#include <vector>

namespace test
{

//===================================================================================
//===================================================================================
// One registered test case.
struct TestCase
{
    const char* suite;
    const char* name;
    std::function<void()> body;
};

std::vector<TestCase>& registry();
void reportFailure(const char* file, int line, const std::string& message);

//===================================================================================
//===================================================================================
// Registers a test case from a static initializer.
struct Registrar
{
    Registrar(const char* suite, const char* name, std::function<void()> body)
    {
        registry().push_back(TestCase{suite, name, std::move(body)});
    }
};

//===================================================================================
//===================================================================================
// Formats any streamable value for failure messages.
template <typename T>
std::string toString(const T& value)
{
    std::ostringstream out;
    out << value;
    return out.str();
}

//===================================================================================
//===================================================================================
// uint8_t prints as a number, not as a character.
inline std::string toString(const uint8_t& value)
{
    return std::to_string(static_cast<unsigned>(value));
}

//===================================================================================
//===================================================================================
// int8_t prints as a number, not as a character.
inline std::string toString(const int8_t& value)
{
    return std::to_string(static_cast<int>(value));
}

}  // namespace test

#define TEST_CONCAT_INNER(a, b) a##b
#define TEST_CONCAT(a, b) TEST_CONCAT_INNER(a, b)

#define TEST(suite, name)                                                                     \
    static void TEST_CONCAT(test_body_, TEST_CONCAT(suite, TEST_CONCAT(_, name)))();          \
    static test::Registrar TEST_CONCAT(test_reg_, TEST_CONCAT(suite, TEST_CONCAT(_, name)))(  \
        #suite, #name, TEST_CONCAT(test_body_, TEST_CONCAT(suite, TEST_CONCAT(_, name))));    \
    static void TEST_CONCAT(test_body_, TEST_CONCAT(suite, TEST_CONCAT(_, name)))()

#define CHECK(cond)                                                                           \
    do                                                                                        \
    {                                                                                         \
        if (!(cond))                                                                          \
        {                                                                                     \
            test::reportFailure(__FILE__, __LINE__, "CHECK(" #cond ")");                      \
        }                                                                                     \
    } while (0)

#define CHECK_EQ(a, b)                                                                        \
    do                                                                                        \
    {                                                                                         \
        const auto& check_a_ = (a);                                                           \
        const auto& check_b_ = (b);                                                           \
        if (!(check_a_ == check_b_))                                                          \
        {                                                                                     \
            test::reportFailure(__FILE__, __LINE__,                                           \
                                "CHECK_EQ(" #a ", " #b "): " + test::toString(check_a_) +     \
                                    " != " + test::toString(check_b_));                       \
        }                                                                                     \
    } while (0)

#define CHECK_NEAR(a, b, eps)                                                                 \
    do                                                                                        \
    {                                                                                         \
        const double check_a_ = (a);                                                          \
        const double check_b_ = (b);                                                          \
        if (!(check_a_ - check_b_ <= (eps) && check_b_ - check_a_ <= (eps)))                  \
        {                                                                                     \
            test::reportFailure(__FILE__, __LINE__,                                           \
                                "CHECK_NEAR(" #a ", " #b "): " + test::toString(check_a_) +   \
                                    " vs " + test::toString(check_b_));                       \
        }                                                                                     \
    } while (0)

// Stops the current test when a precondition for the following checks does not hold.
#define REQUIRE(cond)                                                                         \
    do                                                                                        \
    {                                                                                         \
        if (!(cond))                                                                          \
        {                                                                                     \
            test::reportFailure(__FILE__, __LINE__, "REQUIRE(" #cond ")");                    \
            return;                                                                           \
        }                                                                                     \
    } while (0)
