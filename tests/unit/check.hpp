// One line per promise, in plain words, so a failure reads like the bug report it prevents. A test
// program returns non-zero when any check failed, which is all CTest needs. (test_support.hpp is the
// other style in this folder: named cases that stop at their first failure.)
#pragma once

#include <cmath>
#include <cstdio>

namespace na::test {

inline int& checks() { static int n = 0; return n; }
inline int& failures() { static int n = 0; return n; }

inline void check(bool ok, const char* promise, const char* file, int line)
{
    ++checks();
    if (ok) {
        std::printf("ok   - %s\n", promise);
    } else {
        ++failures();
        std::printf("FAIL - %s (%s:%d)\n", promise, file, line);
    }
}

// Prints the tally and returns the process exit code: 0 only when there were checks and every one held.
inline int summary(const char* suite)
{
    std::printf("%s: %d checks, %d failed\n", suite, checks(), failures());
    return checks() > 0 && failures() == 0 ? 0 : 1;
}

} // namespace na::test

#define NA_CHECK(promise, expression) ::na::test::check(static_cast<bool>(expression), promise, __FILE__, __LINE__)
