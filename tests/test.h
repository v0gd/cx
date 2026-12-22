#pragma once

#include <pthread.h>

#include "base/base.h"
#include "base/memory.h"

// Each test executable is a main() that calls its test functions and returns test_finish().
// CHECK records a failure and continues, so one run reports every broken expectation.

extern uint64_t test_check_count;
extern uint64_t test_failure_count;

void test_report_failure(const char *expression, const char *file, int32_t line);
// Prints the totals for `suite_name` and returns the process exit code: 0 when every CHECK held.
int32_t test_finish(const char *suite_name);

#define CHECK(condition)                                                                                                    \
    do {                                                                                                                    \
        test_check_count += 1;                                                                                              \
        if (!(condition)) test_report_failure(#condition, __FILE__, __LINE__);                                              \
    } while (false)

// Whether the footprint of the process tells how much memory the code under test holds. It does
// not in a build with AddressSanitizer or ThreadSanitizer, whose allocator keeps freed blocks back.
inline bool test_is_footprint_judged() {
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
    return false;
#else
    return true;
#endif
}

// Whether a time tells how much work the code under test does. It does not in a build with
// ThreadSanitizer, in which every access to memory takes several times as long and a process that
// ends waits a second first.
inline bool test_is_time_judged() {
#if __has_feature(thread_sanitizer)
    return false;
#else
    return true;
#endif
}

// A new empty directory below $TMPDIR for the files a test creates: a test directory. The path is
// allocated in `arena`. Sets GIT_CEILING_DIRECTORIES for this process and the commands it runs, so
// that a git program started inside a test directory never finds a repository outside of them, and
// GIT_CONFIG_COUNT with gc.auto and maintenance.auto switched off, so that no git program goes on
// packing a repository in the background when the test has removed it; a command that clears the
// environment hands these on.
String test_directory_create(Arena *arena);
// A new test directory that stands for everything of the user from now on: CX_USER_DIRECTORY, HOME
// and XDG_CONFIG_HOME of this process and of the commands it runs point into it, and the git program
// is told to read no configuration outside a repository. A test of code that can reach the user's
// settings, state or cache directories, or the user's git configuration, calls this before anything else.
String test_user_directory_create(Arena *arena);
// Removes a test directory with everything in it, or an entry inside one. Symbolic links are removed
// and never followed. A path that is not inside a test directory is refused: nothing is removed.
// A test directory is first held to test_directory_links_stay_inside, as a CHECK: a test whose
// directory ends with a symbolic link that leads out of the test directories fails.
void test_directory_remove(String path);
// Whether `path` names a test directory of this process or an entry inside one: the directory that
// holds the entry, with every symbolic link on the way to it resolved, lies in a test directory.
// The entry itself may be missing or a symbolic link. Whatever a helper writes, removes or changes
// is checked with this first, so that no link a test made leads a helper out of the test's own files.
bool test_path_is_inside_test_directory(String path);
// Whether what `path` names exists and, with every symbolic link resolved, the last one included,
// is a test directory or lies inside one. Checked before a helper does what follows links: runs a
// command such as chmod on a path, or opens a directory to empty it.
bool test_path_resolves_inside_test_directory(String path);

// Whether every symbolic link in or below `directory`, which lies in a test directory, leads to a
// path inside a test directory, through any further links and whether or not the path exists. The
// first link that leads out is printed. A test that makes links from random choices checks this
// after every step, before anything follows such a link.
bool test_directory_links_stay_inside(String directory);

// Writes `content` to a new or existing file inside a test directory; false when that fails. A
// symbolic link at `path` is not written through, and a path outside the test directories is refused.
bool test_file_write(String path, String content);
// Writes `content` to the file that the symbolic link at `path` names, through any further links,
// when that file lies inside a test directory too; false otherwise.
bool test_file_write_through_link(String path, String content);
// The content of a file in `arena`; `content->data` is null when it cannot be read.
void test_file_read(String path, Arena *arena, String *content);

// The processor time this thread has used. A limit on work that the calling thread does is judged
// by this and not by the clock, which on a busy machine also counts the time the thread was kept
// waiting for a processor.
uint64_t test_thread_time_nanoseconds();

// The processor time `thread` has used, read from any thread: what a thread that watches another
// one takes to judge how much that one still did after it was asked to stop.
uint64_t test_thread_time_nanoseconds_of(pthread_t thread);

// What the clock and the processor time of this thread say at one moment, or how much of each has
// passed. A test prints the clock and lets a CHECK judge the processor time.
struct TestTimes {
    uint64_t clock_nanoseconds;
    uint64_t thread_nanoseconds;
};
TestTimes test_times_now();
TestTimes test_times_since(TestTimes start);

// How long a test waits for something that happens elsewhere (a job on a worker thread, an event of
// a watch, a child process) before it gives up: far beyond anything a busy machine shows. Such a
// wait ends the moment its condition holds, so a passing run never spends this time.
constexpr double TEST_PATIENCE_SECONDS = 120.0;

// Runs `command` with /bin/sh and waits for it. Its standard output, up to `output_capacity` bytes,
// is returned in `output` (allocated in `arena`; pass capacity 0 to discard it). Returns the exit
// status of the command, or -1 when it could not be run or was killed.
// The command does not inherit Guard Malloc. Used for oracles such as the git program.
int32_t test_command_run(String command, Arena *arena, uint64_t output_capacity, String *output);
