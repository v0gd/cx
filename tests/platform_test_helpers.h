#pragma once

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <pthread.h>
#include <time.h>
#include <unistd.h>

#include "platform/platform_test.h"

// What the tests share that create a platform.

// For the helpers that let the system catch up with a watch. Such a helper makes a change of its
// own, in a new directory with a number as its name, and waits for the report of that directory:
// the system reports the changes below a watched directory in their order, so the watch has then
// reported everything older. It makes the next directory when the system may have lost the first
// (test_watch_settle_wants_change), and returns when the last one it made is reported, so that
// nothing of its own is on its way afterwards. No other report ends the wait: a change of
// everything below the watched directory can stand for something older, such as the making of the
// watched directory, which the system reports to a watch that began just after it.
struct TestWatchSettle {
    uint32_t first_number;       // of the directories this call makes
    uint32_t made_count;
    uint32_t reported_count;     // the directories up to the highest number that was reported
    uint32_t refused_count;      // reports of the watch that named none of them
    bool is_detail_lost;         // the watch reported a change of everything since the last directory was made
    uint64_t change_nanoseconds; // when the last directory was made
    double silence_seconds;      // without any report of them, the next directory is made after this time
};

static inline TestWatchSettle test_watch_settle_begin(uint32_t first_number) {
    TestWatchSettle settle = {};
    settle.first_number = first_number;
    settle.silence_seconds = 15.0;
    return settle;
}

// Whether the helper makes its next directory now: the first one; another one when the watch has
// reported a change of everything, in which the report of the earlier ones may have been lost; and
// one after 15 s, 30 s, 60 s and so on without a report of those it made. The caller makes the
// directory "<first_number + made_count>" and an entry in it, and then calls
// test_watch_settle_note_change.
static inline bool test_watch_settle_wants_change(TestWatchSettle *settle) {
    if (settle->made_count == 0 || settle->is_detail_lost) return true;
    bool is_silent = settle->reported_count == 0 &&
                     (double)(time_now_nanoseconds() - settle->change_nanoseconds) / 1.0e9 >= settle->silence_seconds;
    if (is_silent) settle->silence_seconds *= 2.0;
    return is_silent;
}

static inline void test_watch_settle_note_change(TestWatchSettle *settle) {
    settle->made_count += 1;
    settle->is_detail_lost = false;
    settle->change_nanoseconds = time_now_nanoseconds();
}

// Takes one event. The directories are named "<prefix><number>" relative to the watched directory
// of the watch `watch_id`.
static inline void test_watch_settle_take_event(TestWatchSettle *settle, const PlatformEvent *event, uint32_t watch_id,
                                                const char *prefix) {
    if (event->kind != PlatformEventKind::DirectoryChange || event->watch_id != watch_id) return;
    for (uint32_t index = settle->made_count; index > 0; index -= 1) {
        char name[96];
        int32_t size = snprintf(name, sizeof(name), "%s%u", prefix, settle->first_number + index - 1);
        if (size <= 0 || (uint64_t)size != event->text.size || memcmp(name, event->text.data, event->text.size) != 0)
            continue;
        if (settle->reported_count < index) settle->reported_count = index;
        // What was lost, if anything, is older than this report.
        if (index == settle->made_count) settle->is_detail_lost = false;
        return;
    }
    settle->refused_count += 1;
    if (event->text.size == 0 && event->is_subtree_changed) settle->is_detail_lost = true;
}

static inline bool test_watch_settle_is_done(const TestWatchSettle *settle) {
    return settle->made_count > 0 && settle->reported_count == settle->made_count;
}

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

// The tests with a real window. A window takes the keyboard of whoever works on the machine, so
// such a test runs only when CX_TEST_WINDOW is set, waits for nothing longer than
// TEST_WINDOW_PATIENCE_SECONDS, and ends within the time it gives test_window_watchdog_begin.
// There are three, run one after the other from the directory of the build; each says at its end
// how long it had its windows:
//     CX_TEST_WINDOW=1 ./test_platform_events
//     CX_TEST_WINDOW=1 ./test_platform_window_pacing
//     CX_TEST_WINDOW=1 ./test_platform_window_keys
constexpr double TEST_WINDOW_PATIENCE_SECONDS = 5.0;

// Whether CX_TEST_WINDOW is set. Says what is left out when it is not.
static inline bool test_window_is_wanted(const char *suite_name) {
    if (getenv("CX_TEST_WINDOW") != nullptr) return true;
    printf("%s: needs CX_TEST_WINDOW: nothing was checked in a window\n", suite_name);
    return false;
}

// What the test is doing, as words that complete "while ...": the watchdog says where it stopped.
inline std::atomic<const char *> test_window_stage;
inline std::atomic<bool> test_window_is_finished;
inline double test_window_seconds_limit;
inline pthread_t test_window_watchdog;

static inline void *test_window_watchdog_run(void *) {
    uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    while (!test_window_is_finished.load()) {
        if ((double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / 1.0e9 >= test_window_seconds_limit) {
            const char *stage = test_window_stage.load();
            printf("FAILED: the test with a window was not finished after %.0f s, while %s; its process ends here, and its "
                   "windows "
                   "with it\n",
                   test_window_seconds_limit, stage != nullptr ? stage : "it started");
            fflush(stdout);
            _exit(1);
        }
        struct timespec rest = {0, 10000000};
        nanosleep(&rest, nullptr);
    }
    return nullptr;
}

// From now on the process ends, saying where the test was, unless test_window_watchdog_end is
// called within `seconds_limit`: a process that ends takes its windows with it, and no wait of the
// test, in whatever thread or call of the system, lasts longer.
static inline void test_window_watchdog_begin(double seconds_limit) {
    test_window_seconds_limit = seconds_limit;
    test_window_is_finished.store(false);
    if (pthread_create(&test_window_watchdog, nullptr, test_window_watchdog_run, nullptr) != 0) {
        printf("FAILED: the watchdog of the test with a window could not be started\n");
        exit(1);
    }
}

static inline void test_window_watchdog_end() {
    test_window_is_finished.store(true);
    pthread_join(test_window_watchdog, nullptr);
}
