#include <cstdio>
#include <cstdlib>
#include <pthread.h>

#include "base/string.h"
#include "platform/platform.h"
#include "platform/platform_test.h"
#include "platform_test_helpers.h"
#include "test.h"

// The pacing of frames in a real window, measured against the display: while every frame differs
// from the one before, the display is given one frame per refresh, and while nothing changes it is
// given none. The window runs only with CX_TEST_WINDOW set. Unlike every other test this one judges
// the clock, with margins that only a defect passes; where the system does not show the window it
// says that it could not judge. How the times are judged is tested without a window, on times that
// the test makes up.

constexpr uint32_t EVENT_CAPACITY = 2 * PLATFORM_EVENT_LIMIT;
// How long the system may take to show the window.
constexpr double SHOWN_SECONDS_LIMIT = 3.0;
// Frames that are not measured: the window comes to the screen during the first ones.
constexpr uint32_t WARM_UP_FRAME_COUNT = 30;
// What is measured: this many frames, or as many as there are in MEASURED_SECONDS_LIMIT.
constexpr uint32_t MEASURED_FRAME_COUNT = 300;
constexpr double MEASURED_SECONDS_LIMIT = 3.5;
constexpr double IDLE_SECONDS = 0.5;
// The whole test, with the time the system takes to make and to close the window.
constexpr double TEST_SECONDS_LIMIT = 15.0;

static Arena arena;
static PlatformEvent *events;
static DrawList list;

static double seconds_since(uint64_t start_nanoseconds) {
    return (double)(time_now_nanoseconds() - start_nanoseconds) / 1.0e9;
}

static void sort(uint64_t *values, uint32_t count) {
    for (uint32_t index = 1; index < count; index += 1) {
        uint64_t value = values[index];
        uint32_t position = index;
        for (; position > 0 && values[position - 1] > value; position -= 1) values[position] = values[position - 1];
        values[position] = value;
    }
}

static double milliseconds(uint64_t nanoseconds) {
    return (double)nanoseconds / 1.0e6;
}

// One frame that differs from the one before: a bar that moves.
static void frame_render(uint32_t frame_index) {
    WindowState state = platform_window_state();
    array_clear(&list.instances);
    array_clear(&list.batches);
    list.width = (float)state.width;
    list.height = (float)state.height;
    DrawBatch *batch = array_append(&list.batches);
    batch->clip = {0, 0, (float)state.width, (float)state.height};
    batch->instance_count = 1;
    DrawInstance *instance = array_append(&list.instances);
    *instance = {(float)((frame_index * 8) % maximum(state.width, 1u)),
                 0,
                 40,
                 (float)state.height,
                 0,
                 0,
                 {220, 50, 47, 255},
                 DrawKind::Rectangle};
    platform_render(&list, nullptr, {30, 30, 40, 255});
}

// What the times at which the display was given its frames say against a refresh interval.
struct PacingVerdict {
    double frames_per_second;
    uint64_t longest_gap_nanoseconds;
    // One frame per refresh: a tenth more or fewer is a defect, and so is a display that waits more
    // than three refreshes for a frame.
    bool is_rate_low;
    bool is_rate_high;
    bool is_gap_long;
};

// `present_times` are in their order, and there are at least two.
static PacingVerdict pacing_judge(const uint64_t *present_times, uint32_t present_count, double rate) {
    PacingVerdict verdict = {};
    for (uint32_t index = 1; index < present_count; index += 1) {
        verdict.longest_gap_nanoseconds =
            maximum(verdict.longest_gap_nanoseconds, present_times[index] - present_times[index - 1]);
    }
    verdict.frames_per_second =
        (double)(present_count - 1) * 1.0e9 / (double)(present_times[present_count - 1] - present_times[0]);
    verdict.is_rate_low = verdict.frames_per_second < rate * 0.9;
    verdict.is_rate_high = verdict.frames_per_second > rate * 1.1;
    verdict.is_gap_long = (double)verdict.longest_gap_nanoseconds > 3.0e9 / rate;
    return verdict;
}

// The rate the frames are judged against: that of the display's current mode where the system
// names one. A display whose highest rate is above that of its mode refreshes as often as the mode
// says.
static double pacing_rate(const PlatformTestWindow *window) {
    return window->mode_frames_per_second >= 1.0 ? window->mode_frames_per_second : (double)window->frames_per_second;
}

// The times of the frames of the display, as the measuring loop collects them.
struct PacingFrames {
    uint64_t *present_times;
    uint32_t present_count;
    uint32_t capacity;
    uint32_t late_count; // given to the display by platform_wait_events
};

// What one pass of the measuring loop adds: first the frames that its platform_wait_events gave
// the display, then the frame of its platform_render. A frame that got no drawable within its call
// is given to the display by the next platform_wait_events, which keeps no time of it:
// `wait_end_nanoseconds`, when that call returned, stands for it. `drawn_frame_count_before` and
// `drawn_frame_count` are platform_test_drawn_frame_count before and behind that call.
static void pacing_frames_add(PacingFrames *frames, uint64_t drawn_frame_count_before, uint64_t drawn_frame_count,
                              uint64_t wait_end_nanoseconds, const PlatformTestFrameTimes *frame_times) {
    for (uint64_t count = drawn_frame_count_before; count < drawn_frame_count && frames->present_count < frames->capacity;
         count += 1) {
        frames->present_times[frames->present_count] = wait_end_nanoseconds;
        frames->present_count += 1;
        frames->late_count += 1;
    }
    if (frame_times->is_presented && frames->present_count < frames->capacity) {
        frames->present_times[frames->present_count] = frame_times->present_nanoseconds;
        frames->present_count += 1;
    }
}

static void test_judgement() {
    constexpr uint32_t COUNT = 300;
    constexpr uint64_t INTERVAL = 1000000000ull / 120;
    static uint64_t times[2 * COUNT];
    uint64_t random_state = 0x9ace;

    // One frame per refresh, each up to a millisecond early or late.
    for (uint32_t index = 0; index < COUNT; index += 1)
        times[index] = 5000000000ull + index * INTERVAL + random_next(&random_state) % 2000000;
    PacingVerdict verdict = pacing_judge(times, COUNT, 120.0);
    CHECK(!verdict.is_rate_low && !verdict.is_rate_high && !verdict.is_gap_long);
    CHECK(verdict.frames_per_second > 119.0 && verdict.frames_per_second < 121.0);

    // Every second refresh without a frame, and two frames per refresh.
    for (uint32_t index = 0; index < COUNT; index += 1) times[index] = index * 2 * INTERVAL;
    verdict = pacing_judge(times, COUNT, 120.0);
    CHECK(verdict.is_rate_low && !verdict.is_rate_high && !verdict.is_gap_long);
    CHECK(verdict.longest_gap_nanoseconds == 2 * INTERVAL);
    for (uint32_t index = 0; index < COUNT; index += 1) times[index] = index * INTERVAL / 2;
    verdict = pacing_judge(times, COUNT, 120.0);
    CHECK(!verdict.is_rate_low && verdict.is_rate_high && !verdict.is_gap_long);
    // The same frames on a display whose mode says 60 Hz are one per refresh.
    for (uint32_t index = 0; index < COUNT; index += 1) times[index] = index * 2 * INTERVAL;
    verdict = pacing_judge(times, COUNT, 60.0);
    CHECK(!verdict.is_rate_low && !verdict.is_rate_high && !verdict.is_gap_long);

    // The edges of the rate: 109 and 131 frames per second pass at 120 Hz, 107 and 133 do not.
    const uint32_t rates[4] = {109, 131, 107, 133};
    for (uint32_t rate_index = 0; rate_index < 4; rate_index += 1) {
        for (uint32_t index = 0; index < COUNT; index += 1)
            times[index] = (uint64_t)index * 1000000000ull / rates[rate_index];
        verdict = pacing_judge(times, COUNT, 120.0);
        CHECK(verdict.is_rate_low == (rates[rate_index] == 107) && verdict.is_rate_high == (rates[rate_index] == 133));
    }

    // One time of three intervals between two frames passes, a microsecond more does not.
    for (uint32_t index = 0; index < COUNT; index += 1) times[index] = (index + (index >= 100 ? 2 : 0)) * INTERVAL;
    verdict = pacing_judge(times, COUNT, 120.0);
    CHECK(!verdict.is_rate_low && !verdict.is_rate_high && !verdict.is_gap_long);
    for (uint32_t index = 100; index < COUNT; index += 1) times[index] += 1000;
    verdict = pacing_judge(times, COUNT, 120.0);
    CHECK(!verdict.is_rate_low && !verdict.is_rate_high && verdict.is_gap_long);

    // The measuring loop on a display that is a fifth of a millisecond late twice in a row: two
    // calls end at their deadline without a drawable, and the frame of each is given to the display
    // by the platform_wait_events behind it. With the times of those frames the display got one
    // frame per refresh; the frames of the calls alone are more than three intervals apart.
    constexpr uint64_t LATENESS = 200000;
    PacingFrames frames = {times, 0, 2 * COUNT, 0};
    static uint64_t call_times[COUNT];
    uint32_t call_frame_count = 0;
    uint64_t drawn_frame_count = 0;
    uint64_t now = 1000000000;
    bool is_frame_pending = false;
    for (uint32_t pass = 0; pass < COUNT; pass += 1) {
        uint64_t drawn_frame_count_before = drawn_frame_count;
        if (is_frame_pending) {
            now += LATENESS;
            drawn_frame_count += 1;
        }
        uint64_t wait_end = now;
        uint64_t drawn_frame_count_behind_wait = drawn_frame_count;
        PlatformTestFrameTimes frame_times = {};
        is_frame_pending = pass % 50 == 20 || pass % 50 == 21;
        // The call behind the two gets its drawable at the refresh that follows.
        now += pass % 50 == 22 ? INTERVAL - LATENESS : INTERVAL;
        if (!is_frame_pending) {
            frame_times.is_presented = true;
            frame_times.present_nanoseconds = now;
            drawn_frame_count += 1;
            call_times[call_frame_count++] = now;
        }
        pacing_frames_add(&frames, drawn_frame_count_before, drawn_frame_count_behind_wait, wait_end, &frame_times);
    }
    CHECK(frames.present_count == COUNT && frames.present_count == drawn_frame_count &&
          frames.late_count == 2 * (COUNT / 50));
    verdict = pacing_judge(frames.present_times, frames.present_count, 120.0);
    CHECK(!verdict.is_rate_low && !verdict.is_rate_high && !verdict.is_gap_long);
    CHECK(verdict.longest_gap_nanoseconds == INTERVAL + LATENESS);
    verdict = pacing_judge(call_times, call_frame_count, 120.0);
    CHECK(call_frame_count == COUNT - 2 * (COUNT / 50) && verdict.is_gap_long && !verdict.is_rate_low);

    // The rate that is judged against.
    PlatformTestWindow window = {};
    window.frames_per_second = 120;
    CHECK(pacing_rate(&window) == 120.0);
    window.mode_frames_per_second = 59.94;
    CHECK(pacing_rate(&window) == 59.94);
}

// Why frames cannot be judged on this display now, or null when they can.
static const char *window_obstacle(const PlatformTestWindow *window) {
    if (!window->has_display) return "the window is on no display";
    if (window->is_display_asleep) return "the display is asleep";
    if (window->frames_per_second == 0) return "the system names no refresh rate for the display";
    if (!window->is_shown) {
        return "the system does not show the window: it is covered, on another space or behind a locked screen";
    }
    return nullptr;
}

static void pacing_check() {
    // Frames are drawn only while the system shows the window, which it does some time after the
    // first frame.
    test_window_stage.store("the first frames were rendered and the window was to come to the screen");
    PlatformTestWindow window = {};
    uint32_t frame_index = 0;
    uint64_t start = time_now_nanoseconds();
    const char *obstacle = "no frame was rendered";
    while (obstacle != nullptr && seconds_since(start) < SHOWN_SECONDS_LIMIT) {
        platform_wait_events(events, EVENT_CAPACITY, 0.0);
        frame_render(frame_index);
        frame_index += 1;
        platform_test_read_window(&window);
        obstacle = window_obstacle(&window);
    }
    printf("window pacing: display %u \"%.*s\": highest refresh rate %u Hz, current mode %.2f Hz%s%s; the window %s the "
           "focus\n",
           window.display_id, (int32_t)window.display_name_size, (const char *)window.display_name, window.frames_per_second,
           window.mode_frames_per_second, window.is_display_asleep ? ", asleep" : "",
           window.is_low_power_mode ? ", the machine is in Low Power Mode" : "",
           platform_window_state().is_focused ? "has" : "does not have");
    if (obstacle != nullptr) {
        printf("window pacing: NOT JUDGED: %s\n", obstacle);
        return;
    }
    double rate = pacing_rate(&window);
    uint64_t interval = (uint64_t)(1.0e9 / rate);

    test_window_stage.store("frames that differ were rendered one after the other");
    for (uint32_t index = 0; index < WARM_UP_FRAME_COUNT; index += 1) {
        platform_wait_events(events, EVENT_CAPACITY, 0.0);
        frame_render(frame_index);
        frame_index += 1;
    }
    PacingFrames frames = {};
    frames.capacity = 2 * MEASURED_FRAME_COUNT;
    frames.present_times = arena_allocate_array<uint64_t>(&arena, frames.capacity);
    uint64_t *thread_times = arena_allocate_array<uint64_t>(&arena, MEASURED_FRAME_COUNT);
    uint64_t *drawable_waits = arena_allocate_array<uint64_t>(&arena, MEASURED_FRAME_COUNT);
    uint64_t *next_drawable_waits = arena_allocate_array<uint64_t>(&arena, MEASURED_FRAME_COUNT);
    uint32_t call_count = 0;
    uint32_t presenting_call_count = 0;
    uint64_t drawn_frame_count = platform_test_drawn_frame_count();
    start = time_now_nanoseconds();
    while (call_count < MEASURED_FRAME_COUNT && seconds_since(start) < MEASURED_SECONDS_LIMIT) {
        uint64_t thread_start = test_thread_time_nanoseconds();
        uint64_t drawn_frame_count_before = platform_test_drawn_frame_count();
        platform_wait_events(events, EVENT_CAPACITY, 0.0);
        uint64_t wait_end = time_now_nanoseconds();
        uint64_t drawn_frame_count_behind_wait = platform_test_drawn_frame_count();
        frame_render(frame_index);
        frame_index += 1;
        thread_times[call_count] = test_thread_time_nanoseconds() - thread_start;
        PlatformTestFrameTimes frame_times = {};
        platform_test_read_frame_times(&frame_times);
        pacing_frames_add(&frames, drawn_frame_count_before, drawn_frame_count_behind_wait, wait_end, &frame_times);
        drawable_waits[call_count] = frame_times.drawable_wait_nanoseconds;
        if (frame_times.is_presented) {
            next_drawable_waits[presenting_call_count] = frame_times.next_drawable_wait_nanoseconds;
            presenting_call_count += 1;
        }
        call_count += 1;
    }
    double measured_seconds = seconds_since(start);
    drawn_frame_count = platform_test_drawn_frame_count() - drawn_frame_count;

    // Nothing changes: the loop waits for events and renders nothing.
    test_window_stage.store("the loop waited for events and rendered nothing");
    uint64_t idle_drawn_frame_count = platform_test_drawn_frame_count();
    uint64_t idle_start = time_now_nanoseconds();
    for (;;) {
        // A timeout below zero would wait without an end.
        double remaining_seconds = IDLE_SECONDS - seconds_since(idle_start);
        if (remaining_seconds <= 0.0) break;
        platform_wait_events(events, EVENT_CAPACITY, remaining_seconds);
    }
    idle_drawn_frame_count = platform_test_drawn_frame_count() - idle_drawn_frame_count;

    // The system may have taken the window from the screen meanwhile.
    platform_test_read_window(&window);
    obstacle = window_obstacle(&window);
    if (obstacle != nullptr) {
        printf("window pacing: NOT JUDGED: after the frames, %s\n", obstacle);
        return;
    }

    printf("window pacing: %u calls of platform_render in %.2f s gave the display %u frames, %u of them behind the call "
           "that drew them (%llu were drawn)\n",
           call_count, measured_seconds, frames.present_count, frames.late_count, (unsigned long long)drawn_frame_count);
    CHECK(frames.present_count >= 2);
    if (frames.present_count < 2) return;
    PacingVerdict verdict = pacing_judge(frames.present_times, frames.present_count, rate);
    uint64_t longest_gap = verdict.longest_gap_nanoseconds;
    printf("window pacing: %.2f frames per second against %.2f Hz; the longest time between two frames was %.2f ms, %.2f "
           "refresh "
           "intervals of %.2f ms\n",
           verdict.frames_per_second, rate, milliseconds(longest_gap), (double)longest_gap / (double)interval,
           milliseconds(interval));
    if (verdict.is_rate_low && window.is_low_power_mode) {
        printf("window pacing: NOT JUDGED: whether that is one frame per refresh, because in Low Power Mode the system "
               "refreshes the display less often than it says\n");
    } else {
        CHECK(!verdict.is_rate_low);
    }
    CHECK(!verdict.is_rate_high);
    CHECK(!verdict.is_gap_long);

    sort(thread_times, call_count);
    sort(drawable_waits, call_count);
    sort(next_drawable_waits, presenting_call_count);
    printf("window pacing: processor time of the main loop thread per frame: median %.3f ms, longest %.3f ms\n",
           milliseconds(thread_times[call_count / 2]), milliseconds(thread_times[call_count - 1]));
    printf("window pacing: wait for the drawable of a frame: median %.3f ms, longest %.3f ms; %u calls got none within one "
           "refresh interval\n",
           milliseconds(drawable_waits[call_count / 2]), milliseconds(drawable_waits[call_count - 1]),
           call_count - presenting_call_count);
    if (presenting_call_count > 0) {
        printf("window pacing: wait behind a frame for the next drawable: median %.3f ms, longest %.3f ms\n",
               milliseconds(next_drawable_waits[presenting_call_count / 2]),
               milliseconds(next_drawable_waits[presenting_call_count - 1]));
    }
    // A call gives up its drawable at the deadline of one refresh interval. The margin is that of
    // the time between two frames: what passes it is a call that waited for the layer itself.
    CHECK(drawable_waits[call_count - 1] <= 3 * interval);

    // The system asks for the last frame once more when it shows the window again; a loop that
    // went on drawing would give the display every refresh of the half second.
    printf("window pacing: %llu frames were drawn in %.1f s in which nothing changed\n",
           (unsigned long long)idle_drawn_frame_count, IDLE_SECONDS);
    CHECK(idle_drawn_frame_count <= 2);
}

static void *pacing_loop_run(void *) {
    pthread_setname_np("cx main loop");
    test_window_stage.store("the window was to deliver its first events");
    uint32_t event_count = platform_wait_events(events, EVENT_CAPACITY, TEST_WINDOW_PATIENCE_SECONDS);
    bool has_window = event_count >= 1 && events[0].kind == PlatformEventKind::WindowResize;
    CHECK(has_window);
    if (has_window) {
        pacing_check();
    } else {
        printf("window pacing: NOT reached: the first events of the window within %.0f s\n", TEST_WINDOW_PATIENCE_SECONDS);
    }
    test_window_stage.store("the system loop was to stop");
    platform_stop_system_loop();
    return nullptr;
}

int main() {
    test_judgement();
    if (!test_window_is_wanted("platform_window_pacing")) return test_finish("platform_window_pacing");
    arena = arena_create(1ull << 24);
    String user_directory = test_user_directory_create(&arena);
    events = arena_allocate_array<PlatformEvent>(&arena, EVENT_CAPACITY);
    list.instances = array_create<DrawInstance>(16);
    list.batches = array_create<DrawBatch>(16);

    uint64_t start = time_now_nanoseconds();
    test_window_stage.store("the window was made");
    test_window_watchdog_begin(TEST_SECONDS_LIMIT);
    PlatformOptions options = {};
    options.window_title = string_literal("cx pacing test");
    bool is_created = platform_create(&options);
    CHECK(is_created);
    if (is_created) {
        pthread_t thread;
        bool is_started = pthread_create(&thread, nullptr, pacing_loop_run, nullptr) == 0;
        CHECK(is_started);
        if (is_started) {
            platform_run_system_loop();
            pthread_join(thread, nullptr);
        }
        test_window_stage.store("the window was closed");
        test_platform_destroy();
    }
    test_window_watchdog_end();
    printf("window pacing: the test had its window for %.2f s\n", seconds_since(start));

    array_destroy(&list.instances);
    array_destroy(&list.batches);
    test_directory_remove(user_directory);
    arena_destroy(&arena);
    return test_finish("platform_window_pacing");
}
