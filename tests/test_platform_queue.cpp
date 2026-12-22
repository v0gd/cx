#include <cstdio>

#include "base/string.h"
#include "platform/platform.h"
#include "platform/platform_test.h"
#include "test.h"

// The rules of platform_wait_events against a queue kept as a plain list: random events of every
// kind, random room in every call, a queue that is full most of the time, and the text of the
// events of one call compared after more was queued behind it.

constexpr uint32_t EVENT_CAPACITY = 2 * PLATFORM_EVENT_LIMIT;
constexpr uint32_t SOURCE_SIZE = 1u << 22;
constexpr uint32_t HELD_KIND_COUNT = 3;

struct ModelEvent {
    PlatformEvent event;     // event.text.data points into the source text
};

struct ModelQueue {
    ModelEvent *events;      // PLATFORM_EVENT_LIMIT
    uint32_t count;
    uint64_t text_size;
    PlatformEvent held[HELD_KIND_COUNT];
    bool is_held[HELD_KIND_COUNT];
};

static Arena arena;
static PlatformEvent *events;
static uint8_t *source;

static void platform_begin() {
    PlatformOptions options = {};
    options.is_headless = true;
    options.headless_width = 64;
    options.headless_height = 64;
    options.headless_scale_factor = 1.0f;
    CHECK(platform_create(&options));
    CHECK(platform_wait_events(events, EVENT_CAPACITY, 0.0) == 1);
}

static uint32_t held_index(PlatformEventKind kind) {
    if (kind == PlatformEventKind::WindowResize) return 0;
    if (kind == PlatformEventKind::WindowFocus) return 1;
    if (kind == PlatformEventKind::QuitRequest) return 2;
    return INVALID_INDEX;
}

static bool model_push(ModelQueue *queue, PlatformEvent event) {
    if (event.kind == PlatformEventKind::None) return false;
    ModelEvent *last = queue->count > 0 ? &queue->events[queue->count - 1] : nullptr;
    if (event.kind == PlatformEventKind::PointerMove && last != nullptr &&
        last->event.kind == PlatformEventKind::PointerMove) {
        last->event = event;
        return true;
    }
    uint32_t held = held_index(event.kind);
    if (queue->count == PLATFORM_EVENT_LIMIT) {
        for (uint32_t index = queue->count; index > 0; index -= 1) {
            PlatformEvent *queued = &queue->events[index - 1].event;
            if (queued->kind != event.kind) continue;
            if (event.kind == PlatformEventKind::Scroll) {
                if (queued->scroll_phase != event.scroll_phase || queued->is_delta_in_rows != event.is_delta_in_rows)
                    continue;
                queued->delta_x += event.delta_x;
                queued->delta_y += event.delta_y;
                return true;
            }
            if (held == INVALID_INDEX) return false;
            *queued = event;
            return true;
        }
        if (held == INVALID_INDEX) return false;
        queue->held[held] = event;
        queue->is_held[held] = true;
        return true;
    }
    if (event.text.size > PLATFORM_EVENT_TEXT_SIZE_LIMIT - queue->text_size) return false;
    queue->events[queue->count].event = event;
    queue->count += 1;
    queue->text_size += event.text.size;
    return true;
}

// What is held back is delivered when there is room: it takes its place in the order then, before
// anything that arrives later.
static void model_admit_held(ModelQueue *queue) {
    for (uint32_t index = 0; index < HELD_KIND_COUNT; index += 1) {
        if (!queue->is_held[index] || queue->count == PLATFORM_EVENT_LIMIT) continue;
        queue->events[queue->count].event = queue->held[index];
        queue->count += 1;
        queue->is_held[index] = false;
    }
}

static void model_remove_kind(ModelQueue *queue, PlatformEventKind kind) {
    uint32_t kept_count = 0;
    for (uint32_t index = 0; index < queue->count; index += 1) {
        if (queue->events[index].event.kind == kind) {
            queue->text_size -= queue->events[index].event.text.size;
            continue;
        }
        queue->events[kept_count] = queue->events[index];
        kept_count += 1;
    }
    queue->count = kept_count;
    model_admit_held(queue);
}

static uint32_t model_take(ModelQueue *queue, uint32_t capacity, PlatformEvent *taken, uint32_t taken_count) {
    uint32_t count = minimum(queue->count, capacity - taken_count);
    for (uint32_t index = 0; index < count; index += 1) {
        taken[taken_count + index] = queue->events[index].event;
        queue->text_size -= queue->events[index].event.text.size;
    }
    memmove(queue->events, queue->events + count, (queue->count - count) * sizeof(ModelEvent));
    queue->count -= count;
    return taken_count + count;
}

static uint32_t model_deliver(ModelQueue *queue, uint32_t capacity, PlatformEvent *taken) {
    uint32_t taken_count = model_take(queue, capacity, taken, 0);
    model_admit_held(queue);
    return model_take(queue, capacity, taken, taken_count);
}

static bool events_are_equal(const PlatformEvent *a, const PlatformEvent *b) {
    return a->kind == b->kind && a->key == b->key && a->modifiers == b->modifiers && a->button == b->button &&
           a->press_count == b->press_count && a->is_repeat == b->is_repeat && a->is_focused == b->is_focused &&
           a->is_delta_in_rows == b->is_delta_in_rows && a->is_subtree_changed == b->is_subtree_changed &&
           a->scroll_phase == b->scroll_phase && a->x == b->x && a->y == b->y && a->delta_x == b->delta_x &&
           a->delta_y == b->delta_y && a->width == b->width && a->height == b->height &&
           a->scale_factor == b->scale_factor && a->watch_id == b->watch_id &&
           a->composition_selection_offset == b->composition_selection_offset &&
           a->composition_selection_size == b->composition_selection_size && string_equals(a->text, b->text);
}

static PlatformEvent random_event(uint64_t *random_state, uint32_t sequence, bool is_text_heavy, bool is_held_kind_rare) {
    static const PlatformEventKind KINDS[] = {
        PlatformEventKind::KeyPress,     PlatformEventKind::KeyPress,       PlatformEventKind::KeyPress,
        PlatformEventKind::TextInput,    PlatformEventKind::TextInput,      PlatformEventKind::TextComposition,
        PlatformEventKind::PointerPress, PlatformEventKind::PointerRelease, PlatformEventKind::PointerMove,
        PlatformEventKind::PointerMove,  PlatformEventKind::PointerMove,    PlatformEventKind::PointerLeave,
        PlatformEventKind::Scroll,       PlatformEventKind::Scroll,         PlatformEventKind::Scroll,
        PlatformEventKind::WindowResize, PlatformEventKind::WindowFocus,    PlatformEventKind::QuitRequest,
        PlatformEventKind::PathOpen,     PlatformEventKind::None,
    };
    PlatformEvent event = {};
    event.kind = KINDS[random_next(random_state) % (sizeof(KINDS) / sizeof(KINDS[0]))];
    // A full queue with none of these kinds in it is what holds one of them back.
    if (is_held_kind_rare && held_index(event.kind) != INVALID_INDEX && random_next(random_state) % 400 != 0) {
        event.kind = PlatformEventKind::KeyPress;
    }
    // Every field is filled, whatever the kind: the queue has to carry all of them.
    uint64_t bits = random_next(random_state);
    event.key = (Key)(bits % (uint64_t)Key::Count);
    event.modifiers = (uint8_t)((bits >> 8) & 15);
    event.button = (PointerButton)((bits >> 12) % 3);
    event.press_count = (uint8_t)(1 + (bits >> 14) % 3);
    event.is_repeat = ((bits >> 16) & 1) != 0;
    event.is_focused = ((bits >> 17) & 1) != 0;
    event.is_delta_in_rows = ((bits >> 18) & 1) != 0;
    event.is_subtree_changed = ((bits >> 19) & 1) != 0;
    event.scroll_phase = (ScrollPhase)((bits >> 20) % 5);
    event.x = (float)((bits >> 24) & 1023);
    event.y = (float)((bits >> 34) & 1023);
    event.delta_x = (float)((int32_t)((bits >> 44) & 255) - 128) * 0.25f;
    event.delta_y = (float)((int32_t)((bits >> 52) & 255) - 128) * 0.25f;
    event.width = sequence;
    event.height = (uint32_t)(bits >> 40);
    event.scale_factor = 2.0f;
    event.watch_id = sequence ^ 0x5A5A5A5Au;
    event.composition_selection_offset = (uint32_t)(bits >> 7);
    event.composition_selection_size = (uint32_t)(bits >> 9);
    bool has_text = event.kind == PlatformEventKind::TextInput || event.kind == PlatformEventKind::TextComposition ||
                    event.kind == PlatformEventKind::PathOpen || event.kind == PlatformEventKind::None;
    if (has_text) {
        uint64_t choice = random_next(random_state) % 100;
        uint64_t size_limit = choice < 20 ? 1 : (choice < 90 ? 64 : (choice < 99 ? 5000 : 1500000));
        if (is_text_heavy) size_limit = choice < 50 ? 400000 : 3000;
        if (choice == 99 && random_next(random_state) % 8 == 0) size_limit = PLATFORM_EVENT_TEXT_SIZE_LIMIT + 2;
        uint64_t size = random_next(random_state) % size_limit;
        uint64_t offset = random_next(random_state) % (SOURCE_SIZE - minimum<uint64_t>(size, SOURCE_SIZE - 1));
        event.text = {source + offset, minimum<uint64_t>(size, SOURCE_SIZE - offset)};
    }
    return event;
}

struct RunCounts {
    uint32_t full_push_count;
    uint32_t merged_scroll_count;
    uint32_t held_count;
    uint32_t admitted_count;     // held events that entered the queue when the end of a composition made room
    uint32_t replaced_count;     // of those, the ones a later event of their kind replaced before they were delivered
    uint32_t text_refused_count;
    uint32_t removed_count;
    uint64_t delivered_count;
    uint64_t delivered_text_size;
};

static void run_random(uint64_t seed, uint32_t round_count, RunCounts *counts) {
    uint64_t arena_mark = arena.used_size;
    ModelQueue queue = {};
    queue.events = arena_allocate_array<ModelEvent>(&arena, PLATFORM_EVENT_LIMIT);
    PlatformEvent *expected = arena_allocate_array<PlatformEvent>(&arena, EVENT_CAPACITY);
    PlatformEvent *previous = arena_allocate_array<PlatformEvent>(&arena, EVENT_CAPACITY);
    uint32_t previous_count = 0;
    uint32_t event_count = 0;
    uint64_t random_state = seed;
    uint32_t sequence = 0;
    uint32_t failed_round = INVALID_INDEX;
    uint32_t push_count_since_removal = 1000;
    bool is_admitted[HELD_KIND_COUNT] = {};   // since the last delivery
    const char *failure = "";
    platform_begin();
    for (uint32_t round = 0; round < round_count && failed_round == INVALID_INDEX; round += 1) {
        // Stretches in which more arrives than is taken, so that the queue stays full, stretches of
        // the opposite, and stretches of large texts.
        uint32_t stretch = (round / 64) % 6;
        bool is_text_heavy = stretch == 4;
        bool is_held_kind_rare = stretch == 2 || stretch == 3;
        bool is_burst = round % 97 == 0 || round % 64 == 40 || round % 64 == 50;
        uint32_t push_limit = stretch == 1 || stretch == 2 ? 700 : 40;
        uint32_t push_count =
            (uint32_t)(random_next(&random_state) % push_limit) + (is_burst ? 2 * PLATFORM_EVENT_LIMIT : 0);
        for (uint32_t index = 0; index < push_count; index += 1) {
            // The application ends a composition: its events leave the queue, which makes room in
            // a full one while events may still wait for room.
            if (random_next(&random_state) % 300 == 0) {
                uint32_t count_before = queue.count;
                ModelQueue before = queue;
                platform_end_text_composition();
                model_remove_kind(&queue, PlatformEventKind::TextComposition);
                uint32_t admitted_count = 0;
                for (uint32_t held = 0; held < HELD_KIND_COUNT; held += 1) {
                    if (!before.is_held[held] || queue.is_held[held]) continue;
                    is_admitted[held] = true;
                    admitted_count += 1;
                }
                counts->removed_count += count_before + admitted_count - queue.count;
                counts->admitted_count += admitted_count;
                if (count_before == PLATFORM_EVENT_LIMIT) push_count_since_removal = 0;
            }
            // Rare while the queue fills, so that a full one has none of them; frequent once it is
            // full and right after room was made in it.
            bool is_rare = is_held_kind_rare && queue.count < PLATFORM_EVENT_LIMIT && push_count_since_removal > 30;
            push_count_since_removal += 1;
            PlatformEvent event = random_event(&random_state, sequence, is_text_heavy, is_rare);
            sequence += 1;
            bool was_full = queue.count == PLATFORM_EVENT_LIMIT;
            uint32_t held = held_index(event.kind);
            uint64_t text_size_before = queue.text_size;
            bool is_queued = platform_test_push_event(&event);
            bool is_expected_queued = model_push(&queue, event);
            if (was_full) counts->full_push_count += 1;
            if (held != INVALID_INDEX && queue.is_held[held]) counts->held_count += 1;
            if (held != INVALID_INDEX && is_admitted[held]) {
                if (was_full) counts->replaced_count += 1;
                is_admitted[held] = false;
            }
            if (was_full && is_expected_queued && event.kind == PlatformEventKind::Scroll) counts->merged_scroll_count += 1;
            if (!was_full && !is_expected_queued && event.kind != PlatformEventKind::None &&
                event.text.size > PLATFORM_EVENT_TEXT_SIZE_LIMIT - text_size_before) {
                counts->text_refused_count += 1;
            }
            if (is_queued != is_expected_queued && failed_round == INVALID_INDEX) {
                failed_round = round;
                failure = "an event was taken or dropped against the rules";
            }
        }
        // The events of the call before: what was queued since must not have touched their text.
        for (uint32_t index = 0; index < event_count && failed_round == INVALID_INDEX; index += 1) {
            if (events_are_equal(&events[index], &previous[index])) continue;
            failed_round = round;
            failure = "the text of a delivered event changed before the next call";
        }

        uint64_t capacity_choice = random_next(&random_state) % 16;
        uint32_t capacity_limit =
            capacity_choice == 0 ? 1 : (capacity_choice < 4 ? 4 : (capacity_choice < 14 ? 600 : EVENT_CAPACITY + 1));
        if (stretch == 2) capacity_limit = minimum<uint32_t>(capacity_limit, 4);
        uint32_t capacity = (uint32_t)(random_next(&random_state) % capacity_limit);
        event_count = platform_wait_events(events, capacity, 0.0);
        uint32_t expected_count = model_deliver(&queue, capacity, expected);
        if (capacity > 0) memset(is_admitted, 0, sizeof(is_admitted));
        if (event_count != expected_count && failed_round == INVALID_INDEX) {
            failed_round = round;
            failure = "a call returned another number of events";
        }
        for (uint32_t index = 0; index < minimum(event_count, expected_count) && failed_round == INVALID_INDEX; index += 1) {
            if (events_are_equal(&events[index], &expected[index])) continue;
            failed_round = round;
            failure = "a delivered event differs";
        }
        previous_count = expected_count;
        memcpy(previous, expected, previous_count * sizeof(PlatformEvent));
        counts->delivered_count += expected_count;
        for (uint32_t index = 0; index < expected_count; index += 1)
            counts->delivered_text_size += expected[index].text.size;
    }
    CHECK(failed_round == INVALID_INDEX);
    if (failed_round != INVALID_INDEX)
        printf("test_queue_model: seed %llu fails in round %u: %s\n", (unsigned long long)seed, failed_round, failure);
    platform_destroy();
    arena_rewind(&arena, arena_mark);
}

static void test_queue_model() {
    uint64_t seeds[] = {3, 0xBADC0DEull, 0x1234567ull};
    RunCounts counts = {};
    for (uint64_t seed : seeds) run_random(seed, 1500, &counts);
    printf(
        "test_queue_model: %u pushes into a full queue, %u merged scrolls, %u held, %u let in by the end of a composition and %u "
        "replaced behind one of those, %u refused for their text, %u removed, %llu delivered with %llu bytes\n",
        counts.full_push_count, counts.merged_scroll_count, counts.held_count, counts.admitted_count, counts.replaced_count,
        counts.text_refused_count, counts.removed_count, (unsigned long long)counts.delivered_count,
        (unsigned long long)counts.delivered_text_size);
    // The runs are only worth something when they met every rule.
    CHECK(counts.full_push_count > 10000 && counts.merged_scroll_count > 100 && counts.held_count > 100);
    CHECK(counts.admitted_count > 20 && counts.replaced_count > 5 && counts.text_refused_count > 20 &&
          counts.removed_count > 100);
    CHECK(counts.delivered_count > 20 * PLATFORM_EVENT_LIMIT &&
          counts.delivered_text_size > 10 * PLATFORM_EVENT_TEXT_SIZE_LIMIT);
}

static bool push_kind(PlatformEventKind kind, String text) {
    PlatformEvent event = {};
    event.kind = kind;
    event.text = text;
    return platform_test_push_event(&event);
}

// What the application's end of a composition takes out of the queue is gone in every respect: its
// events, the room they took, and the bytes their text counted for.
static void test_removed_events() {
    constexpr uint64_t MEGABYTE = 1u << 20;
    platform_begin();
    // A full queue holds back a WindowFocus. The composition ends, which makes room, and the
    // window loses the focus again: the application must end up with the later state.
    CHECK(push_kind(PlatformEventKind::TextComposition, string_literal("composing")));
    for (uint32_t index = 1; index < PLATFORM_EVENT_LIMIT; index += 1) CHECK(push_kind(PlatformEventKind::KeyPress, {}));
    PlatformEvent focus = {};
    focus.kind = PlatformEventKind::WindowFocus;
    focus.is_focused = true;
    CHECK(platform_test_push_event(&focus));
    platform_end_text_composition();
    focus.is_focused = false;
    CHECK(platform_test_push_event(&focus));
    uint32_t event_count = platform_wait_events(events, EVENT_CAPACITY, 0.0);
    CHECK(event_count == PLATFORM_EVENT_LIMIT);
    uint32_t focus_count = 0;
    bool is_focused = true;
    for (uint32_t index = 0; index < event_count; index += 1) {
        CHECK(events[index].kind != PlatformEventKind::TextComposition);
        if (events[index].kind != PlatformEventKind::WindowFocus) continue;
        focus_count += 1;
        is_focused = events[index].is_focused;
    }
    CHECK(focus_count == 1 && !is_focused);
    CHECK(platform_wait_events(events, EVENT_CAPACITY, 0.0) == 0);

    // Three of the four megabytes the queue takes belong to compositions, between other text.
    String first = {source, MEGABYTE / 2};
    String second = {source + MEGABYTE, MEGABYTE / 2};
    CHECK(push_kind(PlatformEventKind::TextInput, first));
    CHECK(push_kind(PlatformEventKind::TextComposition, {source, 2 * MEGABYTE}));
    CHECK(push_kind(PlatformEventKind::TextInput, second));
    CHECK(push_kind(PlatformEventKind::TextComposition, {source, MEGABYTE}));
    CHECK(!push_kind(PlatformEventKind::TextInput, {source, 1}));
    platform_end_text_composition();
    String third = {source + MEGABYTE / 2, 3 * MEGABYTE - 1};
    CHECK(push_kind(PlatformEventKind::TextInput, third));
    CHECK(!push_kind(PlatformEventKind::TextInput, {source, 2}));
    CHECK(push_kind(PlatformEventKind::TextInput, {source + 7, 1}));
    event_count = platform_wait_events(events, EVENT_CAPACITY, 0.0);
    CHECK(event_count == 4);
    CHECK(string_equals(events[0].text, first) && string_equals(events[1].text, second) &&
          string_equals(events[2].text, third));
    CHECK(events[3].text.size == 1 && events[3].text.data[0] == source[7]);

    // The most there is to move: all the text the queue takes, behind one byte of a composition.
    CHECK(push_kind(PlatformEventKind::TextComposition, {source, 1}));
    for (uint32_t index = 0; index < 4; index += 1)
        CHECK(push_kind(PlatformEventKind::TextInput, {source + index * MEGABYTE, MEGABYTE - 1}));
    uint64_t start = time_now_nanoseconds();
    platform_end_text_composition();
    printf("measure: platform_end_text_composition with 4 MB of queued text behind a composition: %.3f ms\n",
           (double)(time_now_nanoseconds() - start) / 1.0e6);
    event_count = platform_wait_events(events, EVENT_CAPACITY, 0.0);
    CHECK(event_count == 4);
    for (uint32_t index = 0; index < event_count; index += 1)
        CHECK(string_equals(events[index].text, {source + index * MEGABYTE, MEGABYTE - 1}));
    platform_destroy();
}

// A queue that is as full as it gets, of events and of text, taken one event per call while as
// much arrives as leaves: no call may cost what the whole queue costs to move.
static void test_delivery_cost() {
    platform_begin();
    constexpr uint64_t TEXT_SIZE = PLATFORM_EVENT_TEXT_SIZE_LIMIT / PLATFORM_EVENT_LIMIT;
    for (uint32_t index = 0; index < PLATFORM_EVENT_LIMIT; index += 1)
        CHECK(push_kind(PlatformEventKind::TextInput, {source + index, TEXT_SIZE}));
    CHECK(!push_kind(PlatformEventKind::TextInput, {source, TEXT_SIZE}));
    constexpr uint32_t CALL_COUNT = 5 * PLATFORM_EVENT_LIMIT;
    uint64_t longest_nanoseconds = 0;
    uint32_t slow_call_count = 0;
    bool is_right = true;
    uint64_t start = time_now_nanoseconds();
    for (uint32_t index = 0; index < CALL_COUNT; index += 1) {
        uint64_t call_start = time_now_nanoseconds();
        uint32_t event_count = platform_wait_events(events, 1, 0.0);
        uint64_t call_nanoseconds = time_now_nanoseconds() - call_start;
        longest_nanoseconds = maximum(longest_nanoseconds, call_nanoseconds);
        if (call_nanoseconds > 20000) slow_call_count += 1;
        is_right = is_right && event_count == 1 &&
                   string_equals(events[0].text, {source + index % PLATFORM_EVENT_LIMIT, TEXT_SIZE});
        is_right = is_right && push_kind(PlatformEventKind::TextInput, {source + index % PLATFORM_EVENT_LIMIT, TEXT_SIZE});
    }
    double microseconds = (double)(time_now_nanoseconds() - start) / 1.0e3;
    CHECK(is_right);
    printf(
        "measure: a queue full of 4096 events and 4 MB of text, one event taken and one queued per round: %.2f us per round, the longest call "
        "%.1f us, %u of %u calls above 20 us\n",
        microseconds / CALL_COUNT, (double)longest_nanoseconds / 1.0e3, slow_call_count, CALL_COUNT);
    // The queue is moved once while 4096 events or 4 MB pass through it.
    CHECK(slow_call_count <= CALL_COUNT / 256);
    platform_destroy();
}

int main() {
    arena = arena_create(1ull << 28);
    events = arena_allocate_array<PlatformEvent>(&arena, EVENT_CAPACITY);
    source = arena_allocate(&arena, SOURCE_SIZE, 1);
    uint64_t random_state = 99;
    for (uint32_t offset = 0; offset < SOURCE_SIZE; offset += 1) source[offset] = (uint8_t)random_next(&random_state);

    test_removed_events();
    test_delivery_cost();
    test_queue_model();

    arena_destroy(&arena);
    return test_finish("platform_queue");
}
