#include <cstdio>
#include <cstdlib>
#include <libproc.h>
#include <limits.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "base/string.h"
#include "platform/platform.h"
#include "platform/platform_test.h"
#include "test.h"

// Watches whose starts are held back by the delay of the tests, against a model that says exactly
// which id every call returns, which starts ask the system, and which watch reports the change of
// its whole directory once the starts are answered. Headless.

constexpr uint32_t EVENT_CAPACITY = 2 * PLATFORM_EVENT_LIMIT;
constexpr double DEADLINE_SECONDS = 120.0;
// A delay that does not end by itself: the test ends it.
constexpr uint64_t DELAY_HELD = 3600ull * 1000000000ull;
constexpr uint64_t MILLISECOND = 1000000;

static Arena arena;
static PlatformEvent *events;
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

static uint32_t descriptor_count() {
    static struct proc_fdinfo infos[8192];
    int32_t size = proc_pidinfo(getpid(), PROC_PIDLISTFDS, 0, infos, sizeof(infos));
    return size <= 0 ? 0 : (uint32_t)size / sizeof(struct proc_fdinfo);
}

static bool descriptors_wait(uint32_t expected_count) {
    uint64_t start = time_now_nanoseconds();
    while (descriptor_count() != expected_count && seconds_since(start) < DEADLINE_SECONDS) sleep_nanoseconds(MILLISECOND);
    return descriptor_count() == expected_count;
}

static bool starts_wait() {
    uint64_t start = time_now_nanoseconds();
    while (platform_test_unfinished_watch_start_count() > 0 && seconds_since(start) < DEADLINE_SECONDS)
        sleep_nanoseconds(MILLISECOND / 10);
    return platform_test_unfinished_watch_start_count() == 0;
}

static bool start_in_progress_wait() {
    uint64_t start = time_now_nanoseconds();
    while (!platform_test_is_watch_start_in_progress() && seconds_since(start) < DEADLINE_SECONDS)
        sleep_nanoseconds(MILLISECOND / 20);
    return platform_test_is_watch_start_in_progress();
}

static void hooks_reset() {
    platform_test_set_watch_start_delay(0);
    platform_test_set_watch_start_wait(PLATFORM_WATCH_START_WAIT_NANOSECONDS);
    platform_test_set_watch_report_delay(0);
    platform_test_refuse_watch_starts(0, PLATFORM_WATCH_RETRY_NANOSECONDS);
    platform_test_silence_watches(false);
}

// Every order of the steps below for two and for three watches, each step checked against the
// model. The delay is held except while a step lets the starts go, so nothing depends on timing:
// the first start that is queued is in progress, the ones behind it have not begun.
//
// A step ends the frame it is made in, with platform_wait_events, unless it says that the frame
// goes on. The calls of one frame share one wait (platform_watch_directory): of the calls that
// return before their answer, the first one that has no start ahead of it waits until the wait is
// used up, and no call of that frame waits after it.

constexpr uint32_t ORDER_WATCH_LIMIT = 3;
// As many as a session of sixteen projects makes in the frames of its start.
constexpr uint32_t ORDER_WATCH_CAPACITY = 49;
constexpr uint32_t ORDER_START_LIMIT = 64;
constexpr uint32_t ORDER_STEP_LIMIT = 8;

enum struct OrderStep : uint8_t {
    WatchLate,      // the call returns before the answer
    WatchAwaited,   // the call waits for the answer, however long it takes
    WatchSilent,
    UnwatchFirst,
    UnwatchSecond,
    UnwatchThird,
    Destroy,
    Create,
    Answer,         // the delay ends until every start is finished
    WatchInFrame,   // as WatchLate, and the frame goes on
    AnswerInFrame,  // as Answer, and the frame goes on
    FrameEnd,       // nothing but the end of a frame that went on
    Count,
};

static const char *ORDER_STEP_NAMES[(uint32_t)OrderStep::Count] = {
    "watch-late", "watch-awaited", "watch-silent", "unwatch-0",      "unwatch-1",       "unwatch-2",
    "destroy",    "create",        "answer",       "watch-in-frame", "answer-in-frame", "frame-end"};

constexpr uint32_t ORDER_STEPS_OF_OWN_FRAMES = (1u << (uint32_t)OrderStep::WatchInFrame) - 1;
constexpr uint32_t ORDER_STEPS_OF_SHARED_FRAMES =
    1u << (uint32_t)OrderStep::WatchInFrame | 1u << (uint32_t)OrderStep::AnswerInFrame |
    1u << (uint32_t)OrderStep::FrameEnd | 1u << (uint32_t)OrderStep::UnwatchFirst | 1u << (uint32_t)OrderStep::Destroy |
    1u << (uint32_t)OrderStep::Create;
// The steps that the sequences are made of.
static uint32_t order_steps = ORDER_STEPS_OF_OWN_FRAMES;

static bool order_step_continues_frame(OrderStep step) {
    return step == OrderStep::WatchInFrame || step == OrderStep::AnswerInFrame;
}

struct OrderStart {
    uint32_t watch_id;
    uint64_t serial;     // of the watch it was queued for
    bool has_begun;
    bool is_counted;     // queued by the platform that exists
};

struct OrderWatch {
    bool is_used;
    bool is_silent;
    uint64_t serial;
    uint32_t owed_whole_count;
};

struct OrderModel {
    bool has_platform;
    bool is_frame_open;           // a step let the frame go on
    bool is_wait_spent;           // a call of this frame waited until the wait was used up
    OrderWatch watches[ORDER_WATCH_CAPACITY];
    OrderStart starts[ORDER_START_LIMIT];
    uint32_t start_count;
    uint64_t serial_count;
    uint64_t asked_count;            // since the platform was created
    uint64_t unanswered_wait_count;  // since the platform was created
    uint64_t system_start_count;     // every start that asks the system
};

static OrderModel order_model;
static String order_roots[ORDER_WATCH_LIMIT];
static uint64_t order_sequence_count;
static uint64_t order_failure_count;
// What the calls of platform_watch_directory that return before their answer took together.
static uint64_t order_late_call_nanoseconds;

static uint32_t order_free_id(const OrderModel *model, uint32_t watch_limit) {
    for (uint32_t watch_id = 0; watch_id < watch_limit; watch_id += 1) {
        if (!model->watches[watch_id].is_used) return watch_id;
    }
    return INVALID_INDEX;
}

static bool order_step_is_valid(const OrderModel *model, OrderStep step, uint32_t watch_limit) {
    bool has_free_id = model->has_platform && order_free_id(model, watch_limit) != INVALID_INDEX;
    if (step == OrderStep::Count || (order_steps & 1u << (uint32_t)step) == 0) return false;
    switch (step) {
    case OrderStep::WatchLate:
    case OrderStep::WatchInFrame: return has_free_id && model->start_count < ORDER_START_LIMIT;
    case OrderStep::WatchAwaited: return has_free_id && model->start_count == 0;
    case OrderStep::WatchSilent: return has_free_id;
    case OrderStep::UnwatchFirst:
    case OrderStep::UnwatchSecond:
    case OrderStep::UnwatchThird: {
        uint32_t watch_id = (uint32_t)step - (uint32_t)OrderStep::UnwatchFirst;
        return model->has_platform && watch_id < watch_limit && model->watches[watch_id].is_used;
    }
    case OrderStep::Destroy: return model->has_platform;
    case OrderStep::Create: return !model->has_platform;
    case OrderStep::Answer:
    case OrderStep::AnswerInFrame: return model->start_count > 0;
    case OrderStep::FrameEnd: return model->has_platform && model->is_frame_open;
    default: return false;
    }
}

static void order_model_apply(OrderModel *model, OrderStep step, uint32_t watch_limit) {
    uint32_t free_id = order_free_id(model, watch_limit);
    switch (step) {
    case OrderStep::WatchLate:
    case OrderStep::WatchInFrame:
    case OrderStep::WatchAwaited:
    case OrderStep::WatchSilent: {
        OrderWatch *watch = &model->watches[free_id];
        model->serial_count += 1;
        *watch = {true, step == OrderStep::WatchSilent, model->serial_count, 0};
        if (step == OrderStep::WatchLate || step == OrderStep::WatchInFrame) {
            if (model->start_count == 0 && !model->is_wait_spent) {
                model->unanswered_wait_count += 1;
                model->is_wait_spent = true;
            }
            model->starts[model->start_count] = {free_id, watch->serial, model->start_count == 0, true};
            model->start_count += 1;
        } else if (step == OrderStep::WatchAwaited) {
            model->asked_count += 1;
            model->system_start_count += 1;
        }
        break;
    }
    case OrderStep::UnwatchFirst:
    case OrderStep::UnwatchSecond:
    case OrderStep::UnwatchThird: model->watches[(uint32_t)step - (uint32_t)OrderStep::UnwatchFirst] = {}; break;
    case OrderStep::Destroy:
        for (uint32_t watch_id = 0; watch_id < ORDER_WATCH_CAPACITY; watch_id += 1) model->watches[watch_id] = {};
        for (uint32_t index = 0; index < model->start_count; index += 1) model->starts[index].is_counted = false;
        model->asked_count = 0;
        model->unanswered_wait_count = 0;
        model->has_platform = false;
        break;
    case OrderStep::Create: model->has_platform = true; break;
    case OrderStep::Answer:
    case OrderStep::AnswerInFrame:
        for (uint32_t index = 0; index < model->start_count; index += 1) {
            const OrderStart *start = &model->starts[index];
            OrderWatch *watch = &model->watches[start->watch_id];
            bool is_wanted = watch->is_used && watch->serial == start->serial;
            if (start->has_begun || is_wanted) {
                model->system_start_count += 1;
                if (start->is_counted) model->asked_count += 1;
            }
            if (is_wanted) watch->owed_whole_count += 1;
        }
        model->start_count = 0;
        break;
    default: break;
    }
    model->is_frame_open = order_step_continues_frame(step);
    if (!model->is_frame_open) model->is_wait_spent = false;
}

static void order_fail(const char *what, const OrderStep *steps, uint32_t step_count, uint32_t failed_step) {
    order_failure_count += 1;
    if (order_failure_count > 8) return;
    printf("  order: %s at step %u of:", what, failed_step);
    for (uint32_t index = 0; index < step_count; index += 1) printf(" %s", ORDER_STEP_NAMES[(uint32_t)steps[index]]);
    printf("\n");
}

// Does one step for real and compares what the platform says with the model, which has not taken
// the step yet. False when they differ.
static bool order_step_execute(OrderStep step, uint32_t watch_limit) {
    OrderModel *model = &order_model;
    uint32_t expected_id = order_free_id(model, watch_limit);
    bool is_right = true;
    switch (step) {
    case OrderStep::WatchLate:
    case OrderStep::WatchInFrame: {
        bool is_first = model->start_count == 0;
        uint64_t call_start = time_now_nanoseconds();
        uint32_t watch_id = platform_watch_directory(order_roots[expected_id % ORDER_WATCH_LIMIT]);
        order_late_call_nanoseconds += time_now_nanoseconds() - call_start;
        is_right = watch_id == expected_id && platform_test_is_watch_late(watch_id);
        if (is_first) is_right = start_in_progress_wait() && is_right;
        break;
    }
    case OrderStep::WatchAwaited: {
        platform_test_set_watch_start_wait(UINT64_MAX);
        platform_test_set_watch_start_delay(0);
        uint32_t watch_id = platform_watch_directory(order_roots[expected_id % ORDER_WATCH_LIMIT]);
        platform_test_set_watch_start_delay(DELAY_HELD);
        platform_test_set_watch_start_wait(PLATFORM_WATCH_START_WAIT_NANOSECONDS);
        is_right = watch_id == expected_id && !platform_test_is_watch_late(watch_id);
        break;
    }
    case OrderStep::WatchSilent: {
        platform_test_silence_watches(true);
        uint32_t watch_id = platform_watch_directory(order_roots[expected_id % ORDER_WATCH_LIMIT]);
        platform_test_silence_watches(false);
        is_right = watch_id == expected_id && !platform_test_is_watch_late(watch_id);
        break;
    }
    case OrderStep::UnwatchFirst:
    case OrderStep::UnwatchSecond:
    case OrderStep::UnwatchThird: platform_unwatch_directory((uint32_t)step - (uint32_t)OrderStep::UnwatchFirst); break;
    case OrderStep::Destroy: platform_destroy(); break;
    case OrderStep::Create: platform_begin(); break;
    case OrderStep::Answer:
    case OrderStep::AnswerInFrame:
        platform_test_set_watch_start_delay(0);
        is_right = starts_wait();
        platform_test_set_watch_start_delay(DELAY_HELD);
        break;
    default: break;
    }
    order_model_apply(model, step, watch_limit);

    is_right = is_right && platform_test_unfinished_watch_start_count() == model->start_count;
    is_right = is_right && platform_test_asked_watch_start_count() == model->asked_count;
    is_right = is_right && platform_test_unanswered_watch_wait_count() == model->unanswered_wait_count;
    is_right = is_right && platform_test_is_watch_start_in_progress() == (model->start_count > 0);
    if (order_step_continues_frame(step)) return is_right;
    uint32_t whole_counts[ORDER_WATCH_CAPACITY] = {};
    uint32_t event_count = model->has_platform ? platform_wait_events(events, EVENT_CAPACITY, 0.0) : 0;
    for (uint32_t index = 0; index < event_count; index += 1) {
        const PlatformEvent *event = &events[index];
        bool is_whole = event->kind == PlatformEventKind::DirectoryChange && event->watch_id < ORDER_WATCH_CAPACITY &&
                        event->text.size == 0 && event->is_subtree_changed;
        if (is_whole) whole_counts[event->watch_id] += 1;
        is_right = is_right && is_whole;
    }
    for (uint32_t watch_id = 0; watch_id < ORDER_WATCH_CAPACITY; watch_id += 1) {
        is_right = is_right && whole_counts[watch_id] == model->watches[watch_id].owed_whole_count;
        model->watches[watch_id].owed_whole_count = 0;
    }
    return is_right;
}

// Runs the steps, then lets every start be answered and removes every watch, so that the next
// sequence begins with a platform without watches.
static void order_sequence_run(const OrderStep *steps, uint32_t step_count, uint32_t watch_limit) {
    OrderModel *model = &order_model;
    order_sequence_count += 1;
    for (uint32_t index = 0; index < step_count; index += 1) {
        if (!order_step_execute(steps[index], watch_limit))
            order_fail("the platform differs from the model", steps, step_count, index);
    }
    OrderStep closing_steps[ORDER_WATCH_LIMIT + 2];
    uint32_t closing_count = 0;
    if (model->start_count > 0) closing_steps[closing_count++] = OrderStep::Answer;
    if (!model->has_platform) closing_steps[closing_count++] = OrderStep::Create;
    for (uint32_t watch_id = 0; watch_id < watch_limit; watch_id += 1) {
        if (model->watches[watch_id].is_used)
            closing_steps[closing_count++] = (OrderStep)((uint32_t)OrderStep::UnwatchFirst + watch_id);
    }
    for (uint32_t index = 0; index < closing_count; index += 1) {
        if (!order_step_execute(closing_steps[index], watch_limit))
            order_fail("the platform differs from the model after the sequence", steps, step_count, step_count + index);
    }
}

// While the system is so busy that every start takes a part of a second, the sequences that are
// left when this time has come are not run.
static uint64_t order_deadline_nanoseconds;
static uint64_t order_run_sequence_count;

// Every valid sequence of `step_count` steps that continues `steps`. With `should_run` false only
// the model takes the steps, which counts the sequences and the starts that would ask the system.
static void order_enumerate(OrderStep *steps, uint32_t prefix_count, uint32_t step_count, uint32_t watch_limit,
                            bool should_run, OrderModel *dry_model, uint64_t *sequence_count, uint64_t *system_start_count) {
    if (prefix_count == step_count) {
        OrderModel closed = *dry_model;
        if (closed.start_count > 0) order_model_apply(&closed, OrderStep::Answer, watch_limit);
        *sequence_count += 1;
        *system_start_count += closed.system_start_count;
        if (should_run && time_now_nanoseconds() < order_deadline_nanoseconds) {
            order_sequence_run(steps, step_count, watch_limit);
            order_run_sequence_count += 1;
        }
        return;
    }
    for (uint32_t step_index = 0; step_index < (uint32_t)OrderStep::Count; step_index += 1) {
        OrderStep step = (OrderStep)step_index;
        if (!order_step_is_valid(dry_model, step, watch_limit)) continue;
        OrderModel next = *dry_model;
        order_model_apply(&next, step, watch_limit);
        steps[prefix_count] = step;
        order_enumerate(steps, prefix_count + 1, step_count, watch_limit, should_run, &next, sequence_count,
                        system_start_count);
    }
}

// The longest sequences whose starts ask the system at most `system_start_limit` times in all, and
// those of three steps however often they ask, for at most `seconds`.
static void orders_run(uint32_t step_set, uint32_t watch_limit, uint64_t system_start_limit, double seconds) {
    OrderStep steps[ORDER_STEP_LIMIT];
    OrderModel empty = {};
    empty.has_platform = true;
    order_steps = step_set;
    uint32_t step_count = 0;
    uint64_t sequence_count = 0;
    uint64_t system_start_count = 0;
    for (uint32_t tried_count = 1; tried_count <= ORDER_STEP_LIMIT; tried_count += 1) {
        uint64_t tried_sequence_count = 0;
        uint64_t tried_start_count = 0;
        order_enumerate(steps, 0, tried_count, watch_limit, false, &empty, &tried_sequence_count, &tried_start_count);
        if (tried_count > 3 && tried_start_count > system_start_limit) break;
        step_count = tried_count;
        sequence_count = tried_sequence_count;
        system_start_count = tried_start_count;
    }

    uint64_t start = time_now_nanoseconds();
    uint64_t failures_before = order_failure_count;
    platform_begin();
    platform_test_set_watch_start_delay(DELAY_HELD);
    order_model = empty;
    uint64_t run_sequence_count = 0;
    uint64_t run_start_count = 0;
    OrderModel dry_model = empty;
    order_deadline_nanoseconds = start + (uint64_t)(seconds * 1.0e9);
    order_run_sequence_count = 0;
    order_enumerate(steps, 0, step_count, watch_limit, true, &dry_model, &run_sequence_count, &run_start_count);
    hooks_reset();
    platform_destroy();
    CHECK(run_sequence_count == sequence_count && run_start_count == system_start_count);
    CHECK(order_run_sequence_count > 0 && order_failure_count == failures_before);
    CHECK(starts_wait());
    printf(
        "measure: %u watches, every order of %u steps%s: %llu of %llu sequences in %.1f s, whose starts ask the system %llu "
        "times in all\n",
        watch_limit, step_count, step_set == ORDER_STEPS_OF_SHARED_FRAMES ? " that share frames" : "",
        (unsigned long long)order_run_sequence_count, (unsigned long long)sequence_count, seconds_since(start),
        (unsigned long long)system_start_count);
}

// Sequences of ORDER_STEP_LIMIT random steps, which reach what the complete orders are too short for.
static void orders_run_random(uint32_t step_set, uint32_t watch_limit, uint64_t seed, uint64_t system_start_limit,
                              double seconds) {
    OrderStep steps[ORDER_STEP_LIMIT];
    OrderModel empty = {};
    empty.has_platform = true;
    order_steps = step_set;
    uint64_t random_state = seed;
    uint64_t failures_before = order_failure_count;
    uint64_t sequence_count = 0;
    platform_begin();
    platform_test_set_watch_start_delay(DELAY_HELD);
    order_model = empty;
    uint64_t start = time_now_nanoseconds();
    while (sequence_count == 0 || (order_model.system_start_count < system_start_limit && seconds_since(start) < seconds)) {
        OrderModel dry_model = empty;
        for (uint32_t index = 0; index < ORDER_STEP_LIMIT; index += 1) {
            OrderStep step = OrderStep::Count;
            while (!order_step_is_valid(&dry_model, step, watch_limit))
                step = (OrderStep)(random_next(&random_state) % (uint64_t)OrderStep::Count);
            order_model_apply(&dry_model, step, watch_limit);
            steps[index] = step;
        }
        order_sequence_run(steps, ORDER_STEP_LIMIT, watch_limit);
        sequence_count += 1;
    }
    hooks_reset();
    platform_destroy();
    CHECK(order_failure_count == failures_before);
    CHECK(starts_wait());
    printf("measure: %u watches, %llu random sequences of %u steps%s: %llu starts asked the system\n", watch_limit,
           (unsigned long long)sequence_count, ORDER_STEP_LIMIT,
           step_set == ORDER_STEPS_OF_OWN_FRAMES ? "" : " with shared frames",
           (unsigned long long)order_model.system_start_count);
}

// One frame with ORDER_WATCH_CAPACITY calls, the delay ending between them wherever the seed says:
// exactly one of the calls waits, every watch is started in the end and reports the change of
// its whole directory once, whatever the order of calls and answers.
static void orders_run_full_frames(uint64_t seed, uint32_t frame_count) {
    OrderModel empty = {};
    empty.has_platform = true;
    order_steps = ORDER_STEPS_OF_OWN_FRAMES | ORDER_STEPS_OF_SHARED_FRAMES;
    uint64_t random_state = seed;
    uint64_t failures_before = order_failure_count;
    platform_begin();
    platform_test_set_watch_start_delay(DELAY_HELD);
    order_model = empty;
    uint64_t answer_count = 0;
    uint64_t longest_frame_nanoseconds = 0;
    bool has_one_wait_each = true;
    for (uint32_t frame = 0; frame < frame_count; frame += 1) {
        static OrderStep steps[2 * ORDER_WATCH_CAPACITY + 4];
        uint32_t step_count = 0;
        uint64_t waits_before = platform_test_unanswered_watch_wait_count();
        order_late_call_nanoseconds = 0;
        for (uint32_t call = 0; call < ORDER_WATCH_CAPACITY; call += 1) {
            steps[step_count++] = OrderStep::WatchInFrame;
            // The first frame has no answer before its end: every call is behind the first one.
            if (frame > 0 && random_next(&random_state) % 6 == 0) steps[step_count++] = OrderStep::AnswerInFrame;
        }
        for (uint32_t index = 0; index < step_count; index += 1) {
            bool is_right = order_step_execute(steps[index], ORDER_WATCH_CAPACITY);
            if (steps[index] == OrderStep::AnswerInFrame) answer_count += 1;
            if (!is_right) order_fail("the platform differs from the model in a full frame", steps, step_count, index);
        }
        has_one_wait_each = has_one_wait_each && platform_test_unanswered_watch_wait_count() == waits_before + 1;
        longest_frame_nanoseconds = maximum(longest_frame_nanoseconds, order_late_call_nanoseconds);
        const OrderStep closing_steps[] = {OrderStep::FrameEnd, OrderStep::Answer, OrderStep::Destroy, OrderStep::Create};
        for (OrderStep step : closing_steps) {
            if (order_step_is_valid(&order_model, step, ORDER_WATCH_CAPACITY) &&
                !order_step_execute(step, ORDER_WATCH_CAPACITY))
                order_fail("the platform differs from the model after a full frame", steps, step_count, step_count);
        }
        platform_test_set_watch_start_delay(DELAY_HELD);
    }
    uint64_t system_start_count = order_model.system_start_count;
    hooks_reset();
    platform_destroy();
    CHECK(order_failure_count == failures_before && has_one_wait_each);
    CHECK(system_start_count == (uint64_t)frame_count * ORDER_WATCH_CAPACITY);
    CHECK(starts_wait());
    printf("measure: %u frames of %u calls each with %llu answers in between: one call of each frame waited, the calls of "
           "a frame took %.3f ms together at most, and %llu starts asked the system\n",
           frame_count, ORDER_WATCH_CAPACITY, (unsigned long long)answer_count, (double)longest_frame_nanoseconds / 1.0e6,
           (unsigned long long)system_start_count);
}

// The wait of a frame is the platform's: one that is created behind a platform whose last frame
// used the wait up has all of it for the calls before its first platform_wait_events, which is
// where an application makes its first watches.
static void test_wait_of_new_platform() {
    uint64_t arena_mark = arena.used_size;
    String root = test_directory_create(&arena);
    PlatformOptions options = {};
    options.is_headless = true;
    options.headless_width = 320;
    options.headless_height = 200;
    options.headless_scale_factor = 2.0f;
    platform_test_set_watch_start_delay(DELAY_HELD);
    for (uint32_t round = 0; round < 3; round += 1) {
        CHECK(platform_create(&options));
        CHECK(platform_watch_directory(root) == 0 && platform_test_is_watch_late(0));
        CHECK(platform_test_unanswered_watch_wait_count() == 1);
        // The call behind it finds a start in progress, and the one behind the answer a wait that is used up.
        CHECK(start_in_progress_wait());
        CHECK(platform_watch_directory(root) == 1 && platform_test_unanswered_watch_wait_count() == 1);
        platform_test_set_watch_start_delay(0);
        CHECK(starts_wait());
        platform_test_set_watch_start_delay(DELAY_HELD);
        CHECK(platform_watch_directory(root) == 2 && platform_test_is_watch_late(2));
        CHECK(platform_test_unanswered_watch_wait_count() == 1 && start_in_progress_wait());
        platform_destroy();
        CHECK(platform_test_unanswered_watch_wait_count() == 0);
        // The start that the platform left behind would keep the first call of the next one from waiting.
        platform_test_set_watch_start_delay(0);
        CHECK(starts_wait());
        platform_test_set_watch_start_delay(DELAY_HELD);
    }
    hooks_reset();
    CHECK(descriptors_wait(descriptor_baseline));
    test_directory_remove(root);
    arena_rewind(&arena, arena_mark);
}

static void test_orders() {
    uint64_t arena_mark = arena.used_size;
    for (uint32_t index = 0; index < ORDER_WATCH_LIMIT; index += 1) order_roots[index] = test_directory_create(&arena);
    // While the system is busy every start costs a part of a second: fewer of them then.
    constexpr uint32_t MEASURED_START_COUNT = 8;
    platform_begin();
    platform_test_set_watch_start_wait(UINT64_MAX);
    uint64_t start = time_now_nanoseconds();
    for (uint32_t index = 0; index < MEASURED_START_COUNT; index += 1) {
        CHECK(platform_watch_directory(order_roots[0]) == 0);
        platform_unwatch_directory(0);
    }
    double start_seconds = seconds_since(start) / MEASURED_START_COUNT;
    hooks_reset();
    platform_destroy();
    uint64_t divisor = start_seconds > 0.02 ? 12 : start_seconds > 0.005 ? 4 : 1;
    printf("measure: a start that is waited for took %.3f ms\n", start_seconds * 1.0e3);

    orders_run(ORDER_STEPS_OF_OWN_FRAMES, 2, 1100 / divisor, 10.0);
    orders_run(ORDER_STEPS_OF_OWN_FRAMES, 3, 500 / divisor, 6.0);
    orders_run_random(ORDER_STEPS_OF_OWN_FRAMES, 3, 0x5eed0001, 160 / divisor, 3.0);
    orders_run_random(ORDER_STEPS_OF_OWN_FRAMES, 2, 0x5eed0002, 80 / divisor, 2.0);
    orders_run(ORDER_STEPS_OF_SHARED_FRAMES, 2, 700 / divisor, 6.0);
    orders_run_random(ORDER_STEPS_OF_OWN_FRAMES | ORDER_STEPS_OF_SHARED_FRAMES, 3, 0x5eed0003, 160 / divisor, 3.0);
    orders_run_full_frames(0x5eed0004, divisor == 1 ? 6 : 3);
    CHECK(descriptors_wait(descriptor_baseline));
    for (uint32_t index = 0; index < ORDER_WATCH_LIMIT; index += 1) test_directory_remove(order_roots[index]);
    arena_rewind(&arena, arena_mark);
}

struct WatchReport {
    uint32_t whole_count;   // empty text with is_subtree_changed
    uint32_t other_count;
};

// Adds the DirectoryChange events of the watch that arrive until `seconds` have passed or, with
// `should_end_at_first`, the first has arrived.
static void report_collect(uint32_t watch_id, double seconds, bool should_end_at_first, WatchReport *report) {
    uint64_t start = time_now_nanoseconds();
    do {
        uint32_t event_count = platform_wait_events(events, EVENT_CAPACITY, 0.005);
        for (uint32_t index = 0; index < event_count; index += 1) {
            const PlatformEvent *event = &events[index];
            if (event->kind != PlatformEventKind::DirectoryChange || event->watch_id != watch_id) continue;
            bool is_whole = event->text.size == 0 && event->is_subtree_changed;
            report->whole_count += is_whole ? 1 : 0;
            report->other_count += is_whole ? 0 : 1;
        }
        if (should_end_at_first && report->whole_count + report->other_count > 0) return;
    } while (seconds_since(start) < seconds);
}

static String path_in(String directory, const char *name) {
    String path = path_join(directory, string_from_c_string(name), &arena);
    CHECK(path.data != nullptr && path.data[path.size] == 0);
    return path;
}

enum struct RootChange : uint8_t {
    Remove,
    Rename,
    ReplaceByFile,
    RemoveAndMakeAgain,
    Count,
};

// The watched directory is gone, or another one, when the system is asked at last: the watch
// reports its whole directory all the same, so that its owner looks and finds what is there.
static void test_root_changed_during_start() {
    uint64_t arena_mark = arena.used_size;
    String base = test_directory_create(&arena);
    for (uint32_t index = 0; index < (uint32_t)RootChange::Count; index += 1) {
        RootChange change = (RootChange)index;
        String root = path_in(base, "root");
        String other = path_in(base, "other");
        CHECK(mkdir((const char *)root.data, 0755) == 0);
        platform_begin();
        platform_test_set_watch_start_delay(DELAY_HELD);
        uint32_t watch_id = platform_watch_directory(root);
        CHECK(watch_id == 0 && platform_test_is_watch_late(watch_id) && start_in_progress_wait());
        if (change == RootChange::Rename) {
            CHECK(rename((const char *)root.data, (const char *)other.data) == 0);
        } else {
            CHECK(rmdir((const char *)root.data) == 0);
        }
        if (change == RootChange::ReplaceByFile) CHECK(test_file_write(root, string_literal("a file now")));
        if (change == RootChange::RemoveAndMakeAgain) CHECK(mkdir((const char *)root.data, 0755) == 0);
        platform_test_set_watch_start_delay(0);
        WatchReport report = {};
        report_collect(watch_id, DEADLINE_SECONDS, true, &report);
        CHECK(report.whole_count == 1 && report.other_count == 0);
        CHECK(platform_test_unfinished_watch_start_count() == 0 && platform_test_asked_watch_start_count() == 1);

        // A directory that appears at the path later is reported as the whole directory again, and
        // from then on what changes in it.
        if (change == RootChange::Rename) {
            CHECK(rename((const char *)other.data, (const char *)root.data) == 0);
        } else if (change == RootChange::ReplaceByFile) {
            CHECK(unlink((const char *)root.data) == 0 && mkdir((const char *)root.data, 0755) == 0);
        } else if (change == RootChange::Remove) {
            CHECK(mkdir((const char *)root.data, 0755) == 0);
        }
        if (change != RootChange::RemoveAndMakeAgain) {
            report = {};
            report_collect(watch_id, DEADLINE_SECONDS, true, &report);
            CHECK(report.whole_count == 1 && report.other_count == 0);
        }
        CHECK(test_file_write(path_in(root, "file"), string_literal("x")));
        report = {};
        report_collect(watch_id, DEADLINE_SECONDS, true, &report);
        CHECK(report.whole_count + report.other_count >= 1);
        hooks_reset();
        platform_destroy();
        CHECK(starts_wait());
        CHECK(unlink((const char *)path_in(root, "file").data) == 0 && rmdir((const char *)root.data) == 0);
    }
    CHECK(descriptors_wait(descriptor_baseline));
    test_directory_remove(base);
    arena_rewind(&arena, arena_mark);
}

// A path with a symbolic link in it, which the system reports by its resolved name: every change
// is reported as one of the whole directory, late answer or not.
static void test_root_behind_symbolic_link() {
    uint64_t arena_mark = arena.used_size;
    String base = test_directory_create(&arena);
    String real = path_in(base, "real");
    CHECK(mkdir((const char *)real.data, 0755) == 0);
    CHECK(mkdir((const char *)path_in(real, "root").data, 0755) == 0);
    CHECK(mkdir((const char *)path_in(real, "root/sub").data, 0755) == 0);
    CHECK(symlink("real", (const char *)path_in(base, "link-above").data) == 0);
    CHECK(symlink("real/root", (const char *)path_in(base, "link-to-root").data) == 0);
    String roots[2] = {path_in(base, "link-above/root"), path_in(base, "link-to-root")};
    for (uint32_t round = 0; round < 4; round += 1) {
        bool is_late = round >= 2;
        platform_begin();
        platform_test_set_watch_start_delay(is_late ? DELAY_HELD : 0);
        platform_test_set_watch_start_wait(is_late ? PLATFORM_WATCH_START_WAIT_NANOSECONDS : UINT64_MAX);
        uint32_t watch_id = platform_watch_directory(roots[round % 2]);
        CHECK(watch_id == 0 && platform_test_is_watch_late(watch_id) == is_late);
        WatchReport report = {};
        if (is_late) {
            CHECK(test_file_write(path_in(real, "root/sub/meanwhile"), string_literal("x")));
            platform_test_set_watch_start_delay(0);
            report_collect(watch_id, DEADLINE_SECONDS, true, &report);
            CHECK(report.whole_count == 1 && report.other_count == 0);
            // The system may tell a stream of a change made just before the stream existed.
            report_collect(watch_id, 1.2, false, &report);
        }
        report = {};
        CHECK(test_file_write(path_in(real, "root/sub/file"), string_literal("x")));
        report_collect(watch_id, DEADLINE_SECONDS, true, &report);
        CHECK(report.whole_count == 1 && report.other_count == 0);
        hooks_reset();
        platform_destroy();
        CHECK(starts_wait());
    }
    CHECK(descriptors_wait(descriptor_baseline));
    test_directory_remove(base);
    arena_rewind(&arena, arena_mark);
}

// Random rounds of watching, removing, changing files, holding and ending the delay, and
// destroying the platform. The model knows which ids are in use and, for every watch that asks the
// system, in which of its directories something changed after its call that no event taken after
// the change has covered: whoever reads a directory when its event arrives has then seen the change.

constexpr uint32_t ROUND_ROOT_COUNT = 4;
constexpr uint32_t ROUND_DIRECTORY_COUNT = 4;
constexpr uint32_t ROUND_WATCH_LIMIT = 6;
static const char *ROUND_DIRECTORY_NAMES[ROUND_DIRECTORY_COUNT] = {"", "a", "b", "a/c"};

struct RoundWatch {
    bool is_used;
    bool is_silent;
    uint32_t root_index;
    bool is_owed[ROUND_DIRECTORY_COUNT];
};

struct RoundModel {
    RoundWatch watches[ROUND_WATCH_LIMIT];
    String roots[ROUND_ROOT_COUNT];
    uint64_t random_state;
    bool is_delay_held;
    uint64_t failure_count;
    uint64_t watch_count;
    uint64_t change_count;
    uint64_t event_count;
};

static RoundModel round_model;

static void round_fail(const char *what, uint32_t watch_id) {
    round_model.failure_count += 1;
    if (round_model.failure_count <= 8) printf("  rounds: %s (watch %u)\n", what, watch_id);
}

static uint32_t round_random(uint32_t bound) {
    return (uint32_t)(random_next(&round_model.random_state) % bound);
}

static void round_take_events(double timeout_seconds) {
    RoundModel *model = &round_model;
    uint32_t event_count = platform_wait_events(events, EVENT_CAPACITY, timeout_seconds);
    for (uint32_t index = 0; index < event_count; index += 1) {
        const PlatformEvent *event = &events[index];
        if (event->kind != PlatformEventKind::DirectoryChange) continue;
        model->event_count += 1;
        if (event->watch_id >= ROUND_WATCH_LIMIT || !model->watches[event->watch_id].is_used) {
            round_fail("an event of a watch that does not exist", event->watch_id);
            continue;
        }
        RoundWatch *watch = &model->watches[event->watch_id];
        if (watch->is_silent) {
            round_fail("an event of a silent watch", event->watch_id);
            continue;
        }
        for (uint32_t directory = 0; directory < ROUND_DIRECTORY_COUNT; directory += 1) {
            String name = string_from_c_string(ROUND_DIRECTORY_NAMES[directory]);
            bool is_below = event->text.size == 0 || path_is_inside(event->text, name);
            bool is_covered = string_equals(event->text, name) || (event->is_subtree_changed && is_below);
            if (is_covered) watch->is_owed[directory] = false;
        }
    }
}

static bool round_is_anything_owed() {
    for (uint32_t watch_id = 0; watch_id < ROUND_WATCH_LIMIT; watch_id += 1) {
        const RoundWatch *watch = &round_model.watches[watch_id];
        for (uint32_t directory = 0; directory < ROUND_DIRECTORY_COUNT; directory += 1) {
            if (watch->is_used && watch->is_owed[directory]) return true;
        }
    }
    return false;
}

// Every start is answered, and then every change since a watch's call must get its event.
static void rounds_settle() {
    RoundModel *model = &round_model;
    platform_test_set_watch_start_delay(0);
    model->is_delay_held = false;
    if (!starts_wait()) round_fail("starts that are never answered", INVALID_INDEX);
    uint64_t start = time_now_nanoseconds();
    double deadline_seconds = model->failure_count == 0 ? DEADLINE_SECONDS : 2.0;
    while (round_is_anything_owed() && seconds_since(start) < deadline_seconds) round_take_events(0.01);
    for (uint32_t watch_id = 0; watch_id < ROUND_WATCH_LIMIT; watch_id += 1) {
        RoundWatch *watch = &model->watches[watch_id];
        for (uint32_t directory = 0; directory < ROUND_DIRECTORY_COUNT; directory += 1) {
            if (watch->is_used && watch->is_owed[directory]) round_fail("a change that no event followed", watch_id);
            watch->is_owed[directory] = false;
        }
    }
}

static void round_run() {
    RoundModel *model = &round_model;
    uint32_t choice = round_random(100);
    uint32_t used_count = 0;
    uint32_t free_id = INVALID_INDEX;
    for (uint32_t watch_id = ROUND_WATCH_LIMIT; watch_id > 0; watch_id -= 1) {
        if (model->watches[watch_id - 1].is_used) {
            used_count += 1;
        } else {
            free_id = watch_id - 1;
        }
    }
    if (choice < 15) {
        if (free_id == INVALID_INDEX) return;
        RoundWatch *watch = &model->watches[free_id];
        *watch = {};
        watch->is_used = true;
        watch->is_silent = round_random(4) == 0;
        watch->root_index = round_random(ROUND_ROOT_COUNT);
        platform_test_silence_watches(watch->is_silent);
        uint32_t watch_id = platform_watch_directory(model->roots[watch->root_index]);
        platform_test_silence_watches(false);
        if (watch_id != free_id) round_fail("an id that is not the lowest free one", watch_id);
        if (platform_test_is_watch_late(free_id) != (model->is_delay_held && !watch->is_silent) &&
            (model->is_delay_held || watch->is_silent))
            round_fail("a watch that is late, or not, against the delay", free_id);
        model->watch_count += 1;
    } else if (choice < 22) {
        if (used_count == 0) return;
        uint32_t watch_id = round_random(ROUND_WATCH_LIMIT);
        while (!model->watches[watch_id].is_used) watch_id = (watch_id + 1) % ROUND_WATCH_LIMIT;
        platform_unwatch_directory(watch_id);
        model->watches[watch_id] = {};
    } else if (choice < 62) {
        uint32_t root_index = round_random(ROUND_ROOT_COUNT);
        uint32_t directory = round_random(ROUND_DIRECTORY_COUNT);
        // A file that did not exist, every time. With the system alone, a rewrite of a file right
        // after a rewrite of the same file was sometimes not reported within 3 s to a stream that
        // was started in between; whether the system would have reported it later is not known.
        char name[24];
        snprintf(name, sizeof(name), "f%llu", (unsigned long long)model->change_count);
        uint64_t arena_mark = arena.used_size;
        String path = path_in(path_in(model->roots[root_index], ROUND_DIRECTORY_NAMES[directory]), name);
        CHECK(test_file_write(path, string_literal("written")));
        arena_rewind(&arena, arena_mark);
        for (uint32_t watch_id = 0; watch_id < ROUND_WATCH_LIMIT; watch_id += 1) {
            RoundWatch *watch = &model->watches[watch_id];
            if (watch->is_used && !watch->is_silent && watch->root_index == root_index) watch->is_owed[directory] = true;
        }
        model->change_count += 1;
    } else if (choice < 70) {
        model->is_delay_held = !model->is_delay_held;
        platform_test_set_watch_start_delay(model->is_delay_held ? DELAY_HELD : 0);
    } else if (choice < 72) {
        platform_destroy();
        for (uint32_t watch_id = 0; watch_id < ROUND_WATCH_LIMIT; watch_id += 1) model->watches[watch_id] = {};
        platform_begin();
    } else {
        round_take_events(0.0);
    }
    // Time for the system's own reports, which it groups over a quarter of a second.
    sleep_nanoseconds(round_random(5) * MILLISECOND);
}

static uint64_t memory_footprint() {
    struct rusage_info_v4 usage = {};
    if (proc_pid_rusage(getpid(), RUSAGE_INFO_V4, (rusage_info_t *)&usage) != 0) return 0;
    return usage.ri_phys_footprint;
}

static void test_rounds() {
    constexpr uint32_t SEED_COUNT = 2;
    constexpr uint32_t ROUND_COUNT = 1000;
    constexpr uint32_t SETTLE_ROUND_COUNT = 250;
    uint64_t arena_mark = arena.used_size;
    RoundModel *model = &round_model;
    *model = {};
    for (uint32_t index = 0; index < ROUND_ROOT_COUNT; index += 1) {
        model->roots[index] = test_directory_create(&arena);
        CHECK(mkdir((const char *)path_in(model->roots[index], "a").data, 0755) == 0);
        CHECK(mkdir((const char *)path_in(model->roots[index], "b").data, 0755) == 0);
        CHECK(mkdir((const char *)path_in(model->roots[index], "a/c").data, 0755) == 0);
    }
    uint64_t start = time_now_nanoseconds();
    uint64_t footprint_before = 0;
    for (uint32_t seed = 0; seed < SEED_COUNT; seed += 1) {
        model->random_state = 0x57a27 + seed;
        platform_begin();
        for (uint32_t round = 0; round < ROUND_COUNT; round += 1) {
            round_run();
            if ((round + 1) % SETTLE_ROUND_COUNT == 0) rounds_settle();
        }
        hooks_reset();
        platform_destroy();
        for (uint32_t watch_id = 0; watch_id < ROUND_WATCH_LIMIT; watch_id += 1) model->watches[watch_id] = {};
        CHECK(starts_wait());
        CHECK(descriptors_wait(descriptor_baseline));
        // The first seed has made the process as large as it gets.
        if (seed == 0) footprint_before = memory_footprint();
    }
    uint64_t footprint_after = memory_footprint();
    CHECK(model->failure_count == 0);
    CHECK(model->watch_count > 100 && model->change_count > 300 && model->event_count > 0);
    printf(
        "measure: %u random rounds: %llu watches, %llu changes on disk, %llu events, %.1f s; the footprint of the process "
        "was %.1f MB after the first %u rounds and %.1f MB after all\n",
        SEED_COUNT * ROUND_COUNT, (unsigned long long)model->watch_count, (unsigned long long)model->change_count,
        (unsigned long long)model->event_count, seconds_since(start), (double)footprint_before / 1048576.0, ROUND_COUNT,
        (double)footprint_after / 1048576.0);
    CHECK(footprint_after < footprint_before + (4ull << 20));
    for (uint32_t index = 0; index < ROUND_ROOT_COUNT; index += 1) test_directory_remove(model->roots[index]);
    arena_rewind(&arena, arena_mark);
}

// PLATFORM_WATCH_LIMIT counts the watches that exist, whatever their starts do: one with its start
// in progress, some behind it, the others silent, and after ids were given back and taken again.
static void test_limit() {
    // The first ids ask the system; the rest are silent, so that the test does not wait for
    // PLATFORM_WATCH_LIMIT answers of a busy system.
    constexpr uint32_t ASKING_COUNT = 8;
    constexpr uint32_t REMOVED_COUNT = 4;
    // The start in progress, one that has not begun, and two silent ones, the last id among them.
    constexpr uint32_t REMOVED_IDS[REMOVED_COUNT] = {0, 3, 40, PLATFORM_WATCH_LIMIT - 1};
    // Whether the watch that takes the id again asks the system.
    constexpr bool IS_ASKING_AGAIN[REMOVED_COUNT] = {true, false, true, true};
    uint64_t arena_mark = arena.used_size;
    String root = test_directory_create(&arena);
    platform_begin();
    platform_test_set_watch_start_delay(DELAY_HELD);
    static bool is_asking[PLATFORM_WATCH_LIMIT];
    bool are_ids_lowest = true;
    for (uint32_t index = 0; index < PLATFORM_WATCH_LIMIT; index += 1) {
        is_asking[index] = index < ASKING_COUNT;
        platform_test_silence_watches(!is_asking[index]);
        are_ids_lowest = are_ids_lowest && platform_watch_directory(root) == index;
        are_ids_lowest = are_ids_lowest && platform_test_is_watch_late(index) == is_asking[index];
        if (index == 0) CHECK(start_in_progress_wait());
    }
    platform_test_silence_watches(false);
    CHECK(are_ids_lowest);
    CHECK(platform_watch_directory(root) == INVALID_INDEX);
    CHECK(platform_test_unfinished_watch_start_count() == ASKING_COUNT);
    for (uint32_t index = 0; index < REMOVED_COUNT; index += 1) platform_unwatch_directory(REMOVED_IDS[index]);
    for (uint32_t index = 0; index < REMOVED_COUNT; index += 1) {
        is_asking[REMOVED_IDS[index]] = IS_ASKING_AGAIN[index];
        platform_test_silence_watches(!IS_ASKING_AGAIN[index]);
        CHECK(platform_watch_directory(root) == REMOVED_IDS[index]);
        platform_test_silence_watches(false);
    }
    CHECK(platform_watch_directory(root) == INVALID_INDEX && platform_watch_directory(root) == INVALID_INDEX);
    // The starts of the two removed watches that asked are still on their way; three were added.
    CHECK(platform_test_unfinished_watch_start_count() == ASKING_COUNT + 3);
    CHECK(platform_test_asked_watch_start_count() == 0);
    // The system may report what happened up to a second before it is asked: the directory was made.
    sleep_nanoseconds(1200 * MILLISECOND);
    platform_test_set_watch_start_delay(0);
    CHECK(starts_wait());
    // Asked for: the first watch, whose start was in progress when it was removed, the six that
    // stayed behind it, and the three that took ids again. The one that was removed before its
    // start began never was.
    CHECK(platform_test_asked_watch_start_count() == 1 + (ASKING_COUNT - 2) + 3);
    uint32_t asking_count = 0;
    for (uint32_t watch_id = 0; watch_id < PLATFORM_WATCH_LIMIT; watch_id += 1) asking_count += is_asking[watch_id] ? 1 : 0;
    CHECK(asking_count == ASKING_COUNT - 2 + 3);

    static WatchReport reports[PLATFORM_WATCH_LIMIT];
    memset(reports, 0, sizeof(reports));
    uint32_t reported_count = 0;
    uint64_t start = time_now_nanoseconds();
    uint64_t all_reported_nanoseconds = 0;
    while (seconds_since(start) < DEADLINE_SECONDS) {
        if (reported_count >= asking_count && all_reported_nanoseconds == 0)
            all_reported_nanoseconds = time_now_nanoseconds();
        if (all_reported_nanoseconds != 0 && seconds_since(all_reported_nanoseconds) > 0.3) break;
        uint32_t event_count = platform_wait_events(events, EVENT_CAPACITY, 0.005);
        for (uint32_t index = 0; index < event_count; index += 1) {
            const PlatformEvent *event = &events[index];
            if (event->kind != PlatformEventKind::DirectoryChange) continue;
            CHECK(event->watch_id < PLATFORM_WATCH_LIMIT);
            if (event->watch_id >= PLATFORM_WATCH_LIMIT) continue;
            WatchReport *report = &reports[event->watch_id];
            bool is_whole = event->text.size == 0 && event->is_subtree_changed;
            if (report->whole_count + report->other_count == 0) reported_count += 1;
            report->whole_count += is_whole ? 1 : 0;
            report->other_count += is_whole ? 0 : 1;
        }
    }
    bool is_each_told_once = true;
    for (uint32_t watch_id = 0; watch_id < PLATFORM_WATCH_LIMIT; watch_id += 1) {
        uint32_t expected_count = is_asking[watch_id] ? 1 : 0;
        is_each_told_once =
            is_each_told_once && reports[watch_id].whole_count == expected_count && reports[watch_id].other_count == 0;
    }
    CHECK(is_each_told_once);

    // The watches that asked hold descriptors, and report what changes from now on.
    CHECK(descriptor_count() >= descriptor_baseline + asking_count * 4);
    CHECK(test_file_write(path_in(root, "file"), string_literal("written")));
    memset(reports, 0, sizeof(reports));
    reported_count = 0;
    bool is_silent_told = false;
    start = time_now_nanoseconds();
    while (reported_count < asking_count && seconds_since(start) < DEADLINE_SECONDS) {
        uint32_t event_count = platform_wait_events(events, EVENT_CAPACITY, 0.005);
        for (uint32_t index = 0; index < event_count; index += 1) {
            const PlatformEvent *event = &events[index];
            if (event->kind != PlatformEventKind::DirectoryChange || event->watch_id >= PLATFORM_WATCH_LIMIT) continue;
            is_silent_told = is_silent_told || !is_asking[event->watch_id];
            if (reports[event->watch_id].other_count == 0) reported_count += 1;
            reports[event->watch_id].other_count += 1;
        }
    }
    CHECK(reported_count == asking_count && !is_silent_told);

    platform_test_silence_watches(true);
    for (uint32_t watch_id = 0; watch_id < PLATFORM_WATCH_LIMIT; watch_id += 2) platform_unwatch_directory(watch_id);
    bool are_ids_lowest_again = true;
    for (uint32_t watch_id = 0; watch_id < PLATFORM_WATCH_LIMIT; watch_id += 2) {
        are_ids_lowest_again = are_ids_lowest_again && platform_watch_directory(root) == watch_id;
    }
    CHECK(are_ids_lowest_again && platform_watch_directory(root) == INVALID_INDEX);
    hooks_reset();
    platform_destroy();
    CHECK(starts_wait());
    CHECK(descriptors_wait(descriptor_baseline));
    test_directory_remove(root);
    arena_rewind(&arena, arena_mark);
}

// A watch that the system refuses, in time or late: it stays, says that it is refused, reports
// nothing and asks again until it is started, and then reports its whole directory once; removed
// in between, it never asks again and whoever has its id next hears nothing.
static void test_refusals() {
    uint64_t arena_mark = arena.used_size;
    String root = test_directory_create(&arena);
    String other_root = test_directory_create(&arena);
    sleep_nanoseconds(1200 * MILLISECOND);
    platform_begin();

    platform_test_set_watch_start_wait(UINT64_MAX);
    platform_test_refuse_watch_starts(3, 20 * MILLISECOND);
    CHECK(platform_watch_directory(root) == 0 && platform_watch_is_refused(0) && platform_test_is_watch_late(0));
    CHECK(platform_test_unfinished_watch_start_count() == 1 && platform_test_asked_watch_start_count() == 0);
    WatchReport report = {};
    report_collect(0, DEADLINE_SECONDS, true, &report);
    CHECK(starts_wait() && !platform_watch_is_refused(0));
    report_collect(0, 0.3, false, &report);
    CHECK(report.whole_count == 1 && report.other_count == 0);
    CHECK(platform_test_asked_watch_start_count() == 1);
    platform_unwatch_directory(0);
    CHECK(platform_watch_directory(root) == 0 && !platform_test_is_watch_late(0) && !platform_watch_is_refused(0));
    CHECK(platform_test_asked_watch_start_count() == 2);
    report = {};
    report_collect(0, 0.3, false, &report);
    CHECK(report.whole_count == 0 && report.other_count == 0);
    platform_unwatch_directory(0);

    platform_test_set_watch_start_wait(PLATFORM_WATCH_START_WAIT_NANOSECONDS);
    platform_test_set_watch_start_delay(DELAY_HELD);
    CHECK(platform_watch_directory(root) == 0 && platform_test_is_watch_late(0));
    platform_test_refuse_watch_starts(UINT32_MAX, MILLISECOND);
    platform_test_set_watch_start_delay(0);
    report_collect(0, 0.1, false, &report);
    CHECK(report.whole_count == 0 && report.other_count == 0);
    CHECK(platform_test_unfinished_watch_start_count() == 1 && platform_test_asked_watch_start_count() == 2);
    CHECK(platform_watch_is_refused(0));
    platform_test_refuse_watch_starts(0, MILLISECOND);
    report_collect(0, DEADLINE_SECONDS, true, &report);
    CHECK(starts_wait() && !platform_watch_is_refused(0));
    report_collect(0, 0.3, false, &report);
    CHECK(report.whole_count == 1 && report.other_count == 0);
    CHECK(platform_test_asked_watch_start_count() == 3);
    CHECK(test_file_write(path_in(root, "file"), string_literal("written")));
    report = {};
    report_collect(0, DEADLINE_SECONDS, true, &report);
    CHECK(report.whole_count + report.other_count > 0);
    platform_unwatch_directory(0);

    // Removed while it waits to ask again, and its id taken by a watch that is answered in time.
    platform_test_set_watch_start_delay(DELAY_HELD);
    CHECK(platform_watch_directory(root) == 0 && start_in_progress_wait());
    platform_test_refuse_watch_starts(UINT32_MAX, 200 * MILLISECOND);
    platform_test_set_watch_start_delay(0);
    uint64_t start = time_now_nanoseconds();
    while (platform_test_is_watch_start_in_progress() && seconds_since(start) < DEADLINE_SECONDS)
        sleep_nanoseconds(MILLISECOND / 20);
    CHECK(!platform_test_is_watch_start_in_progress() && platform_test_unfinished_watch_start_count() == 1);
    platform_unwatch_directory(0);
    platform_test_refuse_watch_starts(0, MILLISECOND);
    platform_test_set_watch_start_wait(UINT64_MAX);
    CHECK(platform_watch_directory(other_root) == 0 && !platform_test_is_watch_late(0) && !platform_watch_is_refused(0));
    CHECK(platform_test_asked_watch_start_count() == 4);
    CHECK(starts_wait());
    CHECK(platform_test_asked_watch_start_count() == 4);
    report = {};
    report_collect(0, 0.3, false, &report);
    CHECK(report.whole_count == 0 && report.other_count == 0);

    hooks_reset();
    platform_destroy();
    CHECK(starts_wait());
    CHECK(descriptors_wait(descriptor_baseline));
    test_directory_remove(root);
    test_directory_remove(other_root);
    arena_rewind(&arena, arena_mark);
}

// A report that is on its way when its watch is removed never reaches the watch that gets the id
// next. The watches of one directory report on one thread, one after the other, and the delay of
// the tests keeps each report waiting there: when the first has arrived, the others are held.
static void test_report_of_removed_watch() {
    constexpr uint32_t ROUND_COUNT = 2;
    constexpr uint32_t WATCH_COUNT = 6;
    constexpr uint64_t REPORT_DELAY = 150 * MILLISECOND;
    uint64_t arena_mark = arena.used_size;
    String root = test_directory_create(&arena);
    String other_root = test_directory_create(&arena);
    platform_begin();
    platform_test_set_watch_start_wait(UINT64_MAX);
    for (uint32_t round = 0; round < ROUND_COUNT; round += 1) {
        platform_test_set_watch_report_delay(0);
        for (uint32_t watch_id = 0; watch_id < WATCH_COUNT; watch_id += 1) CHECK(platform_watch_directory(root) == watch_id);
        platform_test_set_watch_report_delay(REPORT_DELAY);
        char name[16];
        snprintf(name, sizeof(name), "file%u", round);
        CHECK(test_file_write(path_in(root, name), string_literal("x")));
        uint32_t first_id = INVALID_INDEX;
        uint64_t start = time_now_nanoseconds();
        while (first_id == INVALID_INDEX && seconds_since(start) < DEADLINE_SECONDS) {
            uint32_t event_count = platform_wait_events(events, EVENT_CAPACITY, 0.005);
            for (uint32_t index = 0; index < event_count && first_id == INVALID_INDEX; index += 1) {
                if (events[index].kind == PlatformEventKind::DirectoryChange) first_id = events[index].watch_id;
            }
        }
        CHECK(first_id < WATCH_COUNT);
        platform_test_silence_watches(true);
        for (uint32_t watch_id = 0; watch_id < WATCH_COUNT; watch_id += 1) {
            if (watch_id == first_id) continue;
            platform_unwatch_directory(watch_id);
            CHECK(platform_watch_directory(other_root) == watch_id);
        }
        platform_test_silence_watches(false);
        uint32_t stale_count = 0;
        start = time_now_nanoseconds();
        while (seconds_since(start) < (double)(WATCH_COUNT * REPORT_DELAY) / 1.0e9 + 0.3) {
            uint32_t event_count = platform_wait_events(events, EVENT_CAPACITY, 0.005);
            for (uint32_t index = 0; index < event_count; index += 1) {
                if (events[index].kind == PlatformEventKind::DirectoryChange && events[index].watch_id != first_id)
                    stale_count += 1;
            }
        }
        CHECK(stale_count == 0);
        platform_test_set_watch_report_delay(0);
        for (uint32_t watch_id = 0; watch_id < WATCH_COUNT; watch_id += 1) platform_unwatch_directory(watch_id);
    }
    hooks_reset();
    platform_destroy();
    CHECK(starts_wait());
    CHECK(descriptors_wait(descriptor_baseline));
    test_directory_remove(root);
    test_directory_remove(other_root);
    arena_rewind(&arena, arena_mark);
}

// The changes of a removed watch that were not delivered are gone without a trace: with nothing
// else pending, platform_wait_events waits for its timeout again.
static void test_removal_drops_pending_changes() {
    uint64_t arena_mark = arena.used_size;
    String root = test_directory_create(&arena);
    platform_begin();
    platform_test_silence_watches(true);
    for (uint32_t round = 0; round < 3; round += 1) {
        CHECK(platform_watch_directory(root) == 0 && platform_watch_directory(root) == 1);
        platform_test_add_watch_change(0, string_literal("a"), false);
        platform_test_add_watch_change(0, string_literal("b"), true);
        platform_test_add_watch_change(1, string_literal("c"), false);
        if (round == 1) CHECK(platform_wait_events(events, 1, 0.0) == 1 && events[0].watch_id == 0);
        platform_unwatch_directory(0);
        platform_unwatch_directory(1);
        uint64_t start = time_now_nanoseconds();
        CHECK(platform_wait_events(events, EVENT_CAPACITY, 0.1) == 0);
        CHECK(seconds_since(start) >= 0.09);
    }
    CHECK(platform_watch_directory(root) == 0);
    platform_test_add_watch_change(0, string_literal("d"), false);
    CHECK(platform_wait_events(events, EVENT_CAPACITY, 0.0) == 1 && string_equals(events[0].text, string_literal("d")));
    hooks_reset();
    platform_destroy();
    test_directory_remove(root);
    arena_rewind(&arena, arena_mark);
}

static uint64_t thread_processor_nanoseconds() {
    return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
}

struct CallCost {
    const char *name;
    uint64_t elapsed_nanoseconds;
    uint64_t processor_nanoseconds;
    uint64_t shortest_elapsed_nanoseconds;
    uint64_t start_nanoseconds;
    uint64_t processor_start_nanoseconds;
};

static void call_begin(CallCost *cost) {
    cost->start_nanoseconds = time_now_nanoseconds();
    cost->processor_start_nanoseconds = thread_processor_nanoseconds();
}

static void call_end(CallCost *cost) {
    cost->processor_nanoseconds =
        maximum(cost->processor_nanoseconds, thread_processor_nanoseconds() - cost->processor_start_nanoseconds);
    cost->elapsed_nanoseconds = maximum(cost->elapsed_nanoseconds, time_now_nanoseconds() - cost->start_nanoseconds);
    cost->shortest_elapsed_nanoseconds =
        minimum(cost->shortest_elapsed_nanoseconds, time_now_nanoseconds() - cost->start_nanoseconds);
}

// A system that takes 30 seconds for every answer: no call of the main loop thread waits for it,
// whatever the state of the starts, and the whole test is over long before one answer is due.
static void test_calls_never_wait() {
    constexpr uint64_t START_DELAY = 30ull * 1000000000ull;
    constexpr uint32_t ROUND_COUNT = 50;
    uint64_t arena_mark = arena.used_size;
    String root = test_directory_create(&arena);
    CallCost watch_first = {"platform_watch_directory with no start in progress", 0, 0, UINT64_MAX, 0, 0};
    CallCost watch_behind = {"platform_watch_directory behind a start in progress", 0, 0, UINT64_MAX, 0, 0};
    CallCost unwatch_queued = {"platform_unwatch_directory of a start that has not begun", 0, 0, UINT64_MAX, 0, 0};
    CallCost unwatch_in_progress = {"platform_unwatch_directory of the start in progress", 0, 0, UINT64_MAX, 0, 0};
    CallCost wait_events = {"platform_wait_events without a timeout", 0, 0, UINT64_MAX, 0, 0};
    CallCost destroy = {"platform_destroy with starts queued and one in progress", 0, 0, UINT64_MAX, 0, 0};
    uint64_t start = time_now_nanoseconds();
    platform_test_set_watch_start_delay(START_DELAY);
    for (uint32_t round = 0; round < ROUND_COUNT; round += 1) {
        platform_begin();
        // Only the first round finds no start in progress: the earlier ones are still waiting.
        CallCost *first_cost = round == 0 ? &watch_first : &watch_behind;
        call_begin(first_cost);
        uint32_t first_id = platform_watch_directory(root);
        call_end(first_cost);
        CHECK(first_id == 0 && platform_test_is_watch_late(first_id));
        if (round == 0) CHECK(start_in_progress_wait());
        uint32_t watch_ids[4];
        for (uint32_t index = 0; index < 4; index += 1) {
            call_begin(&watch_behind);
            watch_ids[index] = platform_watch_directory(root);
            call_end(&watch_behind);
            CHECK(watch_ids[index] == index + 1);
        }
        call_begin(&unwatch_queued);
        platform_unwatch_directory(watch_ids[1]);
        call_end(&unwatch_queued);
        if (round == 0) {
            call_begin(&unwatch_in_progress);
            platform_unwatch_directory(first_id);
            call_end(&unwatch_in_progress);
        }
        call_begin(&wait_events);
        CHECK(platform_wait_events(events, EVENT_CAPACITY, 0.0) == 0);
        call_end(&wait_events);
        call_begin(&destroy);
        platform_destroy();
        call_end(&destroy);
    }
    double seconds = seconds_since(start);
    CHECK(platform_test_asked_watch_start_count() == 0 && platform_test_is_watch_start_in_progress());
    const CallCost *costs[] = {&watch_first, &watch_behind, &unwatch_queued, &unwatch_in_progress, &wait_events, &destroy};
    for (const CallCost *cost : costs) {
        printf("measure: with a start delay of 30 s, the longest %s: %.3f ms (%.3f ms of processor time)\n", cost->name,
               (double)cost->elapsed_nanoseconds / 1.0e6, (double)cost->processor_nanoseconds / 1.0e6);
        // The processor time is judged: the elapsed time of a call depends on what else the machine does.
        uint64_t processor_limit = cost == &destroy ? 100 * MILLISECOND : 5 * MILLISECOND;
        CHECK(cost->processor_nanoseconds < processor_limit);
        CHECK(cost->elapsed_nanoseconds < START_DELAY / 10);
    }
    // Behind a start in progress the call does not wait at all: not even for its own short wait,
    // which the shortest of the calls shows whatever else the machine does.
    CHECK(watch_behind.shortest_elapsed_nanoseconds < PLATFORM_WATCH_START_WAIT_NANOSECONDS / 2);
    printf("measure: %u platforms with 5 watches each, created and destroyed under that delay, took %.2f s\n", ROUND_COUNT,
           seconds);
    CHECK(seconds < 15.0);
    hooks_reset();
    CHECK(starts_wait());
    CHECK(descriptors_wait(descriptor_baseline));
    test_directory_remove(root);
    arena_rewind(&arena, arena_mark);
}

// The process ends while starts are queued, one is in progress, the system is being asked, or
// reports arrive: at once and without a fault. Each way is a child process of its own.

enum struct QuitWay : uint8_t {
    StartsHeld,             // one start in progress in the delay, two that have not begun
    StartsHeldDestroyed,    // the same, after platform_destroy
    SystemAsked,            // eight watches whose starts the system is answering
    SystemAskedDestroyed,
    StartsRefused,          // a refused watch asks again every millisecond
    ReportsArriving,        // a report is being worked on, more are on their way
    Count,
};

static int32_t quit_child_run(uint32_t way_index, bool should_call_exit) {
    QuitWay way = (QuitWay)way_index;
    String root = test_directory_create(&arena);
    platform_begin();
    bool is_held = way == QuitWay::StartsHeld || way == QuitWay::StartsHeldDestroyed;
    if (is_held) platform_test_set_watch_start_delay(DELAY_HELD);
    if (way == QuitWay::StartsRefused) platform_test_refuse_watch_starts(1000000, MILLISECOND);
    if (way == QuitWay::ReportsArriving) {
        platform_test_set_watch_start_wait(UINT64_MAX);
        platform_test_set_watch_report_delay(200 * MILLISECOND);
    }
    uint32_t watch_count = is_held ? 3 : 8;
    for (uint32_t index = 0; index < watch_count; index += 1) platform_watch_directory(root);
    if (is_held && !start_in_progress_wait()) return 3;
    if (way == QuitWay::ReportsArriving) {
        test_file_write(path_in(root, "file"), string_literal("x"));
        // The reports are grouped over a quarter of a second, and then each waits 200 ms.
        sleep_nanoseconds(350 * MILLISECOND);
    }
    if (way == QuitWay::StartsRefused) sleep_nanoseconds(5 * MILLISECOND);
    if (way == QuitWay::StartsHeldDestroyed || way == QuitWay::SystemAskedDestroyed) platform_destroy();
    test_directory_remove(root);
    printf("%llu\n", (unsigned long long)time_now_nanoseconds());
    fflush(stdout);
    if (should_call_exit) exit(0);
    return 0;
}

static void test_quit(const char *executable_path) {
    // Six ways each round; CX_QUIT_ROUND_COUNT asks for more rounds than a run of the whole suite has time for.
    uint32_t round_count = 6;
    const char *round_text = getenv("CX_QUIT_ROUND_COUNT");
    if (round_text != nullptr && atoi(round_text) > 0) round_count = (uint32_t)atoi(round_text);
    uint64_t start = time_now_nanoseconds();
    uint64_t longest_quit_nanoseconds = 0;
    uint32_t failed_count = 0;
    for (uint32_t round = 0; round < round_count; round += 1) {
        for (uint32_t way_index = 0; way_index < (uint32_t)QuitWay::Count; way_index += 1) {
            char command[PATH_MAX + 64];
            snprintf(command, sizeof(command), "'%s' --quit-child %u %u", executable_path, way_index, round % 2);
            FILE *child = popen(command, "r");
            unsigned long long quit_start = 0;
            bool has_stamp = child != nullptr && fscanf(child, "%llu", &quit_start) == 1;
            int32_t status = child != nullptr ? pclose(child) : -1;
            uint64_t now = time_now_nanoseconds();
            bool is_clean = has_stamp && status == 0;
            if (!is_clean) {
                failed_count += 1;
                if (failed_count <= 8) printf("  quit: way %u in round %u ended with status %d\n", way_index, round, status);
                continue;
            }
            longest_quit_nanoseconds = maximum(longest_quit_nanoseconds, now - quit_start);
        }
    }
    CHECK(failed_count == 0);
    printf(
        "measure: %u processes quit with starts queued, in progress, refused or reports arriving: the longest took %.1f ms "
        "to end, all took %.1f s\n",
        round_count * (uint32_t)QuitWay::Count, (double)longest_quit_nanoseconds / 1.0e6, seconds_since(start));
    CHECK(longest_quit_nanoseconds < 2000 * MILLISECOND || !test_is_time_judged());
}

static uint64_t part_start_nanoseconds;

static void part_end(const char *name) {
    printf("  %-32s %5.1f s\n", name, seconds_since(part_start_nanoseconds));
    part_start_nanoseconds = time_now_nanoseconds();
}

int main(int argument_count, char **arguments) {
    arena = arena_create(64ull << 20);
    events = arena_allocate_array<PlatformEvent>(&arena, EVENT_CAPACITY);
    if (argument_count == 4 && strcmp(arguments[1], "--quit-child") == 0)
        return quit_child_run((uint32_t)atoi(arguments[2]), atoi(arguments[3]) != 0);

    // What the system frameworks keep open from the first platform on is open before the count.
    platform_begin();
    platform_destroy();
    descriptor_baseline = descriptor_count();
    uint64_t stable_start = time_now_nanoseconds();
    while (seconds_since(stable_start) < 0.2) {
        sleep_nanoseconds(MILLISECOND);
        if (descriptor_count() == descriptor_baseline) continue;
        descriptor_baseline = descriptor_count();
        stable_start = time_now_nanoseconds();
    }

    part_start_nanoseconds = time_now_nanoseconds();
    test_orders();
    part_end("orders");
    test_wait_of_new_platform();
    part_end("wait of a new platform");
    test_root_changed_during_start();
    part_end("root changed during start");
    test_root_behind_symbolic_link();
    part_end("root behind symbolic link");
    test_rounds();
    part_end("rounds");
    test_limit();
    part_end("limit");
    test_refusals();
    part_end("refusals");
    test_report_of_removed_watch();
    part_end("report of removed watch");
    test_removal_drops_pending_changes();
    part_end("removal drops pending changes");
    test_calls_never_wait();
    part_end("calls never wait");
    test_quit(arguments[0]);
    part_end("quit");
    arena_destroy(&arena);
    return test_finish("platform_watch_start_model");
}
