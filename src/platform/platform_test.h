#pragma once

#include "platform/platform.h"

// Hooks for the tests of the platform layer. The application does not use them.

// Queues an event the way the window does, under the rules of platform_wait_events. `event->text`
// is copied. False when the event was dropped. Callable from any thread after platform_create.
bool platform_test_push_event(const PlatformEvent *event);

// Notes that `directory`, a path below the watched directory of the watch `watch_id`, changed, the
// way the watch does when the system reports it. Callable from any thread.
void platform_test_add_watch_change(uint32_t watch_id, String directory, bool is_subtree_changed);

// The five settings below belong to the process, not to a platform: they are callable at any time
// from the main loop thread and stay as they are across platform_destroy and platform_create.

// Every start of a watch waits `delay_nanoseconds` before it asks the system, as a busy system
// makes it wait; 0, the default, for none. Starts that are waiting follow the new delay at once,
// counted from when they began to wait.
void platform_test_set_watch_start_delay(uint64_t delay_nanoseconds);

// platform_watch_directory waits `wait_nanoseconds` for the system's answer instead of
// PLATFORM_WATCH_START_WAIT_NANOSECONDS. With UINT64_MAX it waits until the answer, however long
// that takes and also behind earlier starts: no watch is answered late then, and none reports the
// change of its whole directory for that. For tests that count what a watch reports.
void platform_test_set_watch_start_wait(uint64_t wait_nanoseconds);

// Every report of the system to a watch waits `delay_nanoseconds` on the thread it arrives on
// before it is looked at, so that the reports behind it are still on their way when the test goes
// on; 0, the default, for none.
void platform_test_set_watch_report_delay(uint64_t delay_nanoseconds);

// The next `start_count` starts of watches are refused the way the system refuses one, without
// asking it, and a refused watch asks again after `retry_nanoseconds` instead of
// PLATFORM_WATCH_RETRY_NANOSECONDS.
void platform_test_refuse_watch_starts(uint32_t start_count, uint64_t retry_nanoseconds);

// While set, platform_watch_directory hands out ids exactly as always but never asks the system:
// such a watch reports only what platform_test_add_watch_change adds, for as long as it exists.
// The default is that the system is asked.
void platform_test_silence_watches(bool should_silence);

// Whether platform_watch_directory returned the id of this watch before the system had answered,
// so that the watch reports the change of its whole directory when it has.
bool platform_test_is_watch_late(uint32_t watch_id);

// Whether a start has begun and is not finished: it waits for the delay of the tests or for the
// system's answer, for whatever watch and platform of the process. A watch that is removed from
// then on is still asked for; one whose start has not begun never is.
bool platform_test_is_watch_start_in_progress();

// The number of starts of watches that asked the system since the platform was created.
uint64_t platform_test_asked_watch_start_count();

// The number of starts that are not finished, for whatever watch and platform of the process:
// those that wait for an earlier one or for the system's answer, and those of refused watches
// that will ask again. At 0 every watch that exists either reports or is silent.
uint32_t platform_test_unfinished_watch_start_count();

// Names the key with the virtual key code `key_code`, pressed with `modifiers`, the way KeyPress
// does under the keyboard layout with the input source id `layout_identifier`
// ("com.apple.keylayout.German"). False when the system has no such layout. Called from the thread
// the process started on.
bool platform_test_name_key(String layout_identifier, uint16_t key_code, uint8_t modifiers, Key *key, uint8_t *named_modifiers);

enum struct PlatformTestInputKind : uint8_t {
    KeyPress,           // key_code, modifiers, is_repeat, text: the characters of the key
    PointerPress,       // button, x, y, modifiers, press_count
    PointerRelease,     // button, x, y, modifiers
    PointerMove,        // x, y, modifiers
    Scroll,             // delta_x, delta_y, is_delta_in_rows, scroll_phase, x, y
    TextInput,          // text: what an input method commits
    TextComposition,    // text, selection_offset, selection_size: what an input method marks
    EditCommand,        // key: Z, X, C, V or A as chosen from the Edit menu; modifiers: MODIFIER_SHIFT for Redo
    PointerLeave,
    WindowSize,         // x, y: the new size of the window's content in points
    WindowHide,         // the window leaves the screen
    WindowShow,         // and returns to it
    QuitEvent,          // the Apple event with which the Dock, a logout, a restart and a shutdown ask the application to quit
    VisibilityAssume,   // from now on the window counts as visible while it is on the screen, whatever covers it
    VisibilityObserve,  // from now on it is visible when the system says so, as without the tests
};

struct PlatformTestInput {
    PlatformTestInputKind kind;
    Key key;
    uint16_t key_code;      // a virtual key code of the system (kVK_...)
    uint8_t modifiers;
    bool is_repeat;
    PointerButton button;
    uint8_t press_count;
    bool is_delta_in_rows;
    ScrollPhase scroll_phase;
    float x;                // pixels from the top-left corner of the window
    float y;
    float delta_x;          // pixels, or rows and cells with is_delta_in_rows
    float delta_y;
    uint32_t selection_offset;   // UTF-16 code units of `text`, as an input method gives them
    uint32_t selection_size;
    String text;            // valid UTF-8
};

// The time the last platform_render spent from its call until the frame was committed to the GPU:
// its cost on the main loop thread without the wait for the GPU or the display.
uint64_t platform_test_render_encode_nanoseconds();

// The number of frames drawn and handed to the GPU so far. In a window, the frames rendered while
// the window is not visible are not among them.
uint64_t platform_test_drawn_frame_count();

// Windowed mode only. From now on the clipboard functions use a pasteboard of their own instead of
// the user's, with the same code. It starts with `other_text` (valid UTF-8) as another application
// would have put it there, or empty when that has no bytes. Called from the main loop thread.
void platform_test_use_private_clipboard(String other_text);

// Windowed mode only. Builds the NSEvent, or makes the call, that the system would deliver for
// `input` and hands it to the responder method of the window's view on the first thread; returns
// when the view has handled it. Called from the main loop thread.
void platform_test_send_input(const PlatformTestInput *input);
