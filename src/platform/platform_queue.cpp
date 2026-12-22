#include "platform/platform_internal.h"

#include "base/string.h"

PlatformShared platform_shared = {
    .mutex = PTHREAD_MUTEX_INITIALIZER,
    .condition = PTHREAD_COND_INITIALIZER,
    .drawable_condition = PTHREAD_COND_INITIALIZER,
};

void platform_queue_create() {
    PlatformShared *shared = &platform_shared;
    pthread_mutex_lock(&shared->mutex);
    shared->event_storage = (QueuedEvent *)memory_reserve(2 * PLATFORM_EVENT_LIMIT * sizeof(QueuedEvent));
    shared->events = shared->event_storage;
    shared->queue_text = memory_reserve(PLATFORM_QUEUE_TEXT_SIZE);
    shared->spare_queue_text = memory_reserve(PLATFORM_QUEUE_TEXT_SIZE);
    shared->watch_delivered_text = memory_reserve(PLATFORM_WATCH_DELIVERED_TEXT_SIZE);
    shared->watch_text = memory_reserve(PLATFORM_WATCH_LIMIT * PLATFORM_WATCH_TEXT_SIZE);
    shared->is_wake_pending.store(false);
    pthread_mutex_unlock(&shared->mutex);
}

void platform_queue_destroy() {
    PlatformShared *shared = &platform_shared;
    pthread_mutex_lock(&shared->mutex);
    memory_release((uint8_t *)shared->event_storage, 2 * PLATFORM_EVENT_LIMIT * sizeof(QueuedEvent));
    memory_release(shared->queue_text, PLATFORM_QUEUE_TEXT_SIZE);
    memory_release(shared->spare_queue_text, PLATFORM_QUEUE_TEXT_SIZE);
    memory_release(shared->watch_delivered_text, PLATFORM_WATCH_DELIVERED_TEXT_SIZE);
    memory_release(shared->watch_text, PLATFORM_WATCH_LIMIT * PLATFORM_WATCH_TEXT_SIZE);
    shared->event_storage = nullptr;
    shared->events = nullptr;
    shared->queue_text = nullptr;
    shared->spare_queue_text = nullptr;
    shared->watch_delivered_text = nullptr;
    shared->watch_text = nullptr;
    shared->event_count = 0;
    shared->queue_text_start = 0;
    shared->queue_text_end = 0;
    shared->watch_delivered_text_size = 0;
    shared->pending_change_count = 0;
    shared->watch_start_waited_nanoseconds = 0;
    memset(shared->has_overflow_events, 0, sizeof(shared->has_overflow_events));
    memset(shared->watches, 0, sizeof(shared->watches));
    pthread_mutex_unlock(&shared->mutex);
}

bool platform_condition_wait(uint64_t deadline_nanoseconds) {
    PlatformShared *shared = &platform_shared;
    if (deadline_nanoseconds == UINT64_MAX) {
        pthread_cond_wait(&shared->condition, &shared->mutex);
        return true;
    }
    uint64_t now = time_now_nanoseconds();
    if (now >= deadline_nanoseconds) return false;
    uint64_t remaining = deadline_nanoseconds - now;
    struct timespec relative_time = {(time_t)(remaining / 1000000000ull), (long)(remaining % 1000000000ull)};
    pthread_cond_timedwait_relative_np(&shared->condition, &shared->mutex, &relative_time);
    return true;
}

static uint32_t overflow_index(PlatformEventKind kind) {
    switch (kind) {
    case PlatformEventKind::WindowResize: return 0;
    case PlatformEventKind::WindowFocus: return 1;
    case PlatformEventKind::QuitRequest: return 2;
    default: return INVALID_INDEX;
    }
}

static uint32_t queue_find_last(const PlatformEvent *event) {
    PlatformShared *shared = &platform_shared;
    for (uint32_t index = shared->event_count; index > 0; index -= 1) {
        const PlatformEvent *queued = &shared->events[index - 1].event;
        if (queued->kind != event->kind) continue;
        bool is_same_scroll =
            queued->scroll_phase == event->scroll_phase && queued->is_delta_in_rows == event->is_delta_in_rows;
        if (event->kind != PlatformEventKind::Scroll || is_same_scroll) return index - 1;
    }
    return INVALID_INDEX;
}

static bool queue_push_locked(const PlatformEvent *event, String text) {
    PlatformShared *shared = &platform_shared;
    if (!shared->is_created || event->kind == PlatformEventKind::None) return false;
    QueuedEvent *last = shared->event_count > 0 ? &shared->events[shared->event_count - 1] : nullptr;
    if (event->kind == PlatformEventKind::PointerMove && last != nullptr &&
        last->event.kind == PlatformEventKind::PointerMove) {
        last->event = *event;
        last->event.text = {};
        return true;
    }
    if (shared->event_count == PLATFORM_EVENT_LIMIT) {
        uint32_t found_index = queue_find_last(event);
        uint32_t overflow = overflow_index(event->kind);
        if (event->kind == PlatformEventKind::Scroll && found_index != INVALID_INDEX) {
            shared->events[found_index].event.delta_x += event->delta_x;
            shared->events[found_index].event.delta_y += event->delta_y;
            return true;
        }
        if (overflow == INVALID_INDEX) return false;
        if (found_index != INVALID_INDEX) {
            shared->events[found_index].event = *event;
            shared->events[found_index].event.text = {};
        } else {
            shared->overflow_events[overflow] = *event;
            shared->overflow_events[overflow].text = {};
            shared->has_overflow_events[overflow] = true;
        }
        return true;
    }
    if (text.size > PLATFORM_EVENT_TEXT_SIZE_LIMIT - (shared->queue_text_end - shared->queue_text_start)) return false;
    QueuedEvent *queued = &shared->events[shared->event_count];
    queued->event = *event;
    queued->event.text = {nullptr, text.size};
    queued->text_offset = shared->queue_text_end;
    if (text.size > 0) memcpy(shared->queue_text + shared->queue_text_end, text.data, text.size);
    shared->queue_text_end += text.size;
    shared->event_count += 1;
    return true;
}

bool platform_queue_push(const PlatformEvent *event, String text) {
    PlatformShared *shared = &platform_shared;
    pthread_mutex_lock(&shared->mutex);
    bool is_queued = queue_push_locked(event, text);
    if (is_queued) pthread_cond_signal(&shared->condition);
    pthread_mutex_unlock(&shared->mutex);
    return is_queued;
}

bool platform_test_push_event(const PlatformEvent *event) {
    return platform_queue_push(event, event->text);
}

// Lets the events that are held back into the queue as far as there is room; they have no text.
static void queue_admit_held_events() {
    PlatformShared *shared = &platform_shared;
    for (uint32_t index = 0; index < PLATFORM_OVERFLOW_EVENT_COUNT; index += 1) {
        if (!shared->has_overflow_events[index] || shared->event_count == PLATFORM_EVENT_LIMIT) continue;
        shared->events[shared->event_count] = {shared->overflow_events[index], 0};
        shared->event_count += 1;
        shared->has_overflow_events[index] = false;
    }
}

void platform_queue_remove_kind(PlatformEventKind kind) {
    PlatformShared *shared = &platform_shared;
    uint32_t kept_count = 0;
    uint64_t text_end = shared->queue_text_start;
    for (uint32_t index = 0; index < shared->event_count; index += 1) {
        QueuedEvent queued = shared->events[index];
        if (queued.event.kind == kind) continue;
        if (queued.text_offset != text_end && queued.event.text.size > 0) {
            memmove(shared->queue_text + text_end, shared->queue_text + queued.text_offset, queued.event.text.size);
            queued.text_offset = text_end;
        }
        text_end += queued.event.text.size;
        shared->events[kept_count] = queued;
        kept_count += 1;
    }
    shared->event_count = kept_count;
    shared->queue_text_end = text_end;
    // Now, or a newer event of their kind could be queued ahead of them.
    queue_admit_held_events();
}

static uint8_t *watch_text(uint32_t watch_id) {
    return platform_shared.watch_text + (uint64_t)watch_id * PLATFORM_WATCH_TEXT_SIZE;
}

// Drops the delivered changes of a watch and closes the gaps they leave in its text.
static void watch_compact(Watch *watch, uint8_t *text) {
    uint32_t kept_count = 0;
    uint32_t text_size = 0;
    for (uint32_t index = watch->delivered_change_count; index < watch->change_count; index += 1) {
        WatchChange change = watch->changes[index];
        memmove(text + text_size, text + change.text_offset, change.text_size);
        change.text_offset = text_size;
        text_size += change.text_size;
        watch->changes[kept_count] = change;
        kept_count += 1;
    }
    watch->change_count = kept_count;
    watch->delivered_change_count = 0;
    watch->text_size = text_size;
}

void platform_watch_add_change(uint32_t watch_id, String relative_path, bool is_subtree_changed) {
    PlatformShared *shared = &platform_shared;
    Watch *watch = &shared->watches[watch_id];
    if (!watch->is_active) return;
    if (relative_path.size > PLATFORM_WATCH_PATH_SIZE_LIMIT) {
        uint64_t separator_offset =
            string_find_last_byte(string_slice(relative_path, 0, PLATFORM_WATCH_PATH_SIZE_LIMIT + 1), '/');
        relative_path.size = separator_offset == INVALID_OFFSET ? 0 : separator_offset;
        is_subtree_changed = true;
    }
    uint8_t *text = watch_text(watch_id);
    uint64_t hash = hash_bytes(relative_path.data, relative_path.size);
    for (uint32_t index = watch->delivered_change_count; index < watch->change_count; index += 1) {
        WatchChange *change = &watch->changes[index];
        String changed_path = {text + change->text_offset, change->text_size};
        if (change->is_subtree_changed && (changed_path.size == 0 || path_is_inside(changed_path, relative_path))) return;
        if (change->hash == hash && string_equals(changed_path, relative_path)) {
            change->is_subtree_changed = change->is_subtree_changed || is_subtree_changed;
            return;
        }
    }

    bool is_full = watch->change_count == PLATFORM_WATCH_CHANGE_LIMIT ||
                   relative_path.size > PLATFORM_WATCH_TEXT_SIZE - watch->text_size;
    if (is_full && watch->delivered_change_count > 0) {
        watch_compact(watch, text);
        is_full = false;
    }
    bool is_whole_watch = is_subtree_changed && relative_path.size == 0;
    if (is_full || is_whole_watch) {
        // One change of everything below the watched directory stands for all that was pending.
        shared->pending_change_count -= watch->change_count - watch->delivered_change_count;
        watch->change_count = 0;
        watch->delivered_change_count = 0;
        watch->text_size = 0;
        relative_path.size = 0;
        is_subtree_changed = true;
        hash = hash_bytes(nullptr, 0);
    }
    WatchChange *change = &watch->changes[watch->change_count];
    change->hash = hash;
    change->text_offset = watch->text_size;
    change->text_size = (uint32_t)relative_path.size;
    change->is_subtree_changed = is_subtree_changed;
    if (relative_path.size > 0) memcpy(text + watch->text_size, relative_path.data, relative_path.size);
    watch->text_size += (uint32_t)relative_path.size;
    watch->change_count += 1;
    shared->pending_change_count += 1;
}

void platform_test_add_watch_change(uint32_t watch_id, String directory, bool is_subtree_changed) {
    PlatformShared *shared = &platform_shared;
    pthread_mutex_lock(&shared->mutex);
    if (shared->is_created && watch_id < PLATFORM_WATCH_LIMIT)
        platform_watch_add_change(watch_id, directory, is_subtree_changed);
    pthread_cond_signal(&shared->condition);
    pthread_mutex_unlock(&shared->mutex);
}

static void queue_text_swap(uint64_t text_end) {
    PlatformShared *shared = &platform_shared;
    uint8_t *text = shared->queue_text;
    shared->queue_text = shared->spare_queue_text;
    shared->spare_queue_text = text;
    shared->queue_text_start = 0;
    shared->queue_text_end = text_end;
}

// Hands the queued events that fit to the caller. Their text stays where it is and is read there
// until the next call. What remains queued is moved only when `events` has passed the middle of
// its storage or the text has passed two thirds of its buffer, which takes PLATFORM_EVENT_LIMIT
// delivered events or PLATFORM_EVENT_TEXT_SIZE_LIMIT queued bytes to happen again.
static uint32_t queue_deliver(PlatformEvent *events, uint32_t event_capacity) {
    PlatformShared *shared = &platform_shared;
    uint32_t delivered_count = minimum(shared->event_count, event_capacity);
    for (uint32_t index = 0; index < delivered_count; index += 1) {
        const QueuedEvent *queued = &shared->events[index];
        events[index] = queued->event;
        if (queued->event.text.size == 0) continue;
        events[index].text.data = shared->queue_text + queued->text_offset;
        shared->queue_text_start = queued->text_offset + queued->event.text.size;
    }
    shared->events += delivered_count;
    shared->event_count -= delivered_count;
    uint32_t remaining_count = shared->event_count;
    if (remaining_count == 0) {
        shared->events = shared->event_storage;
        queue_text_swap(0);
    } else {
        if (shared->events >= shared->event_storage + PLATFORM_EVENT_LIMIT) {
            memmove(shared->event_storage, shared->events, remaining_count * sizeof(QueuedEvent));
            shared->events = shared->event_storage;
        }
        if (shared->queue_text_end > 2 * PLATFORM_EVENT_TEXT_SIZE_LIMIT) {
            uint64_t text_end = 0;
            for (uint32_t index = 0; index < remaining_count; index += 1) {
                QueuedEvent *queued = &shared->events[index];
                if (queued->event.text.size == 0) continue;
                memcpy(shared->spare_queue_text + text_end, shared->queue_text + queued->text_offset,
                       queued->event.text.size);
                queued->text_offset = text_end;
                text_end += queued->event.text.size;
            }
            queue_text_swap(text_end);
        }
    }

    queue_admit_held_events();
    // Only events without text can have entered just now, and only behind everything else.
    while (remaining_count == 0 && shared->event_count > 0 && delivered_count < event_capacity) {
        events[delivered_count] = shared->events[0].event;
        delivered_count += 1;
        shared->event_count -= 1;
        memmove(shared->events, shared->events + 1, shared->event_count * sizeof(QueuedEvent));
    }
    return delivered_count;
}

static uint32_t watches_deliver(PlatformEvent *events, uint32_t event_capacity, uint32_t delivered_count) {
    PlatformShared *shared = &platform_shared;
    shared->watch_delivered_text_size = 0;
    for (uint32_t watch_id = 0; watch_id < PLATFORM_WATCH_LIMIT && shared->pending_change_count > 0; watch_id += 1) {
        Watch *watch = &shared->watches[watch_id];
        while (watch->delivered_change_count < watch->change_count) {
            const WatchChange *change = &watch->changes[watch->delivered_change_count];
            if (delivered_count == event_capacity) return delivered_count;
            if (change->text_size > PLATFORM_WATCH_DELIVERED_TEXT_SIZE - shared->watch_delivered_text_size)
                return delivered_count;
            uint8_t *text = shared->watch_delivered_text + shared->watch_delivered_text_size;
            memcpy(text, watch_text(watch_id) + change->text_offset, change->text_size);
            shared->watch_delivered_text_size += change->text_size;
            PlatformEvent *event = &events[delivered_count];
            *event = {};
            event->kind = PlatformEventKind::DirectoryChange;
            event->watch_id = watch_id;
            event->is_subtree_changed = change->is_subtree_changed;
            event->text = {text, change->text_size};
            delivered_count += 1;
            watch->delivered_change_count += 1;
            shared->pending_change_count -= 1;
        }
        watch->change_count = 0;
        watch->delivered_change_count = 0;
        watch->text_size = 0;
    }
    return delivered_count;
}

uint32_t platform_wait_events(PlatformEvent *events, uint32_t event_capacity, double timeout_seconds) {
    PlatformShared *shared = &platform_shared;
    uint64_t deadline_nanoseconds = time_now_nanoseconds();
    if (timeout_seconds < 0.0 || timeout_seconds > 1.0e9) {
        deadline_nanoseconds = UINT64_MAX;
    } else if (timeout_seconds > 0.0) {
        deadline_nanoseconds += (uint64_t)(timeout_seconds * 1.0e9);
    }

    pthread_mutex_lock(&shared->mutex);
    if (!shared->is_created) {
        pthread_mutex_unlock(&shared->mutex);
        return 0;
    }
    while (!shared->is_launched) platform_condition_wait(UINT64_MAX);
    shared->watch_start_waited_nanoseconds = 0;
    for (;;) {
        if (platform_renderer_has_work()) {
            pthread_mutex_unlock(&shared->mutex);
            platform_renderer_present_pending();
            pthread_mutex_lock(&shared->mutex);
            continue;
        }
        bool has_events = shared->event_count > 0 || shared->pending_change_count > 0 || shared->is_wake_pending.load();
        if (has_events || !platform_condition_wait(deadline_nanoseconds)) break;
    }
    uint32_t delivered_count = queue_deliver(events, event_capacity);
    delivered_count = watches_deliver(events, event_capacity, delivered_count);
    if (delivered_count < event_capacity && shared->is_wake_pending.exchange(false)) {
        events[delivered_count] = {};
        events[delivered_count].kind = PlatformEventKind::Wake;
        delivered_count += 1;
    }
    pthread_mutex_unlock(&shared->mutex);
    return delivered_count;
}

void platform_wake() {
    PlatformShared *shared = &platform_shared;
    if (shared->is_wake_pending.exchange(true)) return;
    pthread_mutex_lock(&shared->mutex);
    pthread_cond_signal(&shared->condition);
    pthread_mutex_unlock(&shared->mutex);
}
