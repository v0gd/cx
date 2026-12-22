#pragma once

#include <cstdio>
#include <cstdlib>

#include "platform/platform_test.h"

// What the tests share that create a platform.

// platform_destroy for a platform of a test. When the environment names a file in
// CX_TEST_WATCH_COUNT_FILE, the number of starts of watches of this platform that asked the system
// is appended to it first, as a line "<executable> <count>": summed over a run of all tests, it
// says how often the tests asked the system for a watch. A start that the system has not been
// asked for yet when the platform ends is not counted.
static inline void test_platform_destroy() {
    const char *count_path = getenv("CX_TEST_WATCH_COUNT_FILE");
    uint64_t asked_count = platform_test_asked_watch_start_count();
    if (count_path != nullptr && count_path[0] != 0 && asked_count > 0) {
        FILE *count_file = fopen(count_path, "a");
        if (count_file != nullptr) {
            fprintf(count_file, "%s %llu\n", getprogname(), (unsigned long long)asked_count);
            fclose(count_file);
        }
    }
    platform_destroy();
}
