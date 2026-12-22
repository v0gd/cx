#include <cstdio>
#include <cstdlib>
#include <libproc.h>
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

// Lets the system catch up with every change made so far: a watch that begins afterwards is told of
// none of them, which the system otherwise does for a change made shortly before, when it likes.
// The system takes the changes in the order in which they were made, so it has taken all of them
// once the started watch `watch_id` on settle_root reports a change that is made now, in a new
// directory of settle_root. Only the report of that very directory counts, and should it not come,
// the next directory follows after 1 s, 2 s, 4 s and so on. Takes the events of every watch.
static bool settle_watch_wait(uint32_t watch_id) {
    uint64_t arena_mark = arena.used_size;
    char name[32] = "";
    bool is_reported = false;
    uint64_t start = time_now_nanoseconds();
    double next_change_seconds = 0.0;
    double change_interval_seconds = 1.0;
    while (!is_reported && deadline_is_ahead(start)) {
        if (seconds_since(start) >= next_change_seconds) {
            snprintf(name, sizeof(name), "%u", settle_change_count);
            settle_change_count += 1;
            directory_make(directory_make(settle_root, name), "entry");
            next_change_seconds = seconds_since(start) + change_interval_seconds;
            change_interval_seconds *= 2.0;
        }
        uint32_t event_count = platform_wait_events(events, EVENT_CAPACITY, 0.01);
        for (uint32_t index = 0; index < event_count; index += 1) {
            const PlatformEvent *event = &events[index];
            is_reported = is_reported || (event->kind == PlatformEventKind::DirectoryChange && event->watch_id == watch_id &&
                                          string_equals(event->text, string_from_c_string(name)));
        }
    }
    settle_wait_count += 1;
    settle_seconds += seconds_since(start);
    longest_settle_seconds = maximum(longest_settle_seconds, seconds_since(start));
    arena_rewind(&arena, arena_mark);
    return is_reported;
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
    platform_test_refuse_watch_starts(1, MILLISECOND);
    CHECK(platform_watch_directory(root) == INVALID_INDEX);
    reports_clear();
    reports_collect(0.3);
    CHECK(report_total() == 0);
    file_write(root, "file", "x");
    CHECK(report_wait(0) && report_wait(1));
    CHECK(reports[0].whole_count == 0 && reports[1].whole_count == 0);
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

    // Within the wait: no watch, and the id stays free.
    uint32_t refused_in_time_count = 0;
    for (uint32_t attempt = 0; attempt < 200 && refused_in_time_count == 0; attempt += 1) {
        platform_test_refuse_watch_starts(1000000, MILLISECOND);
        uint32_t watch_id = platform_watch_directory(root);
        if (watch_id == INVALID_INDEX) {
            refused_in_time_count += 1;
        } else {
            CHECK(watch_id == 0 && platform_test_is_watch_late(watch_id));
            platform_unwatch_directory(watch_id);
        }
        platform_test_refuse_watch_starts(0, 0);
        CHECK(starts_wait());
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
    CHECK(watch_id == 1);
    file_write(root, "meanwhile", "x");
    // The system may tell a stream of a change made just before the stream existed: it has caught
    // up with this one when the watch that began earlier reports a later one.
    CHECK(settle_watch_wait(settle_watch_id));
    platform_unwatch_directory(settle_watch_id);
    platform_test_set_watch_start_delay(0);
    reports_clear();
    CHECK(report_wait(watch_id));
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
    CHECK(platform_test_unfinished_watch_start_count() == 1);
    platform_unwatch_directory(watch_id);
    CHECK(starts_wait());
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
            if (watch_id == INVALID_INDEX) refused_in_time_count += 1;
            CHECK(watch_id != INVALID_INDEX || (path == WatchPath::RefusedThenRemoved && !is_held));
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
    bool may_refuse;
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
    model.may_refuse = false;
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
        if (watch_id == INVALID_INDEX && lowest_free_id != INVALID_INDEX && !is_silent && model.may_refuse &&
            !model.is_delay_held)
            return;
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
        if (!model.is_delay_held) return;
        platform_test_refuse_watch_starts(1 + model_random(3), MILLISECOND);
        model.may_refuse = true;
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

    test_start_in_time();
    test_start_awaited();
    test_start_late();
    test_start_refused();
    test_removal_before_and_during_start();
    test_destroy_during_start();
    test_limit_during_starts();
    test_reports_after_removal();
    test_call_bound();
    test_silent_watches();
    uint64_t start = time_now_nanoseconds();
    test_descriptors();
    printf("measure: the rounds of every path took %.1f s\n", seconds_since(start));
    test_descriptor_limit();
    test_model();
    printf("measure: the system caught up with the changes before a watch %u times, in %.2f s altogether and %.2f s at most, "
           "with %u changes\n",
           settle_wait_count, settle_seconds, longest_settle_seconds, settle_change_count);
    test_directory_remove(settle_root);
    arena_destroy(&arena);
    return test_finish("platform_watch_start");
}
