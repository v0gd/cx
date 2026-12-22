#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <libproc.h>
#include <limits.h>
#include <pthread.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "base/string.h"
#include "platform/platform.h"
#include "platform/platform_test.h"
#include "platform_test_helpers.h"
#include "test.h"

// How a watch starts: within the wait of platform_watch_directory, later, refused, removed before,
// during and after its start, and across platform_destroy and platform_create. The delay of the
// tests stands for a busy system, so the system itself is asked only where its answer is the
// subject. Headless.

constexpr uint32_t EVENT_CAPACITY = 2 * PLATFORM_EVENT_LIMIT;
// For what only the system can make happen. A wait ends the moment its condition holds. After the
// first wait that did not, the later ones are short: the run has failed and should not take an hour.
constexpr double DEADLINE_SECONDS = 120.0;
constexpr double DEADLINE_SECONDS_AFTER_FAILURE = 2.0;
// A delay that does not end by itself: the test ends it.
constexpr uint64_t DELAY_HELD = 3600ull * 1000000000ull;
constexpr uint64_t MILLISECOND = 1000000;

extern char **environ;

static Arena arena;
static PlatformEvent *events;
static const char *executable_path;
// What the process holds while no platform and no stream exists.
static uint32_t descriptor_baseline;

static void platform_begin() {
    PlatformOptions options = {};
    options.is_headless = true;
    options.headless_width = 320;
    options.headless_height = 200;
    options.headless_scale_factor = 2.0f;
    CHECK(platform_create(&options));
    CHECK(platform_wait_events(events, EVENT_CAPACITY, 0.0) == 1);
    CHECK(events[0].kind == PlatformEventKind::WindowResize);
}

static void sleep_nanoseconds(uint64_t nanoseconds) {
    struct timespec duration = {(time_t)(nanoseconds / 1000000000ull), (long)(nanoseconds % 1000000000ull)};
    nanosleep(&duration, nullptr);
}

static double seconds_since(uint64_t start_nanoseconds) {
    return (double)(time_now_nanoseconds() - start_nanoseconds) / 1.0e9;
}

static bool has_deadline_passed;

static bool deadline_is_ahead(uint64_t start_nanoseconds) {
    if (seconds_since(start_nanoseconds) < (has_deadline_passed ? DEADLINE_SECONDS_AFTER_FAILURE : DEADLINE_SECONDS))
        return true;
    has_deadline_passed = true;
    return false;
}

static uint64_t thread_processor_nanoseconds() {
    return test_thread_time_nanoseconds();
}

static uint32_t descriptor_count() {
    static struct proc_fdinfo infos[8192];
    int32_t size = proc_pidinfo(getpid(), PROC_PIDLISTFDS, 0, infos, sizeof(infos));
    return size <= 0 ? 0 : (uint32_t)size / sizeof(struct proc_fdinfo);
}

static String directory_make(String parent, const char *name) {
    String path = path_join(parent, string_from_c_string(name), &arena);
    CHECK(mkdir((const char *)path.data, 0755) == 0);
    return path;
}

static void file_write(String directory, const char *name, const char *content) {
    CHECK(test_file_write(path_join(directory, string_from_c_string(name), &arena), string_from_c_string(content)));
}

// Waits until no start is left unfinished: every watch that exists reports or is silent, and the
// starts of removed watches and destroyed platforms have been answered.
static bool starts_wait() {
    uint64_t start = time_now_nanoseconds();
    while (platform_test_unfinished_watch_start_count() > 0 && deadline_is_ahead(start)) sleep_nanoseconds(MILLISECOND / 5);
    return platform_test_unfinished_watch_start_count() == 0;
}

// Waits until the start queue has begun the start at its head: a watch that is removed before
// that is never asked for, one that is removed afterwards is.
static bool start_in_progress_wait() {
    uint64_t start = time_now_nanoseconds();
    while (!platform_test_is_watch_start_in_progress() && deadline_is_ahead(start)) sleep_nanoseconds(MILLISECOND / 20);
    return platform_test_is_watch_start_in_progress();
}

// Waits until the descriptors of ended streams are given back, which the system does on a thread
// of its own: milliseconds after a stream has ended, and seconds after while it is busy.
static bool descriptors_wait(uint32_t expected_count) {
    uint64_t start = time_now_nanoseconds();
    while (descriptor_count() != expected_count && deadline_is_ahead(start)) sleep_nanoseconds(MILLISECOND);
    return descriptor_count() == expected_count;
}

// What the DirectoryChange events of one call, or of several, say about one watch.
struct WatchReport {
    uint32_t whole_count;   // empty text with is_subtree_changed
    uint32_t other_count;
};

static WatchReport reports[PLATFORM_WATCH_LIMIT];
static uint32_t unknown_report_count;

static void reports_clear() {
    memset(reports, 0, sizeof(reports));
    unknown_report_count = 0;
}

// Adds the events that arrive within `seconds` to `reports`.
static void reports_collect(double seconds) {
    uint64_t start = time_now_nanoseconds();
    do {
        uint32_t event_count = platform_wait_events(events, EVENT_CAPACITY, seconds > 0.0 ? 0.01 : 0.0);
        for (uint32_t index = 0; index < event_count; index += 1) {
            const PlatformEvent *event = &events[index];
            if (event->kind != PlatformEventKind::DirectoryChange) continue;
            if (event->watch_id >= PLATFORM_WATCH_LIMIT) {
                unknown_report_count += 1;
            } else if (event->text.size == 0 && event->is_subtree_changed) {
                reports[event->watch_id].whole_count += 1;
            } else {
                reports[event->watch_id].other_count += 1;
            }
        }
    } while (seconds_since(start) < seconds);
}

static uint32_t report_total() {
    uint32_t total = unknown_report_count;
    for (uint32_t watch_id = 0; watch_id < PLATFORM_WATCH_LIMIT; watch_id += 1)
        total += reports[watch_id].whole_count + reports[watch_id].other_count;
    return total;
}

// Collects until the watch has reported something, or the deadline.
static bool report_wait(uint32_t watch_id) {
    uint64_t start = time_now_nanoseconds();
    while (reports[watch_id].whole_count + reports[watch_id].other_count == 0 && deadline_is_ahead(start))
        reports_collect(0.01);
    return reports[watch_id].whole_count + reports[watch_id].other_count > 0;
}

// Returns every setting of the process to its default and lets what waits go on.
static void hooks_reset() {
    platform_test_set_watch_start_delay(0);
    platform_test_set_watch_start_wait(PLATFORM_WATCH_START_WAIT_NANOSECONDS);
    platform_test_set_watch_report_delay(0);
    platform_test_refuse_watch_starts(0, PLATFORM_WATCH_RETRY_NANOSECONDS);
    platform_test_silence_watches(false);
}

// A directory that is older than every watch of the run. Only settle_watch_wait changes it.
static String settle_root;
static uint32_t settle_change_count;
static uint32_t settle_wait_count;
static double settle_seconds;
static double longest_settle_seconds;
// The last settle_watch_wait.
static TestWatchSettle last_settle;

// Lets the system catch up with every change made so far: a watch that begins afterwards is told of
// none of them, which the system otherwise does for a change made shortly before, when it likes.
// The started watch `watch_id` on settle_root is waited for under the rules of TestWatchSettle
// (platform_test_helpers.h), with new directories of settle_root. Takes the events of every watch.
static bool settle_watch_wait(uint32_t watch_id) {
    uint64_t arena_mark = arena.used_size;
    TestWatchSettle settle = test_watch_settle_begin(settle_change_count);
    uint64_t start = time_now_nanoseconds();
    while (!test_watch_settle_is_done(&settle) && deadline_is_ahead(start)) {
        if (test_watch_settle_wants_change(&settle)) {
            char name[32];
            snprintf(name, sizeof(name), "%u", settle_change_count);
            settle_change_count += 1;
            directory_make(directory_make(settle_root, name), "entry");
            test_watch_settle_note_change(&settle);
        }
        uint32_t event_count = platform_wait_events(events, EVENT_CAPACITY, 0.01);
        for (uint32_t index = 0; index < event_count; index += 1)
            test_watch_settle_take_event(&settle, &events[index], watch_id, "");
    }
    settle_wait_count += 1;
    settle_seconds += seconds_since(start);
    longest_settle_seconds = maximum(longest_settle_seconds, seconds_since(start));
    last_settle = settle;
    arena_rewind(&arena, arena_mark);
    return test_watch_settle_is_done(&settle);
}

// settle_watch_wait with a platform and a watch of its own, for a test that has made its
// directories and has no platform yet.
static void system_settle() {
    platform_begin();
    platform_test_set_watch_start_wait(UINT64_MAX);
    uint32_t watch_id = platform_watch_directory(settle_root);
    CHECK(watch_id == 0 && settle_watch_wait(watch_id));
    hooks_reset();
    test_platform_destroy();
    CHECK(descriptors_wait(descriptor_baseline));
}

// settle_watch_wait itself. With every report held back by the delay of the tests for more than
// a second, one directory is enough: its report ends the wait whenever it comes. The report of a
// change made before the call is not taken for it, and when the call returns that change has been
// reported and nothing is on its way. A watch that reports a change of everything, as one that is
// started late does, is not believed either: the wait ends on a directory that is made after it.
static void test_settle() {
    constexpr uint64_t REPORT_DELAY = 1200 * MILLISECOND;
    uint64_t arena_mark = arena.used_size;
    String changed = directory_make(settle_root, "changed");
    system_settle();
    platform_begin();
    platform_test_set_watch_start_wait(UINT64_MAX);
    uint32_t watch_id = platform_watch_directory(settle_root);
    CHECK(watch_id == 0);
    platform_test_set_watch_report_delay(REPORT_DELAY);
    CHECK(settle_watch_wait(watch_id) && last_settle.made_count == 1);

    file_write(changed, "file", "x");
    CHECK(settle_watch_wait(watch_id));
    CHECK(last_settle.made_count == 1 && last_settle.refused_count >= 1);
    platform_test_set_watch_report_delay(0);
    reports_clear();
    reports_collect(2.0 * (double)REPORT_DELAY / 1.0e9 + 0.5);
    CHECK(report_total() == 0);
    platform_unwatch_directory(watch_id);

    platform_test_set_watch_start_wait(PLATFORM_WATCH_START_WAIT_NANOSECONDS);
    platform_test_set_watch_start_delay(30 * MILLISECOND);
    watch_id = platform_watch_directory(settle_root);
    CHECK(watch_id == 0 && platform_test_is_watch_late(watch_id));
    CHECK(settle_watch_wait(watch_id));
    CHECK(last_settle.made_count >= 2 && last_settle.refused_count >= 1);
    printf(
        "measure: a wait for the system to catch up with a watch that was started late made %u directories and refused %u "
        "reports\n",
        last_settle.made_count, last_settle.refused_count);
    reports_clear();
    reports_collect(0.7);
    CHECK(report_total() == 0);
    hooks_reset();
    test_platform_destroy();
    CHECK(descriptors_wait(descriptor_baseline));
    arena_rewind(&arena, arena_mark);
}

// Answered within the wait: no event of its own, and the changes after the call are reported.
static void test_start_in_time() {
    uint64_t arena_mark = arena.used_size;
    String root = test_directory_create(&arena);
    system_settle();
    platform_begin();
    uint32_t late_count = 0;
    uint32_t watch_id = INVALID_INDEX;
    for (uint32_t attempt = 0; attempt < 500 && watch_id == INVALID_INDEX; attempt += 1) {
        watch_id = platform_watch_directory(root);
        CHECK(watch_id == 0);
        if (!platform_test_is_watch_late(watch_id)) break;
        late_count += 1;
        CHECK(starts_wait());
        platform_unwatch_directory(watch_id);
        watch_id = INVALID_INDEX;
        // The next call has the whole wait again.
        platform_wait_events(events, EVENT_CAPACITY, 0.0);
    }
    printf("measure: a watch was answered within the wait after %u that were not\n", late_count);
    CHECK(watch_id == 0);
    CHECK(platform_test_unfinished_watch_start_count() == 0);
    CHECK(platform_test_asked_watch_start_count() == late_count + 1);
    reports_clear();
    reports_collect(0.5);
    CHECK(report_total() == 0);
    file_write(root, "file", "x");
    CHECK(report_wait(watch_id));
    CHECK(reports[watch_id].whole_count == 0 && reports[watch_id].other_count >= 1);

    // Removed after its start: nothing more arrives, and the id is free.
    platform_unwatch_directory(watch_id);
    file_write(root, "file", "y");
    reports_clear();
    reports_collect(0.5);
    CHECK(report_total() == 0);
    platform_test_silence_watches(true);
    CHECK(platform_watch_directory(root) == 0);
    hooks_reset();
    test_platform_destroy();
    CHECK(descriptors_wait(descriptor_baseline));
    test_directory_remove(root);
    arena_rewind(&arena, arena_mark);
}

// A test may wait for every answer, as the platform did before it had the bound: then no watch
// is late, however long the system takes and however many starts wait.
static void test_start_awaited() {
    uint64_t arena_mark = arena.used_size;
    String root = test_directory_create(&arena);
    system_settle();
    platform_begin();
    platform_test_set_watch_start_wait(UINT64_MAX);
    platform_test_set_watch_start_delay(30 * MILLISECOND);
    uint64_t start = time_now_nanoseconds();
    CHECK(platform_watch_directory(root) == 0);
    CHECK(seconds_since(start) >= 0.03);
    CHECK(!platform_test_is_watch_late(0) && platform_test_unfinished_watch_start_count() == 0);
    // Behind a start that is in progress for a watch that is gone.
    platform_test_set_watch_start_wait(PLATFORM_WATCH_START_WAIT_NANOSECONDS);
    CHECK(platform_watch_directory(root) == 1);
    CHECK(platform_test_is_watch_late(1) && start_in_progress_wait());
    platform_unwatch_directory(1);
    platform_test_set_watch_start_wait(UINT64_MAX);
    CHECK(platform_watch_directory(root) == 1);
    CHECK(!platform_test_is_watch_late(1) && platform_test_unfinished_watch_start_count() == 0);
    CHECK(platform_test_asked_watch_start_count() == 3);
    // A refusal is an answer: the call returns the watch, which reports its whole directory when
    // it is started after all, and nothing else does.
    platform_test_refuse_watch_starts(1, 20 * MILLISECOND);
    CHECK(platform_watch_directory(root) == 2);
    CHECK(platform_watch_is_refused(2) && platform_test_is_watch_late(2));
    CHECK(platform_test_unfinished_watch_start_count() == 1);
    reports_clear();
    CHECK(report_wait(2));
    reports_collect(0.3);
    CHECK(report_total() == 1 && reports[2].whole_count == 1);
    CHECK(!platform_watch_is_refused(2) && platform_test_unfinished_watch_start_count() == 0);
    CHECK(platform_test_asked_watch_start_count() == 4);
    reports_clear();
    file_write(root, "file", "x");
    CHECK(report_wait(0) && report_wait(1) && report_wait(2));
    CHECK(reports[0].whole_count == 0 && reports[1].whole_count == 0 && reports[2].whole_count == 0);
    hooks_reset();
    test_platform_destroy();
    CHECK(descriptors_wait(descriptor_baseline));
    test_directory_remove(root);
    arena_rewind(&arena, arena_mark);
}

// Answered after the call: one change of the whole directory stands for what changed meanwhile.
static void test_start_late() {
    uint64_t arena_mark = arena.used_size;
    String root = test_directory_create(&arena);
    platform_begin();
    // A watch that has begun before the one under test, to let the system catch up with the change
    // made while that one waits: the first start the system is asked for.
    platform_test_set_watch_start_wait(UINT64_MAX);
    uint32_t settle_watch_id = platform_watch_directory(settle_root);
    CHECK(settle_watch_id == 0);
    platform_test_set_watch_start_wait(PLATFORM_WATCH_START_WAIT_NANOSECONDS);
    platform_test_set_watch_start_delay(DELAY_HELD);
    uint32_t watch_id = platform_watch_directory(root);
    CHECK(watch_id == 1);
    CHECK(platform_test_is_watch_late(watch_id));
    CHECK(platform_test_unfinished_watch_start_count() == 1);
    file_write(root, "meanwhile", "x");
    CHECK(settle_watch_wait(settle_watch_id));
    platform_unwatch_directory(settle_watch_id);
    reports_clear();
    reports_collect(0.3);
    CHECK(report_total() == 0);
    CHECK(platform_test_asked_watch_start_count() == 1);

    platform_test_set_watch_start_delay(0);
    CHECK(report_wait(watch_id));
    CHECK(reports[watch_id].whole_count == 1 && reports[watch_id].other_count == 0);
    CHECK(platform_test_unfinished_watch_start_count() == 0);
    CHECK(platform_test_asked_watch_start_count() == 2);
    // Once, and from then on changes as always.
    reports_clear();
    reports_collect(0.5);
    CHECK(report_total() == 0);
    file_write(root, "afterwards", "x");
    CHECK(report_wait(watch_id));
    CHECK(reports[watch_id].whole_count == 0 && reports[watch_id].other_count >= 1);
    test_platform_destroy();
    CHECK(descriptors_wait(descriptor_baseline));
    test_directory_remove(root);
    arena_rewind(&arena, arena_mark);
}

static void test_start_refused() {
    uint64_t arena_mark = arena.used_size;
    String root = test_directory_create(&arena);
    platform_begin();
    uint32_t descriptors_before = descriptor_count();

    // Within the wait: the watch stays and says that it is refused, without a Wake.
    uint32_t refused_in_time_count = 0;
    for (uint32_t attempt = 0; attempt < 200 && refused_in_time_count == 0; attempt += 1) {
        platform_test_refuse_watch_starts(1000000, 50 * MILLISECOND);
        uint32_t watch_id = platform_watch_directory(root);
        CHECK(watch_id == 0 && platform_test_is_watch_late(watch_id));
        if (platform_watch_is_refused(watch_id)) {
            refused_in_time_count += 1;
            CHECK(platform_wait_events(events, EVENT_CAPACITY, 0.0) == 0);
        }
        platform_unwatch_directory(watch_id);
        CHECK(!platform_watch_is_refused(watch_id));
        platform_test_refuse_watch_starts(0, 0);
        CHECK(starts_wait());
        platform_wait_events(events, EVENT_CAPACITY, 0.0);
    }
    CHECK(refused_in_time_count == 1);
    CHECK(platform_test_asked_watch_start_count() == 0);
    reports_clear();
    reports_collect(0.05);
    CHECK(report_total() == 0);

    // After the call: the watch stays, asks again, and reports its whole directory once the system
    // accepts it.
    platform_test_set_watch_start_wait(UINT64_MAX);
    uint32_t settle_watch_id = platform_watch_directory(settle_root);
    CHECK(settle_watch_id == 0 && platform_test_asked_watch_start_count() == 1);
    platform_test_set_watch_start_wait(PLATFORM_WATCH_START_WAIT_NANOSECONDS);
    platform_test_set_watch_start_delay(DELAY_HELD);
    platform_test_refuse_watch_starts(3, 2 * MILLISECOND);
    uint32_t watch_id = platform_watch_directory(root);
    CHECK(watch_id == 1 && !platform_watch_is_refused(watch_id));
    file_write(root, "meanwhile", "x");
    // The system may tell a stream of a change made just before the stream existed: it has caught
    // up with this one when the watch that began earlier reports a later one.
    CHECK(settle_watch_wait(settle_watch_id));
    platform_unwatch_directory(settle_watch_id);
    platform_test_set_watch_start_delay(0);
    // The first refusal after the call ends the wait for events once, the later ones do not; the
    // watch counts as refused until it is started.
    reports_clear();
    uint32_t wake_count = 0;
    uint32_t refused_report_count = 0;
    uint64_t refusal_start = time_now_nanoseconds();
    while (reports[watch_id].whole_count == 0 && deadline_is_ahead(refusal_start)) {
        uint32_t event_count = platform_wait_events(events, EVENT_CAPACITY, 0.01);
        for (uint32_t index = 0; index < event_count; index += 1) {
            if (events[index].kind == PlatformEventKind::Wake) {
                wake_count += 1;
                CHECK(platform_watch_is_refused(watch_id) || reports[watch_id].whole_count > 0);
            } else if (events[index].kind == PlatformEventKind::DirectoryChange && events[index].watch_id == watch_id) {
                if (platform_watch_is_refused(watch_id)) refused_report_count += 1;
                if (events[index].text.size == 0 && events[index].is_subtree_changed)
                    reports[watch_id].whole_count += 1;
                else
                    reports[watch_id].other_count += 1;
            }
        }
    }
    CHECK(wake_count == 1 && refused_report_count == 0 && !platform_watch_is_refused(watch_id));
    CHECK(reports[watch_id].whole_count == 1 && reports[watch_id].other_count == 0);
    CHECK(platform_test_asked_watch_start_count() == 2);
    CHECK(platform_test_unfinished_watch_start_count() == 0);
    reports_clear();
    reports_collect(0.5);
    CHECK(report_total() == 0);
    file_write(root, "afterwards", "x");
    CHECK(report_wait(watch_id));
    CHECK(reports[watch_id].whole_count == 0);
    platform_unwatch_directory(watch_id);

    // A watch that the system keeps refusing is silent, and removing it ends the asking.
    platform_test_set_watch_start_delay(DELAY_HELD);
    platform_test_refuse_watch_starts(1000000, MILLISECOND / 10);
    watch_id = platform_watch_directory(root);
    CHECK(watch_id == 0);
    platform_test_set_watch_start_delay(0);
    file_write(root, "unseen", "x");
    reports_clear();
    reports_collect(0.3);
    CHECK(report_total() == 0);
    CHECK(platform_test_unfinished_watch_start_count() == 1 && platform_watch_is_refused(watch_id));
    platform_unwatch_directory(watch_id);
    CHECK(starts_wait() && !platform_watch_is_refused(watch_id));
    CHECK(platform_test_asked_watch_start_count() == 2);
    hooks_reset();
    test_platform_destroy();
    CHECK(descriptors_wait(descriptors_before));
    CHECK(descriptors_wait(descriptor_baseline));
    test_directory_remove(root);
    arena_rewind(&arena, arena_mark);
}

// A start that has not begun is withdrawn; one in progress is answered for nobody; both ids are
// free at once.
static void test_removal_before_and_during_start() {
    uint64_t arena_mark = arena.used_size;
    String first_root = test_directory_create(&arena);
    String second_root = test_directory_create(&arena);
    String third_root = test_directory_create(&arena);
    system_settle();
    platform_begin();
    uint32_t descriptors_before = descriptor_count();
    platform_test_set_watch_start_delay(DELAY_HELD);
    CHECK(platform_watch_directory(first_root) == 0 && start_in_progress_wait());
    CHECK(platform_watch_directory(second_root) == 1);
    CHECK(platform_test_unfinished_watch_start_count() == 2);
    platform_unwatch_directory(1);
    platform_unwatch_directory(0);
    CHECK(platform_watch_directory(third_root) == 0);
    CHECK(platform_watch_directory(third_root) == 1);
    platform_unwatch_directory(1);
    CHECK(platform_test_is_watch_late(0) && !platform_test_is_watch_late(1));
    file_write(first_root, "file", "x");
    file_write(second_root, "file", "x");
    reports_clear();
    reports_collect(0.1);
    CHECK(report_total() == 0);

    platform_test_set_watch_start_delay(0);
    CHECK(starts_wait());
    // The system was asked for the start that was in progress and for the watch that is left.
    CHECK(platform_test_asked_watch_start_count() == 2);
    file_write(first_root, "file", "y");
    file_write(second_root, "file", "y");
    reports_collect(0.6);
    CHECK(reports[0].whole_count == 1 && reports[0].other_count == 0);
    CHECK(report_total() == 1);
    file_write(third_root, "file", "x");
    reports_clear();
    CHECK(report_wait(0));
    CHECK(reports[0].whole_count == 0 && report_total() == reports[0].other_count);
    test_platform_destroy();
    CHECK(descriptors_wait(descriptors_before));
    CHECK(descriptors_wait(descriptor_baseline));
    test_directory_remove(first_root);
    test_directory_remove(second_root);
    test_directory_remove(third_root);
    arena_rewind(&arena, arena_mark);
}

// The platform ends while a start is in progress, and the answer arrives when the next platform
// has given the same id to another watch, or when there is no platform at all.
static void test_destroy_during_start() {
    uint64_t arena_mark = arena.used_size;
    String old_root = test_directory_create(&arena);
    String new_root = test_directory_create(&arena);
    uint32_t descriptors_before = 0;
    system_settle();
    for (uint32_t round = 0; round < 2; round += 1) {
        bool is_new_watch_silent = round == 0;
        platform_begin();
        if (round == 0) descriptors_before = descriptor_count();
        platform_test_set_watch_start_delay(DELAY_HELD);
        CHECK(platform_watch_directory(old_root) == 0);
        CHECK(platform_watch_directory(old_root) == 1);
        uint64_t start = time_now_nanoseconds();
        uint64_t processor_start = thread_processor_nanoseconds();
        test_platform_destroy();
        printf("measure: platform_destroy with a start in progress took %.3f ms, %.3f ms of processor time\n",
               seconds_since(start) * 1.0e3, (double)(thread_processor_nanoseconds() - processor_start) / 1.0e6);
        CHECK(platform_test_unfinished_watch_start_count() == 2);
        CHECK(platform_watch_directory(old_root) == INVALID_INDEX);

        platform_begin();
        platform_test_silence_watches(is_new_watch_silent);
        CHECK(platform_watch_directory(new_root) == 0);
        CHECK(platform_watch_directory(new_root) == 1);
        platform_test_silence_watches(false);
        CHECK(platform_test_asked_watch_start_count() == 0);
        file_write(old_root, "file", "x");
        platform_test_set_watch_start_delay(0);
        CHECK(starts_wait());
        file_write(old_root, "file", "y");
        reports_clear();
        reports_collect(0.6);
        if (is_new_watch_silent) {
            CHECK(report_total() == 0);
            CHECK(platform_test_asked_watch_start_count() == 0);
            platform_test_add_watch_change(1, string_literal("added"), false);
            reports_collect(0.0);
            CHECK(reports[1].other_count == 1 && report_total() == 1);
        } else {
            // The new watches were late themselves, behind the old start.
            CHECK(reports[0].whole_count == 1 && reports[1].whole_count == 1 && report_total() == 2);
            CHECK(platform_test_asked_watch_start_count() == 2);
            file_write(new_root, "file", "x");
            reports_clear();
            CHECK(report_wait(0) && report_wait(1));
            CHECK(reports[0].whole_count == 0 && reports[1].whole_count == 0);
        }
        test_platform_destroy();
    }

    // No platform when the answer arrives.
    platform_begin();
    platform_test_set_watch_start_delay(DELAY_HELD);
    CHECK(platform_watch_directory(old_root) == 0);
    test_platform_destroy();
    platform_test_set_watch_start_delay(0);
    CHECK(starts_wait());
    CHECK(platform_test_asked_watch_start_count() == 0);
    CHECK(descriptors_wait(descriptors_before));
    CHECK(descriptors_wait(descriptor_baseline));
    test_directory_remove(old_root);
    test_directory_remove(new_root);
    arena_rewind(&arena, arena_mark);
}

// PLATFORM_WATCH_LIMIT counts the watches that exist, whatever the state of their starts.
static void test_limit_during_starts() {
    uint64_t arena_mark = arena.used_size;
    String root = test_directory_create(&arena);
    system_settle();
    platform_begin();
    uint32_t descriptors_before = descriptor_count();
    platform_test_set_watch_start_delay(DELAY_HELD);
    bool are_ids_in_order = true;
    for (uint32_t index = 0; index < PLATFORM_WATCH_LIMIT; index += 1)
        are_ids_in_order = are_ids_in_order && platform_watch_directory(root) == index;
    CHECK(are_ids_in_order && start_in_progress_wait());
    CHECK(platform_watch_directory(root) == INVALID_INDEX);
    // The one in progress and one that has not begun make room at once.
    platform_unwatch_directory(0);
    platform_unwatch_directory(40);
    CHECK(platform_watch_directory(root) == 0);
    CHECK(platform_watch_directory(root) == 40);
    CHECK(platform_watch_directory(root) == INVALID_INDEX);
    CHECK(platform_test_unfinished_watch_start_count() == PLATFORM_WATCH_LIMIT + 2);

    platform_test_set_watch_start_delay(0);
    CHECK(starts_wait());
    CHECK(platform_test_asked_watch_start_count() == PLATFORM_WATCH_LIMIT + 1);
    reports_clear();
    reports_collect(0.3);
    bool has_each_reported_once = true;
    for (uint32_t watch_id = 0; watch_id < PLATFORM_WATCH_LIMIT; watch_id += 1) {
        has_each_reported_once =
            has_each_reported_once && reports[watch_id].whole_count == 1 && reports[watch_id].other_count == 0;
    }
    CHECK(has_each_reported_once);
    uint32_t descriptors_held = descriptor_count() - descriptors_before;
    uint32_t level_count = 0;
    for (uint64_t offset = 0; offset < root.size; offset += 1) level_count += root.data[offset] == '/' ? 1 : 0;
    printf("measure: %u watches of a directory %u levels below \"/\" hold %u file descriptors, %.1f each\n",
           PLATFORM_WATCH_LIMIT, level_count, descriptors_held, (double)descriptors_held / PLATFORM_WATCH_LIMIT);
    CHECK(descriptors_held <= PLATFORM_WATCH_LIMIT * (level_count + 4));
    for (uint32_t watch_id = 0; watch_id < PLATFORM_WATCH_LIMIT; watch_id += 2) platform_unwatch_directory(watch_id);
    test_platform_destroy();
    CHECK(descriptors_wait(descriptors_before));
    CHECK(descriptors_wait(descriptor_baseline));
    test_directory_remove(root);
    arena_rewind(&arena, arena_mark);
}

// While the system takes five seconds for every answer, no call takes longer than the wait.
static void test_call_bound() {
    uint64_t arena_mark = arena.used_size;
    String root = test_directory_create(&arena);
    platform_begin();
    platform_test_set_watch_start_delay(5000 * MILLISECOND);
    constexpr uint32_t ROUND_COUNT = 300;
    uint64_t longest[2] = {};
    uint64_t longest_processor[2] = {};
    uint32_t watch_ids[PLATFORM_WATCH_LIMIT];
    uint32_t watch_count = 0;
    for (uint32_t round = 0; round < ROUND_COUNT; round += 1) {
        // Round 0 finds the start queue idle and waits; the others find the first start in progress.
        bool is_removal = watch_count == PLATFORM_WATCH_LIMIT || (round % 3 == 2 && watch_count > 0);
        uint32_t removed_watch_id = INVALID_INDEX;
        if (is_removal) {
            uint32_t position = round % 2 == 0 ? 0 : watch_count - 1;
            removed_watch_id = watch_ids[position];
            watch_ids[position] = watch_ids[watch_count - 1];
            watch_count -= 1;
        }
        uint64_t start = time_now_nanoseconds();
        uint64_t processor_start = thread_processor_nanoseconds();
        uint32_t watch_id = INVALID_INDEX;
        if (is_removal) {
            platform_unwatch_directory(removed_watch_id);
        } else {
            watch_id = platform_watch_directory(root);
        }
        uint64_t processor_time = thread_processor_nanoseconds() - processor_start;
        uint64_t elapsed_time = time_now_nanoseconds() - start;
        if (!is_removal) {
            CHECK(watch_id != INVALID_INDEX && platform_test_is_watch_late(watch_id));
            watch_ids[watch_count] = watch_id;
            watch_count += 1;
        }
        longest[is_removal] = maximum(longest[is_removal], elapsed_time);
        longest_processor[is_removal] = maximum(longest_processor[is_removal], processor_time);
    }
    uint64_t start = time_now_nanoseconds();
    uint64_t processor_start = thread_processor_nanoseconds();
    test_platform_destroy();
    uint64_t destroy_processor_time = thread_processor_nanoseconds() - processor_start;
    printf("measure: with a start delay of 5 s, the longest of %u calls: platform_watch_directory %.3f ms (%.3f ms of "
           "processor time), "
           "platform_unwatch_directory %.3f ms (%.3f ms); platform_destroy %.3f ms (%.3f ms)\n",
           ROUND_COUNT, (double)longest[0] / 1.0e6, (double)longest_processor[0] / 1.0e6, (double)longest[1] / 1.0e6,
           (double)longest_processor[1] / 1.0e6, seconds_since(start) * 1.0e3, (double)destroy_processor_time / 1.0e6);
    CHECK(longest_processor[0] <= PLATFORM_WATCH_START_WAIT_NANOSECONDS);
    CHECK(longest_processor[1] <= PLATFORM_WATCH_START_WAIT_NANOSECONDS);
    CHECK(destroy_processor_time <= 10 * PLATFORM_WATCH_START_WAIT_NANOSECONDS);
    CHECK(platform_test_asked_watch_start_count() == 0);
    platform_test_set_watch_start_delay(0);
    CHECK(starts_wait());
    CHECK(descriptors_wait(descriptor_baseline));
    test_directory_remove(root);
    arena_rewind(&arena, arena_mark);
}

// The file descriptors the process can still open under the limit `limit`, counted as the platform
// counts them: every descriptor below the limit takes a place.
static uint64_t free_descriptor_count(uint64_t limit) {
    static struct proc_fdinfo infos[8192];
    int32_t size = proc_pidinfo(getpid(), PROC_PIDLISTFDS, 0, infos, sizeof(infos));
    uint64_t used_count = 0;
    for (uint32_t index = 0; size > 0 && index < (uint32_t)size / sizeof(struct proc_fdinfo); index += 1) {
        used_count += (uint64_t)infos[index].proc_fd < limit ? 1 : 0;
    }
    return limit - minimum(limit, used_count);
}

static void descriptor_limit_set(uint64_t soft_limit) {
    struct rlimit limit;
    CHECK(getrlimit(RLIMIT_NOFILE, &limit) == 0);
    limit.rlim_cur = soft_limit;
    CHECK(setrlimit(RLIMIT_NOFILE, &limit) == 0);
}

// A start that would leave fewer than PLATFORM_WATCH_DESCRIPTOR_RESERVE descriptors free is refused
// before anything is opened and without asking the system; the watch says so, asks again, and is
// started when descriptors are free again.
static void test_descriptor_reserve() {
    uint64_t arena_mark = arena.used_size;
    String root = test_directory_create(&arena);
    system_settle();
    platform_begin();
    struct rlimit old_limit;
    CHECK(getrlimit(RLIMIT_NOFILE, &old_limit) == 0);
    platform_test_set_watch_start_wait(UINT64_MAX);
    platform_test_refuse_watch_starts(0, 5 * MILLISECOND);
    uint32_t descriptors_before = descriptor_count();
    CHECK(platform_watch_directory(root) == 0 && !platform_watch_is_refused(0));
    uint32_t watch_descriptor_count = descriptor_count() - descriptors_before;
    uint32_t directory_count = 1;
    for (uint64_t index = 0; index < root.size; index += 1) directory_count += root.data[index] == '/' ? 1 : 0;
    CHECK(watch_descriptor_count == directory_count + 3);

    // Room for two more watches and half of a third above the reserve.
    uint64_t wanted_free_count = PLATFORM_WATCH_DESCRIPTOR_RESERVE + 2 * watch_descriptor_count + watch_descriptor_count / 2;
    uint64_t soft_limit = 0;
    while (free_descriptor_count(soft_limit) < wanted_free_count) soft_limit += 1;
    descriptor_limit_set(soft_limit);
    CHECK(platform_watch_directory(root) == 1 && !platform_watch_is_refused(1) && !platform_test_is_watch_late(1));
    CHECK(platform_watch_directory(root) == 2 && !platform_watch_is_refused(2) && !platform_test_is_watch_late(2));
    uint32_t descriptors_started = descriptor_count();
    CHECK(descriptors_started == descriptors_before + 3 * watch_descriptor_count);
    CHECK(platform_watch_directory(root) == 3 && platform_watch_is_refused(3) && platform_test_is_watch_late(3));
    CHECK(platform_watch_directory(root) == 4 && platform_watch_is_refused(4));
    // Asked again every 5 ms, and refused each time without a descriptor taken or the system asked.
    reports_clear();
    reports_collect(0.1);
    CHECK(report_total() == 0 && platform_watch_is_refused(3) && platform_watch_is_refused(4));
    CHECK(descriptor_count() == descriptors_started && platform_test_asked_watch_start_count() == 3);
    uint64_t free_count = free_descriptor_count(soft_limit);
    CHECK(free_count >= PLATFORM_WATCH_DESCRIPTOR_RESERVE &&
          free_count < PLATFORM_WATCH_DESCRIPTOR_RESERVE + watch_descriptor_count);
    printf("measure: under a limit of %llu open files, 3 watches of %u descriptors each were started and 2 refused, "
           "with %llu descriptors free (the reserve is %u)\n",
           (unsigned long long)soft_limit, watch_descriptor_count, (unsigned long long)free_count,
           PLATFORM_WATCH_DESCRIPTOR_RESERVE);
    // What the reserve is for: the descriptors of a save can be opened.
    int32_t opened[PLATFORM_WATCH_DESCRIPTOR_RESERVE];
    uint32_t opened_count = 0;
    while (opened_count < PLATFORM_WATCH_DESCRIPTOR_RESERVE) {
        opened[opened_count] = open("/dev/null", O_RDONLY);
        if (opened[opened_count] < 0) break;
        opened_count += 1;
    }
    CHECK(opened_count == PLATFORM_WATCH_DESCRIPTOR_RESERVE);
    for (uint32_t index = 0; index < opened_count; index += 1) close(opened[index]);

    // A watch goes: its descriptors are enough for one of the two that wait, and not for both.
    platform_unwatch_directory(1);
    uint64_t start = time_now_nanoseconds();
    while (platform_watch_is_refused(3) && platform_watch_is_refused(4) && deadline_is_ahead(start)) reports_collect(0.01);
    reports_collect(0.1);
    uint32_t started_watch_id = platform_watch_is_refused(3) ? 4 : 3;
    CHECK(platform_watch_is_refused(3) != platform_watch_is_refused(4));
    CHECK(report_total() == 1 && reports[started_watch_id].whole_count == 1);
    CHECK(platform_test_asked_watch_start_count() == 4 && descriptor_count() == descriptors_started);

    // No descriptor is free at all: the count itself needs none.
    descriptor_limit_set(0);
    CHECK(platform_watch_directory(root) == 1 && platform_watch_is_refused(1));
    descriptor_limit_set(old_limit.rlim_cur);
    start = time_now_nanoseconds();
    while ((platform_watch_is_refused(1) || platform_watch_is_refused(3) || platform_watch_is_refused(4)) &&
           deadline_is_ahead(start))
        reports_collect(0.01);
    CHECK(!platform_watch_is_refused(1) && !platform_watch_is_refused(3) && !platform_watch_is_refused(4));
    CHECK(starts_wait() && platform_test_asked_watch_start_count() == 6);
    hooks_reset();
    test_platform_destroy();
    CHECK(descriptors_wait(descriptor_baseline));
    test_directory_remove(root);
    arena_rewind(&arena, arena_mark);
}

// The calls of one frame share one wait: with a system that takes a millisecond for every answer,
// 49 calls, as many as a session of sixteen projects makes, wait for the first answers and then
// not at all, and the calls after the next platform_wait_events wait again.
static void test_frame_wait() {
    constexpr uint32_t WATCH_COUNT = 49;
    uint64_t arena_mark = arena.used_size;
    String root = test_directory_create(&arena);
    system_settle();
    platform_begin();
    platform_test_set_watch_start_delay(MILLISECOND);
    uint64_t start = time_now_nanoseconds();
    uint32_t late_count = 0;
    for (uint32_t index = 0; index < WATCH_COUNT; index += 1) {
        CHECK(platform_watch_directory(root) == index);
        late_count += platform_test_is_watch_late(index) ? 1 : 0;
    }
    double seconds = seconds_since(start);
    // Two answers of a millisecond each fit into the wait at most.
    uint32_t in_time_limit = (uint32_t)(PLATFORM_WATCH_START_WAIT_NANOSECONDS / MILLISECOND);
    CHECK(late_count >= WATCH_COUNT - in_time_limit);
    printf(
        "measure: %u calls of platform_watch_directory in one frame, every answer delayed by 1 ms, took %.3f ms together; "
        "%u were answered within the wait\n",
        WATCH_COUNT, seconds * 1.0e3, WATCH_COUNT - late_count);
    CHECK(starts_wait());
    for (uint32_t index = 0; index < WATCH_COUNT; index += 1) platform_unwatch_directory(index);

    platform_test_set_watch_start_delay(0);
    uint32_t frame_count = 0;
    bool is_answered_in_time = false;
    while (!is_answered_in_time && frame_count < 500) {
        platform_wait_events(events, EVENT_CAPACITY, 0.0);
        CHECK(platform_watch_directory(root) == 0);
        is_answered_in_time = !platform_test_is_watch_late(0);
        CHECK(starts_wait());
        platform_unwatch_directory(0);
        frame_count += 1;
    }
    CHECK(is_answered_in_time);
    printf("measure: after platform_wait_events a call waited for its answer again, in frame %u\n", frame_count);
    hooks_reset();
    test_platform_destroy();
    CHECK(descriptors_wait(descriptor_baseline));
    test_directory_remove(root);
    arena_rewind(&arena, arena_mark);
}

// Silent watches take ids as always and never ask the system.
static void test_silent_watches() {
    uint64_t arena_mark = arena.used_size;
    String root = test_directory_create(&arena);
    file_write(root, "file", "x");
    platform_begin();
    uint32_t descriptors_before = descriptor_count();
    platform_test_silence_watches(true);
    CHECK(platform_watch_directory(string_literal("relative")) == INVALID_INDEX);
    CHECK(platform_watch_directory(path_join(root, string_literal("file"), &arena)) == INVALID_INDEX);
    CHECK(platform_watch_directory(path_join(root, string_literal("missing"), &arena)) == INVALID_INDEX);
    bool are_ids_in_order = true;
    for (uint32_t index = 0; index < PLATFORM_WATCH_LIMIT; index += 1)
        are_ids_in_order = are_ids_in_order && platform_watch_directory(root) == index;
    CHECK(are_ids_in_order);
    CHECK(platform_watch_directory(root) == INVALID_INDEX);
    platform_unwatch_directory(7);
    CHECK(platform_watch_directory(root) == 7);
    CHECK(!platform_test_is_watch_late(7));
    CHECK(platform_test_unfinished_watch_start_count() == 0);
    CHECK(descriptor_count() == descriptors_before);
    platform_unwatch_directory(3);

    // A watch made while the switch was set stays silent; one made afterwards asks the system.
    platform_test_silence_watches(false);
    file_write(root, "file", "y");
    reports_clear();
    reports_collect(0.5);
    CHECK(report_total() == 0);
    CHECK(platform_test_asked_watch_start_count() == 0);
    platform_test_add_watch_change(7, string_literal("src"), false);
    platform_test_add_watch_change(3, string_literal("src"), false);
    platform_test_add_watch_change(8, {}, true);
    reports_collect(0.0);
    CHECK(reports[7].other_count == 1 && reports[8].whole_count == 1 && report_total() == 2);
    // The system has caught up with the changes above before the watch that asks it begins.
    platform_test_set_watch_start_wait(UINT64_MAX);
    uint32_t settle_watch_id = platform_watch_directory(settle_root);
    CHECK(settle_watch_id == 3 && settle_watch_wait(settle_watch_id));
    platform_unwatch_directory(settle_watch_id);
    platform_test_set_watch_start_wait(PLATFORM_WATCH_START_WAIT_NANOSECONDS);
    CHECK(platform_watch_directory(root) == 3);
    CHECK(starts_wait());
    CHECK(platform_test_asked_watch_start_count() == 2);
    reports_clear();
    reports_collect(0.3);
    CHECK(report_total() == (platform_test_is_watch_late(3) ? 1 : 0));
    file_write(root, "file", "z");
    reports_clear();
    CHECK(report_wait(3));
    CHECK(report_total() == reports[3].other_count);
    test_platform_destroy();
    CHECK(descriptors_wait(descriptors_before));
    CHECK(descriptors_wait(descriptor_baseline));
    test_directory_remove(root);
    arena_rewind(&arena, arena_mark);
}

// Watches are removed while the reports of their streams wait on the watch queue, and their ids go
// at once to silent watches: a report that arrives then is for a watch that no longer exists.
static void test_reports_after_removal() {
    uint64_t arena_mark = arena.used_size;
    String busy_root = test_directory_create(&arena);
    String quiet_root = test_directory_create(&arena);
    constexpr uint32_t WATCH_COUNT = 8;
    system_settle();
    platform_begin();
    for (uint32_t index = 0; index < WATCH_COUNT; index += 1) CHECK(platform_watch_directory(busy_root) == index);
    CHECK(starts_wait());
    reports_clear();
    reports_collect(0.7);

    // Every stream reports the change, one after the other and each after the delay: when the first
    // report has arrived the others wait behind it.
    platform_test_set_watch_report_delay(20 * MILLISECOND);
    file_write(busy_root, "file", "x");
    reports_clear();
    uint64_t start = time_now_nanoseconds();
    while (report_total() == 0 && deadline_is_ahead(start)) reports_collect(0.0);
    CHECK(report_total() == 1);
    platform_test_silence_watches(true);
    for (uint32_t index = 0; index < WATCH_COUNT; index += 1) {
        platform_unwatch_directory(index);
        CHECK(platform_watch_directory(quiet_root) == index);
    }
    platform_test_silence_watches(false);
    reports_clear();
    reports_collect(0.7);
    CHECK(report_total() == 0);

    // The same across platform_destroy and platform_create.
    for (uint32_t index = 0; index < WATCH_COUNT; index += 1) platform_unwatch_directory(index);
    platform_test_set_watch_report_delay(0);
    for (uint32_t index = 0; index < WATCH_COUNT; index += 1) CHECK(platform_watch_directory(busy_root) == index);
    CHECK(starts_wait());
    reports_clear();
    reports_collect(0.7);
    platform_test_set_watch_report_delay(20 * MILLISECOND);
    file_write(busy_root, "file", "y");
    reports_clear();
    start = time_now_nanoseconds();
    while (report_total() == 0 && deadline_is_ahead(start)) reports_collect(0.0);
    CHECK(report_total() == 1);
    test_platform_destroy();
    platform_begin();
    platform_test_silence_watches(true);
    for (uint32_t index = 0; index < WATCH_COUNT; index += 1) CHECK(platform_watch_directory(quiet_root) == index);
    reports_clear();
    reports_collect(0.7);
    CHECK(report_total() == 0);
    hooks_reset();
    test_platform_destroy();
    CHECK(descriptors_wait(descriptor_baseline));
    test_directory_remove(busy_root);
    test_directory_remove(quiet_root);
    arena_rewind(&arena, arena_mark);
}

// One way a watch comes and goes, repeated: `path` names it.
enum struct WatchPath : uint8_t {
    Silent,
    WithdrawnBeforeStart,
    RefusedThenRemoved,
    RemovedDuringStart,
    StartedThenRemoved,
    StartedThenDestroyed,
    Count,
};

static const char *WATCH_PATH_NAMES[] = {
    "silent, removed",  "removed before its start began",  "refused, removed", "removed while its start is in progress",
    "started, removed", "started, the platform destroyed",
};

// No path keeps a file descriptor. The paths that ask the system run fewer rounds and stop after a
// time budget, so that this test is no load on a busy system; the refused starts go through the
// same making and ending of streams a thousand times without asking it.
static void test_descriptors() {
    uint64_t arena_mark = arena.used_size;
    String root = test_directory_create(&arena);
    constexpr uint32_t ROUND_COUNT = 1000;
    constexpr uint32_t SYSTEM_ROUND_COUNT = 64;
    constexpr double SYSTEM_SECONDS = 3.0;
    platform_begin();
    uint32_t descriptors_before = descriptor_count();
    for (uint32_t path_index = 0; path_index < (uint32_t)WatchPath::Count; path_index += 1) {
        WatchPath path = (WatchPath)path_index;
        bool is_system_asked = path == WatchPath::RemovedDuringStart || path == WatchPath::StartedThenRemoved ||
                               path == WatchPath::StartedThenDestroyed;
        uint32_t blocker_watch_id = INVALID_INDEX;
        hooks_reset();
        if (path == WatchPath::Silent) platform_test_silence_watches(true);
        if (path == WatchPath::WithdrawnBeforeStart) {
            platform_test_set_watch_start_delay(DELAY_HELD);
            blocker_watch_id = platform_watch_directory(root);
        }
        if (path == WatchPath::RefusedThenRemoved) platform_test_refuse_watch_starts(UINT32_MAX, MILLISECOND / 10);
        uint64_t start = time_now_nanoseconds();
        uint32_t round_count = 0;
        uint32_t refused_in_time_count = 0;
        uint32_t highest_descriptor_count = 0;
        uint32_t wanted_round_count = is_system_asked ? SYSTEM_ROUND_COUNT : ROUND_COUNT;
        while (round_count < wanted_round_count &&
               (!is_system_asked || round_count < 16 || seconds_since(start) < SYSTEM_SECONDS)) {
            // Every other refusal comes after the call has returned, and the watch is removed while it
            // waits to ask again.
            bool is_held =
                path == WatchPath::RemovedDuringStart || (path == WatchPath::RefusedThenRemoved && round_count % 2 == 1);
            if (is_held) platform_test_set_watch_start_delay(DELAY_HELD);
            uint32_t watch_id = platform_watch_directory(root);
            CHECK(watch_id != INVALID_INDEX);
            if (platform_watch_is_refused(watch_id)) refused_in_time_count += 1;
            if (path == WatchPath::RefusedThenRemoved && is_held) {
                platform_test_set_watch_start_delay(0);
                sleep_nanoseconds(MILLISECOND / 4);
            }
            if (path == WatchPath::StartedThenRemoved || path == WatchPath::StartedThenDestroyed) CHECK(starts_wait());
            if (path == WatchPath::RemovedDuringStart) CHECK(start_in_progress_wait());
            highest_descriptor_count = maximum(highest_descriptor_count, descriptor_count());
            if (path == WatchPath::StartedThenDestroyed) {
                test_platform_destroy();
                platform_begin();
            } else {
                platform_unwatch_directory(watch_id);
            }
            if (path == WatchPath::RemovedDuringStart) {
                platform_test_set_watch_start_delay(0);
                CHECK(starts_wait());
            }
            round_count += 1;
        }
        platform_unwatch_directory(blocker_watch_id);
        hooks_reset();
        CHECK(starts_wait());
        bool is_given_back = descriptors_wait(descriptors_before);
        CHECK(is_given_back);
        CHECK(round_count == ROUND_COUNT || (is_system_asked && round_count >= 16));
        printf("measure: %4u rounds of \"%s\": file descriptors %u before, at most %u during, %u after", round_count,
               WATCH_PATH_NAMES[path_index], descriptors_before, highest_descriptor_count, descriptor_count());
        if (path == WatchPath::RefusedThenRemoved) printf(" (%u refused within the wait)", refused_in_time_count);
        printf("\n");
        reports_clear();
        reports_collect(0.0);
        CHECK(report_total() == 0);
    }
    test_platform_destroy();
    CHECK(descriptors_wait(descriptor_baseline));
    test_directory_remove(root);
    arena_rewind(&arena, arena_mark);
}

// The child of test_descriptor_limit: it was started with a limit of 256 open files.
static int32_t descriptor_limit_child_run() {
    struct rlimit limit_before = {};
    CHECK(getrlimit(RLIMIT_NOFILE, &limit_before) == 0);
    CHECK(limit_before.rlim_cur == 256);
    String root = test_directory_create(&arena);
    platform_begin();
    struct rlimit limit = {};
    CHECK(getrlimit(RLIMIT_NOFILE, &limit) == 0);
    int32_t process_limit = 0;
    size_t process_limit_size = sizeof(process_limit);
    CHECK(sysctlbyname("kern.maxfilesperproc", &process_limit, &process_limit_size, nullptr, 0) == 0);
    rlim_t expected_limit = minimum<rlim_t>(limit_before.rlim_max, (rlim_t)process_limit);
    printf(
        "measure: the limit of open files, 256 when the process started (hard limit %llu, kern.maxfilesperproc %d), is %llu "
        "after platform_create\n",
        (unsigned long long)limit_before.rlim_max, process_limit, (unsigned long long)limit.rlim_cur);
    CHECK(limit.rlim_cur == expected_limit && limit.rlim_max == limit_before.rlim_max);
    CHECK(limit.rlim_cur >= OPEN_MAX || limit.rlim_cur == limit_before.rlim_max);

    // More descriptors than the process was started with: every watch, and files besides.
    uint32_t descriptors_before = descriptor_count();
    bool are_ids_in_order = true;
    for (uint32_t index = 0; index < PLATFORM_WATCH_LIMIT; index += 1)
        are_ids_in_order = are_ids_in_order && platform_watch_directory(root) == index;
    CHECK(are_ids_in_order);
    CHECK(starts_wait());
    uint32_t descriptors_held = descriptor_count() - descriptors_before;
    printf("measure: %u watches hold %u file descriptors in a process that started with a limit of 256\n",
           PLATFORM_WATCH_LIMIT, descriptors_held);
    CHECK(descriptors_held > 256);
    file_write(root, "file", "x");
    reports_clear();
    reports_collect(0.3);
    CHECK(report_wait(0) && report_wait(PLATFORM_WATCH_LIMIT - 1));

    // A second platform never lowers what it finds.
    test_platform_destroy();
    limit.rlim_cur = expected_limit - 1;
    CHECK(setrlimit(RLIMIT_NOFILE, &limit) == 0);
    platform_begin();
    CHECK(getrlimit(RLIMIT_NOFILE, &limit) == 0);
    CHECK(limit.rlim_cur == expected_limit);
    test_platform_destroy();
    test_directory_remove(root);
    return test_finish("platform_watch_start (the child with a limit of 256 open files)");
}

static void test_descriptor_limit() {
    struct rlimit limit = {};
    CHECK(getrlimit(RLIMIT_NOFILE, &limit) == 0);
    // A platform in a process that has more than the system would give it leaves the limit alone.
    platform_begin();
    struct rlimit limit_after = {};
    CHECK(getrlimit(RLIMIT_NOFILE, &limit_after) == 0);
    CHECK(limit_after.rlim_cur >= limit.rlim_cur && limit_after.rlim_max == limit.rlim_max);
    test_platform_destroy();

    fflush(stdout);
    pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        struct rlimit child_limit = limit;
        child_limit.rlim_cur = 256;
        if (setrlimit(RLIMIT_NOFILE, &child_limit) != 0) _exit(3);
        char *arguments[] = {(char *)executable_path, (char *)"--descriptor-limit-child", nullptr};
        execve(executable_path, arguments, environ);
        _exit(4);
    }
    int status = 0;
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

// The model: which ids are in use, and for every watch that asks the system which of the changes
// made since its call no event has covered yet.
constexpr uint32_t MODEL_ROOT_COUNT = 5;
constexpr uint32_t MODEL_QUIET_ROOT_COUNT = 2;   // the last ones: nothing ever changes below them
constexpr uint32_t MODEL_DIRECTORY_COUNT = 5;
constexpr uint32_t MODEL_PENDING_LIMIT = MODEL_DIRECTORY_COUNT;

struct ModelWatch {
    bool is_used;
    bool is_silent;
    bool is_late;
    uint32_t root_index;
    uint32_t whole_count;
    uint32_t other_count;
    // Directories relative to the root that changed and that no later event has covered.
    String pending[MODEL_PENDING_LIMIT];
    uint32_t pending_count;
};

struct Model {
    ModelWatch watches[PLATFORM_WATCH_LIMIT];
    String roots[MODEL_ROOT_COUNT];
    String directories[MODEL_DIRECTORY_COUNT];
    uint64_t random_state;
    uint64_t created_count;      // watches of the platform that exists that ask the system
    uint32_t failure_count;
    bool is_delay_held;
};

static Model model;

static uint32_t model_random(uint32_t bound) {
    model.random_state = model.random_state * 6364136223846793005ull + 1442695040888963407ull;
    return (uint32_t)((model.random_state >> 33) % bound);
}

static void model_fail(const char *what, uint32_t watch_id) {
    model.failure_count += 1;
    if (model.failure_count <= 8) printf("  model: %s (watch %u)\n", what, watch_id);
}

// Takes the events that arrive within `seconds`. `added_watch_id` names a silent watch that is
// owed the directory `added_directory`; returns whether it arrived.
static bool model_take_events(double seconds, uint32_t added_watch_id, String added_directory) {
    bool is_added_found = false;
    uint64_t start = time_now_nanoseconds();
    do {
        uint32_t event_count = platform_wait_events(events, EVENT_CAPACITY, seconds > 0.0 ? 0.01 : 0.0);
        for (uint32_t index = 0; index < event_count; index += 1) {
            const PlatformEvent *event = &events[index];
            if (event->kind != PlatformEventKind::DirectoryChange) continue;
            if (event->watch_id >= PLATFORM_WATCH_LIMIT || !model.watches[event->watch_id].is_used) {
                model_fail("an event of a watch that does not exist", event->watch_id);
                continue;
            }
            ModelWatch *watch = &model.watches[event->watch_id];
            bool is_whole = event->text.size == 0 && event->is_subtree_changed;
            if (watch->is_silent) {
                bool is_added =
                    event->watch_id == added_watch_id && !is_added_found && string_equals(event->text, added_directory);
                if (!is_added) model_fail("a silent watch reported what was not added", event->watch_id);
                is_added_found = is_added_found || is_added;
                continue;
            }
            if (is_whole) {
                watch->whole_count += 1;
                watch->pending_count = 0;
                if (watch->whole_count > (watch->is_late ? 1u : 0u))
                    model_fail("a change of the whole directory that no late answer explains", event->watch_id);
                continue;
            }
            watch->other_count += 1;
            if (watch->root_index >= MODEL_ROOT_COUNT - MODEL_QUIET_ROOT_COUNT)
                model_fail("a change below a directory in which nothing changes", event->watch_id);
            uint32_t kept_count = 0;
            for (uint32_t pending_index = 0; pending_index < watch->pending_count; pending_index += 1) {
                String pending = watch->pending[pending_index];
                bool is_covered = string_equals(pending, event->text) ||
                                  (event->is_subtree_changed && path_is_inside(event->text, pending));
                if (!is_covered) watch->pending[kept_count++] = pending;
            }
            watch->pending_count = kept_count;
        }
    } while (seconds_since(start) < seconds);
    return is_added_found;
}

static bool model_is_settled() {
    for (uint32_t watch_id = 0; watch_id < PLATFORM_WATCH_LIMIT; watch_id += 1) {
        const ModelWatch *watch = &model.watches[watch_id];
        if (!watch->is_used || watch->is_silent) continue;
        if (watch->pending_count > 0 || (watch->is_late && watch->whole_count == 0)) return false;
    }
    return true;
}

// Every start is answered, and then every change since a watch's call must have been covered.
static void model_settle() {
    platform_test_set_watch_start_delay(0);
    platform_test_refuse_watch_starts(0, MILLISECOND);
    model.is_delay_held = false;
    if (!starts_wait()) model_fail("starts that are never answered", INVALID_INDEX);
    uint64_t start = time_now_nanoseconds();
    while (!model_is_settled() && deadline_is_ahead(start)) model_take_events(0.01, INVALID_INDEX, {});
    model_take_events(0.3, INVALID_INDEX, {});
    uint64_t existing_count = 0;
    for (uint32_t watch_id = 0; watch_id < PLATFORM_WATCH_LIMIT; watch_id += 1) {
        const ModelWatch *watch = &model.watches[watch_id];
        if (!watch->is_used || watch->is_silent) continue;
        existing_count += 1;
        if (watch->pending_count > 0) model_fail("a change that no event covered", watch_id);
        if (watch->whole_count != (watch->is_late ? 1u : 0u))
            model_fail("a late answer without its change of the whole directory", watch_id);
        if (platform_test_is_watch_late(watch_id) != watch->is_late)
            model_fail("a watch that became late after its call", watch_id);
    }
    uint64_t asked_count = platform_test_asked_watch_start_count();
    if (asked_count < existing_count || asked_count > model.created_count)
        model_fail("a wrong count of starts that asked the system", INVALID_INDEX);
}

static void model_step() {
    uint32_t choice = model_random(100);
    uint32_t used_count = 0;
    uint32_t lowest_free_id = INVALID_INDEX;
    for (uint32_t watch_id = PLATFORM_WATCH_LIMIT; watch_id > 0; watch_id -= 1) {
        if (model.watches[watch_id - 1].is_used)
            used_count += 1;
        else
            lowest_free_id = watch_id - 1;
    }
    if (choice < 42) {
        bool is_silent = model_random(10) < 6;
        uint32_t root_index = model_random(MODEL_ROOT_COUNT);
        platform_test_silence_watches(is_silent);
        uint32_t watch_id = platform_watch_directory(model.roots[root_index]);
        if (watch_id != lowest_free_id) model_fail("not the lowest free id", watch_id);
        if (watch_id >= PLATFORM_WATCH_LIMIT) return;
        ModelWatch *watch = &model.watches[watch_id];
        *watch = {};
        watch->is_used = true;
        watch->is_silent = is_silent;
        watch->root_index = root_index;
        watch->is_late = platform_test_is_watch_late(watch_id);
        if (!is_silent) model.created_count += 1;
        if (is_silent && watch->is_late) model_fail("a silent watch that is late", watch_id);
        if (!is_silent && model.is_delay_held && !watch->is_late)
            model_fail("a watch that is not late while starts are held", watch_id);
    } else if (choice < 62) {
        uint32_t watch_id = model_random(used_count < 8 ? 12 : PLATFORM_WATCH_LIMIT + 2);
        platform_unwatch_directory(watch_id);
        if (watch_id < PLATFORM_WATCH_LIMIT) model.watches[watch_id] = {};
    } else if (choice < 76) {
        // A change on disk. What arrived before it cannot cover it.
        model_take_events(0.0, INVALID_INDEX, {});
        String directory = model.directories[model_random(MODEL_DIRECTORY_COUNT)];
        file_write(directory, model_random(2) == 0 ? "even" : "odd", "x");
        for (uint32_t watch_id = 0; watch_id < PLATFORM_WATCH_LIMIT; watch_id += 1) {
            ModelWatch *watch = &model.watches[watch_id];
            if (!watch->is_used || watch->is_silent || !path_is_inside(model.roots[watch->root_index], directory)) continue;
            String relative = path_relative_to(model.roots[watch->root_index], directory);
            bool is_pending = false;
            for (uint32_t index = 0; index < watch->pending_count; index += 1)
                is_pending = is_pending || string_equals(watch->pending[index], relative);
            if (!is_pending) watch->pending[watch->pending_count++] = relative;
        }
    } else if (choice < 86) {
        uint32_t watch_id = model_random(PLATFORM_WATCH_LIMIT);
        if (!model.watches[watch_id].is_used || !model.watches[watch_id].is_silent) return;
        model_take_events(0.0, INVALID_INDEX, {});
        platform_test_add_watch_change(watch_id, string_literal("added"), false);
        if (!model_take_events(0.0, watch_id, string_literal("added")))
            model_fail("an added change that did not arrive", watch_id);
    } else if (choice < 93) {
        uint32_t delay_choice = model_random(4);
        model.is_delay_held = delay_choice < 2;
        platform_test_set_watch_start_delay(delay_choice < 2 ? DELAY_HELD : delay_choice == 2 ? 0 : 3 * MILLISECOND);
    } else if (choice < 96) {
        platform_test_refuse_watch_starts(1 + model_random(3), MILLISECOND);
    } else {
        test_platform_destroy();
        platform_begin();
        memset(model.watches, 0, sizeof(model.watches));
        model.created_count = 0;
    }
}

static void test_model() {
    uint64_t arena_mark = arena.used_size;
    String base = test_directory_create(&arena);
    model = {};
    model.roots[0] = directory_make(base, "b0");
    model.roots[1] = directory_make(model.roots[0], "a");
    model.roots[2] = directory_make(base, "b1");
    model.roots[3] = directory_make(base, "q0");
    model.roots[4] = directory_make(base, "q1");
    model.directories[0] = model.roots[0];
    model.directories[1] = model.roots[1];
    model.directories[2] = directory_make(model.roots[1], "deep");
    model.directories[3] = model.roots[2];
    model.directories[4] = directory_make(model.roots[2], "x");
    // No watch is told of the creation of the directories.
    system_settle();
    constexpr uint64_t SEEDS[] = {1, 20261222, 77, 4096, 31337};
    constexpr uint32_t SEGMENT_COUNT = 4;
    constexpr uint32_t STEP_COUNT = 60;
    uint64_t start = time_now_nanoseconds();
    for (uint64_t seed : SEEDS) {
        model.random_state = seed;
        memset(model.watches, 0, sizeof(model.watches));
        model.created_count = 0;
        hooks_reset();
        platform_begin();
        for (uint32_t segment = 0; segment < SEGMENT_COUNT; segment += 1) {
            for (uint32_t step = 0; step < STEP_COUNT && model.failure_count == 0; step += 1) model_step();
            if (model.failure_count == 0) model_settle();
        }
        hooks_reset();
        test_platform_destroy();
        CHECK(starts_wait());
        if (model.failure_count > 0) printf("  model: seed %llu failed\n", (unsigned long long)seed);
    }
    printf("measure: the model ran %u steps in %.1f s\n",
           (uint32_t)(sizeof(SEEDS) / sizeof(SEEDS[0])) * SEGMENT_COUNT * STEP_COUNT, seconds_since(start));
    CHECK(model.failure_count == 0);
    CHECK(descriptors_wait(descriptor_baseline));
    test_directory_remove(base);
    arena_rewind(&arena, arena_mark);
}

// The reserve of file descriptors, against a count of this test's own: every descriptor number is
// asked for with fcntl, which is another way than the platform's and slow.
constexpr uint64_t TABLE_WALK_END = 32768;
constexpr uint64_t RESERVE_RETRY_NANOSECONDS = 5 * MILLISECOND;

static uint64_t table_used_count(uint64_t limit) {
    uint64_t used_count = 0;
    for (uint64_t descriptor = 0; descriptor < minimum(limit, TABLE_WALK_END); descriptor += 1) {
        if (fcntl((int32_t)descriptor, F_GETFD) != -1) used_count += 1;
    }
    return used_count;
}

static uint64_t table_free_count(uint64_t limit) {
    return limit - minimum(limit, table_used_count(limit));
}

// The lowest limit of open files that leaves exactly `free_count` descriptors free.
static uint64_t table_limit_for(uint64_t free_count) {
    uint64_t limit = free_count;
    while (table_free_count(limit) < free_count) limit += free_count - table_free_count(limit);
    return limit;
}

static struct rlimit table_limit_get() {
    struct rlimit limit = {};
    CHECK(getrlimit(RLIMIT_NOFILE, &limit) == 0);
    return limit;
}

// Waits until the process holds `expected_count` descriptors below TABLE_WALK_END: the system gives
// those of an ended stream back on a thread of its own.
static bool table_wait(uint64_t expected_count) {
    uint64_t start = time_now_nanoseconds();
    while (table_used_count(TABLE_WALK_END) != expected_count && deadline_is_ahead(start)) sleep_nanoseconds(MILLISECOND);
    return table_used_count(TABLE_WALK_END) == expected_count;
}

// The directories from "/" down to a resolved path, each of which a watch holds a descriptor for.
static uint64_t path_directory_count(String path) {
    uint64_t count = 1;
    for (uint64_t index = 0; index < path.size; index += 1) count += path.data[index] == '/' ? 1 : 0;
    return path.size == 1 ? 1 : count;
}

static uint32_t refused_watch_count(uint32_t watch_count) {
    uint32_t count = 0;
    for (uint32_t watch_id = 0; watch_id < watch_count; watch_id += 1) count += platform_watch_is_refused(watch_id) ? 1 : 0;
    return count;
}

// A watch is started when exactly its own descriptors and the reserve are free, and refused when
// one fewer is, whatever lies above the limit; a started watch holds what the contract says it
// holds, and a refused one nothing. Every call waits for its answer, so nothing here depends on time.
static void reserve_boundary_run(bool has_descriptors_above_limit) {
    uint64_t arena_mark = arena.used_size;
    String root = test_directory_create(&arena);
    char resolved[PATH_MAX];
    CHECK(realpath((const char *)root.data, resolved) != nullptr && string_equals(root, string_from_c_string(resolved)));
    uint64_t watch_descriptor_count = path_directory_count(root) + 3;
    uint64_t needed_count = watch_descriptor_count + PLATFORM_WATCH_DESCRIPTOR_RESERVE;
    platform_begin();
    platform_test_set_watch_start_wait(UINT64_MAX);
    platform_test_refuse_watch_starts(0, RESERVE_RETRY_NANOSECONDS);
    struct rlimit old_limit = table_limit_get();

    // Descriptors far above the limits of this test: they take no place below it.
    constexpr uint32_t HIGH_COUNT = 40;
    constexpr int32_t HIGH_START = 3000;
    int32_t high_descriptors[HIGH_COUNT];
    uint32_t high_count = has_descriptors_above_limit ? HIGH_COUNT : 0;
    for (uint32_t index = 0; index < high_count; index += 1) {
        high_descriptors[index] = fcntl(0, F_DUPFD, HIGH_START);
        CHECK(high_descriptors[index] >= HIGH_START);
    }
    uint64_t used_count = table_used_count(TABLE_WALK_END);
    CHECK(used_count == descriptor_count());

    // With no watch, and with one that is started and holds its descriptors.
    uint32_t held_watch_id = INVALID_INDEX;
    for (uint32_t round = 0; round < 2; round += 1) {
        for (int32_t delta = -1; delta <= 1; delta += 1) {
            uint64_t limit = table_limit_for((uint64_t)((int64_t)needed_count + delta));
            CHECK(limit < HIGH_START);
            descriptor_limit_set(limit);
            uint64_t used_before = table_used_count(TABLE_WALK_END);
            uint64_t asked_before = platform_test_asked_watch_start_count();
            uint32_t watch_id = platform_watch_directory(root);
            bool is_refused = platform_watch_is_refused(watch_id);
            uint64_t used_after = table_used_count(TABLE_WALK_END);
            uint64_t asked_after = platform_test_asked_watch_start_count();
            uint64_t free_after = table_free_count(limit);
            CHECK(setrlimit(RLIMIT_NOFILE, &old_limit) == 0);
            CHECK(watch_id != INVALID_INDEX);
            CHECK(is_refused == (delta < 0));
            if (is_refused != (delta < 0)) {
                printf("  reserve: with %lld descriptors free a watch that needs %llu and the reserve of %u was %s\n",
                       (long long)needed_count + delta, (unsigned long long)watch_descriptor_count,
                       PLATFORM_WATCH_DESCRIPTOR_RESERVE, is_refused ? "refused" : "started");
            }
            if (is_refused) {
                // Nothing was opened and the system was not asked.
                CHECK(used_after == used_before && asked_after == asked_before);
            } else {
                CHECK(used_after == used_before + watch_descriptor_count && asked_after == asked_before + 1);
                CHECK(free_after == PLATFORM_WATCH_DESCRIPTOR_RESERVE + (uint64_t)delta);
            }
            // The first watch that is started stays for the second round.
            if (!is_refused && round == 0 && held_watch_id == INVALID_INDEX) {
                held_watch_id = watch_id;
                continue;
            }
            platform_unwatch_directory(watch_id);
            CHECK(table_wait(used_before));
        }
    }
    CHECK(held_watch_id != INVALID_INDEX && !platform_watch_is_refused(held_watch_id));

    for (uint32_t index = 0; index < high_count; index += 1) close(high_descriptors[index]);
    hooks_reset();
    test_platform_destroy();
    CHECK(starts_wait());
    CHECK(descriptors_wait(descriptor_baseline));
    test_directory_remove(root);
    arena_rewind(&arena, arena_mark);
}

static void test_reserve_boundary() {
    reserve_boundary_run(false);
    reserve_boundary_run(true);
}

// PLATFORM_WATCH_LIMIT watches under a limit that has room for three of them above the reserve,
// every call returning before its answer: three are started and the others refused, however often
// they ask again, the reserve stays free, and the application is woken once to ask which. When the
// limit returns, every one of them is started, reports its whole directory once, and reports what
// changes from then on: none is forgotten.
static void test_reserve_every_watch_starts() {
    constexpr uint32_t STARTED_COUNT = 3;
    uint64_t arena_mark = arena.used_size;
    String root = test_directory_create(&arena);
    uint64_t watch_descriptor_count = path_directory_count(root) + 3;
    platform_begin();
    platform_test_refuse_watch_starts(0, RESERVE_RETRY_NANOSECONDS);
    platform_test_set_watch_start_delay(DELAY_HELD);
    struct rlimit old_limit = table_limit_get();
    uint64_t used_before = table_used_count(TABLE_WALK_END);
    // One descriptor short of a fourth watch.
    uint64_t limit = table_limit_for(PLATFORM_WATCH_DESCRIPTOR_RESERVE + (STARTED_COUNT + 1) * watch_descriptor_count - 1);
    descriptor_limit_set(limit);
    bool are_ids_in_order = true;
    for (uint32_t index = 0; index < PLATFORM_WATCH_LIMIT; index += 1)
        are_ids_in_order = are_ids_in_order && platform_watch_directory(root) == index;
    bool is_none_answered = refused_watch_count(PLATFORM_WATCH_LIMIT) == 0 && platform_test_asked_watch_start_count() == 0 &&
                            platform_wait_events(events, EVENT_CAPACITY, 0.0) == 0;
    platform_test_set_watch_start_delay(0);
    uint64_t start = time_now_nanoseconds();
    while (refused_watch_count(PLATFORM_WATCH_LIMIT) != PLATFORM_WATCH_LIMIT - STARTED_COUNT && deadline_is_ahead(start))
        sleep_nanoseconds(MILLISECOND / 5);
    bool is_refused_count_right = refused_watch_count(PLATFORM_WATCH_LIMIT) == PLATFORM_WATCH_LIMIT - STARTED_COUNT;
    // The refused ones ask again every few milliseconds: for twenty of those times nothing changes.
    bool is_reserve_kept = true;
    uint64_t lowest_free_count = UINT64_MAX;
    start = time_now_nanoseconds();
    while (time_now_nanoseconds() - start < 20 * RESERVE_RETRY_NANOSECONDS) {
        uint64_t free_count = table_free_count(limit);
        lowest_free_count = minimum(lowest_free_count, free_count);
        is_reserve_kept = is_reserve_kept && free_count >= PLATFORM_WATCH_DESCRIPTOR_RESERVE &&
                          platform_test_asked_watch_start_count() == STARTED_COUNT &&
                          refused_watch_count(PLATFORM_WATCH_LIMIT) == PLATFORM_WATCH_LIMIT - STARTED_COUNT;
        sleep_nanoseconds(MILLISECOND / 2);
    }
    uint64_t used_under_limit = table_used_count(TABLE_WALK_END);
    bool are_first_started = true;
    for (uint32_t watch_id = 0; watch_id < STARTED_COUNT; watch_id += 1)
        are_first_started = are_first_started && !platform_watch_is_refused(watch_id);
    uint32_t wake_count = 0;
    reports_clear();
    uint32_t event_count = platform_wait_events(events, EVENT_CAPACITY, 0.0);
    for (uint32_t index = 0; index < event_count; index += 1) {
        const PlatformEvent *event = &events[index];
        wake_count += event->kind == PlatformEventKind::Wake ? 1 : 0;
        if (event->kind == PlatformEventKind::DirectoryChange && event->watch_id < PLATFORM_WATCH_LIMIT)
            reports[event->watch_id].whole_count += event->text.size == 0 && event->is_subtree_changed ? 1 : 0;
    }
    // Asking again wakes nobody.
    sleep_nanoseconds(4 * RESERVE_RETRY_NANOSECONDS);
    event_count = platform_wait_events(events, EVENT_CAPACITY, 0.0);
    for (uint32_t index = 0; index < event_count; index += 1)
        wake_count += events[index].kind == PlatformEventKind::Wake ? 1 : 0;
    CHECK(setrlimit(RLIMIT_NOFILE, &old_limit) == 0);
    CHECK(are_ids_in_order && is_none_answered && is_refused_count_right && is_reserve_kept && are_first_started);
    CHECK(used_under_limit == used_before + STARTED_COUNT * watch_descriptor_count);
    CHECK(lowest_free_count == PLATFORM_WATCH_DESCRIPTOR_RESERVE + watch_descriptor_count - 1);
    CHECK(wake_count == 1);

    start = time_now_nanoseconds();
    while ((refused_watch_count(PLATFORM_WATCH_LIMIT) > 0 || platform_test_unfinished_watch_start_count() > 0) &&
           deadline_is_ahead(start))
        sleep_nanoseconds(MILLISECOND / 5);
    CHECK(refused_watch_count(PLATFORM_WATCH_LIMIT) == 0 && platform_test_unfinished_watch_start_count() == 0);
    CHECK(platform_test_asked_watch_start_count() == PLATFORM_WATCH_LIMIT);
    CHECK(table_used_count(TABLE_WALK_END) == used_before + PLATFORM_WATCH_LIMIT * watch_descriptor_count);
    reports_collect(0.3);
    // What else a watch reports of the time before its start is the system's own business.
    uint32_t told_once_count = 0;
    for (uint32_t watch_id = 0; watch_id < PLATFORM_WATCH_LIMIT; watch_id += 1)
        told_once_count += reports[watch_id].whole_count == 1 ? 1 : 0;
    CHECK(told_once_count == PLATFORM_WATCH_LIMIT);

    file_write(root, "made after every start", "x");
    reports_clear();
    bool is_each_reporting = true;
    for (uint32_t watch_id = 0; watch_id < PLATFORM_WATCH_LIMIT; watch_id += 1)
        is_each_reporting = report_wait(watch_id) && is_each_reporting;
    CHECK(is_each_reporting);

    hooks_reset();
    test_platform_destroy();
    CHECK(starts_wait());
    CHECK(descriptors_wait(descriptor_baseline));
    test_directory_remove(root);
    arena_rewind(&arena, arena_mark);
}

// The limit of open files is lowered below what the process holds while watches report: they go on
// reporting, a new watch is refused, and it is started when the limit returns.
static void test_reserve_limit_lowered() {
    constexpr uint32_t EARLY_COUNT = 4;
    uint64_t arena_mark = arena.used_size;
    String root = test_directory_create(&arena);
    platform_begin();
    platform_test_set_watch_start_wait(UINT64_MAX);
    platform_test_refuse_watch_starts(0, RESERVE_RETRY_NANOSECONDS);
    struct rlimit old_limit = table_limit_get();
    for (uint32_t index = 0; index < EARLY_COUNT; index += 1) {
        CHECK(platform_watch_directory(root) == index && !platform_watch_is_refused(index));
    }
    uint64_t used_before = table_used_count(TABLE_WALK_END);
    descriptor_limit_set(16);
    uint64_t asked_before = platform_test_asked_watch_start_count();
    uint32_t late_id = platform_watch_directory(root);
    bool is_refused = platform_watch_is_refused(late_id);
    bool is_untouched =
        platform_test_asked_watch_start_count() == asked_before && table_used_count(TABLE_WALK_END) == used_before;
    // The file is made by a process of its own: this one can open nothing.
    char command[PATH_MAX + 64];
    snprintf(command, sizeof(command), "/usr/bin/touch '%s/made under the limit'", (const char *)root.data);
    int32_t status = system(command);
    reports_clear();
    bool is_each_reporting = true;
    for (uint32_t watch_id = 0; watch_id < EARLY_COUNT; watch_id += 1)
        is_each_reporting = report_wait(watch_id) && is_each_reporting;
    bool is_late_silent = reports[late_id].whole_count + reports[late_id].other_count == 0;
    bool is_still_refused = platform_watch_is_refused(late_id);
    CHECK(setrlimit(RLIMIT_NOFILE, &old_limit) == 0);
    CHECK(late_id == EARLY_COUNT && is_refused && is_untouched && status == 0);
    CHECK(is_each_reporting && is_late_silent && is_still_refused);

    uint64_t start = time_now_nanoseconds();
    while (platform_watch_is_refused(late_id) && deadline_is_ahead(start)) sleep_nanoseconds(MILLISECOND / 5);
    CHECK(!platform_watch_is_refused(late_id) && starts_wait());
    CHECK(report_wait(late_id) && reports[late_id].whole_count == 1);
    hooks_reset();
    test_platform_destroy();
    CHECK(starts_wait());
    CHECK(descriptors_wait(descriptor_baseline));
    test_directory_remove(root);
    arena_rewind(&arena, arena_mark);
}

// While watches are started and refused at the edge of the reserve, another thread opens and closes
// up to forty descriptors at its own times, between the count of a start and its stream too. What
// a save, the load of a large file and a recovery file hold together, fourteen descriptors, can be
// opened at every moment all the same: that is what the size of the reserve is for.
constexpr uint32_t HOG_DESCRIPTOR_LIMIT = 40;
constexpr uint32_t SAVE_DESCRIPTOR_COUNT = 14;
static std::atomic<bool> should_hog_end;
static std::atomic<uint64_t> hog_failure_count;
static std::atomic<uint64_t> hog_round_count;

static void *hog_run(void *) {
    uint64_t random_state = 0x40c;
    int32_t descriptors[HOG_DESCRIPTOR_LIMIT];
    while (!should_hog_end.load()) {
        uint32_t count = (uint32_t)(random_next(&random_state) % (HOG_DESCRIPTOR_LIMIT + 1));
        for (uint32_t index = 0; index < count; index += 1) {
            descriptors[index] = dup(0);
            if (descriptors[index] < 0) hog_failure_count.fetch_add(1);
        }
        sleep_nanoseconds(random_next(&random_state) % (MILLISECOND / 5));
        for (uint32_t index = 0; index < count; index += 1) {
            if (descriptors[index] >= 0) close(descriptors[index]);
        }
        hog_round_count.fetch_add(1);
    }
    return nullptr;
}

static void test_reserve_beside_other_threads() {
    constexpr uint32_t WATCH_COUNT = 12;
    constexpr uint32_t ROUND_COUNT = 400;
    uint64_t arena_mark = arena.used_size;
    String root = test_directory_create(&arena);
    uint64_t watch_descriptor_count = path_directory_count(root) + 3;
    platform_begin();
    // A refused watch asks again at once, so that starts happen all the time.
    platform_test_refuse_watch_starts(0, MILLISECOND / 10);
    struct rlimit old_limit = table_limit_get();
    // Room for four watches above the reserve when nothing else is open.
    uint64_t limit = table_limit_for(PLATFORM_WATCH_DESCRIPTOR_RESERVE + 4 * watch_descriptor_count + 3);
    should_hog_end.store(false);
    hog_failure_count.store(0);
    hog_round_count.store(0);
    pthread_t hog;
    CHECK(pthread_create(&hog, nullptr, hog_run, nullptr) == 0);
    descriptor_limit_set(limit);
    for (uint32_t index = 0; index < WATCH_COUNT; index += 1) platform_watch_directory(root);
    uint64_t save_failure_count = 0;
    uint64_t random_state = 0x5a7e;
    uint64_t started_count = 0;
    uint32_t round_count = 0;
    uint64_t rounds_start = time_now_nanoseconds();
    // A busy machine delays the starts: the rounds go on until enough of them have asked the system.
    while (round_count < ROUND_COUNT ||
           ((platform_test_asked_watch_start_count() < 8 || started_count < 4) && deadline_is_ahead(rounds_start))) {
        round_count += 1;
        int32_t descriptors[SAVE_DESCRIPTOR_COUNT];
        for (uint32_t index = 0; index < SAVE_DESCRIPTOR_COUNT; index += 1) {
            descriptors[index] = dup(0);
            if (descriptors[index] < 0) save_failure_count += 1;
        }
        for (uint32_t index = 0; index < SAVE_DESCRIPTOR_COUNT; index += 1) {
            if (descriptors[index] >= 0) close(descriptors[index]);
        }
        // A started watch makes room for a refused one, which is started while the other thread
        // holds whatever it holds.
        uint32_t watch_id = (uint32_t)(random_next(&random_state) % WATCH_COUNT);
        if (!platform_watch_is_refused(watch_id)) {
            platform_unwatch_directory(watch_id);
            platform_watch_directory(root);
            started_count += 1;
        }
        sleep_nanoseconds(MILLISECOND / 4);
    }
    should_hog_end.store(true);
    pthread_join(hog, nullptr);
    uint64_t asked_count = platform_test_asked_watch_start_count();
    CHECK(setrlimit(RLIMIT_NOFILE, &old_limit) == 0);
    printf("measure: beside a thread that held up to %u descriptors in %llu rounds, %llu starts of watches asked the system "
           "under a limit of %llu open files; %llu of %u times fourteen descriptors could not be opened\n",
           HOG_DESCRIPTOR_LIMIT, (unsigned long long)hog_round_count.load(), (unsigned long long)asked_count,
           (unsigned long long)limit, (unsigned long long)save_failure_count, round_count);
    CHECK(save_failure_count == 0 && hog_failure_count.load() == 0);
    CHECK(asked_count >= 8 && started_count >= 4 && hog_round_count.load() > ROUND_COUNT / 4);
    hooks_reset();
    test_platform_destroy();
    CHECK(starts_wait());
    CHECK(descriptors_wait(descriptor_baseline));
    test_directory_remove(root);
    arena_rewind(&arena, arena_mark);
}

// A process that holds PLATFORM_WATCH_COUNTED_DESCRIPTOR_LIMIT descriptors counts as having none
// free, and one fewer is counted exactly.
static void test_reserve_counted_descriptor_limit() {
    struct rlimit old_limit = table_limit_get();
    if (old_limit.rlim_max < 2 * PLATFORM_WATCH_COUNTED_DESCRIPTOR_LIMIT) {
        printf("NOT JUDGED: a process with %u descriptors, because the hard limit of open files is %llu\n",
               PLATFORM_WATCH_COUNTED_DESCRIPTOR_LIMIT, (unsigned long long)old_limit.rlim_max);
        return;
    }
    uint64_t arena_mark = arena.used_size;
    String root = test_directory_create(&arena);
    platform_begin();
    platform_test_set_watch_start_wait(UINT64_MAX);
    platform_test_refuse_watch_starts(0, RESERVE_RETRY_NANOSECONDS);
    descriptor_limit_set(2 * PLATFORM_WATCH_COUNTED_DESCRIPTOR_LIMIT);
    uint64_t used_before = table_used_count(TABLE_WALK_END);
    static int32_t descriptors[PLATFORM_WATCH_COUNTED_DESCRIPTOR_LIMIT];
    uint64_t opened_count = PLATFORM_WATCH_COUNTED_DESCRIPTOR_LIMIT - 1 - used_before;
    bool are_opened = true;
    for (uint64_t index = 0; index < opened_count; index += 1) {
        descriptors[index] = dup(0);
        are_opened = are_opened && descriptors[index] >= 0;
    }
    CHECK(are_opened && table_used_count(TABLE_WALK_END) == PLATFORM_WATCH_COUNTED_DESCRIPTOR_LIMIT - 1);
    uint32_t watch_id = platform_watch_directory(root);
    CHECK(watch_id == 0 && !platform_watch_is_refused(watch_id));
    platform_unwatch_directory(watch_id);
    CHECK(table_wait(PLATFORM_WATCH_COUNTED_DESCRIPTOR_LIMIT - 1));
    descriptors[opened_count] = dup(0);
    CHECK(descriptors[opened_count] >= 0);
    opened_count += 1;
    watch_id = platform_watch_directory(root);
    CHECK(watch_id == 0 && platform_watch_is_refused(watch_id));
    for (uint64_t index = 0; index < opened_count; index += 1) close(descriptors[index]);
    uint64_t start = time_now_nanoseconds();
    while (platform_watch_is_refused(watch_id) && deadline_is_ahead(start)) sleep_nanoseconds(MILLISECOND / 5);
    CHECK(!platform_watch_is_refused(watch_id));
    CHECK(setrlimit(RLIMIT_NOFILE, &old_limit) == 0);
    hooks_reset();
    test_platform_destroy();
    CHECK(starts_wait());
    CHECK(descriptors_wait(descriptor_baseline));
    test_directory_remove(root);
    arena_rewind(&arena, arena_mark);
}

// What the count of the free descriptors costs, as the platform makes it, in a table of 20, 1000
// and 4000 descriptors; and that the list holds what the walk through the table finds, with holes
// in the table and descriptors far above the rest. The cost follows the size the table has reached,
// so the holes come last.
static void test_reserve_count_cost() {
    constexpr uint32_t LEVEL_COUNT = 3;
    constexpr uint64_t LEVELS[LEVEL_COUNT] = {20, 1000, 4000};
    constexpr uint32_t CALL_COUNT = 200;
    static struct proc_fdinfo infos[PLATFORM_WATCH_COUNTED_DESCRIPTOR_LIMIT];
    static int32_t descriptors[4096];
    uint64_t opened_count = 0;
    double microseconds[LEVEL_COUNT] = {};
    bool is_exact = true;
    for (uint32_t level = 0; level < LEVEL_COUNT; level += 1) {
        while (table_used_count(TABLE_WALK_END) < LEVELS[level] && opened_count < 4096) {
            descriptors[opened_count] = dup(0);
            if (descriptors[opened_count] < 0) break;
            opened_count += 1;
        }
        uint64_t shortest = UINT64_MAX;
        int32_t size = 0;
        for (uint32_t call = 0; call < CALL_COUNT; call += 1) {
            uint64_t start = time_now_nanoseconds();
            size = proc_pidinfo(getpid(), PROC_PIDLISTFDS, 0, infos, sizeof(infos));
            shortest = minimum(shortest, time_now_nanoseconds() - start);
        }
        microseconds[level] = (double)shortest / 1.0e3;
        is_exact = is_exact && size > 0 && (uint64_t)size / sizeof(struct proc_fdinfo) == table_used_count(TABLE_WALK_END);
    }
    for (uint64_t index = 0; index < opened_count; index += 7) {
        close(descriptors[index]);
        descriptors[index] = index % 2 == 0 ? fcntl(0, F_DUPFD, 20000) : -1;
    }
    int32_t size = proc_pidinfo(getpid(), PROC_PIDLISTFDS, 0, infos, sizeof(infos));
    uint64_t listed_count = size > 0 ? (uint64_t)size / sizeof(struct proc_fdinfo) : 0;
    uint64_t listed_below_count = 0;
    for (uint64_t index = 0; index < listed_count; index += 1) listed_below_count += infos[index].proc_fd < 20000 ? 1 : 0;
    is_exact = is_exact && listed_count == table_used_count(TABLE_WALK_END) &&
               listed_below_count == table_used_count(20000) && listed_below_count < listed_count;
    for (uint64_t index = 0; index < opened_count; index += 1) {
        if (descriptors[index] >= 0) close(descriptors[index]);
    }
    printf("measure: listing the descriptors of the process, the shortest of %u calls: %.2f us with %llu open, %.2f us with "
           "%llu, %.2f us with %llu\n",
           CALL_COUNT, microseconds[0], (unsigned long long)LEVELS[0], microseconds[1], (unsigned long long)LEVELS[1],
           microseconds[2], (unsigned long long)LEVELS[2]);
    CHECK(is_exact);
    CHECK(descriptors_wait(descriptor_baseline));
}

int main(int argument_count, char **arguments) {
    arena = arena_create(64ull << 20);
    events = arena_allocate_array<PlatformEvent>(&arena, EVENT_CAPACITY);
    executable_path = arguments[0];
    if (argument_count > 1 && strcmp(arguments[1], "--descriptor-limit-child") == 0) return descriptor_limit_child_run();

    // What the system frameworks keep open from the first platform on is open before the count.
    // No stream has existed yet, so nothing is on its way out.
    settle_root = test_directory_create(&arena);
    platform_begin();
    test_platform_destroy();
    descriptor_baseline = descriptor_count();
    uint64_t stable_start = time_now_nanoseconds();
    while (seconds_since(stable_start) < 0.2) {
        sleep_nanoseconds(MILLISECOND);
        if (descriptor_count() == descriptor_baseline) continue;
        descriptor_baseline = descriptor_count();
        stable_start = time_now_nanoseconds();
    }

    test_settle();
    test_start_in_time();
    test_start_awaited();
    test_start_late();
    test_start_refused();
    test_removal_before_and_during_start();
    test_destroy_during_start();
    test_limit_during_starts();
    test_reports_after_removal();
    test_call_bound();
    test_frame_wait();
    test_descriptor_reserve();
    test_reserve_boundary();
    test_reserve_every_watch_starts();
    test_reserve_limit_lowered();
    test_reserve_beside_other_threads();
    test_reserve_count_cost();
    test_reserve_counted_descriptor_limit();
    test_silent_watches();
    uint64_t start = time_now_nanoseconds();
    test_descriptors();
    printf("measure: the rounds of every path took %.1f s\n", seconds_since(start));
    test_descriptor_limit();
    test_model();
    printf(
        "measure: the system caught up with the changes before a watch %u times, in %.2f s altogether and %.2f s at most, "
        "with %u changes\n",
        settle_wait_count, settle_seconds, longest_settle_seconds, settle_change_count);
    test_directory_remove(settle_root);
    arena_destroy(&arena);
    return test_finish("platform_watch_start");
}
