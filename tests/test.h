#pragma once

#include "base/base.h"
#include "base/memory.h"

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

// A new empty directory below $TMPDIR for the files a test creates; the path is allocated in `arena`.
String test_directory_create(Arena *arena);
// Removes a directory made by test_directory_create with everything in it.
void test_directory_remove(String path);

// Writes `content` to a new or existing file; false when that fails.
bool test_file_write(String path, String content);
// The content of a file in `arena`; `content->data` is null when it cannot be read.
void test_file_read(String path, Arena *arena, String *content);

// Runs `command` with /bin/sh and waits for it. Its standard output, up to `output_capacity` bytes,
// is returned in `output` (allocated in `arena`; pass capacity 0 to discard it). Returns the exit
// status of the command, or -1 when it could not be run or was killed.
// The command does not inherit Guard Malloc. Used for oracles such as the git program.
int32_t test_command_run(String command, Arena *arena, uint64_t output_capacity, String *output);
