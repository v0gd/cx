#include <Carbon/Carbon.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <limits.h>
#include <mach/mach.h>
#include <pthread.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "base/string.h"
#include "platform/platform.h"
#include "platform/platform_test.h"
#include "platform_test_helpers.h"
#include "test.h"

// The event queue, waking, the clipboard, directory watches and key naming, all in headless mode.
// With CX_TEST_WINDOW set the run is test_window instead and nothing else: real windows, the first
// of them on the screen for three seconds, fed the events the system would deliver. It takes the
// keyboard of whoever works on the machine, so it is kept as short as it can be.

constexpr uint32_t EVENT_CAPACITY = 2 * PLATFORM_EVENT_LIMIT;
constexpr uint32_t FRAME_WIDTH = 320;
constexpr uint32_t FRAME_HEIGHT = 200;
// How long a test waits for something that must happen before it calls it missing.
// A limit for a call that must return without waiting: only a call that hangs reaches it.
constexpr double PROMPT_SECONDS_LIMIT = 60.0;

static Arena arena;
static PlatformEvent *events;

// The directory of each watch that watch_begin made, by watch id; empty for any other id.
static String watch_paths[PLATFORM_WATCH_LIMIT];
// Whether that path is the one the system reports changes by: it has no symbolic link in it.
static bool watch_path_is_resolved[PLATFORM_WATCH_LIMIT];

static void platform_begin() {
    for (String &watch_path : watch_paths) watch_path = {};
    PlatformOptions options = {};
    options.is_headless = true;
    options.headless_width = FRAME_WIDTH;
    options.headless_height = FRAME_HEIGHT;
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

static uint64_t median(uint64_t *values, uint32_t count) {
    for (uint32_t index = 1; index < count; index += 1) {
        uint64_t value = values[index];
        uint32_t target = index;
        for (; target > 0 && values[target - 1] > value; target -= 1) values[target] = values[target - 1];
        values[target] = value;
    }
    return values[count / 2];
}

static PlatformEvent key_press(Key key) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::KeyPress;
    event.key = key;
    return event;
}

static PlatformEvent text_input(String text) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::TextInput;
    event.text = text;
    return event;
}

static PlatformEvent pointer_move(float x, float y) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::PointerMove;
    event.x = x;
    event.y = y;
    return event;
}

static PlatformEvent scroll(ScrollPhase phase, float delta_x, float delta_y, bool is_delta_in_rows) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::Scroll;
    event.scroll_phase = phase;
    event.delta_x = delta_x;
    event.delta_y = delta_y;
    event.is_delta_in_rows = is_delta_in_rows;
    return event;
}

static PlatformEvent window_resize(uint32_t width, uint32_t height) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::WindowResize;
    event.width = width;
    event.height = height;
    event.scale_factor = 2.0f;
    return event;
}

static PlatformEvent window_focus(bool is_focused) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::WindowFocus;
    event.is_focused = is_focused;
    return event;
}

static bool push(PlatformEvent event) {
    return platform_test_push_event(&event);
}

static void test_first_events() {
    PlatformOptions options = {};
    options.is_headless = true;
    options.headless_width = 640;
    options.headless_height = 480;
    options.headless_scale_factor = 1.5f;
    CHECK(platform_wait_events(events, EVENT_CAPACITY, 0.0) == 0);
    CHECK(platform_create(&options));
    WindowState state = platform_window_state();
    CHECK(state.width == 640 && state.height == 480 && state.scale_factor == 1.5f);
    CHECK(platform_wait_events(events, EVENT_CAPACITY, 0.0) == 1);
    CHECK(events[0].kind == PlatformEventKind::WindowResize);
    CHECK(events[0].width == 640 && events[0].height == 480 && events[0].scale_factor == 1.5f);
    CHECK(platform_wait_events(events, EVENT_CAPACITY, 0.0) == 0);

    // What a window would be asked for does nothing without one.
    Arena path_arena = arena_create(1 << 16);
    String path = {};
    uint64_t start = time_now_nanoseconds();
    CHECK(!platform_choose_open_path(&path_arena, &path));
    CHECK(!platform_choose_save_path(string_literal("/tmp"), string_literal("name.txt"), &path_arena, &path));
    CHECK(seconds_since(start) < PROMPT_SECONDS_LIMIT);
    arena_destroy(&path_arena);
    Rectangle rectangles[2] = {{0, 0, 100, 20}, {200, 0, 50, 20}};
    platform_set_window_drag_rectangles(rectangles, 2);
    platform_set_window_drag_rectangles(nullptr, 0);
    platform_set_window_title(string_literal("title"));
    platform_set_window_is_dark(true);
    platform_set_pointer_shape(PointerShape::Hand);
    platform_set_text_input_rectangle({1, 2, 3, 4});
    platform_end_text_composition();
    platform_answer_quit_request(false);
    platform_stop_system_loop();
    platform_run_system_loop();
    CHECK(platform_wait_events(events, EVENT_CAPACITY, 0.0) == 0);
    test_platform_destroy();
    CHECK(platform_wait_events(events, EVENT_CAPACITY, 0.0) == 0);
    platform_wake();
}

struct WakeCaller {
    uint64_t delay_nanoseconds;
    uint32_t call_count;
    std::atomic<uint64_t> call_nanoseconds;
};

static void *wake_caller_run(void *argument) {
    WakeCaller *caller = (WakeCaller *)argument;
    sleep_nanoseconds(caller->delay_nanoseconds);
    caller->call_nanoseconds.store(time_now_nanoseconds());
    for (uint32_t index = 0; index < caller->call_count; index += 1) platform_wake();
    return nullptr;
}

static void test_timeouts() {
    platform_begin();
    uint64_t start = time_now_nanoseconds();
    CHECK(platform_wait_events(events, EVENT_CAPACITY, 0.0) == 0);
    CHECK(seconds_since(start) < PROMPT_SECONDS_LIMIT);
    start = time_now_nanoseconds();
    CHECK(platform_wait_events(events, EVENT_CAPACITY, __builtin_nan("")) == 0);
    CHECK(seconds_since(start) < PROMPT_SECONDS_LIMIT);

    start = time_now_nanoseconds();
    CHECK(platform_wait_events(events, EVENT_CAPACITY, 0.05) == 0);
    double waited_seconds = seconds_since(start);
    CHECK(waited_seconds >= 0.05 && waited_seconds < PROMPT_SECONDS_LIMIT);

    // An event that is already there ends a wait at once, whatever the timeout: the timeout is
    // ten times what a call may take that returns at once.
    CHECK(push(key_press(Key::A)));
    start = time_now_nanoseconds();
    CHECK(platform_wait_events(events, EVENT_CAPACITY, 10.0 * PROMPT_SECONDS_LIMIT) == 1 &&
          events[0].kind == PlatformEventKind::KeyPress);
    CHECK(seconds_since(start) < PROMPT_SECONDS_LIMIT);

    // A wait that ended by its timeout would bring no event, so the Wake itself shows that the
    // call ended the wait; the clock only shows that it did not end before the call.
    double timeouts[] = {-1.0, -1.0e30, 1.0e30, 10.0 * PROMPT_SECONDS_LIMIT};
    for (double timeout : timeouts) {
        WakeCaller caller = {};
        caller.delay_nanoseconds = 50000000;
        caller.call_count = 1;
        pthread_t thread;
        start = time_now_nanoseconds();
        CHECK(pthread_create(&thread, nullptr, wake_caller_run, &caller) == 0);
        uint32_t event_count = platform_wait_events(events, EVENT_CAPACITY, timeout);
        waited_seconds = seconds_since(start);
        CHECK(event_count == 1 && events[0].kind == PlatformEventKind::Wake);
        CHECK(waited_seconds >= 0.05 && waited_seconds < PROMPT_SECONDS_LIMIT);
        pthread_join(thread, nullptr);
    }
    test_platform_destroy();
}

struct WakeRounds {
    std::atomic<uint32_t> requested_round;
    std::atomic<bool> should_stop;
};

static void *wake_rounds_run(void *argument) {
    WakeRounds *rounds = (WakeRounds *)argument;
    uint32_t round = 0;
    while (!rounds->should_stop.load()) {
        if (rounds->requested_round.load() == round) {
            sched_yield();
            continue;
        }
        round += 1;
        platform_wake();
    }
    return nullptr;
}

static void *wake_storm_run(void *) {
    for (uint32_t index = 0; index < 20000; index += 1) platform_wake();
    return nullptr;
}

static void test_wake() {
    platform_begin();
    // Any number of calls before the wait give one Wake.
    for (uint32_t index = 0; index < 1000; index += 1) platform_wake();
    CHECK(platform_wait_events(events, EVENT_CAPACITY, -1.0) == 1 && events[0].kind == PlatformEventKind::Wake);
    CHECK(platform_wait_events(events, EVENT_CAPACITY, 0.0) == 0);

    // A Wake comes behind the events that are queued, and waits when there is no room for it.
    CHECK(push(key_press(Key::A)));
    platform_wake();
    CHECK(push(key_press(Key::B)));
    CHECK(platform_wait_events(events, 2, 0.0) == 2);
    CHECK(events[0].key == Key::A && events[1].key == Key::B);
    CHECK(platform_wait_events(events, 0, 0.0) == 0);
    CHECK(platform_wait_events(events, EVENT_CAPACITY, 0.0) == 1 && events[0].kind == PlatformEventKind::Wake);

    // One call, made by another thread before, while or after the wait begins, is never lost. A
    // lost one would show as a wait that ends without an event.
    WakeRounds rounds = {};
    pthread_t thread;
    CHECK(pthread_create(&thread, nullptr, wake_rounds_run, &rounds) == 0);
    constexpr uint32_t ROUND_COUNT = 3000;
    uint32_t wake_count = 0;
    for (uint32_t round = 1; round <= ROUND_COUNT; round += 1) {
        rounds.requested_round.store(round);
        if (round % 3 == 0) sched_yield();
        uint32_t event_count = platform_wait_events(events, EVENT_CAPACITY, TEST_PATIENCE_SECONDS);
        if (event_count == 1 && events[0].kind == PlatformEventKind::Wake) wake_count += 1;
    }
    rounds.should_stop.store(true);
    pthread_join(thread, nullptr);
    CHECK(wake_count == ROUND_COUNT);
    CHECK(platform_wait_events(events, EVENT_CAPACITY, 0.0) == 0);

    // Many threads call at once while the loop keeps waiting: every wait that returns brings
    // exactly one Wake, and a call after the last wait is still delivered.
    constexpr uint32_t THREAD_COUNT = 4;
    pthread_t threads[THREAD_COUNT];
    for (pthread_t &storm_thread : threads) CHECK(pthread_create(&storm_thread, nullptr, wake_storm_run, nullptr) == 0);
    bool is_always_one_wake = true;
    for (uint32_t round = 0; round < 200; round += 1) {
        uint32_t event_count = platform_wait_events(events, EVENT_CAPACITY, 0.001);
        is_always_one_wake =
            is_always_one_wake && (event_count == 0 || (event_count == 1 && events[0].kind == PlatformEventKind::Wake));
    }
    for (pthread_t &storm_thread : threads) pthread_join(storm_thread, nullptr);
    CHECK(is_always_one_wake);
    CHECK(platform_wait_events(events, EVENT_CAPACITY, 0.0) <= 1);
    platform_wake();
    CHECK(platform_wait_events(events, EVENT_CAPACITY, TEST_PATIENCE_SECONDS) == 1 &&
          events[0].kind == PlatformEventKind::Wake);

    // The time from the call on one thread to the return of the wait on another.
    constexpr uint32_t SAMPLE_COUNT = 200;
    uint64_t latencies[SAMPLE_COUNT];
    for (uint64_t &latency : latencies) {
        WakeCaller caller = {};
        caller.delay_nanoseconds = 2000000;
        caller.call_count = 1;
        CHECK(pthread_create(&thread, nullptr, wake_caller_run, &caller) == 0);
        uint32_t event_count = platform_wait_events(events, EVENT_CAPACITY, TEST_PATIENCE_SECONDS);
        uint64_t return_nanoseconds = time_now_nanoseconds();
        pthread_join(thread, nullptr);
        CHECK(event_count == 1);
        latency = return_nanoseconds - caller.call_nanoseconds.load();
    }
    uint64_t latency = median(latencies, SAMPLE_COUNT);
    printf("measure: platform_wake on one thread to platform_wait_events returning on another: median %.1f us, "
           "longest %.1f us (%u samples)\n",
           (double)latency / 1.0e3, (double)latencies[SAMPLE_COUNT - 1] / 1.0e3, SAMPLE_COUNT);
    CHECK(latency < 50000000);
    test_platform_destroy();
}

static void test_event_capacity() {
    platform_begin();
    String texts[] = {string_literal("first"),
                      string_literal(""),
                      string_literal("third \xE2\x82\xAC"),
                      string_literal("4"),
                      string_literal("the fifth text"),
                      string_literal("six"),
                      string_literal("7777777"),
                      string_literal("eight"),
                      string_literal("nine"),
                      string_literal("ten")};
    for (uint32_t index = 0; index < 10; index += 1) {
        PlatformEvent event = text_input(texts[index]);
        event.watch_id = index;
        CHECK(push(event));
    }
    CHECK(platform_wait_events(events, 0, 0.0) == 0);
    uint32_t next_index = 0;
    uint32_t expected_counts[] = {3, 3, 3, 1, 0};
    for (uint32_t expected_count : expected_counts) {
        uint32_t event_count = platform_wait_events(events, 3, 0.0);
        CHECK(event_count == expected_count);
        for (uint32_t index = 0; index < event_count; index += 1) {
            CHECK(events[index].kind == PlatformEventKind::TextInput && events[index].watch_id == next_index);
            CHECK(string_equals(events[index].text, texts[next_index]));
            next_index += 1;
        }
    }
    CHECK(next_index == 10);
    test_platform_destroy();
}

static void queue_fill(uint32_t count) {
    bool is_queued = true;
    for (uint32_t index = 0; index < count; index += 1) {
        PlatformEvent event = key_press(Key::K);
        event.watch_id = index;
        is_queued = is_queued && push(event);
    }
    CHECK(is_queued);
}

static void test_queue_rules() {
    platform_begin();
    PlatformEvent none = {};
    CHECK(!push(none));

    // A PointerMove that follows a PointerMove replaces it.
    CHECK(push(pointer_move(1, 1)));
    CHECK(push(pointer_move(2, 2)));
    PlatformEvent press = {};
    press.kind = PlatformEventKind::PointerPress;
    CHECK(push(press));
    CHECK(push(pointer_move(3, 3)));
    CHECK(push(pointer_move(4, 4)));
    CHECK(platform_wait_events(events, EVENT_CAPACITY, 0.0) == 3);
    CHECK(events[0].kind == PlatformEventKind::PointerMove && events[0].x == 2 && events[0].y == 2);
    CHECK(events[1].kind == PlatformEventKind::PointerPress);
    CHECK(events[2].kind == PlatformEventKind::PointerMove && events[2].x == 4 && events[2].y == 4);

    // A full queue drops what it cannot merge.
    queue_fill(PLATFORM_EVENT_LIMIT);
    CHECK(!push(key_press(Key::A)));
    CHECK(!push(text_input(string_literal("dropped"))));
    CHECK(!push(scroll(ScrollPhase::Continue, 1, 1, false)));
    CHECK(!push(pointer_move(5, 5)));
    uint32_t event_count = platform_wait_events(events, EVENT_CAPACITY, 0.0);
    CHECK(event_count == PLATFORM_EVENT_LIMIT);
    bool is_in_order = true;
    for (uint32_t index = 0; index < event_count; index += 1) {
        is_in_order = is_in_order && events[index].kind == PlatformEventKind::KeyPress && events[index].watch_id == index;
    }
    CHECK(is_in_order);
    CHECK(platform_wait_events(events, EVENT_CAPACITY, 0.0) == 0);

    // In a full queue a Scroll is added to the last queued Scroll of the same phase and unit.
    CHECK(push(scroll(ScrollPhase::Continue, 1, 2, false)));
    CHECK(push(scroll(ScrollPhase::Begin, 10, 20, false)));
    CHECK(push(scroll(ScrollPhase::Continue, 100, 200, false)));
    CHECK(push(scroll(ScrollPhase::Single, 1, 1, true)));
    queue_fill(PLATFORM_EVENT_LIMIT - 4);
    CHECK(push(scroll(ScrollPhase::Continue, 1000, 2000, false)));
    CHECK(push(scroll(ScrollPhase::Continue, -0.5f, 0.25f, false)));
    CHECK(push(scroll(ScrollPhase::Begin, 1, 1, false)));
    CHECK(push(scroll(ScrollPhase::Single, 2, 3, true)));
    CHECK(!push(scroll(ScrollPhase::Single, 2, 3, false)));
    CHECK(!push(scroll(ScrollPhase::Continue, 2, 3, true)));
    CHECK(!push(scroll(ScrollPhase::End, 2, 3, false)));
    CHECK(!push(scroll(ScrollPhase::Momentum, 2, 3, false)));
    CHECK(platform_wait_events(events, EVENT_CAPACITY, 0.0) == PLATFORM_EVENT_LIMIT);
    CHECK(events[0].scroll_phase == ScrollPhase::Continue && events[0].delta_x == 1 && events[0].delta_y == 2);
    CHECK(events[1].scroll_phase == ScrollPhase::Begin && events[1].delta_x == 11 && events[1].delta_y == 21);
    CHECK(events[2].scroll_phase == ScrollPhase::Continue && events[2].delta_x == 1099.5f && events[2].delta_y == 2200.25f);
    CHECK(events[3].scroll_phase == ScrollPhase::Single && events[3].delta_x == 3 && events[3].delta_y == 4 &&
          events[3].is_delta_in_rows);
    CHECK(events[4].kind == PlatformEventKind::KeyPress &&
          events[PLATFORM_EVENT_LIMIT - 1].kind == PlatformEventKind::KeyPress);

    // In a full queue WindowResize and WindowFocus replace the queued one of their kind, where it
    // stands.
    CHECK(push(window_resize(100, 100)));
    CHECK(push(window_focus(true)));
    queue_fill(PLATFORM_EVENT_LIMIT - 2);
    CHECK(push(window_resize(200, 200)));
    CHECK(push(window_resize(300, 300)));
    CHECK(push(window_focus(false)));
    CHECK(platform_wait_events(events, EVENT_CAPACITY, 0.0) == PLATFORM_EVENT_LIMIT);
    CHECK(events[0].kind == PlatformEventKind::WindowResize && events[0].width == 300 && events[0].height == 300);
    CHECK(events[1].kind == PlatformEventKind::WindowFocus && !events[1].is_focused);

    // With none of their kind in a full queue they wait for room instead of being lost, and so
    // does a QuitRequest; the later one of a kind wins.
    PlatformEvent quit = {};
    quit.kind = PlatformEventKind::QuitRequest;
    queue_fill(PLATFORM_EVENT_LIMIT);
    CHECK(push(window_resize(400, 400)));
    CHECK(push(window_focus(true)));
    CHECK(push(quit));
    CHECK(push(window_resize(500, 500)));
    CHECK(push(quit));
    CHECK(platform_wait_events(events, 100, 0.0) == 100);
    CHECK(events[99].kind == PlatformEventKind::KeyPress && events[99].watch_id == 99);
    CHECK(platform_wait_events(events, EVENT_CAPACITY, 0.0) == PLATFORM_EVENT_LIMIT - 100 + 3);
    CHECK(events[PLATFORM_EVENT_LIMIT - 101].kind == PlatformEventKind::KeyPress);
    CHECK(events[PLATFORM_EVENT_LIMIT - 100].kind == PlatformEventKind::WindowResize &&
          events[PLATFORM_EVENT_LIMIT - 100].width == 500);
    CHECK(events[PLATFORM_EVENT_LIMIT - 99].kind == PlatformEventKind::WindowFocus &&
          events[PLATFORM_EVENT_LIMIT - 99].is_focused);
    CHECK(events[PLATFORM_EVENT_LIMIT - 98].kind == PlatformEventKind::QuitRequest);
    CHECK(platform_wait_events(events, EVENT_CAPACITY, 0.0) == 0);
    queue_fill(PLATFORM_EVENT_LIMIT);
    CHECK(push(window_focus(false)));
    CHECK(platform_wait_events(events, EVENT_CAPACITY, 0.0) == PLATFORM_EVENT_LIMIT + 1);
    CHECK(events[PLATFORM_EVENT_LIMIT].kind == PlatformEventKind::WindowFocus && !events[PLATFORM_EVENT_LIMIT].is_focused);
    CHECK(platform_wait_events(events, EVENT_CAPACITY, 0.0) == 0);

    // The text of the queued events is limited too.
    uint64_t arena_mark = arena.used_size;
    uint64_t text_size = PLATFORM_EVENT_TEXT_SIZE_LIMIT / 4;
    uint8_t *text = arena_allocate(&arena, PLATFORM_EVENT_TEXT_SIZE_LIMIT + 1, 1);
    uint64_t random_state = 7;
    for (uint64_t offset = 0; offset < PLATFORM_EVENT_TEXT_SIZE_LIMIT; offset += 1)
        text[offset] = (uint8_t)random_next(&random_state);
    for (uint32_t index = 0; index < 4; index += 1) CHECK(push(text_input({text + index * 1000, text_size})));
    CHECK(!push(text_input(string_literal("x"))));
    CHECK(push(key_press(Key::A)));
    CHECK(platform_wait_events(events, 1, 0.0) == 1);
    CHECK(events[0].text.size == text_size && memcmp(events[0].text.data, text, text_size) == 0);
    CHECK(push(text_input({text, text_size})));
    CHECK(!push(text_input(string_literal("x"))));
    CHECK(!push(text_input({text, PLATFORM_EVENT_TEXT_SIZE_LIMIT + 1})));
    CHECK(platform_wait_events(events, EVENT_CAPACITY, 0.0) == 5);
    bool is_text_intact = true;
    for (uint32_t index = 0; index < 3; index += 1) {
        is_text_intact = is_text_intact && events[index].text.size == text_size &&
                         memcmp(events[index].text.data, text + (index + 1) * 1000, text_size) == 0;
    }
    CHECK(is_text_intact);
    CHECK(events[3].kind == PlatformEventKind::KeyPress);
    CHECK(events[4].text.size == text_size && memcmp(events[4].text.data, text, text_size) == 0);
    CHECK(push(text_input({text, PLATFORM_EVENT_TEXT_SIZE_LIMIT})));
    CHECK(platform_wait_events(events, EVENT_CAPACITY, 0.0) == 1 && events[0].text.size == PLATFORM_EVENT_TEXT_SIZE_LIMIT);
    arena_rewind(&arena, arena_mark);
    test_platform_destroy();
}

struct ModelEvent {
    PlatformEventKind kind;
    uint32_t sequence;
    uint32_t text_offset;
    uint32_t text_size;
};

// Random pushes and partial deliveries against a queue kept as a plain list.
static void test_queue_random() {
    constexpr uint32_t SOURCE_SIZE = 1u << 20;
    uint64_t seeds[] = {1, 2, 0xC0FFEEull};
    uint64_t arena_mark = arena.used_size;
    ModelEvent *model = arena_allocate_array<ModelEvent>(&arena, PLATFORM_EVENT_LIMIT);
    uint8_t *source = arena_allocate(&arena, SOURCE_SIZE, 1);
    for (uint64_t seed : seeds) {
        platform_begin();
        uint64_t random_state = seed;
        for (uint32_t offset = 0; offset < SOURCE_SIZE; offset += 1) source[offset] = (uint8_t)random_next(&random_state);
        uint32_t model_count = 0;
        uint64_t model_text_size = 0;
        uint32_t sequence = 0;
        bool is_matching = true;
        uint32_t failed_round = 0;
        for (uint32_t round = 0; round < 400 && is_matching; round += 1) {
            uint32_t push_count = (uint32_t)(random_next(&random_state) % (round % 7 == 0 ? 6000 : 300));
            for (uint32_t index = 0; index < push_count; index += 1) {
                ModelEvent pushed = {};
                pushed.sequence = sequence;
                sequence += 1;
                uint64_t choice = random_next(&random_state) % 10;
                pushed.kind = choice < 4 ? PlatformEventKind::KeyPress
                                         : (choice < 7 ? PlatformEventKind::PointerMove : PlatformEventKind::TextInput);
                if (pushed.kind == PlatformEventKind::TextInput) {
                    uint32_t size_limit = random_next(&random_state) % 50 == 0 ? 600000 : 3000;
                    pushed.text_size = (uint32_t)(random_next(&random_state) % size_limit);
                    pushed.text_offset = (uint32_t)(random_next(&random_state) % (SOURCE_SIZE - pushed.text_size));
                }
                PlatformEvent event = {};
                event.kind = pushed.kind;
                event.watch_id = pushed.sequence;
                event.text = {source + pushed.text_offset, pushed.text_size};
                bool is_queued = platform_test_push_event(&event);

                bool is_expected_queued = true;
                if (pushed.kind == PlatformEventKind::PointerMove && model_count > 0 &&
                    model[model_count - 1].kind == PlatformEventKind::PointerMove) {
                    model[model_count - 1] = pushed;
                } else if (model_count == PLATFORM_EVENT_LIMIT ||
                           pushed.text_size > PLATFORM_EVENT_TEXT_SIZE_LIMIT - model_text_size) {
                    is_expected_queued = false;
                } else {
                    model[model_count] = pushed;
                    model_count += 1;
                    model_text_size += pushed.text_size;
                }
                is_matching = is_matching && is_queued == is_expected_queued;
            }
            uint32_t capacity = (uint32_t)(random_next(&random_state) % (round % 5 == 0 ? EVENT_CAPACITY : 500));
            uint32_t event_count = platform_wait_events(events, capacity, 0.0);
            uint32_t expected_count = minimum(capacity, model_count);
            is_matching = is_matching && event_count == expected_count;
            for (uint32_t index = 0; index < event_count && is_matching; index += 1) {
                const ModelEvent *expected = &model[index];
                String expected_text = {source + expected->text_offset, expected->text_size};
                is_matching = events[index].kind == expected->kind && events[index].watch_id == expected->sequence &&
                              string_equals(events[index].text, expected_text);
                model_text_size -= expected->text_size;
            }
            memmove(model, model + expected_count, (model_count - expected_count) * sizeof(ModelEvent));
            model_count -= expected_count;
            failed_round = round;
        }
        CHECK(is_matching);
        if (!is_matching) printf("test_queue_random: seed %llu fails in round %u\n", (unsigned long long)seed, failed_round);
        test_platform_destroy();
    }
    arena_rewind(&arena, arena_mark);
}

// A queue that is fed all the time and never emptied: a few events are taken per call, so that
// what remains queued travels through its storage many times over. The text of the events of one
// call is compared after more events were queued, which is how long it has to stay valid.
static void test_queue_partial_deliveries() {
    constexpr uint32_t SOURCE_SIZE = 1u << 20;
    constexpr uint32_t ROUND_COUNT = 12000;
    constexpr uint32_t DELIVERED_CAPACITY = 3;
    ModelEvent delivered[DELIVERED_CAPACITY];
    uint64_t seeds[] = {21, 0xFEEDull};
    uint64_t arena_mark = arena.used_size;
    ModelEvent *model = arena_allocate_array<ModelEvent>(&arena, PLATFORM_EVENT_LIMIT);
    uint8_t *source = arena_allocate(&arena, SOURCE_SIZE, 1);
    for (uint64_t seed : seeds) {
        platform_begin();
        uint64_t random_state = seed;
        for (uint32_t offset = 0; offset < SOURCE_SIZE; offset += 1) source[offset] = (uint8_t)random_next(&random_state);
        uint32_t model_count = 0;
        uint64_t model_text_size = 0;
        uint64_t delivered_text_size = 0;
        uint32_t delivered_event_count = 0;
        uint32_t sequence = 0;
        uint32_t event_count = 0;
        uint32_t failed_round = INVALID_INDEX;
        for (uint32_t round = 0; round < ROUND_COUNT && failed_round == INVALID_INDEX; round += 1) {
            // Mostly as many events as are taken, with stretches in which the queue fills up.
            uint32_t push_count = (uint32_t)(random_next(&random_state) % ((round / 1000) % 4 == 3 ? 12 : 5));
            for (uint32_t index = 0; index < push_count; index += 1) {
                ModelEvent pushed = {};
                pushed.kind = PlatformEventKind::TextInput;
                pushed.sequence = sequence;
                sequence += 1;
                uint64_t choice = random_next(&random_state) % 100;
                uint32_t size_limit = choice < 25 ? 1 : (choice < 95 ? 100 : 300000);
                pushed.text_size = (uint32_t)(random_next(&random_state) % size_limit);
                pushed.text_offset = (uint32_t)(random_next(&random_state) % (SOURCE_SIZE - pushed.text_size));
                PlatformEvent event = {};
                event.kind = pushed.kind;
                event.watch_id = pushed.sequence;
                event.text = {source + pushed.text_offset, pushed.text_size};
                bool is_queued = platform_test_push_event(&event);
                bool is_expected_queued = model_count < PLATFORM_EVENT_LIMIT &&
                                          pushed.text_size <= PLATFORM_EVENT_TEXT_SIZE_LIMIT - model_text_size;
                if (is_queued != is_expected_queued) failed_round = round;
                if (!is_expected_queued) continue;
                model[model_count] = pushed;
                model_count += 1;
                model_text_size += pushed.text_size;
            }
            // The events of the call before, which the pushes above must not have touched.
            for (uint32_t index = 0; index < event_count; index += 1) {
                const ModelEvent *expected = &delivered[index];
                String expected_text = {source + expected->text_offset, expected->text_size};
                bool is_matching = events[index].kind == expected->kind && events[index].watch_id == expected->sequence &&
                                   string_equals(events[index].text, expected_text);
                if (!is_matching) failed_round = round;
                delivered_text_size += expected->text_size;
            }
            delivered_event_count += event_count;

            uint32_t capacity = (uint32_t)(random_next(&random_state) % (DELIVERED_CAPACITY + 1));
            event_count = platform_wait_events(events, capacity, 0.0);
            if (event_count != minimum(capacity, model_count)) {
                failed_round = round;
                break;
            }
            for (uint32_t index = 0; index < event_count; index += 1) {
                delivered[index] = model[index];
                model_text_size -= model[index].text_size;
            }
            memmove(model, model + event_count, (model_count - event_count) * sizeof(ModelEvent));
            model_count -= event_count;
        }
        CHECK(failed_round == INVALID_INDEX);
        if (failed_round != INVALID_INDEX) {
            printf("test_queue_partial_deliveries: seed %llu fails in round %u\n", (unsigned long long)seed, failed_round);
        }
        // Enough to have moved what remained queued several times, events and text alike.
        CHECK(delivered_event_count > 3 * PLATFORM_EVENT_LIMIT && delivered_text_size > 6 * PLATFORM_EVENT_TEXT_SIZE_LIMIT);
        test_platform_destroy();
    }
    arena_rewind(&arena, arena_mark);
}

static void test_clipboard() {
    Arena text_arena = arena_create(3 * PLATFORM_CLIPBOARD_SIZE_LIMIT);
    String text = {};
    CHECK(platform_write_clipboard_text(string_literal("before create")) == ClipboardResult::Failed);
    CHECK(platform_read_clipboard_text(&text_arena, &text) == ClipboardResult::Failed);
    platform_begin();
    text = string_literal("stale");
    CHECK(platform_read_clipboard_text(&text_arena, &text) == ClipboardResult::Empty);
    CHECK(text.size == 0);

    String samples[] = {
        string_literal("plain text"),
        string_literal("line one\r\nline two\rline three\n\ttab"),
        string_literal("gr\xC3\xBC\xC3\x9F"
                       "e \xF0\x9F\x99\x82 e\xCC\x81"),
        // Bytes that are not UTF-8 come back as they were written.
        string_literal("invalid \xFF\xFE \xC3 \xE2\x82 \xF0\x9F\x99 \xED\xA0\x80 \xC0\xAF end"),
        string_literal("zero \0 inside"),
        string_literal(""),
    };
    for (String sample : samples) {
        CHECK(platform_write_clipboard_text(sample) == ClipboardResult::Ok);
        CHECK(platform_read_clipboard_text(&text_arena, &text) == ClipboardResult::Ok);
        CHECK(string_equals(text, sample));
        CHECK(platform_read_clipboard_text(&text_arena, &text) == ClipboardResult::Ok);
        CHECK(string_equals(text, sample));
    }

    // A text that is too large is refused and leaves the clipboard as it was.
    CHECK(platform_write_clipboard_text(string_literal("kept")) == ClipboardResult::Ok);
    uint8_t *large = arena_allocate(&text_arena, PLATFORM_CLIPBOARD_SIZE_LIMIT + 1, 1);
    for (uint64_t offset = 0; offset < PLATFORM_CLIPBOARD_SIZE_LIMIT + 1; offset += 4096)
        memset(large + offset, (int32_t)(offset >> 12), 1);
    CHECK(platform_write_clipboard_text({large, PLATFORM_CLIPBOARD_SIZE_LIMIT + 1}) == ClipboardResult::TooLarge);
    CHECK(platform_read_clipboard_text(&text_arena, &text) == ClipboardResult::Ok);
    CHECK(string_equals(text, string_literal("kept")));

    // The largest text is taken, and reading needs an arena with room for it.
    Arena small_arena = arena_create(1 << 16);
    CHECK(platform_write_clipboard_text({large, PLATFORM_CLIPBOARD_SIZE_LIMIT}) == ClipboardResult::Ok);
    CHECK(platform_read_clipboard_text(&small_arena, &text) == ClipboardResult::TooLarge);
    CHECK(text.size == 0);
    CHECK(platform_read_clipboard_text(&text_arena, &text) == ClipboardResult::Ok);
    CHECK(text.size == PLATFORM_CLIPBOARD_SIZE_LIMIT && memcmp(text.data, large, text.size) == 0);
    arena_destroy(&small_arena);

    // A new platform starts with an empty clipboard.
    test_platform_destroy();
    platform_begin();
    CHECK(platform_read_clipboard_text(&text_arena, &text) == ClipboardResult::Empty);
    test_platform_destroy();
    arena_destroy(&text_arena);
}

static const char *path_c_string(String directory, const char *name) {
    String path = name[0] == 0 ? string_copy(directory, &arena) : path_join(directory, string_from_c_string(name), &arena);
    return (const char *)path.data;
}

static void file_write(String directory, const char *name, const char *content) {
    CHECK(test_file_write(string_from_c_string(path_c_string(directory, name)), string_from_c_string(content)));
}

struct WatchExpectation {
    uint32_t watch_id;
    const char *directory;
    bool is_subtree_changed;
    bool is_found;
};

static bool watch_event_matches(const PlatformEvent *event, uint32_t watch_id, String directory, bool is_subtree_changed) {
    return event->kind == PlatformEventKind::DirectoryChange && event->watch_id == watch_id &&
           string_equals(event->text, directory) && event->is_subtree_changed == is_subtree_changed;
}

static void watch_event_print(const PlatformEvent *event) {
    printf("    watch %u \"%.*s\"%s\n", event->watch_id, (int32_t)minimum<uint64_t>(event->text.size, 200),
           (const char *)event->text.data, event->is_subtree_changed ? " with is_subtree_changed" : "");
}

// Waits until every expected event has arrived: the directory under exactly that name, with that
// is_subtree_changed. Checks on the way that no call reports a directory twice. When the wait
// fails, the events that arrived from then on are printed.
static bool watch_wait(WatchExpectation *expectations, uint32_t expectation_count) {
    uint64_t start = time_now_nanoseconds();
    for (uint32_t index = 0; index < expectation_count; index += 1) expectations[index].is_found = false;
    for (;;) {
        bool is_complete = true;
        for (uint32_t index = 0; index < expectation_count; index += 1)
            is_complete = is_complete && expectations[index].is_found;
        if (is_complete) return true;
        bool is_late = seconds_since(start) > TEST_PATIENCE_SECONDS;
        if (seconds_since(start) > TEST_PATIENCE_SECONDS + 1.0) return false;
        uint32_t event_count = platform_wait_events(events, EVENT_CAPACITY, 0.1);
        for (uint32_t index = 0; index < event_count; index += 1) {
            const PlatformEvent *event = &events[index];
            if (event->kind != PlatformEventKind::DirectoryChange) continue;
            if (is_late) watch_event_print(event);
            for (uint32_t other_index = 0; other_index < index; other_index += 1) {
                const PlatformEvent *other = &events[other_index];
                bool is_same = other->kind == PlatformEventKind::DirectoryChange && other->watch_id == event->watch_id &&
                               string_equals(other->text, event->text);
                CHECK(!is_same);
            }
            for (uint32_t expectation_index = 0; expectation_index < expectation_count; expectation_index += 1) {
                WatchExpectation *expectation = &expectations[expectation_index];
                String directory = string_from_c_string(expectation->directory);
                if (watch_event_matches(event, expectation->watch_id, directory, expectation->is_subtree_changed))
                    expectation->is_found = true;
            }
        }
        if (!is_late) continue;
        for (uint32_t index = 0; index < expectation_count; index += 1) {
            if (expectations[index].is_found) continue;
            printf("  no DirectoryChange of watch %u for \"%s\"%s; what arrives now is listed\n",
                   expectations[index].watch_id, expectations[index].directory,
                   expectations[index].is_subtree_changed ? " with is_subtree_changed" : "");
        }
    }
}

static bool watch_wait_one(uint32_t watch_id, const char *directory) {
    WatchExpectation expectation = {watch_id, directory, false, false};
    return watch_wait(&expectation, 1);
}

// Waits until the system has answered every watch, so that what a watch reports for a late answer
// is not taken for a change.
static void watch_starts_wait() {
    uint64_t start = time_now_nanoseconds();
    while (platform_test_unfinished_watch_start_count() > 0 && seconds_since(start) < 120.0) sleep_nanoseconds(1000000);
    CHECK(platform_test_unfinished_watch_start_count() == 0);
}

static bool watch_path_is_at_or_below(String ancestor, String path) {
    if (ancestor.size == 0) return true;
    if (path.size < ancestor.size || memcmp(path.data, ancestor.data, ancestor.size) != 0) return false;
    return path.size == ancestor.size || path.data[ancestor.size] == '/';
}

// The changes watch_settle may make in one call, each in a directory of its own.
constexpr uint32_t SETTLE_ROUND_COUNT = 8;
// The reports of a call that failed may still be on their way: the next call uses other directories.
constexpr uint32_t SETTLE_DIRECTORY_COUNT = 2 * SETTLE_ROUND_COUNT;
// The changes watch_settle has made in all its calls.
static uint32_t settle_change_total;

// platform_watch_directory for a watch that watch_settle waits for. The directory gets the
// directories "settle/0", "settle/1" and so on first, in which nothing but watch_settle makes changes.
static uint32_t watch_begin(String path) {
    while (path.size > 1 && path.data[path.size - 1] == '/') path.size -= 1;
    path = string_copy(path, &arena);
    mkdir(path_c_string(path, "settle"), 0755);
    for (uint32_t index = 0; index < SETTLE_DIRECTORY_COUNT; index += 1) {
        char name[32];
        snprintf(name, sizeof(name), "settle/%u", index);
        mkdir(path_c_string(path, name), 0755);
    }
    uint32_t watch_id = platform_watch_directory(path);
    if (watch_id < PLATFORM_WATCH_LIMIT) {
        char resolved[PATH_MAX];
        watch_paths[watch_id] = path;
        watch_path_is_resolved[watch_id] =
            realpath(path_c_string(path, ""), resolved) != nullptr && string_equals(string_from_c_string(resolved), path);
    }
    return watch_id;
}

static void watch_end(uint32_t watch_id) {
    platform_unwatch_directory(watch_id);
    if (watch_id < PLATFORM_WATCH_LIMIT) watch_paths[watch_id] = {};
}

// Lets the changes made so far arrive at every watch of watch_begin, and forgets them. The system
// reports the changes below a watched directory in the order in which they were made, so a watch has
// reported everything once it reports a change that is made now: an entry of one of its
// directories "settle/<number>" comes or goes, which is waited for however long a busy machine
// takes. The next change, in the next of those directories, is made only when the system may have
// lost the first: when a watch reports a change of everything, and after 15 s, 30 s, 60 s and so
// on in which no watch reported the last one. A watch is done when it has reported the last
// directory that was changed for it, so that nothing of this call is on its way afterwards. No
// other report ends the wait: a change of everything below a directory above can stand for
// something older, such as the making of the watched directory, which the system reports to a
// watch that began just after it. A watch on a path with a symbolic link is told of every change
// as a change of everything: for it that report counts, and its directory changes once. A watch
// whose directory is gone is left out.
static void watch_settle() {
    watch_starts_wait();
    // What is here already is older than the change that is waited for.
    while (platform_wait_events(events, EVENT_CAPACITY, 0.0) > 0) {}
    static bool is_awaited[PLATFORM_WATCH_LIMIT][PLATFORM_WATCH_LIMIT];
    // For every watched path, the last round of this call that changed a directory of it.
    static uint32_t last_changed_round[PLATFORM_WATCH_LIMIT];
    uint64_t arena_mark = arena.used_size;
    memset(is_awaited, 0, sizeof(is_awaited));
    memset(last_changed_round, 0, sizeof(last_changed_round));
    uint32_t awaited_count = 0;
    uint32_t round_count = 0;
    uint32_t first_change = settle_change_total;
    bool is_detail_lost = false;
    bool is_any_reported = false;
    char name[32] = "";
    uint64_t start = time_now_nanoseconds();
    uint64_t change_nanoseconds = start;
    double silence_seconds = 15.0;
    for (;;) {
        bool is_silent = !is_any_reported && seconds_since(change_nanoseconds) >= silence_seconds;
        if (round_count < SETTLE_ROUND_COUNT && (round_count == 0 || is_detail_lost || is_silent)) {
            if (is_silent) silence_seconds *= 2.0;
            snprintf(name, sizeof(name), "settle/%u", settle_change_total % SETTLE_DIRECTORY_COUNT);
            for (uint32_t changed_id = 0; changed_id < PLATFORM_WATCH_LIMIT; changed_id += 1) {
                String changed_path = watch_paths[changed_id];
                if (changed_path.size == 0 || (round_count > 0 && !watch_path_is_resolved[changed_id])) continue;
                bool is_first_of_path = true;
                for (uint32_t earlier_id = 0; earlier_id < changed_id; earlier_id += 1) {
                    is_first_of_path = is_first_of_path && !string_equals(watch_paths[earlier_id], changed_path);
                }
                if (!is_first_of_path) continue;
                String entry_path =
                    path_join(path_join(changed_path, string_from_c_string(name), &arena), string_literal("entry"), &arena);
                bool is_changed =
                    rmdir(path_c_string(entry_path, "")) == 0 || mkdir(path_c_string(entry_path, ""), 0755) == 0;
                if (is_changed) last_changed_round[changed_id] = round_count;
                for (uint32_t watch_id = 0; watch_id < PLATFORM_WATCH_LIMIT; watch_id += 1) {
                    is_awaited[watch_id][changed_id] = is_changed && watch_paths[watch_id].size != 0 &&
                                                       watch_path_is_at_or_below(watch_paths[watch_id], changed_path);
                }
            }
            round_count += 1;
            settle_change_total += 1;
            is_detail_lost = false;
            is_any_reported = false;
            change_nanoseconds = time_now_nanoseconds();
        }
        awaited_count = 0;
        for (uint32_t watch_id = 0; watch_id < PLATFORM_WATCH_LIMIT; watch_id += 1) {
            for (uint32_t changed_id = 0; changed_id < PLATFORM_WATCH_LIMIT; changed_id += 1)
                awaited_count += is_awaited[watch_id][changed_id] ? 1 : 0;
        }
        if (awaited_count == 0 || seconds_since(start) >= TEST_PATIENCE_SECONDS) break;
        uint32_t event_count = platform_wait_events(events, EVENT_CAPACITY, 0.1);
        for (uint32_t index = 0; index < event_count; index += 1) {
            const PlatformEvent *event = &events[index];
            if (event->kind != PlatformEventKind::DirectoryChange || event->watch_id >= PLATFORM_WATCH_LIMIT) continue;
            String watch_path = watch_paths[event->watch_id];
            bool is_whole = event->text.size == 0 && event->is_subtree_changed;
            bool is_watch_awaited = false;
            for (uint32_t changed_id = 0; changed_id < PLATFORM_WATCH_LIMIT; changed_id += 1) {
                if (!is_awaited[event->watch_id][changed_id]) continue;
                is_watch_awaited = true;
                bool is_reported = !watch_path_is_resolved[event->watch_id] && is_whole;
                if (watch_path_is_resolved[event->watch_id]) {
                    char last_name[32];
                    snprintf(last_name, sizeof(last_name), "settle/%u",
                             (first_change + last_changed_round[changed_id]) % SETTLE_DIRECTORY_COUNT);
                    String settle_path = path_join(watch_paths[changed_id], string_from_c_string(last_name), &arena);
                    is_reported =
                        string_equals(event->text, string_slice(settle_path, watch_path.size + 1, settle_path.size));
                }
                if (is_reported) is_awaited[event->watch_id][changed_id] = false;
                is_any_reported = is_any_reported || is_reported;
            }
            if (is_whole && is_watch_awaited && watch_path_is_resolved[event->watch_id]) is_detail_lost = true;
        }
    }
    CHECK(awaited_count == 0);
    for (uint32_t watch_id = 0; watch_id < PLATFORM_WATCH_LIMIT && awaited_count > 0; watch_id += 1) {
        for (uint32_t changed_id = 0; changed_id < PLATFORM_WATCH_LIMIT; changed_id += 1) {
            if (!is_awaited[watch_id][changed_id]) continue;
            printf("  watch %u on \"%.*s\" did not report the change in \"%.*s/%s\"\n", watch_id,
                   (int32_t)watch_paths[watch_id].size, (const char *)watch_paths[watch_id].data,
                   (int32_t)watch_paths[changed_id].size, (const char *)watch_paths[changed_id].data, name);
        }
    }
    while (platform_wait_events(events, EVENT_CAPACITY, 0.0) > 0) {}
    arena_rewind(&arena, arena_mark);
}

// Counts the DirectoryChange events of one watch that arrive within `seconds`, or with
// INVALID_INDEX those of every watch.
static uint32_t watch_event_count_or_print(uint32_t watch_id, double seconds, bool should_print) {
    uint32_t change_count = 0;
    uint64_t start = time_now_nanoseconds();
    while (seconds_since(start) < seconds) {
        uint32_t event_count = platform_wait_events(events, EVENT_CAPACITY, 0.1);
        for (uint32_t index = 0; index < event_count; index += 1) {
            if (events[index].kind != PlatformEventKind::DirectoryChange) continue;
            if (watch_id != INVALID_INDEX && events[index].watch_id != watch_id) continue;
            change_count += 1;
            if (should_print) watch_event_print(&events[index]);
        }
    }
    return change_count;
}

static uint32_t watch_event_count(uint32_t watch_id, double seconds) {
    return watch_event_count_or_print(watch_id, seconds, false);
}

// For a stretch in which no DirectoryChange may arrive: those that do are printed.
static uint32_t watch_unexpected_event_count(uint32_t watch_id, double seconds) {
    return watch_event_count_or_print(watch_id, seconds, true);
}

static void test_watch_changes() {
    uint64_t arena_mark = arena.used_size;
    String root = test_directory_create(&arena);
    CHECK(platform_watch_directory(root) == INVALID_INDEX);
    platform_begin();
    CHECK(mkdir(path_c_string(root, "src"), 0755) == 0);
    uint32_t watch_id = watch_begin(root);
    CHECK(watch_id != INVALID_INDEX);
    watch_settle();

    // A file is created, modified, renamed and removed in the watched directory itself.
    uint64_t change_times[4];
    uint64_t start = time_now_nanoseconds();
    file_write(root, "a.txt", "one");
    CHECK(watch_wait_one(watch_id, ""));
    change_times[0] = time_now_nanoseconds() - start;
    start = time_now_nanoseconds();
    file_write(root, "a.txt", "one and two");
    CHECK(watch_wait_one(watch_id, ""));
    change_times[1] = time_now_nanoseconds() - start;
    start = time_now_nanoseconds();
    CHECK(rename(path_c_string(root, "a.txt"), path_c_string(root, "b.txt")) == 0);
    CHECK(watch_wait_one(watch_id, ""));
    change_times[2] = time_now_nanoseconds() - start;
    start = time_now_nanoseconds();
    CHECK(unlink(path_c_string(root, "b.txt")) == 0);
    CHECK(watch_wait_one(watch_id, ""));
    change_times[3] = time_now_nanoseconds() - start;
    printf(
        "measure: from a file change to its DirectoryChange: create %.0f ms, modify %.0f ms, rename %.0f ms, remove %.0f ms\n",
        (double)change_times[0] / 1.0e6, (double)change_times[1] / 1.0e6, (double)change_times[2] / 1.0e6,
        (double)change_times[3] / 1.0e6);

    // Nested directories are reported by their path below the watched one.
    CHECK(mkdir(path_c_string(root, "src/text"), 0755) == 0);
    CHECK(watch_wait_one(watch_id, "src"));
    watch_settle();
    file_write(root, "src/text/utf8.cpp", "x");
    CHECK(watch_wait_one(watch_id, "src/text"));
    watch_settle();
    file_write(root, "src/text/utf8.cpp", "changed");
    CHECK(watch_wait_one(watch_id, "src/text"));
    watch_settle();
    CHECK(rename(path_c_string(root, "src/text/utf8.cpp"), path_c_string(root, "src/moved.cpp")) == 0);
    WatchExpectation both[2] = {{watch_id, "src/text", false, false}, {watch_id, "src", false, false}};
    CHECK(watch_wait(both, 2));
    watch_settle();
    CHECK(unlink(path_c_string(root, "src/moved.cpp")) == 0);
    CHECK(watch_wait_one(watch_id, "src"));
    watch_settle();
    CHECK(rmdir(path_c_string(root, "src/text")) == 0);
    CHECK(watch_wait_one(watch_id, "src"));

    // A second watch on a directory below sees the same change under its own name for it, and a
    // watch that was removed sees nothing.
    CHECK(mkdir(path_c_string(root, "src/deep"), 0755) == 0);
    CHECK(mkdir(path_c_string(root, "other"), 0755) == 0);
    uint32_t nested_watch_id = watch_begin(string_from_c_string(path_c_string(root, "src/")));
    uint32_t removed_watch_id = watch_begin(string_from_c_string(path_c_string(root, "other")));
    CHECK(nested_watch_id != INVALID_INDEX && removed_watch_id != INVALID_INDEX);
    CHECK(nested_watch_id != watch_id && removed_watch_id != watch_id && nested_watch_id != removed_watch_id);
    watch_settle();
    file_write(root, "other/before.txt", "x");
    WatchExpectation before[2] = {{removed_watch_id, "", false, false}, {watch_id, "other", false, false}};
    CHECK(watch_wait(before, 2));
    watch_settle();
    watch_end(removed_watch_id);
    file_write(root, "other/after.txt", "x");
    file_write(root, "src/deep/file.txt", "x");
    WatchExpectation nested[3] = {
        {watch_id, "src/deep", false, false}, {nested_watch_id, "deep", false, false}, {watch_id, "other", false, false}};
    CHECK(watch_wait(nested, 3));
    // The change in "other" has reached the watch above it by now. A busy machine can only make an
    // event later, which this check then misses: it never fails for an event that is not there.
    CHECK(watch_unexpected_event_count(removed_watch_id, 0.7) == 0);
    watch_end(nested_watch_id);
    platform_unwatch_directory(nested_watch_id);
    platform_unwatch_directory(INVALID_INDEX);

    // A burst over more directories than a watch holds: each of them arrives, under its name or
    // within a change of a whole subtree, and no call delivers more than the watch holds.
    watch_settle();
    constexpr uint32_t BURST_COUNT = PLATFORM_WATCH_CHANGE_LIMIT + 50;
    String *burst_names = arena_allocate_array<String>(&arena, BURST_COUNT);
    bool *is_reported = arena_allocate_array<bool>(&arena, BURST_COUNT);
    for (uint32_t index = 0; index < BURST_COUNT; index += 1) {
        char name[64];
        snprintf(name, sizeof(name), "other/directory%u", index);
        burst_names[index] = string_copy(string_from_c_string(name), &arena);
        CHECK(mkdir(path_c_string(root, name), 0755) == 0);
        snprintf(name, sizeof(name), "other/directory%u/file", index);
        file_write(root, name, "x");
    }
    uint32_t reported_count = 0;
    bool is_bounded = true;
    start = time_now_nanoseconds();
    while (reported_count < BURST_COUNT && seconds_since(start) < TEST_PATIENCE_SECONDS) {
        uint32_t event_count = platform_wait_events(events, EVENT_CAPACITY, 0.1);
        uint32_t change_count = 0;
        for (uint32_t index = 0; index < event_count; index += 1) {
            const PlatformEvent *event = &events[index];
            if (event->kind != PlatformEventKind::DirectoryChange || event->watch_id != watch_id) continue;
            change_count += 1;
            for (uint32_t burst_index = 0; burst_index < BURST_COUNT; burst_index += 1) {
                bool is_covered = event->is_subtree_changed &&
                                  (event->text.size == 0 || path_is_inside(event->text, burst_names[burst_index]));
                if (is_reported[burst_index] || (!is_covered && !string_equals(event->text, burst_names[burst_index])))
                    continue;
                is_reported[burst_index] = true;
                reported_count += 1;
            }
        }
        is_bounded = is_bounded && change_count <= PLATFORM_WATCH_CHANGE_LIMIT;
    }
    CHECK(reported_count == BURST_COUNT);
    CHECK(is_bounded);

    // One event per call: every changed directory still arrives, and nothing else does.
    watch_settle();
    file_write(root, "other/directory1/again", "x");
    file_write(root, "other/directory2/again", "x");
    file_write(root, "other/directory3/again", "x");
    uint32_t found_counts[3] = {};
    uint32_t other_count = 0;
    start = time_now_nanoseconds();
    while ((found_counts[0] == 0 || found_counts[1] == 0 || found_counts[2] == 0) &&
           seconds_since(start) < TEST_PATIENCE_SECONDS) {
        if (platform_wait_events(events, 1, 0.1) == 0) continue;
        bool is_expected = false;
        for (uint32_t index = 0; index < 3; index += 1) {
            if (!watch_event_matches(&events[0], watch_id, burst_names[index + 1], false)) continue;
            found_counts[index] += 1;
            is_expected = true;
        }
        if (!is_expected) {
            other_count += 1;
            if (other_count <= 8) watch_event_print(&events[0]);
        }
    }
    CHECK(found_counts[0] > 0 && found_counts[1] > 0 && found_counts[2] > 0 && other_count == 0);

    test_platform_destroy();
    test_directory_remove(root);
    arena_rewind(&arena, arena_mark);
}

static void test_watch_root_changes() {
    uint64_t arena_mark = arena.used_size;
    platform_begin();
    String removed_root = test_directory_create(&arena);
    String other_root = test_directory_create(&arena);
    CHECK(mkdir(path_c_string(other_root, "watched"), 0755) == 0);
    CHECK(mkdir(path_c_string(other_root, "real"), 0755) == 0);
    CHECK(symlink(path_c_string(other_root, "real"), path_c_string(other_root, "link")) == 0);
    uint32_t removed_watch_id = watch_begin(removed_root);
    uint32_t moved_watch_id = watch_begin(string_from_c_string(path_c_string(other_root, "watched")));
    uint32_t link_watch_id = watch_begin(string_from_c_string(path_c_string(other_root, "link")));
    CHECK(removed_watch_id != INVALID_INDEX && moved_watch_id != INVALID_INDEX && link_watch_id != INVALID_INDEX);
    watch_settle();

    // The watched directory itself goes away: everything below it has to be rechecked.
    test_directory_remove(removed_root);
    WatchExpectation removed = {removed_watch_id, "", true, false};
    CHECK(watch_wait(&removed, 1));

    CHECK(rename(path_c_string(other_root, "watched"), path_c_string(other_root, "moved")) == 0);
    WatchExpectation moved = {moved_watch_id, "", true, false};
    CHECK(watch_wait(&moved, 1));

    // A path that was not resolved: the system names what changed by its real path, which cannot
    // be told apart from the watched directory's own, so all of it is rechecked.
    file_write(other_root, "real/file.txt", "x");
    WatchExpectation linked = {link_watch_id, "", true, false};
    CHECK(watch_wait(&linked, 1));

    platform_unwatch_directory(removed_watch_id);
    platform_unwatch_directory(moved_watch_id);
    platform_unwatch_directory(link_watch_id);
    test_platform_destroy();
    test_directory_remove(other_root);
    arena_rewind(&arena, arena_mark);
}

// The changes a watch holds, as the test expects them: a plain list in the order of their arrival.
struct ModelChange {
    String directory;
    bool is_subtree_changed;
};

struct ModelWatch {
    ModelChange changes[PLATFORM_WATCH_CHANGE_LIMIT];
    uint32_t change_count;
    uint32_t full_count;   // how often a change found the list full
};

static bool model_path_is_at_or_below(String ancestor, String path) {
    if (ancestor.size == 0) return true;
    if (path.size < ancestor.size || memcmp(path.data, ancestor.data, ancestor.size) != 0) return false;
    return path.size == ancestor.size || path.data[ancestor.size] == '/';
}

static void model_watch_add(ModelWatch *watch, String directory, bool is_subtree_changed) {
    for (uint32_t index = 0; index < watch->change_count; index += 1) {
        ModelChange *change = &watch->changes[index];
        if (change->is_subtree_changed && model_path_is_at_or_below(change->directory, directory)) return;
        if (string_equals(change->directory, directory)) {
            change->is_subtree_changed = change->is_subtree_changed || is_subtree_changed;
            return;
        }
    }
    bool is_full = watch->change_count == PLATFORM_WATCH_CHANGE_LIMIT;
    if (is_full) watch->full_count += 1;
    if (is_full || (is_subtree_changed && directory.size == 0)) {
        watch->change_count = 0;
        directory = {};
        is_subtree_changed = true;
    }
    watch->changes[watch->change_count] = {directory, is_subtree_changed};
    watch->change_count += 1;
}

static uint32_t watch_drain(uint32_t capacity) {
    return platform_wait_events(events, capacity, 0.0);
}

// What a watch does with the changes it is told of, without the file system: the changes are
// handed over the way the watch's stream hands them over.
static void test_watch_change_rules() {
    uint64_t arena_mark = arena.used_size;
    platform_begin();
    String root = test_directory_create(&arena);
    constexpr uint32_t WATCH_COUNT = 3;
    // Silent watches: every change below comes from the test, and none from the system, which
    // reports the making of the directory to a watch that began just after it, when it likes.
    platform_test_silence_watches(true);
    for (uint32_t index = 0; index < WATCH_COUNT; index += 1) CHECK(platform_watch_directory(root) == index);

    // A directory that changes again before it is delivered is one event; a change of its whole
    // subtree makes that event one of the subtree and takes in what lies below.
    platform_test_add_watch_change(0, string_literal("a"), false);
    platform_test_add_watch_change(0, string_literal("a"), false);
    platform_test_add_watch_change(0, string_literal("b/c"), false);
    platform_test_add_watch_change(0, string_literal("a"), true);
    platform_test_add_watch_change(0, string_literal("a/deep/below"), false);
    platform_test_add_watch_change(0, string_literal("a/deep"), true);
    platform_test_add_watch_change(0, string_literal("ab"), false);
    platform_test_add_watch_change(0, string_literal(""), false);
    platform_test_add_watch_change(1, string_literal("a"), false);
    platform_test_add_watch_change(PLATFORM_WATCH_LIMIT - 1, string_literal("unwatched"), false);
    platform_test_add_watch_change(PLATFORM_WATCH_LIMIT, string_literal("no watch"), false);
    platform_test_add_watch_change(INVALID_INDEX, string_literal("no watch"), false);
    CHECK(watch_drain(EVENT_CAPACITY) == 5);
    CHECK(watch_event_matches(&events[0], 0, string_literal("a"), true));
    CHECK(watch_event_matches(&events[1], 0, string_literal("b/c"), false));
    CHECK(watch_event_matches(&events[2], 0, string_literal("ab"), false));
    CHECK(watch_event_matches(&events[3], 0, string_literal(""), false));
    CHECK(watch_event_matches(&events[4], 1, string_literal("a"), false));
    CHECK(watch_drain(EVENT_CAPACITY) == 0);

    // A change of everything stands for all that the watch held, and for what follows.
    platform_test_add_watch_change(0, string_literal("a"), false);
    platform_test_add_watch_change(0, string_literal("b"), true);
    platform_test_add_watch_change(0, string_literal(""), true);
    platform_test_add_watch_change(0, string_literal("c"), false);
    platform_test_add_watch_change(0, string_literal(""), false);
    CHECK(watch_drain(EVENT_CAPACITY) == 1 && watch_event_matches(&events[0], 0, string_literal(""), true));

    // A call that has room for some: the rest follows, and a directory that was delivered and
    // changes again is reported again.
    platform_test_add_watch_change(0, string_literal("a"), false);
    platform_test_add_watch_change(0, string_literal("b"), false);
    platform_test_add_watch_change(0, string_literal("c"), false);
    platform_test_add_watch_change(1, string_literal("d"), false);
    CHECK(watch_drain(2) == 2);
    CHECK(watch_event_matches(&events[0], 0, string_literal("a"), false) &&
          watch_event_matches(&events[1], 0, string_literal("b"), false));
    platform_test_add_watch_change(0, string_literal("a"), false);
    platform_test_add_watch_change(0, string_literal("c"), false);
    CHECK(watch_drain(EVENT_CAPACITY) == 3);
    CHECK(watch_event_matches(&events[0], 0, string_literal("c"), false) &&
          watch_event_matches(&events[1], 0, string_literal("a"), false));
    CHECK(watch_event_matches(&events[2], 1, string_literal("d"), false));

    // As many directories as a watch holds arrive each; one more collapses them.
    uint8_t name[32];
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        uint32_t directory_count = PLATFORM_WATCH_CHANGE_LIMIT + pass;
        for (uint32_t index = 0; index < directory_count; index += 1) {
            int32_t name_size = snprintf((char *)name, sizeof(name), "directory/%u", index);
            platform_test_add_watch_change(2, {name, (uint64_t)name_size}, false);
        }
        platform_test_add_watch_change(2, string_literal("directory/7"), false);
        uint32_t event_count = watch_drain(EVENT_CAPACITY);
        if (pass == 1) {
            CHECK(event_count == 1 && watch_event_matches(&events[0], 2, string_literal(""), true));
            continue;
        }
        CHECK(event_count == PLATFORM_WATCH_CHANGE_LIMIT);
        bool is_in_order = true;
        for (uint32_t index = 0; index < event_count; index += 1) {
            int32_t name_size = snprintf((char *)name, sizeof(name), "directory/%u", index);
            is_in_order = is_in_order && watch_event_matches(&events[index], 2, {name, (uint64_t)name_size}, false);
        }
        CHECK(is_in_order);
    }
    // Delivered directories make room again: the limit counts what still waits.
    for (uint32_t index = 0; index < PLATFORM_WATCH_CHANGE_LIMIT; index += 1) {
        int32_t name_size = snprintf((char *)name, sizeof(name), "first/%u", index);
        platform_test_add_watch_change(2, {name, (uint64_t)name_size}, false);
    }
    CHECK(watch_drain(100) == 100);
    for (uint32_t index = 0; index < 100; index += 1) {
        int32_t name_size = snprintf((char *)name, sizeof(name), "second/%u", index);
        platform_test_add_watch_change(2, {name, (uint64_t)name_size}, false);
    }
    CHECK(watch_drain(EVENT_CAPACITY) == PLATFORM_WATCH_CHANGE_LIMIT);
    CHECK(watch_event_matches(&events[0], 2, string_literal("first/100"), false));
    CHECK(watch_event_matches(&events[PLATFORM_WATCH_CHANGE_LIMIT - 1], 2, string_literal("second/99"), false));

    // A directory whose path is too long is reported as the nearest ancestor that fits.
    uint64_t long_size = 2 * PLATFORM_WATCH_PATH_SIZE_LIMIT;
    uint8_t *long_path = arena_allocate(&arena, long_size, 1);
    memset(long_path, 'x', long_size);
    platform_test_add_watch_change(0, {long_path, PLATFORM_WATCH_PATH_SIZE_LIMIT}, false);
    CHECK(watch_drain(EVENT_CAPACITY) == 1 &&
          watch_event_matches(&events[0], 0, {long_path, PLATFORM_WATCH_PATH_SIZE_LIMIT}, false));
    memcpy(long_path, "top/next/", 9);
    platform_test_add_watch_change(0, {long_path, PLATFORM_WATCH_PATH_SIZE_LIMIT + 1}, false);
    CHECK(watch_drain(EVENT_CAPACITY) == 1 && watch_event_matches(&events[0], 0, string_literal("top/next"), true));
    long_path[PLATFORM_WATCH_PATH_SIZE_LIMIT] = '/';
    platform_test_add_watch_change(0, {long_path, long_size}, false);
    CHECK(watch_drain(EVENT_CAPACITY) == 1 &&
          watch_event_matches(&events[0], 0, {long_path, PLATFORM_WATCH_PATH_SIZE_LIMIT}, true));
    memset(long_path, 'x', long_size);
    platform_test_add_watch_change(0, string_literal("kept"), false);
    platform_test_add_watch_change(0, {long_path, long_size}, false);
    CHECK(watch_drain(EVENT_CAPACITY) == 1 && watch_event_matches(&events[0], 0, string_literal(""), true));

    // Removing a watch drops what it held.
    platform_test_add_watch_change(1, string_literal("dropped"), false);
    platform_test_add_watch_change(2, string_literal("kept"), false);
    platform_unwatch_directory(1);
    CHECK(watch_drain(EVENT_CAPACITY) == 1 && watch_event_matches(&events[0], 2, string_literal("kept"), false));
    CHECK(platform_watch_directory(root) == 1);

    // Random changes and calls with random room, against the list above.
    constexpr uint32_t NAME_COUNT = 7;
    constexpr uint32_t DIRECTORY_COUNT = 1 + NAME_COUNT + NAME_COUNT * NAME_COUNT + NAME_COUNT * NAME_COUNT * NAME_COUNT;
    const char *const names[NAME_COUNT] = {"a", "ab", "b", "src", "src2", "text", "x"};
    String *directories = arena_allocate_array<String>(&arena, DIRECTORY_COUNT);
    uint32_t directory_count = 0;
    directories[directory_count++] = string_literal("");
    for (uint32_t first = 0; first < NAME_COUNT; first += 1) {
        String first_path = string_copy(string_from_c_string(names[first]), &arena);
        directories[directory_count++] = first_path;
        for (uint32_t second = 0; second < NAME_COUNT; second += 1) {
            String second_path = path_join(first_path, string_from_c_string(names[second]), &arena);
            directories[directory_count++] = second_path;
            for (uint32_t third = 0; third < NAME_COUNT; third += 1) {
                directories[directory_count++] = path_join(second_path, string_from_c_string(names[third]), &arena);
            }
        }
    }
    CHECK(directory_count == DIRECTORY_COUNT);
    ModelWatch *model = arena_allocate_array<ModelWatch>(&arena, WATCH_COUNT);
    uint64_t seeds[] = {11, 12, 0xD1FFull};
    for (uint64_t seed : seeds) {
        uint64_t random_state = seed;
        uint32_t partial_call_count = 0;
        uint32_t failed_round = INVALID_INDEX;
        for (uint32_t round = 0; round < 1500 && failed_round == INVALID_INDEX; round += 1) {
            // Mostly a few changes below a few directories; at times many all over, which fills a watch.
            bool is_wide = (round / 100) % 3 == 2;
            uint32_t add_count = (uint32_t)(random_next(&random_state) % (is_wide ? 160 : 12));
            for (uint32_t index = 0; index < add_count; index += 1) {
                uint32_t watch_id = (uint32_t)(random_next(&random_state) % WATCH_COUNT);
                uint64_t choice = random_next(&random_state) % 100;
                uint32_t directory_index = (uint32_t)(random_next(&random_state) % (is_wide ? DIRECTORY_COUNT : 60));
                String directory = directories[directory_index];
                bool is_subtree_changed = choice < 4;
                String expected_directory = directory;
                if (choice == 99 && directory.size > 0) {
                    // The same directory under a path that is too long: a name of 'x' below it.
                    memcpy(long_path, directory.data, directory.size);
                    long_path[directory.size] = '/';
                    directory = {long_path, long_size};
                    is_subtree_changed = true;
                }
                platform_test_add_watch_change(watch_id, directory, choice == 99 ? false : is_subtree_changed);
                if (choice == 99) memset(long_path, 'x', expected_directory.size + 1);
                model_watch_add(&model[watch_id], expected_directory, is_subtree_changed);
            }
            // Stretches without any room let the first watch fill up too.
            uint32_t capacity_limit = round % 25 == 0 ? EVENT_CAPACITY : ((round / 20) % 5 == 4 ? 1 : 24);
            uint32_t capacity = (uint32_t)(random_next(&random_state) % capacity_limit);
            uint32_t event_count = watch_drain(capacity);
            uint32_t expected_count = 0;
            bool is_matching = true;
            for (uint32_t watch_id = 0; watch_id < WATCH_COUNT; watch_id += 1) {
                ModelWatch *watch = &model[watch_id];
                uint32_t delivered_count = minimum(watch->change_count, capacity - expected_count);
                for (uint32_t index = 0; index < delivered_count && expected_count + index < event_count; index += 1) {
                    const ModelChange *change = &watch->changes[index];
                    is_matching = is_matching && watch_event_matches(&events[expected_count + index], watch_id,
                                                                     change->directory, change->is_subtree_changed);
                }
                if (delivered_count > 0 && delivered_count < watch->change_count) partial_call_count += 1;
                memmove(watch->changes, watch->changes + delivered_count,
                        (watch->change_count - delivered_count) * sizeof(ModelChange));
                watch->change_count -= delivered_count;
                expected_count += delivered_count;
            }
            if (!is_matching || event_count != expected_count) failed_round = round;
        }
        CHECK(failed_round == INVALID_INDEX);
        if (failed_round != INVALID_INDEX)
            printf("test_watch_change_rules: seed %llu fails in round %u\n", (unsigned long long)seed, failed_round);
        // The run is only worth something when it filled the watches and made calls without room.
        CHECK(model[0].full_count > 0 && model[1].full_count > 0 && model[2].full_count > 0 && partial_call_count > 100);
        watch_drain(EVENT_CAPACITY);
        for (uint32_t watch_id = 0; watch_id < WATCH_COUNT; watch_id += 1) model[watch_id] = {};
    }

    CHECK(platform_test_asked_watch_start_count() == 0);
    platform_test_silence_watches(false);
    test_platform_destroy();
    test_directory_remove(root);
    arena_rewind(&arena, arena_mark);
}

static void test_watch_limit() {
    uint64_t arena_mark = arena.used_size;
    platform_begin();
    String root = test_directory_create(&arena);
    file_write(root, "file.txt", "x");
    CHECK(platform_watch_directory({}) == INVALID_INDEX);
    CHECK(platform_watch_directory(string_literal("relative/path")) == INVALID_INDEX);
    CHECK(platform_watch_directory(string_literal("/nonexistent-cx-test-directory/below")) == INVALID_INDEX);
    CHECK(platform_watch_directory(string_from_c_string(path_c_string(root, "file.txt"))) == INVALID_INDEX);
    CHECK(platform_watch_directory(string_from_c_string(path_c_string(root, "missing"))) == INVALID_INDEX);
    String with_zero = path_join(root, string_literal("a\0b"), &arena);
    CHECK(platform_watch_directory(with_zero) == INVALID_INDEX);
    uint8_t *long_path = arena_allocate(&arena, 8192, 1);
    memset(long_path, 'a', 8192);
    long_path[0] = '/';
    CHECK(platform_watch_directory({long_path, 8192}) == INVALID_INDEX);

    bool is_used[PLATFORM_WATCH_LIMIT] = {};
    bool is_valid = true;
    for (uint32_t index = 0; index < PLATFORM_WATCH_LIMIT; index += 1) {
        uint32_t watch_id = watch_begin(root);
        is_valid = is_valid && watch_id < PLATFORM_WATCH_LIMIT && !is_used[watch_id];
        if (watch_id < PLATFORM_WATCH_LIMIT) is_used[watch_id] = true;
    }
    CHECK(is_valid);
    CHECK(platform_watch_directory(root) == INVALID_INDEX);
    platform_unwatch_directory(17);
    CHECK(platform_watch_directory(root) == 17);
    CHECK(platform_watch_directory(root) == INVALID_INDEX);

    // Every one of them reports.
    watch_settle();
    file_write(root, "file.txt", "changed");
    WatchExpectation expectations[PLATFORM_WATCH_LIMIT];
    for (uint32_t index = 0; index < PLATFORM_WATCH_LIMIT; index += 1) expectations[index] = {index, "", false, false};
    CHECK(watch_wait(expectations, PLATFORM_WATCH_LIMIT));

    // Every watch full of the longest paths is more text than one call delivers: all of it
    // arrives over several calls, in order, while a queued event with text keeps its own.
    watch_settle();
    uint8_t *directory = arena_allocate(&arena, PLATFORM_WATCH_PATH_SIZE_LIMIT, 1);
    memset(directory, 'd', PLATFORM_WATCH_PATH_SIZE_LIMIT);
    for (uint32_t watch_id = 0; watch_id < PLATFORM_WATCH_LIMIT; watch_id += 1) {
        for (uint32_t index = 0; index < PLATFORM_WATCH_CHANGE_LIMIT; index += 1) {
            snprintf((char *)directory, 16, "%02u/%03u/dddddddd", watch_id, index);
            directory[15] = 'd';
            platform_test_add_watch_change(watch_id, {directory, PLATFORM_WATCH_PATH_SIZE_LIMIT}, false);
        }
    }
    CHECK(push(text_input(string_literal("typed meanwhile"))));
    uint32_t total_count = PLATFORM_WATCH_LIMIT * PLATFORM_WATCH_CHANGE_LIMIT;
    uint32_t next_index = 0;
    bool is_in_order = true;
    for (uint32_t call_index = 0; call_index < 64 && next_index < total_count; call_index += 1) {
        uint32_t event_count = platform_wait_events(events, EVENT_CAPACITY, 0.0);
        uint32_t first_index = 0;
        if (call_index == 0) {
            CHECK(event_count > 1 && events[0].kind == PlatformEventKind::TextInput &&
                  string_equals(events[0].text, string_literal("typed meanwhile")));
            first_index = 1;
        }
        for (uint32_t index = first_index; index < event_count; index += 1) {
            snprintf((char *)directory, 16, "%02u/%03u/dddddddd", next_index / PLATFORM_WATCH_CHANGE_LIMIT,
                     next_index % PLATFORM_WATCH_CHANGE_LIMIT);
            directory[15] = 'd';
            is_in_order = is_in_order && watch_event_matches(&events[index], next_index / PLATFORM_WATCH_CHANGE_LIMIT,
                                                             {directory, PLATFORM_WATCH_PATH_SIZE_LIMIT}, false);
            next_index += 1;
        }
    }
    CHECK(is_in_order && next_index == total_count);
    CHECK(platform_wait_events(events, EVENT_CAPACITY, 0.0) == 0);

    // platform_destroy ends the watches that are left: a change in their directory reaches the
    // next platform under no watch id, while its own watch elsewhere takes the first id again.
    CHECK(mkdir(path_c_string(root, "quiet"), 0755) == 0);
    test_platform_destroy();
    platform_begin();
    CHECK(watch_begin(string_from_c_string(path_c_string(root, "quiet"))) == 0);
    watch_settle();
    file_write(root, "file.txt", "changed again");
    // Nothing is on its way after watch_settle, so an event here can only come from the change
    // above; a busy machine can make it late and so missed, never make one that is not there.
    CHECK(watch_unexpected_event_count(INVALID_INDEX, 0.7) == 0);
    file_write(root, "quiet/file.txt", "x");
    CHECK(watch_wait_one(0, ""));
    test_platform_destroy();
    test_directory_remove(root);
    arena_rewind(&arena, arena_mark);
}

// Watches are removed while the system is delivering their changes, and their ids go at once to
// watches of a directory in which nothing changes: whatever arrives then was meant for a watch
// that no longer exists.
static void test_watch_reuse() {
    uint64_t arena_mark = arena.used_size;
    platform_begin();
    String busy_root = test_directory_create(&arena);
    String quiet_root = test_directory_create(&arena);
    constexpr uint32_t WATCH_COUNT = 24;
    constexpr uint32_t ROUND_COUNT = 3;
    uint32_t stale_count = 0;
    uint32_t reported_count = 0;
    bool is_id_reused = true;
    // What the system still has to say about the making of the quiet directory is taken first, so
    // that on a busy machine none of it is left for the watches below, where it would count as stale.
    uint32_t settled_watch_id = watch_begin(quiet_root);
    watch_settle();
    watch_end(settled_watch_id);
    for (uint32_t round = 0; round < ROUND_COUNT; round += 1) {
        uint64_t round_mark = arena.used_size;
        uint32_t watch_ids[WATCH_COUNT];
        for (uint32_t index = 0; index < WATCH_COUNT; index += 1) {
            watch_ids[index] = platform_watch_directory(busy_root);
            CHECK(watch_ids[index] != INVALID_INDEX);
        }
        watch_starts_wait();
        // Changes all the while. The system groups them over a quarter of a second, so the removals
        // below begin when the first reports are due, a little later in every round.
        uint64_t start = time_now_nanoseconds();
        uint32_t file_index = 0;
        while (seconds_since(start) < 0.22 + 0.02 * round) {
            file_write(busy_root, file_index % 2 == 0 ? "even" : "odd", "x");
            file_index += 1;
            sleep_nanoseconds(1000000);
        }
        // The new watches are silent: one that the system answers late would report its whole
        // directory, which is what a report of a removed watch looks like under the new one.
        platform_test_silence_watches(true);
        for (uint32_t index = 0; index < WATCH_COUNT; index += 1) {
            file_write(busy_root, "even", "y");
            platform_unwatch_directory(watch_ids[index]);
            uint32_t watch_id = platform_watch_directory(quiet_root);
            is_id_reused = is_id_reused && watch_id == watch_ids[index];
        }
        platform_test_silence_watches(false);
        // What the removed watches had collected went with them, and nothing changes below the new ones.
        uint64_t wait_start = time_now_nanoseconds();
        while (seconds_since(wait_start) < 0.35) {
            uint32_t event_count = platform_wait_events(events, EVENT_CAPACITY, 0.05);
            for (uint32_t index = 0; index < event_count; index += 1) {
                if (events[index].kind != PlatformEventKind::DirectoryChange) continue;
                stale_count += 1;
                if (stale_count <= 8) watch_event_print(&events[index]);
            }
        }
        for (uint32_t index = 0; index < WATCH_COUNT; index += 1) platform_unwatch_directory(watch_ids[index]);
        arena_rewind(&arena, round_mark);
    }
    // The same without the removals shows that the changes above were being reported.
    uint32_t watch_id = platform_watch_directory(busy_root);
    watch_settle();
    uint64_t start = time_now_nanoseconds();
    while (reported_count == 0 && seconds_since(start) < TEST_PATIENCE_SECONDS) {
        file_write(busy_root, "even", "z");
        reported_count += watch_event_count(watch_id, 0.1);
    }
    CHECK(reported_count > 0);
    CHECK(is_id_reused);
    CHECK(stale_count == 0);
    test_platform_destroy();
    test_directory_remove(busy_root);
    test_directory_remove(quiet_root);
    arena_rewind(&arena, arena_mark);
}

// Virtual key codes of the system (kVK_... in HIToolbox/Events.h).
constexpr uint16_t KEY_CODE_A = 0x00;
constexpr uint16_t KEY_CODE_S = 0x01;
constexpr uint16_t KEY_CODE_Z = 0x06;
constexpr uint16_t KEY_CODE_Q = 0x0C;
constexpr uint16_t KEY_CODE_Y = 0x10;
constexpr uint16_t KEY_CODE_1 = 0x12;
constexpr uint16_t KEY_CODE_EQUAL = 0x18;
constexpr uint16_t KEY_CODE_7 = 0x1A;
constexpr uint16_t KEY_CODE_MINUS = 0x1B;
constexpr uint16_t KEY_CODE_0 = 0x1D;
constexpr uint16_t KEY_CODE_RIGHT_BRACKET = 0x1E;
constexpr uint16_t KEY_CODE_LEFT_BRACKET = 0x21;
constexpr uint16_t KEY_CODE_RETURN = 0x24;
constexpr uint16_t KEY_CODE_QUOTE = 0x27;
constexpr uint16_t KEY_CODE_SEMICOLON = 0x29;
constexpr uint16_t KEY_CODE_BACKSLASH = 0x2A;
constexpr uint16_t KEY_CODE_COMMA = 0x2B;
constexpr uint16_t KEY_CODE_SLASH = 0x2C;
constexpr uint16_t KEY_CODE_PERIOD = 0x2F;
constexpr uint16_t KEY_CODE_TAB = 0x30;
constexpr uint16_t KEY_CODE_SPACE = 0x31;
constexpr uint16_t KEY_CODE_GRAVE = 0x32;
constexpr uint16_t KEY_CODE_BACKSPACE = 0x33;
constexpr uint16_t KEY_CODE_ESCAPE = 0x35;
constexpr uint16_t KEY_CODE_KEYPAD_PLUS = 0x45;
constexpr uint16_t KEY_CODE_KEYPAD_ENTER = 0x4C;
constexpr uint16_t KEY_CODE_KEYPAD_0 = 0x52;
constexpr uint16_t KEY_CODE_KEYPAD_5 = 0x57;
constexpr uint16_t KEY_CODE_KEYPAD_9 = 0x5C;
constexpr uint16_t KEY_CODE_KEYPAD_MINUS = 0x4E;
constexpr uint16_t KEY_CODE_F5 = 0x60;
constexpr uint16_t KEY_CODE_F13 = 0x69;
constexpr uint16_t KEY_CODE_F12 = 0x6F;
constexpr uint16_t KEY_CODE_HOME = 0x73;
constexpr uint16_t KEY_CODE_PAGE_UP = 0x74;
constexpr uint16_t KEY_CODE_DELETE = 0x75;
constexpr uint16_t KEY_CODE_END = 0x77;
constexpr uint16_t KEY_CODE_PAGE_DOWN = 0x79;
constexpr uint16_t KEY_CODE_F1 = 0x7A;
constexpr uint16_t KEY_CODE_LEFT = 0x7B;
constexpr uint16_t KEY_CODE_RIGHT = 0x7C;
constexpr uint16_t KEY_CODE_DOWN = 0x7D;
constexpr uint16_t KEY_CODE_UP = 0x7E;
constexpr uint16_t KEY_CODE_VOLUME_UP = 0x48;

struct KeyNameCase {
    const char *layout;
    uint16_t key_code;
    uint8_t modifiers;
    Key key;
    uint8_t named_modifiers;
};

static void test_key_names() {
    constexpr const char *US = "com.apple.keylayout.US";
    constexpr const char *GERMAN = "com.apple.keylayout.German";
    constexpr const char *RUSSIAN = "com.apple.keylayout.Russian";
    constexpr const char *FRENCH = "com.apple.keylayout.French";
    constexpr const char *DVORAK = "com.apple.keylayout.Dvorak";
    constexpr const char *DVORAK_QWERTY = "com.apple.keylayout.DVORAK-QWERTYCMD";
    constexpr uint8_t SHIFT = MODIFIER_SHIFT;
    constexpr uint8_t COMMAND = MODIFIER_COMMAND;
    KeyNameCase cases[] = {
        {US, KEY_CODE_A, 0, Key::A, 0},
        {US, KEY_CODE_A, SHIFT, Key::A, SHIFT},
        {US, KEY_CODE_A, SHIFT | COMMAND | MODIFIER_OPTION | MODIFIER_CONTROL, Key::A,
         SHIFT | COMMAND | MODIFIER_OPTION | MODIFIER_CONTROL},
        {US, KEY_CODE_Z, COMMAND, Key::Z, COMMAND},
        {US, KEY_CODE_1, 0, Key::Digit1, 0},
        {US, KEY_CODE_7, COMMAND, Key::Digit7, COMMAND},
        // Shift+7 is "&", which is no Key: the key keeps its name and Shift.
        {US, KEY_CODE_7, SHIFT, Key::Digit7, SHIFT},
        {US, KEY_CODE_EQUAL, COMMAND, Key::Equal, COMMAND},
        // "US Shift+= is Plus", and Shift is spent on it.
        {US, KEY_CODE_EQUAL, SHIFT, Key::Plus, 0},
        {US, KEY_CODE_EQUAL, SHIFT | COMMAND, Key::Plus, COMMAND},
        {US, KEY_CODE_MINUS, 0, Key::Minus, 0},
        {US, KEY_CODE_MINUS, SHIFT | COMMAND, Key::Minus, SHIFT | COMMAND},
        {US, KEY_CODE_LEFT_BRACKET, 0, Key::LeftBracket, 0},
        {US, KEY_CODE_LEFT_BRACKET, SHIFT, Key::LeftBracket, SHIFT},
        {US, KEY_CODE_RIGHT_BRACKET, 0, Key::RightBracket, 0},
        {US, KEY_CODE_BACKSLASH, 0, Key::Backslash, 0},
        {US, KEY_CODE_SEMICOLON, 0, Key::Semicolon, 0},
        {US, KEY_CODE_QUOTE, 0, Key::Quote, 0},
        {US, KEY_CODE_COMMA, 0, Key::Comma, 0},
        {US, KEY_CODE_PERIOD, 0, Key::Period, 0},
        {US, KEY_CODE_SLASH, 0, Key::Slash, 0},
        {US, KEY_CODE_SLASH, SHIFT, Key::Slash, SHIFT},
        {US, KEY_CODE_GRAVE, 0, Key::Grave, 0},
        // Keys without a character are named by their place, with every modifier kept.
        {US, KEY_CODE_RETURN, SHIFT, Key::Return, SHIFT},
        {US, KEY_CODE_KEYPAD_ENTER, 0, Key::Return, 0},
        {US, KEY_CODE_TAB, SHIFT, Key::Tab, SHIFT},
        {US, KEY_CODE_SPACE, COMMAND, Key::Space, COMMAND},
        {US, KEY_CODE_BACKSPACE, 0, Key::Backspace, 0},
        {US, KEY_CODE_DELETE, 0, Key::Delete, 0},
        {US, KEY_CODE_ESCAPE, 0, Key::Escape, 0},
        {US, KEY_CODE_LEFT, SHIFT, Key::Left, SHIFT},
        {US, KEY_CODE_RIGHT, 0, Key::Right, 0},
        {US, KEY_CODE_UP, 0, Key::Up, 0},
        {US, KEY_CODE_DOWN, 0, Key::Down, 0},
        {US, KEY_CODE_HOME, 0, Key::Home, 0},
        {US, KEY_CODE_END, 0, Key::End, 0},
        {US, KEY_CODE_PAGE_UP, 0, Key::PageUp, 0},
        {US, KEY_CODE_PAGE_DOWN, 0, Key::PageDown, 0},
        {US, KEY_CODE_F1, 0, Key::F1, 0},
        {US, KEY_CODE_F5, SHIFT, Key::F5, SHIFT},
        {US, KEY_CODE_F12, 0, Key::F12, 0},
        {US, KEY_CODE_F13, 0, Key::None, 0},
        {US, KEY_CODE_VOLUME_UP, 0, Key::None, 0},
        {US, 0x7F, 0, Key::None, 0},
        {US, 0xFFFF, 0, Key::None, 0},
        {US, KEY_CODE_KEYPAD_0, COMMAND, Key::Digit0, COMMAND},
        {US, KEY_CODE_KEYPAD_PLUS, COMMAND, Key::Plus, COMMAND},
        // The keys of the numeric keypad produce the same character with Shift: it is not spent.
        {US, KEY_CODE_KEYPAD_0, SHIFT, Key::Digit0, SHIFT},
        {US, KEY_CODE_KEYPAD_5, SHIFT, Key::Digit5, SHIFT},
        {US, KEY_CODE_KEYPAD_9, SHIFT | COMMAND, Key::Digit9, SHIFT | COMMAND},
        {US, KEY_CODE_KEYPAD_5, 0, Key::Digit5, 0},
        {US, KEY_CODE_KEYPAD_PLUS, SHIFT, Key::Plus, SHIFT},
        {US, KEY_CODE_KEYPAD_MINUS, SHIFT | COMMAND, Key::Minus, SHIFT | COMMAND},
        {GERMAN, KEY_CODE_KEYPAD_5, SHIFT, Key::Digit5, SHIFT},
        {FRENCH, KEY_CODE_KEYPAD_5, SHIFT | COMMAND, Key::Digit5, SHIFT | COMMAND},
        {RUSSIAN, KEY_CODE_KEYPAD_0, SHIFT, Key::Digit0, SHIFT},
        // "German Shift+7 is Slash", "German 'ü' is LeftBracket".
        {GERMAN, KEY_CODE_7, SHIFT, Key::Slash, 0},
        {GERMAN, KEY_CODE_7, SHIFT | COMMAND, Key::Slash, COMMAND},
        {GERMAN, KEY_CODE_7, 0, Key::Digit7, 0},
        {GERMAN, KEY_CODE_LEFT_BRACKET, 0, Key::LeftBracket, 0},
        {GERMAN, KEY_CODE_LEFT_BRACKET, COMMAND, Key::LeftBracket, COMMAND},
        {GERMAN, KEY_CODE_Z, COMMAND, Key::Y, COMMAND},
        {GERMAN, KEY_CODE_Y, COMMAND, Key::Z, COMMAND},
        {GERMAN, KEY_CODE_Y, SHIFT | COMMAND, Key::Z, SHIFT | COMMAND},
        {GERMAN, KEY_CODE_0, SHIFT, Key::Equal, 0},
        {GERMAN, KEY_CODE_RIGHT_BRACKET, COMMAND, Key::Plus, COMMAND},
        {GERMAN, KEY_CODE_SLASH, COMMAND, Key::Minus, COMMAND},
        // "The Russian key for 'я' is Z."
        {RUSSIAN, KEY_CODE_Z, COMMAND, Key::Z, COMMAND},
        {RUSSIAN, KEY_CODE_Z, 0, Key::Z, 0},
        {RUSSIAN, KEY_CODE_A, SHIFT | COMMAND, Key::A, SHIFT | COMMAND},
        {FRENCH, KEY_CODE_A, COMMAND, Key::Q, COMMAND},
        {FRENCH, KEY_CODE_Q, COMMAND, Key::A, COMMAND},
        {FRENCH, KEY_CODE_1, SHIFT, Key::Digit1, 0},
        {FRENCH, KEY_CODE_1, 0, Key::Digit1, 0},
        {DVORAK, KEY_CODE_S, COMMAND, Key::O, COMMAND},
        {DVORAK, KEY_CODE_SLASH, 0, Key::Z, 0},
        {DVORAK, KEY_CODE_MINUS, 0, Key::LeftBracket, 0},
        // A layout with other letters under Command is named by those.
        {DVORAK_QWERTY, KEY_CODE_S, COMMAND, Key::S, COMMAND},
        {DVORAK_QWERTY, KEY_CODE_S, 0, Key::S, 0},
    };
    const char *missing_layout = nullptr;
    for (const KeyNameCase &name_case : cases) {
        Key key = Key::None;
        uint8_t named_modifiers = 0xFF;
        if (!platform_test_name_key(string_from_c_string(name_case.layout), name_case.key_code, name_case.modifiers, &key,
                                    &named_modifiers)) {
            if (missing_layout != name_case.layout)
                printf("test_key_names: the system has no layout %s, its cases are skipped\n", name_case.layout);
            missing_layout = name_case.layout;
            CHECK(name_case.layout != US);
            continue;
        }
        bool is_named = key == name_case.key && named_modifiers == name_case.named_modifiers;
        CHECK(is_named);
        if (!is_named) {
            printf("test_key_names: %s key code 0x%02X modifiers %u is key %u modifiers %u, expected key %u modifiers %u\n",
                   name_case.layout, name_case.key_code, name_case.modifiers, (uint32_t)key, named_modifiers,
                   (uint32_t)name_case.key, name_case.named_modifiers);
        }
    }
    Key key = Key::None;
    uint8_t named_modifiers = 0;
    CHECK(
        !platform_test_name_key(string_literal("com.apple.keylayout.NoSuchLayout"), KEY_CODE_A, 0, &key, &named_modifiers));
    CHECK(!platform_test_name_key(string_literal("\xFF\xFE"), KEY_CODE_A, 0, &key, &named_modifiers));
}

// The rules of KeyPress written anew, on what the layout itself says: every key of several layouts,
// with and without Shift.
static const char *const KEY_CHARACTERS = "-=+[]\\;',./`";
static const Key CHARACTER_KEYS[] = {Key::Minus,        Key::Equal,     Key::Plus,      Key::LeftBracket,
                                     Key::RightBracket, Key::Backslash, Key::Semicolon, Key::Quote,
                                     Key::Comma,        Key::Period,    Key::Slash,     Key::Grave};

static Key key_of_character(uint16_t character, bool *is_letter) {
    *is_letter = false;
    if (character >= 'A' && character <= 'Z') character = (uint16_t)(character - 'A' + 'a');
    if (character >= 'a' && character <= 'z') {
        *is_letter = true;
        return (Key)((uint32_t)Key::A + character - 'a');
    }
    if (character >= '0' && character <= '9') return (Key)((uint32_t)Key::Digit0 + character - '0');
    for (uint32_t index = 0; KEY_CHARACTERS[index] != 0; index += 1) {
        if (character == (uint16_t)KEY_CHARACTERS[index]) return CHARACTER_KEYS[index];
    }
    return Key::None;
}

// The one character a key produces with the given modifiers of the system; a dead key gives what
// it leaves when a space follows it. 0 when there is none or more than one.
static uint16_t layout_key_character(const UCKeyboardLayout *layout, uint16_t key_code, uint32_t system_modifiers) {
    UInt32 dead_key_state = 0;
    UniChar characters[8] = {};
    UniCharCount character_count = 0;
    OSStatus status = UCKeyTranslate(layout, key_code, kUCKeyActionDown, (system_modifiers >> 8) & 0xFF, LMGetKbdType(), 0,
                                     &dead_key_state, 8, &character_count, characters);
    if (status == noErr && dead_key_state != 0) {
        status = UCKeyTranslate(layout, kVK_Space, kUCKeyActionDown, 0, LMGetKbdType(), 0, &dead_key_state, 8,
                                &character_count, characters);
    }
    return status == noErr && character_count == 1 ? characters[0] : 0;
}

struct KeyPlace {
    uint16_t key_code;
    Key key;
};

static Key key_name_by_rules(const UCKeyboardLayout *layout, uint16_t key_code, uint8_t *modifiers) {
    static const KeyPlace KEYS_WITHOUT_CHARACTER[] = {{kVK_Return, Key::Return},
                                                      {kVK_ANSI_KeypadEnter, Key::Return},
                                                      {kVK_Tab, Key::Tab},
                                                      {kVK_Space, Key::Space},
                                                      {kVK_Delete, Key::Backspace},
                                                      {kVK_ForwardDelete, Key::Delete},
                                                      {kVK_Escape, Key::Escape},
                                                      {kVK_LeftArrow, Key::Left},
                                                      {kVK_RightArrow, Key::Right},
                                                      {kVK_UpArrow, Key::Up},
                                                      {kVK_DownArrow, Key::Down},
                                                      {kVK_Home, Key::Home},
                                                      {kVK_End, Key::End},
                                                      {kVK_PageUp, Key::PageUp},
                                                      {kVK_PageDown, Key::PageDown},
                                                      {kVK_F1, Key::F1},
                                                      {kVK_F2, Key::F2},
                                                      {kVK_F3, Key::F3},
                                                      {kVK_F4, Key::F4},
                                                      {kVK_F5, Key::F5},
                                                      {kVK_F6, Key::F6},
                                                      {kVK_F7, Key::F7},
                                                      {kVK_F8, Key::F8},
                                                      {kVK_F9, Key::F9},
                                                      {kVK_F10, Key::F10},
                                                      {kVK_F11, Key::F11},
                                                      {kVK_F12, Key::F12}};
    static const KeyPlace ANSI_PLACES[] = {{kVK_ANSI_A, Key::A},
                                           {kVK_ANSI_B, Key::B},
                                           {kVK_ANSI_C, Key::C},
                                           {kVK_ANSI_D, Key::D},
                                           {kVK_ANSI_E, Key::E},
                                           {kVK_ANSI_F, Key::F},
                                           {kVK_ANSI_G, Key::G},
                                           {kVK_ANSI_H, Key::H},
                                           {kVK_ANSI_I, Key::I},
                                           {kVK_ANSI_J, Key::J},
                                           {kVK_ANSI_K, Key::K},
                                           {kVK_ANSI_L, Key::L},
                                           {kVK_ANSI_M, Key::M},
                                           {kVK_ANSI_N, Key::N},
                                           {kVK_ANSI_O, Key::O},
                                           {kVK_ANSI_P, Key::P},
                                           {kVK_ANSI_Q, Key::Q},
                                           {kVK_ANSI_R, Key::R},
                                           {kVK_ANSI_S, Key::S},
                                           {kVK_ANSI_T, Key::T},
                                           {kVK_ANSI_U, Key::U},
                                           {kVK_ANSI_V, Key::V},
                                           {kVK_ANSI_W, Key::W},
                                           {kVK_ANSI_X, Key::X},
                                           {kVK_ANSI_Y, Key::Y},
                                           {kVK_ANSI_Z, Key::Z},
                                           {kVK_ANSI_0, Key::Digit0},
                                           {kVK_ANSI_1, Key::Digit1},
                                           {kVK_ANSI_2, Key::Digit2},
                                           {kVK_ANSI_3, Key::Digit3},
                                           {kVK_ANSI_4, Key::Digit4},
                                           {kVK_ANSI_5, Key::Digit5},
                                           {kVK_ANSI_6, Key::Digit6},
                                           {kVK_ANSI_7, Key::Digit7},
                                           {kVK_ANSI_8, Key::Digit8},
                                           {kVK_ANSI_9, Key::Digit9},
                                           {kVK_ANSI_Minus, Key::Minus},
                                           {kVK_ANSI_Equal, Key::Equal},
                                           {kVK_ANSI_LeftBracket, Key::LeftBracket},
                                           {kVK_ANSI_RightBracket, Key::RightBracket},
                                           {kVK_ANSI_Backslash, Key::Backslash},
                                           {kVK_ANSI_Semicolon, Key::Semicolon},
                                           {kVK_ANSI_Quote, Key::Quote},
                                           {kVK_ANSI_Comma, Key::Comma},
                                           {kVK_ANSI_Period, Key::Period},
                                           {kVK_ANSI_Slash, Key::Slash},
                                           {kVK_ANSI_Grave, Key::Grave}};
    for (const KeyPlace &place : KEYS_WITHOUT_CHARACTER) {
        if (place.key_code == key_code) return place.key;
    }
    bool is_letter = false;
    if ((*modifiers & MODIFIER_SHIFT) != 0) {
        uint16_t shift_character = layout_key_character(layout, key_code, shiftKey);
        Key key = key_of_character(shift_character, &is_letter);
        if (key != Key::None && !is_letter && shift_character != layout_key_character(layout, key_code, 0)) {
            *modifiers = (uint8_t)(*modifiers & ~MODIFIER_SHIFT);
            return key;
        }
    }
    Key key = key_of_character(layout_key_character(layout, key_code, cmdKey), &is_letter);
    if (key != Key::None) return key;
    for (const KeyPlace &place : ANSI_PLACES) {
        if (place.key_code == key_code) return place.key;
    }
    return Key::None;
}

static void test_key_names_by_rules() {
    const char *layouts[] = {"com.apple.keylayout.US",      "com.apple.keylayout.German", "com.apple.keylayout.French",
                             "com.apple.keylayout.Russian", "com.apple.keylayout.Greek",  "com.apple.keylayout.Dvorak",
                             "com.apple.keylayout.Turkish", "com.apple.keylayout.Hebrew"};
    uint8_t modifier_sets[] = {0, MODIFIER_SHIFT, MODIFIER_SHIFT | MODIFIER_COMMAND};
    uint32_t layout_count = 0;
    uint32_t wrong_count = 0;
    for (const char *layout_name : layouts) {
        CFStringRef identifier = CFStringCreateWithCString(nullptr, layout_name, kCFStringEncodingUTF8);
        CFStringRef property = kTISPropertyInputSourceID;
        CFDictionaryRef filter = CFDictionaryCreate(nullptr, (const void **)&property, (const void **)&identifier, 1,
                                                    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFArrayRef sources = TISCreateInputSourceList(filter, true);
        CFDataRef layout_data = nullptr;
        if (sources != nullptr && CFArrayGetCount(sources) > 0) {
            layout_data = (CFDataRef)TISGetInputSourceProperty((TISInputSourceRef)CFArrayGetValueAtIndex(sources, 0),
                                                               kTISPropertyUnicodeKeyLayoutData);
        }
        if (layout_data != nullptr) {
            layout_count += 1;
            const UCKeyboardLayout *layout = (const UCKeyboardLayout *)CFDataGetBytePtr(layout_data);
            for (uint16_t key_code = 0; key_code < 128; key_code += 1) {
                for (uint8_t modifiers : modifier_sets) {
                    Key key = Key::None;
                    uint8_t named_modifiers = 0xFF;
                    uint8_t expected_modifiers = modifiers;
                    Key expected_key = key_name_by_rules(layout, key_code, &expected_modifiers);
                    bool is_named = platform_test_name_key(string_from_c_string(layout_name), key_code, modifiers, &key,
                                                           &named_modifiers);
                    if (is_named && key == expected_key && named_modifiers == expected_modifiers) continue;
                    wrong_count += 1;
                    if (wrong_count > 8) continue;
                    printf(
                        "test_key_names_by_rules: %s key code 0x%02X modifiers %u is key %u modifiers %u, by the rules key %u modifiers %u\n",
                        layout_name, key_code, modifiers, (uint32_t)key, named_modifiers, (uint32_t)expected_key,
                        expected_modifiers);
                }
            }
        }
        if (sources != nullptr) CFRelease(sources);
        CFRelease(filter);
        CFRelease(identifier);
    }
    CHECK(layout_count >= 1 && wrong_count == 0);
}

static const char *const EVENT_KIND_NAMES[] = {"None",         "KeyPress",        "TextInput",   "TextComposition",
                                               "PointerPress", "PointerRelease",  "PointerMove", "PointerLeave",
                                               "Scroll",       "WindowResize",    "WindowFocus", "QuitRequest",
                                               "PathOpen",     "DirectoryChange", "Wake"};

static void event_print(const PlatformEvent *event, double seconds) {
    printf("  %7.3f s  %-15s", seconds, EVENT_KIND_NAMES[(uint32_t)event->kind]);
    switch (event->kind) {
    case PlatformEventKind::KeyPress:
        printf(" key %u modifiers %u repeat %d", (uint32_t)event->key, event->modifiers, event->is_repeat);
        break;
    case PlatformEventKind::TextInput: printf(" \"%.*s\"", (int32_t)event->text.size, (const char *)event->text.data); break;
    case PlatformEventKind::TextComposition:
        printf(" \"%.*s\" selection %u+%u", (int32_t)event->text.size, (const char *)event->text.data,
               event->composition_selection_offset, event->composition_selection_size);
        break;
    case PlatformEventKind::PointerPress:
        printf(" button %u at %.1f,%.1f modifiers %u count %u", (uint32_t)event->button, (double)event->x, (double)event->y,
               event->modifiers, event->press_count);
        break;
    case PlatformEventKind::PointerRelease:
    case PlatformEventKind::PointerMove:
        printf(" button %u at %.1f,%.1f modifiers %u", (uint32_t)event->button, (double)event->x, (double)event->y,
               event->modifiers);
        break;
    case PlatformEventKind::Scroll:
        printf(" delta %.2f,%.2f %s phase %u at %.1f,%.1f", (double)event->delta_x, (double)event->delta_y,
               event->is_delta_in_rows ? "rows" : "pixels", (uint32_t)event->scroll_phase, (double)event->x,
               (double)event->y);
        break;
    case PlatformEventKind::WindowResize:
        printf(" %u x %u scale %.2f", event->width, event->height, (double)event->scale_factor);
        break;
    case PlatformEventKind::WindowFocus: printf(" focused %d", event->is_focused); break;
    case PlatformEventKind::PathOpen: printf(" %.*s", (int32_t)event->text.size, (const char *)event->text.data); break;
    default: break;
    }
    printf("\n");
}

// What the window check remembers of the events it was given.
struct SeenEvent {
    PlatformEvent event;
    uint8_t text[64];
};

constexpr uint32_t SEEN_EVENT_LIMIT = 4096;
constexpr uint32_t WINDOW_FRAME_LIMIT = 4096;
constexpr double WINDOW_CHECK_SECONDS = 3.0;
// The whole of test_window: its eleven platforms, with what the system takes to make and to close
// their windows.
constexpr double WINDOW_TEST_SECONDS_LIMIT = 16.0;

static SeenEvent *seen_events;
static uint32_t seen_event_count;
static uint32_t seen_event_search_start;

static uint32_t window_collect_events(uint64_t start_nanoseconds, double timeout_seconds) {
    uint32_t event_count = platform_wait_events(events, EVENT_CAPACITY, timeout_seconds);
    for (uint32_t index = 0; index < event_count; index += 1) {
        event_print(&events[index], seconds_since(start_nanoseconds));
        if (seen_event_count == SEEN_EVENT_LIMIT) continue;
        SeenEvent *seen = &seen_events[seen_event_count];
        seen->event = events[index];
        uint64_t text_size = minimum<uint64_t>(events[index].text.size, sizeof(seen->text));
        memcpy(seen->text, events[index].text.data, text_size);
        seen->event.text = {seen->text, text_size};
        seen_event_count += 1;
    }
    return event_count;
}

// Looks for an event of `kind` behind the one found last; events of other kinds may lie between,
// because the real pointer and the system take part too.
static const PlatformEvent *window_find_event(PlatformEventKind kind, const char *what) {
    for (uint32_t index = seen_event_search_start; index < seen_event_count; index += 1) {
        if (seen_events[index].event.kind != kind) continue;
        seen_event_search_start = index + 1;
        printf("  reached: %s\n", what);
        return &seen_events[index].event;
    }
    printf("  NOT reached: %s\n", what);
    return nullptr;
}

static void window_send(PlatformTestInput input) {
    platform_test_send_input(&input);
}

// Refuses the pending QuitRequest and returns when the first thread has done so. Without that, a
// request that arrives on another way than the test input does (an Apple event, a signal) can
// reach the first thread before the answer, find the earlier request still pending, and be dropped.
static void window_refuse_quit_request() {
    platform_answer_quit_request(false);
    PlatformTestInput nothing = {};
    nothing.kind = PlatformTestInputKind::Nothing;
    platform_test_send_input(&nothing);
}

// The signals that ask a process with a window to quit, and whether the process was started with
// each ignored (under nohup, or as a job of a shell without job control): such a signal stays
// ignored. Read before the first platform is created.
constexpr uint32_t QUIT_SIGNAL_COUNT = 3;
static const int32_t QUIT_SIGNALS[QUIT_SIGNAL_COUNT] = {SIGTERM, SIGHUP, SIGINT};
static const char *const QUIT_SIGNAL_NAMES[QUIT_SIGNAL_COUNT] = {"SIGTERM", "SIGHUP", "SIGINT"};
static bool is_quit_signal_ignored[QUIT_SIGNAL_COUNT];

static PlatformTestInput key_input(uint16_t key_code, uint8_t modifiers, const char *characters) {
    PlatformTestInput input = {};
    input.kind = PlatformTestInputKind::KeyPress;
    input.key_code = key_code;
    input.modifiers = modifiers;
    input.text = string_from_c_string(characters);
    return input;
}

static PlatformTestInput pointer_input(PlatformTestInputKind kind, PointerButton button, float x, float y,
                                       uint8_t press_count) {
    PlatformTestInput input = {};
    input.kind = kind;
    input.button = button;
    input.x = x;
    input.y = y;
    input.press_count = press_count;
    return input;
}

static PlatformTestInput scroll_input(ScrollPhase phase, float delta_x, float delta_y, bool is_delta_in_rows) {
    PlatformTestInput input = {};
    input.kind = PlatformTestInputKind::Scroll;
    input.scroll_phase = phase;
    input.delta_x = delta_x;
    input.delta_y = delta_y;
    input.is_delta_in_rows = is_delta_in_rows;
    input.x = 300;
    input.y = 200;
    return input;
}

static PlatformTestInput text_test_input(PlatformTestInputKind kind, const char *text, uint32_t selection_offset,
                                         uint32_t selection_size) {
    PlatformTestInput input = {};
    input.kind = kind;
    input.text = string_from_c_string(text);
    input.selection_offset = selection_offset;
    input.selection_size = selection_size;
    return input;
}

// Hands the view the events the system would deliver and checks what comes out of the queue.
static void window_check_input(uint64_t start_nanoseconds, float scale_factor) {
    printf("window check: synthetic input\n");
    seen_event_search_start = seen_event_count;

    window_send(key_input(KEY_CODE_LEFT, 0, "\xEF\x9C\x82"));
    window_send(key_input(KEY_CODE_RETURN, MODIFIER_SHIFT, "\r"));
    window_send(key_input(KEY_CODE_F5, 0, "\xEF\x9C\x88"));
    window_send(key_input(KEY_CODE_S, MODIFIER_COMMAND, "s"));
    window_send(key_input(KEY_CODE_EQUAL, MODIFIER_SHIFT | MODIFIER_COMMAND, "+"));
    window_send(key_input(KEY_CODE_A, MODIFIER_CONTROL, "\x01"));
    window_send(key_input(KEY_CODE_Z, MODIFIER_COMMAND, "z"));
    window_send(key_input(KEY_CODE_A, 0, "a"));
    window_collect_events(start_nanoseconds, 0.0);
    const PlatformEvent *event = window_find_event(PlatformEventKind::KeyPress, "Left arrow through the key bindings");
    CHECK(event != nullptr && event->key == Key::Left && event->modifiers == 0);
    event = window_find_event(PlatformEventKind::KeyPress, "Shift+Return through the key bindings");
    CHECK(event != nullptr && event->key == Key::Return && event->modifiers == MODIFIER_SHIFT);
    event = window_find_event(PlatformEventKind::KeyPress, "F5");
    CHECK(event != nullptr && event->key == Key::F5);
    // The names of the next keys depend on the keyboard layout in use; the log shows them.
    event = window_find_event(PlatformEventKind::KeyPress, "Command+S, named with the current layout");
    CHECK(event != nullptr && event->key != Key::None && event->modifiers == MODIFIER_COMMAND);
    event = window_find_event(PlatformEventKind::KeyPress,
                              "Shift+Command+=, named with the current layout (Plus without Shift on a US layout)");
    CHECK(event != nullptr && event->key != Key::None && (event->modifiers & MODIFIER_COMMAND) != 0);
    event = window_find_event(PlatformEventKind::KeyPress, "Control+A");
    CHECK(event != nullptr && event->key != Key::None && event->modifiers == MODIFIER_CONTROL);
    // The Edit menu takes Command+Z and sends its action to the window that has the focus. A window
    // that could not get the focus, because the user works in another application, is sent nothing.
    bool is_focused = platform_window_state().is_focused;
    uint32_t search_start = seen_event_search_start;
    event = window_find_event(PlatformEventKind::KeyPress,
                              "Command+Z through the Edit menu (only a window with the focus is sent it)");
    if (event != nullptr && event->modifiers != MODIFIER_COMMAND) {
        // That is the key A below, which the input context of a window without the focus leaves a KeyPress.
        printf("  no: that KeyPress has no Command and belongs to the next key\n");
        seen_event_search_start = search_start;
        event = nullptr;
    }
    CHECK(event == nullptr || event->key != Key::None);
    CHECK(event != nullptr || !is_focused);
    search_start = seen_event_search_start;
    event = window_find_event(PlatformEventKind::TextInput, "the key A becomes the text \"a\" through the input context");
    if (event == nullptr) {
        seen_event_search_start = search_start;
        event = window_find_event(PlatformEventKind::KeyPress,
                                  "the key A arrives as KeyPress: the input context did not take it");
        CHECK(event != nullptr && event->key != Key::None);
    } else {
        CHECK(string_equals(event->text, string_literal("a")));
    }

    // Menu items as the responder chain delivers them: those of the Edit menu, then Key List.
    PlatformTestInput menu_item = {};
    menu_item.kind = PlatformTestInputKind::MenuItem;
    Key menu_item_keys[] = {Key::Z, Key::Z, Key::X, Key::C, Key::V, Key::A, Key::F1};
    uint8_t menu_item_modifiers[] = {0, MODIFIER_SHIFT, 0, 0, 0, 0, 0};
    uint8_t key_press_modifiers[] = {MODIFIER_COMMAND,
                                     MODIFIER_SHIFT | MODIFIER_COMMAND,
                                     MODIFIER_COMMAND,
                                     MODIFIER_COMMAND,
                                     MODIFIER_COMMAND,
                                     MODIFIER_COMMAND,
                                     0};
    for (uint32_t index = 0; index < 7; index += 1) {
        menu_item.key = menu_item_keys[index];
        menu_item.modifiers = menu_item_modifiers[index];
        window_send(menu_item);
    }
    window_collect_events(start_nanoseconds, 0.0);
    for (uint32_t index = 0; index < 7; index += 1) {
        event = window_find_event(PlatformEventKind::KeyPress, "a menu item as the KeyPress of its key equivalent");
        CHECK(event != nullptr && event->key == menu_item_keys[index] && event->modifiers == key_press_modifiers[index]);
    }

    // An input method marks text, changes it and commits it. Offsets are bytes of the UTF-8 text.
    window_send(text_test_input(PlatformTestInputKind::TextComposition, "n", 1, 0));
    window_send(text_test_input(PlatformTestInputKind::TextComposition, "\xE4\xBD\xA0\xF0\x9F\x99\x82\xE5\xA5\xBD", 1, 2));
    window_send(key_input(KEY_CODE_S, MODIFIER_COMMAND, "s"));
    window_send(text_test_input(PlatformTestInputKind::TextInput, "\xE4\xBD\xA0\xE5\xA5\xBD", 0, 0));
    window_send(text_test_input(PlatformTestInputKind::TextComposition, "", 0, 0));
    window_collect_events(start_nanoseconds, 0.0);
    event = window_find_event(PlatformEventKind::TextComposition, "marked text");
    CHECK(event != nullptr && string_equals(event->text, string_literal("n")) && event->composition_selection_offset == 1 &&
          event->composition_selection_size == 0);
    event = window_find_event(PlatformEventKind::TextComposition, "marked text with a selection, in bytes");
    CHECK(event != nullptr && string_equals(event->text, string_literal("\xE4\xBD\xA0\xF0\x9F\x99\x82\xE5\xA5\xBD")) &&
          event->composition_selection_offset == 3 && event->composition_selection_size == 4);
    search_start = seen_event_search_start;
    event = window_find_event(PlatformEventKind::KeyPress,
                              "Command+S while composing: offered to the input method, which did not use it");
    if (event == nullptr) seen_event_search_start = search_start;
    event = window_find_event(PlatformEventKind::TextInput, "committed text");
    CHECK(event != nullptr && string_equals(event->text, string_literal("\xE4\xBD\xA0\xE5\xA5\xBD")));
    bool has_composition_after_commit = false;
    for (uint32_t index = seen_event_search_start; index < seen_event_count; index += 1) {
        has_composition_after_commit =
            has_composition_after_commit || seen_events[index].event.kind == PlatformEventKind::TextComposition;
    }
    CHECK(!has_composition_after_commit);

    // A composition that is cancelled, and one the application ends: nothing of it arrives later.
    window_send(text_test_input(PlatformTestInputKind::TextComposition, "ab", 2, 0));
    window_send(text_test_input(PlatformTestInputKind::TextComposition, "", 0, 0));
    window_collect_events(start_nanoseconds, 0.0);
    event = window_find_event(PlatformEventKind::TextComposition, "marked text");
    event = window_find_event(PlatformEventKind::TextComposition, "cancelled composition as empty text");
    CHECK(event != nullptr && event->text.size == 0);
    window_send(text_test_input(PlatformTestInputKind::TextComposition, "pending", 7, 0));
    platform_end_text_composition();
    window_send(text_test_input(PlatformTestInputKind::TextInput, "after", 0, 0));
    window_collect_events(start_nanoseconds, 0.0);
    bool has_composition_after_end = false;
    for (uint32_t index = seen_event_search_start; index < seen_event_count; index += 1) {
        has_composition_after_end =
            has_composition_after_end || seen_events[index].event.kind == PlatformEventKind::TextComposition;
    }
    CHECK(!has_composition_after_end);
    printf("  %s: platform_end_text_composition leaves no TextComposition behind\n",
           has_composition_after_end ? "NOT reached" : "reached");
    event = window_find_event(PlatformEventKind::TextInput, "text typed after the composition was ended");
    CHECK(event != nullptr && string_equals(event->text, string_literal("after")));

    // Pointer events, in pixels from the top-left corner.
    window_send(pointer_input(PlatformTestInputKind::PointerMove, PointerButton::Left, 100, 300, 0));
    window_send(pointer_input(PlatformTestInputKind::PointerPress, PointerButton::Left, 100, 300, 1));
    window_send(pointer_input(PlatformTestInputKind::PointerRelease, PointerButton::Left, 100, 300, 1));
    window_send(pointer_input(PlatformTestInputKind::PointerPress, PointerButton::Left, 100, 300, 2));
    window_send(pointer_input(PlatformTestInputKind::PointerRelease, PointerButton::Left, 100, 300, 2));
    window_send(pointer_input(PlatformTestInputKind::PointerPress, PointerButton::Left, 100, 300, 5));
    window_send(pointer_input(PlatformTestInputKind::PointerRelease, PointerButton::Left, 100, 300, 5));
    PlatformTestInput right_press =
        pointer_input(PlatformTestInputKind::PointerPress, PointerButton::Right, 40.5f, 250.5f, 1);
    right_press.modifiers = MODIFIER_SHIFT | MODIFIER_OPTION;
    window_send(right_press);
    window_send(pointer_input(PlatformTestInputKind::PointerRelease, PointerButton::Right, 40.5f, 250.5f, 1));
    window_send(pointer_input(PlatformTestInputKind::PointerPress, PointerButton::Middle, 7, 399, 1));
    window_send(pointer_input(PlatformTestInputKind::PointerRelease, PointerButton::Middle, 7, 399, 1));
    window_collect_events(start_nanoseconds, 0.0);
    float tolerance = scale_factor;
    event = window_find_event(PlatformEventKind::PointerPress, "left press");
    CHECK(event != nullptr && event->button == PointerButton::Left && event->press_count == 1);
    CHECK(event != nullptr && __builtin_fabsf(event->x - 100) <= tolerance && __builtin_fabsf(event->y - 300) <= tolerance);
    event = window_find_event(PlatformEventKind::PointerRelease, "left release");
    CHECK(event != nullptr && event->button == PointerButton::Left);
    event = window_find_event(PlatformEventKind::PointerPress, "second press in quick succession");
    CHECK(event != nullptr && event->press_count == 2);
    event = window_find_event(PlatformEventKind::PointerPress, "fifth press counts as the third");
    CHECK(event != nullptr && event->press_count == 3);
    event = window_find_event(PlatformEventKind::PointerPress, "right press with modifiers");
    CHECK(event != nullptr && event->button == PointerButton::Right &&
          event->modifiers == (MODIFIER_SHIFT | MODIFIER_OPTION));
    CHECK(event != nullptr && __builtin_fabsf(event->x - 40.5f) <= tolerance &&
          __builtin_fabsf(event->y - 250.5f) <= tolerance);
    event = window_find_event(PlatformEventKind::PointerRelease, "right release");
    CHECK(event != nullptr && event->button == PointerButton::Right);
    event = window_find_event(PlatformEventKind::PointerPress, "middle press");
    CHECK(event != nullptr && event->button == PointerButton::Middle);
    event = window_find_event(PlatformEventKind::PointerRelease, "middle release");
    CHECK(event != nullptr && event->button == PointerButton::Middle);

    // Scrolling: a trackpad gesture in pixels with its phases, and a wheel in rows.
    window_send(scroll_input(ScrollPhase::Begin, 0, -4, false));
    window_send(scroll_input(ScrollPhase::Continue, 6, -30, false));
    window_send(scroll_input(ScrollPhase::End, 0, 0, false));
    window_send(scroll_input(ScrollPhase::Momentum, 0, -12, false));
    window_send(scroll_input(ScrollPhase::Single, 0, 3, true));
    window_collect_events(start_nanoseconds, 0.0);
    event = window_find_event(PlatformEventKind::Scroll, "scroll gesture begins");
    CHECK(event != nullptr && event->scroll_phase == ScrollPhase::Begin && !event->is_delta_in_rows &&
          event->delta_y == -4 * scale_factor);
    event = window_find_event(PlatformEventKind::Scroll, "scroll gesture continues, deltas in pixels");
    CHECK(event != nullptr && event->scroll_phase == ScrollPhase::Continue && event->delta_x == 6 * scale_factor &&
          event->delta_y == -30 * scale_factor);
    CHECK(event != nullptr && __builtin_fabsf(event->x - 300) <= tolerance && __builtin_fabsf(event->y - 200) <= tolerance);
    event = window_find_event(PlatformEventKind::Scroll, "scroll gesture ends");
    CHECK(event != nullptr && event->scroll_phase == ScrollPhase::End);
    event = window_find_event(PlatformEventKind::Scroll, "momentum after the gesture");
    CHECK(event != nullptr && event->scroll_phase == ScrollPhase::Momentum && event->delta_y == -12 * scale_factor);
    event = window_find_event(PlatformEventKind::Scroll, "wheel with notches, deltas in rows");
    CHECK(event != nullptr && event->scroll_phase == ScrollPhase::Single && event->is_delta_in_rows && event->delta_y == 3);

    PlatformTestInput leave = {};
    leave.kind = PlatformTestInputKind::PointerLeave;
    window_send(leave);
    window_collect_events(start_nanoseconds, 0.0);
    CHECK(window_find_event(PlatformEventKind::PointerLeave, "the pointer leaves the window") != nullptr);

    // Quit from the menu: the request is pending until it is answered, then the next one arrives.
    window_send(key_input(KEY_CODE_Q, MODIFIER_COMMAND, "q"));
    window_send(key_input(KEY_CODE_Q, MODIFIER_COMMAND, "q"));
    window_collect_events(start_nanoseconds, 0.05);
    CHECK(window_find_event(PlatformEventKind::QuitRequest, "Command+Q as QuitRequest") != nullptr);
    bool has_second_request = false;
    for (uint32_t index = seen_event_search_start; index < seen_event_count; index += 1) {
        has_second_request = has_second_request || seen_events[index].event.kind == PlatformEventKind::QuitRequest;
    }
    CHECK(!has_second_request);
    window_refuse_quit_request();
    window_send(key_input(KEY_CODE_Q, MODIFIER_COMMAND, "q"));
    window_collect_events(start_nanoseconds, 0.05);
    CHECK(window_find_event(PlatformEventKind::QuitRequest, "a QuitRequest again after the first was refused") != nullptr);
    window_refuse_quit_request();

    // Quit as the Dock and a logout ask for it. The event travels through the system.
    for (uint32_t round = 0; round < 2; round += 1) {
        PlatformTestInput quit = {};
        quit.kind = PlatformTestInputKind::QuitEvent;
        window_send(quit);
        uint64_t wait_start = time_now_nanoseconds();
        const PlatformEvent *quit_request = nullptr;
        while (quit_request == nullptr && seconds_since(wait_start) < TEST_WINDOW_PATIENCE_SECONDS) {
            window_collect_events(start_nanoseconds, 0.05);
            for (uint32_t index = seen_event_search_start; index < seen_event_count && quit_request == nullptr; index += 1) {
                if (seen_events[index].event.kind == PlatformEventKind::QuitRequest)
                    quit_request = &seen_events[index].event;
            }
        }
        CHECK(window_find_event(PlatformEventKind::QuitRequest,
                                "the quit Apple event as QuitRequest; refused, the process goes on") != nullptr);
        window_refuse_quit_request();
    }

    // The signals that would end the process ask as the menu does. Each is sent to this process
    // alone, which has replaced what the signal would do; should the request not come, the
    // process is still there to say so.
    for (uint32_t signal_index = 0; signal_index < QUIT_SIGNAL_COUNT; signal_index += 1) {
        if (is_quit_signal_ignored[signal_index]) {
            printf("  NOT JUDGED: %s as QuitRequest, because the process was started with that signal ignored and it stays "
                   "so\n",
                   QUIT_SIGNAL_NAMES[signal_index]);
            continue;
        }
        test_window_stage.store("a signal was to become a QuitRequest");
        printf("  %s is sent to this process\n", QUIT_SIGNAL_NAMES[signal_index]);
        kill(getpid(), QUIT_SIGNALS[signal_index]);
        uint64_t wait_start = time_now_nanoseconds();
        const PlatformEvent *quit_request = nullptr;
        while (quit_request == nullptr && seconds_since(wait_start) < TEST_WINDOW_PATIENCE_SECONDS) {
            window_collect_events(start_nanoseconds, 0.05);
            for (uint32_t index = seen_event_search_start; index < seen_event_count && quit_request == nullptr; index += 1) {
                if (seen_events[index].event.kind == PlatformEventKind::QuitRequest)
                    quit_request = &seen_events[index].event;
            }
        }
        CHECK(window_find_event(PlatformEventKind::QuitRequest, "the signal as QuitRequest; refused, the process goes on") !=
              nullptr);
        window_refuse_quit_request();
        // One signal is one request.
        window_collect_events(start_nanoseconds, 0.0);
        bool has_another_request = false;
        for (uint32_t index = seen_event_search_start; index < seen_event_count; index += 1) {
            has_another_request = has_another_request || seen_events[index].event.kind == PlatformEventKind::QuitRequest;
        }
        CHECK(!has_another_request);
    }
}

static void window_check_clipboard() {
    printf("window check: clipboard on a private pasteboard\n");
    Arena text_arena = arena_create(1 << 20);
    String text = {};
    platform_test_use_private_clipboard({});
    CHECK(platform_read_clipboard_text(&text_arena, &text) == ClipboardResult::Empty);
    String other = string_literal("from another application \xF0\x9F\x99\x82\r\ne\xCC\x81");
    platform_test_use_private_clipboard(other);
    CHECK(platform_read_clipboard_text(&text_arena, &text) == ClipboardResult::Ok);
    CHECK(string_equals(text, other));
    String invalid = string_literal("cut \xFF\xFE \xC3 text \0 end");
    CHECK(platform_write_clipboard_text(invalid) == ClipboardResult::Ok);
    CHECK(platform_read_clipboard_text(&text_arena, &text) == ClipboardResult::Ok);
    CHECK(string_equals(text, invalid));
    CHECK(platform_write_clipboard_text({}) == ClipboardResult::Ok);
    CHECK(platform_read_clipboard_text(&text_arena, &text) == ClipboardResult::Ok && text.size == 0);
    // An arena with sixteen bytes left has no room for the bytes cx wrote, nor for another
    // application's text, and stays as it was.
    Arena small_arena = arena_create(1 << 14);
    CHECK(arena_allocate(&small_arena, small_arena.reserved_size - 16, 1) != nullptr);
    uint64_t small_arena_used_size = small_arena.used_size;
    CHECK(platform_write_clipboard_text(string_literal("a text that needs more room than sixteen bytes")) ==
          ClipboardResult::Ok);
    CHECK(platform_read_clipboard_text(&small_arena, &text) == ClipboardResult::TooLarge);
    CHECK(text.size == 0 && small_arena.used_size == small_arena_used_size);
    // Another application replaces what cx wrote: its text is read, not the bytes cx kept.
    platform_test_use_private_clipboard(string_literal("replaced by another application"));
    CHECK(platform_read_clipboard_text(&small_arena, &text) == ClipboardResult::TooLarge);
    CHECK(text.size == 0 && small_arena.used_size == small_arena_used_size);
    CHECK(platform_read_clipboard_text(&text_arena, &text) == ClipboardResult::Ok);
    CHECK(string_equals(text, string_literal("replaced by another application")));
    arena_destroy(&small_arena);
    arena_destroy(&text_arena);
}

// The times of the frames of one part of the window check, in the order they were rendered.
struct FrameLog {
    uint64_t *frame_times;    // from the return of one platform_render to the return of the next
    uint64_t *render_times;   // inside platform_render
    uint32_t count;
};

static FrameLog frame_log_create() {
    FrameLog log = {};
    log.frame_times = arena_allocate_array<uint64_t>(&arena, WINDOW_FRAME_LIMIT);
    log.render_times = arena_allocate_array<uint64_t>(&arena, WINDOW_FRAME_LIMIT);
    return log;
}

// Prints the log and checks that the frames were paced: neither as fast as the loop can spin nor
// held up. Sorts the log.
static void frame_log_report(FrameLog *log, const char *what) {
    printf("window check: %u frames %s; time from frame to frame in ms:\n", log->count, what);
    for (uint32_t index = 0; index < log->count; index += 1) {
        printf("%s%6.2f%s", index % 16 == 0 ? "  " : "", (double)log->frame_times[index] / 1.0e6,
               index % 16 == 15 || index + 1 == log->count ? "\n" : "");
    }
    CHECK(log->count > 2);
    if (log->count == 0) return;
    uint64_t frame_time = median(log->frame_times, log->count);
    uint64_t render_time = median(log->render_times, log->count);
    printf(
        "window check: %s: median time from frame to frame %.2f ms (shortest %.2f, longest %.2f); inside platform_render median %.2f ms "
        "(shortest %.2f, longest %.2f)\n",
        what, (double)frame_time / 1.0e6, (double)log->frame_times[0] / 1.0e6,
        (double)log->frame_times[log->count - 1] / 1.0e6, (double)render_time / 1.0e6, (double)log->render_times[0] / 1.0e6,
        (double)log->render_times[log->count - 1] / 1.0e6);
    CHECK(frame_time > 1000000 && frame_time < 250000000);
    // No call waits for a drawable that the system withholds for as long as a second.
    CHECK(log->render_times[log->count - 1] < 250000000);
}

static void window_send_kind(PlatformTestInputKind kind) {
    PlatformTestInput input = {};
    input.kind = kind;
    platform_test_send_input(&input);
}

static void *window_loop_run(void *) {
    pthread_setname_np("cx main loop");
    DrawList list = {};
    list.instances = array_create<DrawInstance>(1024);
    list.batches = array_create<DrawBatch>(16);
    FrameLog visible_log = frame_log_create();
    FrameLog hidden_log = frame_log_create();
    uint32_t frame_count = 0;

    uint64_t start = time_now_nanoseconds();
    printf("window check: events\n");
    test_window_stage.store("the first window was to deliver its first events");
    uint32_t event_count = window_collect_events(start, TEST_WINDOW_PATIENCE_SECONDS);
    CHECK(event_count >= 1 && events[0].kind == PlatformEventKind::WindowResize);
    if (event_count == 0) {
        printf("  NOT reached: the first events of the window within %.0f s\n", TEST_WINDOW_PATIENCE_SECONDS);
        array_destroy(&list.instances);
        array_destroy(&list.batches);
        platform_stop_system_loop();
        return nullptr;
    }
    test_window_stage.store("the first window drew frames and was fed input");
    WindowState state = platform_window_state();
    printf(
        "window check: state %u x %u pixels, scale %.2f, focused %d, full screen %d, window buttons %.1f, title strip %.1f, corner radius %.1f\n",
        state.width, state.height, (double)state.scale_factor, state.is_focused, state.is_fullscreen,
        (double)state.window_buttons_width, (double)state.title_strip_height, (double)state.corner_radius);
    CHECK(state.width > 0 && state.height > 0 && state.scale_factor >= 1.0f);
    CHECK(events[0].width == state.width && events[0].height == state.height &&
          events[0].scale_factor == state.scale_factor);
    CHECK(state.window_buttons_width > 0 && state.title_strip_height > 0 && state.corner_radius > 0 && !state.is_fullscreen);

    // Whether frames are drawn must not depend on what else is on the user's screen.
    window_send_kind(PlatformTestInputKind::VisibilityAssume);
    platform_set_window_title(string_literal("cx platform test \xE2\x9C\x93"));
    platform_set_window_is_dark(true);
    platform_set_pointer_shape(PointerShape::TextBeam);
    platform_set_text_input_rectangle({100, 100, 2, 32});
    Rectangle drag_rectangle = {0, 0, (float)state.width, state.title_strip_height};
    platform_set_window_drag_rectangles(&drag_rectangle, 1);
    uint8_t *pixels = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    CHECK(!platform_read_frame(&arena, &pixels, &width, &height));
    CHECK(!platform_save_frame(string_literal("/nonexistent-cx-test-directory/frame.png")));

    // What happens when, in seconds from the start.
    constexpr double INPUT_SECONDS = 0.5;
    constexpr double CLIPBOARD_SECONDS = 1.0;
    constexpr double RESIZE_SECONDS = 1.4;
    constexpr double HIDE_SECONDS = 1.9;
    constexpr double SHOW_SECONDS = 2.4;
    uint32_t step_count = 0;
    bool is_hidden = false;
    uint32_t resize_frame_index = 0;
    uint32_t shown_frame_index = 0;
    bool was_focused = false;
    uint64_t hidden_drawn_frame_count = 0;
    uint64_t shown_drawn_frame_count = 0;
    uint64_t previous_frame_nanoseconds = time_now_nanoseconds();
    while (seconds_since(start) < WINDOW_CHECK_SECONDS) {
        window_collect_events(start, 0.0);
        state = platform_window_state();
        // The test pattern: a moving bar, so that every frame differs from the one before.
        array_clear(&list.instances);
        array_clear(&list.batches);
        list.width = (float)state.width;
        list.height = (float)state.height;
        DrawBatch *batch = array_append(&list.batches);
        batch->clip = {0, 0, (float)state.width, (float)state.height};
        Rectangle rectangles[3] = {
            {0, 0, (float)state.width, state.title_strip_height},
            {(float)((frame_count * 8) % maximum(state.width, 1u)), 100, 40, (float)state.height - 200},
            {20, (float)state.height - 60, (float)state.width - 40, 40}};
        Color colors[3] = {{60, 60, 70, 255}, {220, 50, 47, 255}, {133, 153, 0, 160}};
        for (uint32_t index = 0; index < 3; index += 1) {
            DrawInstance *instance = array_append(&list.instances);
            *instance = {rectangles[index].x, rectangles[index].y, rectangles[index].width, rectangles[index].height, 0, 0,
                         colors[index],       DrawKind::Rectangle};
        }
        batch->instance_count = 3;
        uint64_t render_start = time_now_nanoseconds();
        platform_render(&list, nullptr, {30, 30, 40, 255});
        uint64_t now = time_now_nanoseconds();
        FrameLog *log = is_hidden ? &hidden_log : &visible_log;
        if (log->count < WINDOW_FRAME_LIMIT) {
            log->frame_times[log->count] = now - previous_frame_nanoseconds;
            log->render_times[log->count] = now - render_start;
            log->count += 1;
        }
        frame_count += 1;
        previous_frame_nanoseconds = now;

        double seconds = seconds_since(start);
        if (step_count == 0 && seconds > INPUT_SECONDS) {
            window_check_input(start, state.scale_factor);
        } else if (step_count == 1 && seconds > CLIPBOARD_SECONDS) {
            window_check_clipboard();
        } else if (step_count == 2 && seconds > RESIZE_SECONDS) {
            resize_frame_index = visible_log.count;
            printf("window check: the window's content becomes 900 x 500 points\n");
            PlatformTestInput resize = {};
            resize.kind = PlatformTestInputKind::WindowSize;
            resize.x = 900;
            resize.y = 500;
            platform_test_send_input(&resize);
            seen_event_search_start = seen_event_count;
        } else if (step_count == 3 && seconds > HIDE_SECONDS) {
            printf("window check: the window leaves the screen\n");
            was_focused = platform_window_state().is_focused;
            window_send_kind(PlatformTestInputKind::WindowHide);
            is_hidden = true;
            hidden_drawn_frame_count = platform_test_drawn_frame_count();
        } else if (step_count == 4 && seconds > SHOW_SECONDS) {
            uint64_t drawn_frame_count = platform_test_drawn_frame_count();
            printf("window check: %u calls of platform_render while the window was off the screen drew %llu frames\n",
                   hidden_log.count, (unsigned long long)(drawn_frame_count - hidden_drawn_frame_count));
            CHECK(hidden_log.count > 0 && drawn_frame_count == hidden_drawn_frame_count);
            printf("window check: the window is shown again\n");
            window_send_kind(PlatformTestInputKind::WindowShow);
            is_hidden = false;
            shown_drawn_frame_count = platform_test_drawn_frame_count();
            shown_frame_index = visible_log.count;
        } else {
            continue;
        }
        step_count += 1;
        previous_frame_nanoseconds = time_now_nanoseconds();
    }
    window_collect_events(start, 0.0);
    CHECK(step_count == 5);
    const PlatformEvent *resize_event =
        window_find_event(PlatformEventKind::WindowResize, "WindowResize after the window changed its size");
    state = platform_window_state();
    CHECK(resize_event != nullptr && resize_event->width == (uint32_t)(900 * state.scale_factor) &&
          resize_event->height == (uint32_t)(500 * state.scale_factor));
    CHECK(state.width == (uint32_t)(900 * state.scale_factor) && state.height == (uint32_t)(500 * state.scale_factor));

    uint64_t drawn_frame_count = platform_test_drawn_frame_count();
    printf(
        "window check: %u calls of platform_render in %.2f s drew %llu frames; of the calls while the window is on the screen, the one "
        "at index %u is the first after the resize and the one at index %u the first after the window was shown again\n",
        frame_count, seconds_since(start), (unsigned long long)drawn_frame_count, resize_frame_index, shown_frame_index);
    // Every call while the window is on the screen draws at most one frame, and the frame of the
    // last call is presented again when the window returns. A window that got the focus, which it
    // does not when the user works in another application, has nothing above it, and all calls draw
    // but the few whose drawable did not come in time.
    CHECK(drawn_frame_count <= (uint64_t)visible_log.count + 2);
    static PlatformTestWindow window;
    platform_test_read_window(&window);
    if (!window.has_display || window.is_display_asleep || !window.is_shown) {
        printf("window check: NOT JUDGED: that nearly every call drew a frame, because %s\n",
               !window.has_display
                   ? "the window is on no display"
                   : (window.is_display_asleep ? "the display is asleep" : "the system does not show the window"));
    } else if (!was_focused) {
        printf("window check: NOT JUDGED: that nearly every call drew a frame, because the window did not get the focus and "
               "the system "
               "may have withheld frames from it\n");
    } else {
        CHECK(drawn_frame_count > shown_drawn_frame_count && drawn_frame_count + 16 >= visible_log.count);
    }
    frame_log_report(&visible_log, "while the window is on the screen");
    frame_log_report(&hidden_log, "while the window is off the screen");

    // What the system itself says about the window, for the log only: it depends on what else is
    // on the user's screen.
    window_send_kind(PlatformTestInputKind::VisibilityObserve);
    uint64_t observed_frame_count = platform_test_drawn_frame_count();
    for (uint32_t index = 0; index < 10; index += 1) platform_render(&list, nullptr, {30, 30, 40, 255});
    printf(
        "window check: with the visibility the system reports (the window %s the focus), 10 calls of platform_render drew %llu frames\n",
        platform_window_state().is_focused ? "has" : "does not have",
        (unsigned long long)(platform_test_drawn_frame_count() - observed_frame_count));
    array_destroy(&list.instances);
    array_destroy(&list.batches);
    platform_stop_system_loop();
    return nullptr;
}

// Whether the window has the title `title`.
static bool window_has_title(String title) {
    static PlatformTestWindow window;
    platform_test_read_window(&window);
    return string_equals(title, {window.title, window.title_size});
}

// A title reaches the window on the first thread some time after the call that set it.
static bool window_title_becomes(String title, bool should_exist) {
    uint64_t start = time_now_nanoseconds();
    while (window_has_title(title) != should_exist && seconds_since(start) < TEST_WINDOW_PATIENCE_SECONDS)
        sleep_nanoseconds(5000000);
    return window_has_title(title) == should_exist;
}

static uint32_t thread_count_named(const char *name) {
    thread_act_array_t threads = nullptr;
    mach_msg_type_number_t thread_count = 0;
    if (task_threads(mach_task_self(), &threads, &thread_count) != KERN_SUCCESS) return UINT32_MAX;
    uint32_t named_count = 0;
    for (mach_msg_type_number_t index = 0; index < thread_count; index += 1) {
        char thread_name[64] = "";
        pthread_t thread = pthread_from_mach_thread_np(threads[index]);
        if (thread != nullptr && pthread_getname_np(thread, thread_name, sizeof(thread_name)) == 0 &&
            strcmp(thread_name, name) == 0)
            named_count += 1;
        mach_port_deallocate(mach_task_self(), threads[index]);
    }
    vm_deallocate(mach_task_self(), (vm_address_t)threads, thread_count * sizeof(thread_act_t));
    return named_count;
}

static uint64_t memory_footprint_size() {
    task_vm_info_data_t info = {};
    mach_msg_type_number_t info_count = TASK_VM_INFO_COUNT;
    return task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &info_count) == KERN_SUCCESS ? info.phys_footprint
                                                                                                      : 0;
}

static uint32_t descriptor_count() {
    uint32_t count = 0;
    int32_t descriptor_limit = getdtablesize();
    for (int32_t descriptor = 0; descriptor < descriptor_limit; descriptor += 1) {
        if (fcntl(descriptor, F_GETFD) != -1) count += 1;
    }
    return count;
}

// The main loop of a second platform with a window in the same process. It draws nothing, so its
// window never comes to the screen.
static void *window_second_loop_run(void *) {
    pthread_setname_np("cx main loop");
    uint64_t start = time_now_nanoseconds();
    printf("window check: a second platform in the same process\n");
    // AppKit finished launching during the first platform and does not say so again.
    test_window_stage.store("a second platform in the same process was to deliver its first events");
    uint32_t event_count = window_collect_events(start, TEST_WINDOW_PATIENCE_SECONDS);
    WindowState state = platform_window_state();
    CHECK(event_count >= 1 && events[0].kind == PlatformEventKind::WindowResize);
    if (event_count == 0) {
        printf("  NOT reached: the first events of the second platform within %.0f s\n", TEST_WINDOW_PATIENCE_SECONDS);
        platform_stop_system_loop();
        return nullptr;
    }
    test_window_stage.store("the second window was given titles and asked to quit");
    CHECK(events[0].width == state.width && events[0].height == state.height && state.width > 0 && state.height > 0);
    CHECK(thread_count_named("cx drawable") == 1);

    // The title the platform was created with is the one a later title is compared with.
    uint8_t long_title_bytes[2 * PLATFORM_TITLE_SIZE_LIMIT];
    for (uint64_t index = 0; index < sizeof(long_title_bytes); index += 1)
        long_title_bytes[index] = (uint8_t)"\xE4\xBD\xA0"[index % 3];
    String long_title = {long_title_bytes, sizeof(long_title_bytes)};
    String first_title = string_literal("cx platform test, second");
    CHECK(window_has_title(first_title));
    platform_set_window_title({});
    bool is_title_replaced = window_title_becomes(first_title, false);
    CHECK(is_title_replaced);
    printf("  %s: an empty title replaces the one the platform was created with\n",
           is_title_replaced ? "reached" : "NOT reached");
    platform_set_window_title(long_title);
    // 1024 bytes hold 341 code points of three bytes and one byte of the next, which is left out.
    bool is_title_cut = window_title_becomes({long_title.data, 1023}, true);
    CHECK(is_title_cut);
    printf("  %s: a title of 2048 bytes is cut to 1023, between code points\n", is_title_cut ? "reached" : "NOT reached");
    platform_set_window_title(string_literal("b\xFFye"));
    bool is_title_sanitized = window_title_becomes(string_literal("b\xEF\xBF\xBDye"), true);
    CHECK(is_title_sanitized);
    printf("  %s: a byte of a title that is not UTF-8 is shown as U+FFFD\n", is_title_sanitized ? "reached" : "NOT reached");

    // The quit Apple event finds the handler of this platform, not the one of the first.
    seen_event_search_start = seen_event_count;
    window_send_kind(PlatformTestInputKind::QuitEvent);
    const PlatformEvent *quit_request = nullptr;
    uint64_t wait_start = time_now_nanoseconds();
    while (quit_request == nullptr && seconds_since(wait_start) < TEST_WINDOW_PATIENCE_SECONDS) {
        window_collect_events(start, 0.05);
        for (uint32_t index = seen_event_search_start; index < seen_event_count && quit_request == nullptr; index += 1) {
            if (seen_events[index].event.kind == PlatformEventKind::QuitRequest) quit_request = &seen_events[index].event;
        }
    }
    CHECK(window_find_event(PlatformEventKind::QuitRequest, "the quit Apple event as QuitRequest of the second platform") !=
          nullptr);
    window_refuse_quit_request();
    platform_stop_system_loop();
    return nullptr;
}

// What the main loop of a platform does before it stops the system loop. Only Draw brings a window
// to the screen; behind its last frame the drawable thread has been asked for the next drawable,
// which is how the platform is then destroyed.
enum struct BriefLoopKind : uint8_t {
    Stop,
    Draw,
    Rest,   // for a second
};

static std::atomic<uint64_t> brief_drawn_frame_count;
// Whether a platform that drew had a display that takes frames.
static std::atomic<bool> has_brief_display;

static void *window_brief_loop_run(void *argument) {
    BriefLoopKind kind = *(const BriefLoopKind *)argument;
    uint32_t event_count = platform_wait_events(events, EVENT_CAPACITY, TEST_WINDOW_PATIENCE_SECONDS);
    CHECK(event_count >= 1 && events[0].kind == PlatformEventKind::WindowResize);
    if (event_count == 0) printf("window check: NOT reached: the first events of a platform that is destroyed at once\n");
    if (kind == BriefLoopKind::Draw && event_count > 0) {
        WindowState state = platform_window_state();
        window_send_kind(PlatformTestInputKind::VisibilityAssume);
        DrawList list = {};
        list.instances = array_create<DrawInstance>(16);
        list.batches = array_create<DrawBatch>(16);
        list.width = (float)state.width;
        list.height = (float)state.height;
        DrawBatch *batch = array_append(&list.batches);
        batch->clip = {0, 0, (float)state.width, (float)state.height};
        *array_append(&list.instances) = {40, 40, (float)state.width - 80, (float)state.height - 80,
                                          0,  0,  {38, 139, 210, 255},     DrawKind::Rectangle};
        batch->instance_count = 1;
        uint64_t drawn_frame_count = platform_test_drawn_frame_count();
        for (uint32_t frame = 0; frame < 6; frame += 1) platform_render(&list, nullptr, {30, 30, 40, 255});
        brief_drawn_frame_count.fetch_add(platform_test_drawn_frame_count() - drawn_frame_count);
        static PlatformTestWindow window;
        platform_test_read_window(&window);
        if (window.has_display && !window.is_display_asleep) has_brief_display.store(true);
        array_destroy(&list.instances);
        array_destroy(&list.batches);
    }
    if (kind == BriefLoopKind::Rest) sleep_nanoseconds(1000000000);
    platform_stop_system_loop();
    return nullptr;
}

// A real window: the first thread sits in the system loop while a second one runs the main loop
// for three seconds, draws every frame and is fed input.
static void test_window() {
    uint64_t arena_mark = arena.used_size;
    seen_events = arena_allocate_array<SeenEvent>(&arena, SEEN_EVENT_LIMIT);
    seen_event_count = 0;
    for (uint32_t signal_index = 0; signal_index < QUIT_SIGNAL_COUNT; signal_index += 1) {
        struct sigaction action = {};
        is_quit_signal_ignored[signal_index] =
            sigaction(QUIT_SIGNALS[signal_index], nullptr, &action) == 0 && action.sa_handler == SIG_IGN;
    }
    test_window_stage.store("the first window was made");
    test_window_watchdog_begin(WINDOW_TEST_SECONDS_LIMIT);
    PlatformOptions options = {};
    options.window_title = string_literal("cx platform test");
    uint64_t start = time_now_nanoseconds();
    uint64_t footprint_start = memory_footprint_size();
    CHECK(platform_create(&options));
    printf("window check: platform_create with a window took %.1f ms\n", seconds_since(start) * 1.0e3);
    pthread_t thread;
    CHECK(pthread_create(&thread, nullptr, window_loop_run, nullptr) == 0);
    platform_run_system_loop();
    printf("window check: the system loop returned after %.2f s\n", seconds_since(start));
    pthread_join(thread, nullptr);
    test_platform_destroy();
    printf("window check: destroyed after %.2f s; memory footprint %.1f MB before platform_create, %.1f MB now\n",
           seconds_since(start), (double)footprint_start / 1048576.0, (double)memory_footprint_size() / 1048576.0);
    CHECK(thread_count_named("cx drawable") == 0);

    options.window_title = string_literal("cx platform test, second");
    CHECK(platform_create(&options));
    CHECK(pthread_create(&thread, nullptr, window_second_loop_run, nullptr) == 0);
    platform_run_system_loop();
    pthread_join(thread, nullptr);
    test_platform_destroy();
    CHECK(thread_count_named("cx drawable") == 0);
    printf("window check: the second platform is destroyed after %.2f s\n", seconds_since(start));

    // More of them: what one leaves behind adds up. Most never draw and so never come to the
    // screen; two are destroyed right behind a frame.
    constexpr uint32_t BRIEF_PLATFORM_COUNT = 8;
    test_window_stage.store("more platforms with a window were created and destroyed");
    uint64_t footprint_before = memory_footprint_size();
    uint32_t descriptor_count_before = descriptor_count();
    double longest_destroy_seconds = 0.0;
    for (uint32_t index = 0; index <= BRIEF_PLATFORM_COUNT; index += 1) {
        // The system lets the drawables of a closed window go some time later, while the first
        // thread's run loop runs: the last platform gives it that time.
        BriefLoopKind kind = index == BRIEF_PLATFORM_COUNT ? BriefLoopKind::Rest
                                                           : (index % 4 == 3 ? BriefLoopKind::Draw : BriefLoopKind::Stop);
        if (kind == BriefLoopKind::Rest) {
            printf(
                "window check: %u more platforms with a window, two of which drew %llu frames: memory footprint %.1f MB -> %.1f MB right "
                "behind the last platform_destroy, the longest of which took %.1f ms\n",
                BRIEF_PLATFORM_COUNT, (unsigned long long)brief_drawn_frame_count.load(),
                (double)footprint_before / 1048576.0, (double)memory_footprint_size() / 1048576.0,
                longest_destroy_seconds * 1.0e3);
        }
        CHECK(platform_create(&options));
        CHECK(pthread_create(&thread, nullptr, window_brief_loop_run, &kind) == 0);
        platform_run_system_loop();
        pthread_join(thread, nullptr);
        uint64_t destroy_start = time_now_nanoseconds();
        test_platform_destroy();
        longest_destroy_seconds = maximum(longest_destroy_seconds, seconds_since(destroy_start));
    }
    uint64_t footprint_after = memory_footprint_size();
    uint32_t descriptor_count_after = descriptor_count();
    printf(
        "window check: after one more platform whose system loop ran for a second: memory footprint %.1f MB, file descriptors %u -> %u, "
        "%u drawable threads left, all destroyed after %.2f s\n",
        (double)footprint_after / 1048576.0, descriptor_count_before, descriptor_count_after,
        thread_count_named("cx drawable"), seconds_since(start));
    CHECK(thread_count_named("cx drawable") == 0);
    if (has_brief_display.load()) {
        CHECK(brief_drawn_frame_count.load() >= 1);
    } else {
        printf("window check: NOT JUDGED: that a platform that is destroyed behind its frames drew one, because no display "
               "takes frames\n");
    }
    // Less than one drawable of the window.
    CHECK(footprint_after < footprint_before + (12ull << 20));
    CHECK(descriptor_count_after < descriptor_count_before + BRIEF_PLATFORM_COUNT);
    test_window_watchdog_end();
    printf("window check: the test had its windows for %.2f s\n", seconds_since(start));
    arena_rewind(&arena, arena_mark);
}

int main() {
    arena = arena_create(1ull << 30);
    events = arena_allocate_array<PlatformEvent>(&arena, EVENT_CAPACITY);
    // The watch tests count what the system reports: no watch is answered late, which would add the
    // change of its whole directory. tests/test_platform_watch_start.cpp has the late answers.
    platform_test_set_watch_start_wait(UINT64_MAX);

    if (test_window_is_wanted("platform_events")) {
        String user_directory = test_user_directory_create(&arena);
        test_window();
        test_directory_remove(user_directory);
    } else {
        test_first_events();
        test_timeouts();
        test_wake();
        test_event_capacity();
        test_queue_rules();
        test_queue_random();
        test_queue_partial_deliveries();
        test_clipboard();
        test_key_names();
        test_key_names_by_rules();
        test_watch_change_rules();
        test_watch_changes();
        test_watch_root_changes();
        test_watch_limit();
        test_watch_reuse();
    }

    arena_destroy(&arena);
    return test_finish("platform_events");
}
