#pragma once

#include <atomic>
#include <pthread.h>

#include "platform/platform.h"
#include "platform/platform_test.h"

// What the files of the platform layer share with each other; no other module includes this.
// Which thread owns what is described at the top of platform.mm.

constexpr uint64_t PLATFORM_WATCH_TEXT_SIZE = PLATFORM_WATCH_CHANGE_LIMIT * PLATFORM_WATCH_PATH_SIZE_LIMIT;
// Each of the two buffers for the text of the queued events: the text that was delivered last, the
// text that stayed queued behind it, and what may be queued before the next delivery.
constexpr uint64_t PLATFORM_QUEUE_TEXT_SIZE = 3 * PLATFORM_EVENT_TEXT_SIZE_LIMIT;
// Room for the directories of the DirectoryChange events of one call; what does not fit comes with
// the next call.
constexpr uint64_t PLATFORM_WATCH_DELIVERED_TEXT_SIZE = 1ull << 20;
constexpr uint64_t PLATFORM_PATH_SIZE_LIMIT = 4096;
constexpr uint32_t PLATFORM_TEXTURE_SIZE_LIMIT = 16384;
constexpr uint32_t PLATFORM_OVERFLOW_EVENT_COUNT = 3;
constexpr uint32_t PLATFORM_FIRST_THREAD_REQUEST_LIMIT = 8;

struct QueuedEvent {
    PlatformEvent event;     // event.text.data is unused while queued
    uint64_t text_offset;    // of event.text in the queue text
};

struct WatchChange {
    uint64_t hash;
    uint32_t text_offset;
    uint32_t text_size;
    bool is_subtree_changed;
};

// The changed directories of one watch that platform_wait_events has not delivered yet:
// changes[delivered_change_count, change_count). Delivered ones keep their place until all are
// delivered, which empties the list and the text.
struct Watch {
    bool is_active;
    uint32_t change_count;
    uint32_t delivered_change_count;
    uint32_t text_size;
    WatchChange changes[PLATFORM_WATCH_CHANGE_LIMIT];
};

// Work the main loop thread hands to the first thread, which pulls it from `requests` when its run
// loop source fires.
enum struct FirstThreadRequestKind : uint8_t {
    None,
    ApplyWindowChanges,   // the title, pointer shape, appearance, text input rectangle, background; showing the window
    StopSystemLoop,
    AnswerQuitRequest,    // flag: should_quit
    WriteClipboard,       // text; clipboard_result
    ReadClipboard,        // arena, result_text; clipboard_result
    ChooseOpenPath,       // arena, result_text; result_flag
    ChooseSavePath,       // text: directory, second_text: name; arena, result_text; result_flag
    EndTextComposition,
    SendTestInput,        // test_input
    UsePrivateClipboard,  // text: what the pasteboard starts with
    ReadTestWindow,       // test_window
};

struct FirstThreadRequest {
    FirstThreadRequestKind kind;
    bool flag;
    bool *is_finished;        // set under the mutex when the request is done; null when nobody waits
    String text;
    String second_text;
    Arena *arena;
    String *result_text;
    bool *result_flag;
    ClipboardResult *clipboard_result;
    const PlatformTestInput *test_input;
    PlatformTestWindow *test_window;
};

// Everything more than one thread touches. `mutex` guards all of it except the atomics.
struct PlatformShared {
    pthread_mutex_t mutex;
    // The main loop thread waits on it: events, wake, directory changes, drawables, and the end of
    // requests it waits for.
    pthread_cond_t condition;
    // The drawable thread waits on it for is_drawable_requested and should_drawable_thread_exit.
    pthread_cond_t drawable_condition;

    bool is_created;
    bool is_headless;
    // Set by the first thread when the launch-time PathOpen events are queued; platform_wait_events
    // holds everything back until then.
    bool is_launched;

    // The queued events are event_count items at `events`, which moves through event_storage as
    // events are delivered and returns to its start before it passes the middle.
    QueuedEvent *event_storage;    // 2 * PLATFORM_EVENT_LIMIT
    QueuedEvent *events;
    uint32_t event_count;
    // The text of the queued events lies in queue_text[queue_text_start, queue_text_end) in their
    // order and without gaps, at most PLATFORM_EVENT_TEXT_SIZE_LIMIT bytes; below queue_text_start
    // lies text that was delivered and is still read.
    uint8_t *queue_text;           // PLATFORM_QUEUE_TEXT_SIZE
    uint64_t queue_text_start;
    uint64_t queue_text_end;
    // Takes over as queue_text when all queued text was delivered or queue_text is nearly used up;
    // until then it may hold the text delivered by the call before the last.
    uint8_t *spare_queue_text;     // PLATFORM_QUEUE_TEXT_SIZE
    uint8_t *watch_delivered_text; // PLATFORM_WATCH_DELIVERED_TEXT_SIZE; the directories of the last call
    uint64_t watch_delivered_text_size;
    // WindowResize, WindowFocus and QuitRequest are never lost: one that finds the queue full and
    // none of its kind in it waits here and enters the queue as soon as there is room, so one waits
    // only while the queue is full.
    PlatformEvent overflow_events[PLATFORM_OVERFLOW_EVENT_COUNT];
    bool has_overflow_events[PLATFORM_OVERFLOW_EVENT_COUNT];

    Watch watches[PLATFORM_WATCH_LIMIT];
    uint8_t *watch_text;           // PLATFORM_WATCH_TEXT_SIZE bytes per watch
    uint32_t pending_change_count; // over all watches
    // What the calls of platform_watch_directory have waited since the last platform_wait_events.
    uint64_t watch_start_waited_nanoseconds;

    WindowState window_state;
    uint32_t drawable_width;       // what the first thread set as the size of new drawables
    uint32_t drawable_height;
    // Whether the system shows any part of the window; frames are only drawn while it does.
    bool is_window_visible;

    // The drawable thread fetches one drawable per request and keeps it until the main loop thread
    // takes it.
    bool is_drawable_requested;
    bool has_drawable;
    bool should_drawable_thread_exit;
    // The first thread asks for the last frame to be presented again: the window was just shown or
    // became visible, and what was rendered meanwhile never reached the screen.
    bool is_present_requested;

    FirstThreadRequest requests[PLATFORM_FIRST_THREAD_REQUEST_LIMIT];
    uint32_t request_count;
    // False before platform_create and once the system loop has ended: requests are then finished
    // without being executed.
    bool is_first_thread_available;

    // What the main loop thread wants the window to be; ApplyWindowChanges applies what changed.
    uint8_t title[PLATFORM_TITLE_SIZE_LIMIT];
    uint64_t title_size;
    bool is_title_changed;
    PointerShape pointer_shape;
    bool is_pointer_shape_changed;
    bool is_dark;
    bool has_appearance;      // platform_set_window_is_dark was called
    bool is_dark_changed;
    bool is_text_input_rectangle_changed;
    // The background of the frames, which the window shows where a frame does not reach while the
    // window is being resized.
    Color background;
    bool is_background_changed;
    bool should_show_window;
    bool is_apply_requested;
    Rectangle text_input_rectangle;
    Rectangle drag_rectangles[PLATFORM_DRAG_RECTANGLE_LIMIT];
    uint32_t drag_rectangle_count;

    std::atomic<bool> is_wake_pending;
    std::atomic<uint64_t> refresh_interval_nanoseconds;
};

extern PlatformShared platform_shared;

// platform_queue.cpp
void platform_queue_create();
void platform_queue_destroy();
// Queues an event under the rules of platform_wait_events and wakes the main loop thread. `text`
// is copied. False when the event was dropped. Takes the mutex.
bool platform_queue_push(const PlatformEvent *event, String text);
// Removes every queued event of `kind`; events that waited for room enter the queue. The mutex
// must be held. O(queued events), and the queued text behind the first removed event that has text
// is moved.
void platform_queue_remove_kind(PlatformEventKind kind);
// Notes that the directory `relative_path` of a watch changed. The mutex must be held; the caller
// signals `condition` afterwards. O(PLATFORM_WATCH_CHANGE_LIMIT).
void platform_watch_add_change(uint32_t watch_id, String relative_path, bool is_subtree_changed);
// Waits on `condition` until it is signalled or the monotonic time `deadline_nanoseconds` is
// reached (UINT64_MAX: no deadline). The mutex must be held. False when the deadline has passed.
bool platform_condition_wait(uint64_t deadline_nanoseconds);

// platform_text.cpp
// The size of `text` as valid UTF-8, with every byte that is not part of a valid sequence replaced
// by U+FFFD (3 bytes). O(text.size).
uint64_t platform_text_sanitized_size(String text);
// Writes that form to `target`, which has room for platform_text_sanitized_size(text) bytes.
void platform_text_sanitize(String text, uint8_t *target);
// The size of the UTF-8 form of UTF-16 text in which every unpaired surrogate becomes U+FFFD.
uint64_t platform_text_utf16_to_utf8_size(const uint16_t *units, uint64_t unit_count);
// Writes that form to `target`, which has room for platform_text_utf16_to_utf8_size bytes.
void platform_text_utf16_to_utf8(const uint16_t *units, uint64_t unit_count, uint8_t *target);
// The largest size <= `size` at which valid UTF-8 `text` can be cut between code points.
uint64_t platform_text_cut_size(String text, uint64_t size);

// platform_keys.cpp
// Names a key by the three rules of PlatformEventKind::KeyPress. `plain_character`,
// `shift_character` and `command_character` are what the keyboard layout produces for the key
// without a modifier, with Shift alone and with Command alone (0: nothing, or more than one UTF-16
// code unit). Returns Key::None for a key without a name; `modifiers` loses MODIFIER_SHIFT when
// rule 1 applied.
Key platform_key_name(uint16_t key_code, uint32_t plain_character, uint32_t shift_character, uint32_t command_character,
                      uint8_t *modifiers);
// The key whose character `character` is, in either case of a letter; Key::None for any other
// character.
Key platform_key_from_character(uint32_t character);

// platform_render.mm
// `metal_layer` is the CAMetalLayer of the window's view; null in headless mode.
bool platform_renderer_create(const PlatformOptions *options, void *metal_layer);
void platform_renderer_destroy();
// Whether platform_wait_events has to call platform_renderer_present_pending now: a frame waits
// for a drawable that has arrived, or the first thread asked for the last frame again. The mutex
// must be held.
bool platform_renderer_has_work();
// Presents the frame that found no drawable when it was rendered, or the last frame again. Called
// by the main loop thread without the mutex.
void platform_renderer_present_pending();

// platform_watch.mm
// Removes every watch as platform_unwatch_directory does. Called by platform_destroy.
void platform_watches_destroy();

// platform.mm
// Hands a request to the first thread and wakes its run loop. Waits for room when
// PLATFORM_FIRST_THREAD_REQUEST_LIMIT requests are queued, and with `should_wait` until the first
// thread has finished the request. Called by the main loop thread without the mutex.
void platform_first_thread_request(const FirstThreadRequest *request, bool should_wait);
// Asks the first thread to make the window what PlatformShared says it should be. Called by the
// main loop thread without the mutex; costs nothing while an earlier call is still on its way.
void platform_window_request_changes();
// Queues a QuitRequest unless one is already waiting for its answer. First thread.
void platform_quit_request_begin();

// platform_window.mm, all called by the first thread.
// Creates the hidden window with its view and returns the view's CAMetalLayer.
void *platform_window_create(String title);
void platform_window_destroy();
void platform_window_apply_changes();
void platform_window_end_text_composition();
void platform_window_send_test_input(const PlatformTestInput *input);
void platform_window_read_test_window(PlatformTestWindow *test_window);
