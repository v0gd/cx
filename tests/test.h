#pragma once

#include "base/base.h"

// Each test executable is a main() that calls its test functions and returns test_finish().
// CHECK records a failure and continues, so one run reports every broken expectation.

extern uint64_t test_check_count;
extern uint64_t test_failure_count;

void test_report_failure(const char *expression, const char *file, int32_t line);
// Prints the totals for `suite_name` and returns the process exit code: 0 when every CHECK held.
int32_t test_finish(const char *suite_name);

#define CHECK(condition)                                                        \
    do {                                                                        \
        test_check_count += 1;                                                  \
        if (!(condition)) test_report_failure(#condition, __FILE__, __LINE__);  \
    } while (false)
