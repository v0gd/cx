#include "test.h"

#include <cstdio>

uint64_t test_check_count = 0;
uint64_t test_failure_count = 0;

constexpr uint64_t TEST_REPORTED_FAILURE_LIMIT = 50;

void test_report_failure(const char *expression, const char *file, int32_t line) {
    test_failure_count += 1;
    if (test_failure_count <= TEST_REPORTED_FAILURE_LIMIT) {
        fprintf(stderr, "%s:%d: CHECK failed: %s\n", file, line, expression);
    }
}

int32_t test_finish(const char *suite_name) {
    printf("%s: %llu checks, %llu failed\n", suite_name, (unsigned long long)test_check_count,
           (unsigned long long)test_failure_count);
    return test_failure_count == 0 ? 0 : 1;
}
