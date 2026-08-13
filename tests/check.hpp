// Minimal check harness. No framework dependency on purpose -- the tests
// here need to run under ThreadSanitizer with an exact, controlled set of
// threads, and pulling in a test runner would put its own threading and
// allocation in the way of that.
#pragma once
#include <cstdio>
#include <cstdlib>
#include <string>

namespace lfcheck {

inline int g_checks = 0;
inline int g_failures = 0;

inline void report(bool ok, const char* expr, const char* file, int line,
                   const std::string& extra) {
    ++g_checks;
    if (ok) return;
    ++g_failures;
    std::printf("FAIL %s:%d  %s%s%s\n", file, line, expr, extra.empty() ? "" : "  -- ",
                extra.c_str());
}

inline int finish(const char* suite) {
    std::printf("\n%s: %d checks, %d failures -- %s\n", suite, g_checks, g_failures,
                g_failures == 0 ? "PASS" : "FAIL");
    return g_failures == 0 ? 0 : 1;
}

}  // namespace lfcheck

#define CHECK(expr) ::lfcheck::report((expr), #expr, __FILE__, __LINE__, "")
#define CHECK_MSG(expr, msg) ::lfcheck::report((expr), #expr, __FILE__, __LINE__, (msg))
#define CHECK_EQ(a, b)                                                                    \
    ::lfcheck::report((a) == (b), #a " == " #b, __FILE__, __LINE__,                       \
                      std::string("got ") + std::to_string(a) + " vs " + std::to_string(b))
