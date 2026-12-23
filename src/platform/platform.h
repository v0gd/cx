#pragma once

#include "base/base.h"
#include "base/memory.h"
#include "render/draw.h"
#include "render/glyph_atlas.h"

// Everything that needs AppKit or Metal: the window, input, drawing a DrawList, the clipboard,
// system panels and file system notifications. The rest of the program is plain C++ and never sees
// an Objective-C type.
//
// Two threads. AppKit does not return from its own loop while the user resizes the window or holds
// a menu open, so it keeps the thread the process started on, and the application's main loop runs
// on a second thread that the application starts:
//
//     first thread                          main loop thread
//     platform_create(&options);
//     <start the main loop thread>          while (running) {
//     platform_run_system_loop();               count = platform_wait_events(events, capacity, timeout);
//     <join the main loop thread>               <update state from events, build a DrawList if anything changed>
//     platform_destroy();                       platform_render(&draw_list, &atlas, background);
//                                           }
//                                           platform_stop_system_loop();
//
// AppKit delivers input through delegate methods on the first thread; the platform layer only turns
// those into PlatformEvent values and queues them. The first thread never waits for the main loop
// thread. platform_create, platform_run_system_loop and platform_destroy are called from the first
// thread, platform_wake from any thread, every other function from the main loop thread.
//
// platform_create installs a fixed menu bar:
//   cx:     About cx, Hide cx (Command+H), Hide Others (Option+Command+H), Show All, Quit cx (Command+Q)
//   Edit:   Undo, Redo, Cut, Copy, Paste, Select All, and the items the system adds
//   Window: Minimize (Command+M), Zoom, Enter Full Screen (Control+Command+F)
//   Help:   Key List (F1), and the search field the system adds
// Quit arrives as QuitRequest. An Edit item or Key List, chosen with the pointer or by its key
// equivalent while the window has the focus, arrives as the KeyPress of that key equivalent
// (Command+Z, Shift+Command+Z, Command+X, Command+C, Command+V, Command+A, F1); while a system panel
// has the focus an Edit item acts on the panel and Key List does nothing. The other key equivalents
// above and those of the system's items are handled by the system and never arrive as KeyPress.
//
// resources/Info.plist belongs to this module. It declares the bundle (identifier, name,
// executable, package type APPL, minimum system version 14.0) and two document types with role
// Editor and handler rank Alternate, so that cx is offered for folders (public.folder) and files
// (public.text, public.data) without becoming the default application for either.

enum struct Key : uint8_t {
    None,
    A,
    B,
    C,
    D,
    E,
    F,
    G,
    H,
    I,
    J,
    K,
    L,
    M,
    N,
    O,
    P,
    Q,
    R,
    S,
    T,
    U,
    V,
    W,
    X,
    Y,
    Z,
    Digit0,
    Digit1,
    Digit2,
    Digit3,
    Digit4,
    Digit5,
    Digit6,
    Digit7,
    Digit8,
    Digit9,
    F1,
    F2,
    F3,
    F4,
    F5,
    F6,
    F7,
    F8,
    F9,
    F10,
    F11,
    F12,
    Escape,
    Return,
    Tab,
    Space,
    Backspace,
    Delete,
    Left,
    Right,
    Up,
    Down,
    Home,
    End,
    PageUp,
    PageDown,
    Minus,
    Equal,
    Plus,
    LeftBracket,
    RightBracket,
    Backslash,
    Semicolon,
    Quote,
    Comma,
    Period,
    Slash,
    Grave,
    Count,
};

constexpr uint8_t MODIFIER_SHIFT = 1;
constexpr uint8_t MODIFIER_CONTROL = 2;
constexpr uint8_t MODIFIER_OPTION = 4;
constexpr uint8_t MODIFIER_COMMAND = 8;

enum struct PointerButton : uint8_t {
    Left,
    Right,
    Middle,
};

enum struct ScrollPhase : uint8_t {
    Single,     // a wheel with notches: no gesture
    Begin,      // fingers started to move
    Continue,
    End,        // fingers lifted
    Momentum,   // the system keeps scrolling after End
};

enum struct PlatformEventKind : uint8_t {
    None,
    // A key was pressed and did not become text: every key with Command or Control held, and keys
    // such as arrows, Return, Tab, Backspace and Escape. Fields: key, modifiers, is_repeat.
    //
    // A key that produces a character is named by the first of these rules that yields a Key (the
    // characters of keys are a-z, 0-9 and - = + [ ] \ ; ' , . / `):
    //   1. Shift is held and the character the keyboard layout produces with Shift alone belongs
    //      to a Key that is not a letter, and is not what the key produces without Shift: that
    //      Key, reported without MODIFIER_SHIFT, which was spent on the character (German Shift+7
    //      is Slash, US Shift+= is Plus; Shift with 5 of the numeric keypad is Shift+Digit5).
    //   2. The character the layout produces with Command alone, ignoring case. Layouts for other
    //      scripts produce Latin letters there: the Russian key for "я" is Z.
    //   3. The key at the same place of the ANSI US layout (German "ü" is LeftBracket).
    // A key that still has no Key (F13 and above, media keys) produces no event.
    //
    // While an input method composes, it is offered every key first, also with Control or Command;
    // a key it uses produces no KeyPress.
    KeyPress,
    // Text was typed or committed by an input method; it is valid UTF-8 and is inserted at the
    // carets. Ends a composition in progress; no empty TextComposition precedes it. Fields: text.
    //
    // A held key repeats: the accent menu of held keys is off for the process (accents are typed
    // with dead keys, which arrive as TextComposition and TextInput), and a request of an input
    // method to replace text outside its own composition is ignored.
    TextInput,
    // The uncommitted text of an input method changed; it is valid UTF-8 and is not part of the
    // document. Empty text means the composition was cancelled. Fields: text,
    // composition_selection_offset, composition_selection_size.
    TextComposition,
    // Fields: button, x, y, modifiers, press_count.
    PointerPress,
    // Fields: button, x, y, modifiers.
    PointerRelease,
    // The pointer moved, with or without a button held. Fields: x, y, modifiers.
    PointerMove,
    // The pointer left the window.
    PointerLeave,
    // Fields: delta_x, delta_y, is_delta_in_rows, scroll_phase, x, y, modifiers.
    // A trackpad or Magic Mouse reports pixels. A wheel with notches sets is_delta_in_rows: the
    // deltas count rows and cells (fractions occur) and the caller multiplies them by its cell
    // size. The events from Begin through the Momentum events after End belong to whatever was
    // under the pointer at Begin, wherever the pointer is now.
    Scroll,
    // The drawable area changed size, moved to a display with another scale, or another member of
    // WindowState except is_focused changed (full screen entered or left); delivered when the
    // change is complete. Fields: width, height, scale_factor.
    WindowResize,
    // Fields: is_focused.
    WindowFocus,
    // The user asked to close the window or quit, or the system asks because of a logout, restart
    // or shutdown, or the process got SIGTERM, SIGHUP or SIGINT (Control+C in the terminal it was
    // started from, that terminal closing); a headless process has no user to ask and ends at
    // such a signal as every process does. The request stays pending, and the system waits, until
    // the application calls platform_answer_quit_request.
    QuitRequest,
    // The user asked to open a file or directory: Finder, the Dock, or a drop on the window.
    // Requests the application was launched with are delivered by the first call of
    // platform_wait_events. Command-line arguments are never reported: the application reads them
    // itself. Fields: text (an absolute path).
    PathOpen,
    // Something changed in a directory at or below a watched directory. Fields: watch_id, text,
    // is_subtree_changed.
    // text: the directory whose entries were created, removed, renamed or modified, relative to
    // the watched directory ("src/text"; empty for the watched directory itself). The caller lists
    // it or checks its files.
    // is_subtree_changed: everything at or below `text` must be rechecked, because details were
    // lost, the watched directory itself was moved or removed, or the watch was started after
    // platform_watch_directory had returned.
    // A directory is reported once per call of platform_wait_events. At most
    // PLATFORM_WATCH_CHANGE_LIMIT directories are held per watch; beyond that they collapse into
    // one event with empty text and is_subtree_changed. A directory whose `text` would be longer
    // than PLATFORM_WATCH_PATH_SIZE_LIMIT bytes is reported as its nearest ancestor that fits, with
    // is_subtree_changed.
    DirectoryChange,
    // Another thread called platform_wake, or a watch was refused for the first time after
    // platform_watch_directory had returned (platform_watch_is_refused).
    Wake,
};

struct PlatformEvent {
    PlatformEventKind kind;
    Key key;
    uint8_t modifiers;
    PointerButton button;
    uint8_t press_count;   // 1, then 2 and 3 for presses in quick succession at the same place
    bool is_repeat;        // the key is being held
    bool is_focused;
    bool is_delta_in_rows;
    bool is_subtree_changed;
    ScrollPhase scroll_phase;
    float x;               // pointer position in pixels from the top-left corner of the window
    float y;
    float delta_x;         // distance to move the content by; positive delta_y moves it down, toward its start
    float delta_y;
    uint32_t width;        // pixels
    uint32_t height;
    float scale_factor;    // pixels per point
    uint32_t watch_id;
    uint32_t composition_selection_offset;   // the bytes of `text` the input method works on;
    uint32_t composition_selection_size;     // size 0: its caret
    String text;           // valid until the next call of platform_wait_events
};

struct PlatformOptions {
    String window_title;   // cut like the title of platform_set_window_title
    // No window, no input and no system loop: every function is called from one thread and
    // platform_run_system_loop is not called. Frames are rendered into an offscreen texture of the
    // given size and platform_render returns when the frame is complete. The clipboard is a
    // private buffer under the same rules. platform_wait_events delivers the WindowResize with the
    // headless size and afterwards only Wake and DirectoryChange. The panels return false at once.
    // For tests and screenshots.
    bool is_headless;
    uint32_t headless_width;
    uint32_t headless_height;
    float headless_scale_factor;
};

struct WindowState {
    uint32_t width;                  // drawable area in pixels
    uint32_t height;
    float scale_factor;
    bool is_focused;
    bool is_fullscreen;
    // The window has no system title bar; its top strip is drawn by the application. The system's
    // window buttons sit in that strip and cover this many pixels from the left edge; 0 in full
    // screen and headless.
    float window_buttons_width;
    float title_strip_height;        // the height the system would use for a title bar; 0 headless
    // The system rounds the corners of the window with this radius and cuts off what is drawn
    // outside; 0 in full screen and headless.
    float corner_radius;
};

// False, with nothing created, when the system gives no Metal device or no window, when a platform
// exists already, or when the headless size is not 1 to 16384 pixels each way or the headless scale
// factor is not above 0 and at most 16.
// Raises the limit of open files of the process, which is 256 when the Finder or the Dock starts
// it, to the smaller of its hard limit and what the system gives one process
// (kern.maxfilesperproc), and never lowers it: see platform_watch_directory for what watches hold.
bool platform_create(const PlatformOptions *options);
// Removes every watch as platform_unwatch_directory does, without waiting for the system.
void platform_destroy();
// Runs AppKit's loop; returns after platform_stop_system_loop.
void platform_run_system_loop();
void platform_stop_system_loop();
// The state now, which may be ahead of the events delivered so far.
WindowState platform_window_state();

constexpr uint32_t PLATFORM_EVENT_LIMIT = 4096;
constexpr uint64_t PLATFORM_EVENT_TEXT_SIZE_LIMIT = 4ull << 20;

// Waits until an event is available or `timeout_seconds` passed (0: do not wait; negative: wait
// without limit), then writes the events that are available, at most `event_capacity`, and returns
// their number. The first call delivers a WindowResize with the initial size; with a window it
// first waits, whatever the timeout, until AppKit has finished launching.
//
// The queue holds at most PLATFORM_EVENT_LIMIT events and PLATFORM_EVENT_TEXT_SIZE_LIMIT bytes of
// their text. A PointerMove that follows a PointerMove replaces it. When the queue is full, a
// Scroll is added to the last queued Scroll of the same phase and unit, WindowResize and
// WindowFocus replace the queued one of their kind, and anything else is dropped; except that a
// WindowResize, WindowFocus or QuitRequest with none of its kind queued is held back and delivered
// when there is room.
//
// A call costs O(events written); the events and text that stay queued are moved once for every
// PLATFORM_EVENT_LIMIT events and PLATFORM_EVENT_TEXT_SIZE_LIMIT bytes that pass through the queue.
uint32_t platform_wait_events(PlatformEvent *events, uint32_t event_capacity, double timeout_seconds);

// Makes platform_wait_events return with a Wake event. Any number of calls before it returns
// produce one Wake; a call while one is pending costs one atomic exchange.
void platform_wake();

// should_quit: the application ends now; it leaves its loop. Otherwise the request is refused,
// which also cancels a logout, restart or shutdown in progress.
void platform_answer_quit_request(bool should_quit);

// Copies the changed atlas texels to the GPU, draws the list over `background` at the size the
// list was begun with, and presents the frame in step with the display. Blocks until the display
// can take another frame, which paces the main loop at the refresh rate while it keeps drawing.
// While the window is being resized a frame may be shown that is smaller or larger than the
// window: it stays anchored at the top-left corner, unscaled. While the window is not visible
// nothing is drawn and the call returns after about one refresh interval. The window appears on
// the screen with its first frame.
//
// On the calling thread a call costs one copy of the instances, the batches and the changed texels
// and one draw call per batch; before it changes texels it waits for the GPU to finish the frames
// that still read them. At most DRAW_INSTANCE_LIMIT instances and DRAW_BATCH_LIMIT batches are drawn.
void platform_render(const DrawList *draw_list, GlyphAtlas *atlas, Color background);
// Headless only: copies the frame rendered last into `arena`, as `height` rows of `width` BGRA
// pixels from the top. False when the arena is full or nothing was rendered.
bool platform_read_frame(Arena *arena, uint8_t **pixels, uint32_t *width, uint32_t *height);
// Headless only: writes the frame rendered last as a PNG file.
bool platform_save_frame(String png_path);

constexpr uint64_t PLATFORM_CLIPBOARD_SIZE_LIMIT = 64ull << 20;

enum struct ClipboardResult : uint8_t {
    Ok,
    Empty,      // the clipboard holds no text
    TooLarge,   // more than PLATFORM_CLIPBOARD_SIZE_LIMIT bytes, or more than `arena` has room for
    Failed,     // the system did not take or give the text
};

// `text` is arbitrary bytes. Other applications receive it as UTF-8 in which every byte that is
// not part of valid UTF-8 is replaced by U+FFFD. TooLarge leaves the clipboard unchanged; Failed
// leaves it unchanged or, when the system refused the text only after it had made room for it,
// empty. After anything but Ok the caller must not delete what it meant to cut. Both functions
// cost O(text.size) and wait for the first thread, which copies the text.
ClipboardResult platform_write_clipboard_text(String text);
// For as long as the clipboard still holds what cx put there, exactly those bytes (they travel in
// a second clipboard type that only cx reads). Otherwise the text of the clipboard as valid UTF-8,
// with line terminators and normalization untouched.
ClipboardResult platform_read_clipboard_text(Arena *arena, String *text);

enum struct PointerShape : uint8_t {
    Arrow,
    TextBeam,
    Hand,
    ResizeHorizontal,
};

void platform_set_pointer_shape(PointerShape shape);
// Where the caret is, so that an input method can place its candidate window next to it.
void platform_set_text_input_rectangle(Rectangle rectangle);
// The input method drops its uncommitted text, and no TextComposition for it is delivered after
// this call returns. The application calls this before it moves the caret, changes the document or
// shows another view while a composition is in progress, after deciding itself whether to insert
// the text it was last shown.
void platform_end_text_composition();
constexpr uint64_t PLATFORM_TITLE_SIZE_LIMIT = 1024;

// Shown by the system in Mission Control and the Window menu. A title of more than
// PLATFORM_TITLE_SIZE_LIMIT bytes is cut there, between code points.
void platform_set_window_title(String title);
// Whether the system draws its window buttons for a dark or a light background.
void platform_set_window_is_dark(bool is_dark);

constexpr uint32_t PLATFORM_DRAG_RECTANGLE_LIMIT = 16;

// The parts of the window that behave like a title bar, in pixels: a press there moves the window
// with the pointer, and a double press does what the user chose in System Settings for title bars.
// Neither is reported as an event. Replaces the previous set; at most
// PLATFORM_DRAG_RECTANGLE_LIMIT are used.
void platform_set_window_drag_rectangles(const Rectangle *rectangles, uint32_t rectangle_count);

// System panels. Each blocks until the user answers and returns false when they cancel or `arena`
// is full. Paths are absolute.
// A directory to open as a project, or a file.
bool platform_choose_open_path(Arena *arena, String *path);
bool platform_choose_save_path(String suggested_directory, String suggested_name, Arena *arena, String *path);

constexpr uint32_t PLATFORM_WATCH_LIMIT = 64;
constexpr uint32_t PLATFORM_WATCH_CHANGE_LIMIT = 256;
constexpr uint64_t PLATFORM_WATCH_PATH_SIZE_LIMIT = 1024;
// The longest that the calls of platform_watch_directory between two calls of
// platform_wait_events wait for the system's answers together: four times what one answer takes
// while the system is idle (half a millisecond).
constexpr uint64_t PLATFORM_WATCH_START_WAIT_NANOSECONDS = 2000000;
// After this time a watch that was refused asks again.
constexpr uint64_t PLATFORM_WATCH_RETRY_NANOSECONDS = 5000000000;
// The file descriptors that a start of a watch leaves free for everything else. What src/file
// holds at once is 7 for a save in place (the directory, the file twice, the file being written,
// the recovery directory and two files in it), 4 for the load of a large file and 3 for a recovery
// file: 14 together. The reserve is that more than four times, for the jobs that run beside them.
constexpr uint32_t PLATFORM_WATCH_DESCRIPTOR_RESERVE = 64;
// A process that holds this many file descriptors or more counts as having none free.
constexpr uint32_t PLATFORM_WATCH_COUNTED_DESCRIPTOR_LIMIT = 16384;

// Starts reporting changes at or below the directory `path` (resolved, see file_path_resolve) as
// DirectoryChange events, grouped over about a quarter of a second. Returns the watch id, or
// INVALID_INDEX when PLATFORM_WATCH_LIMIT watches exist or `path` can never be watched: it is no
// absolute path of a directory, is not valid UTF-8 or has 4096 bytes or more.
//
// The system is asked on a thread of the platform, one watch after the other, and takes many
// seconds to answer while it is busy. The call reads the status of `path`, which is its one step
// that waits for as long as a volume does not answer, and then waits for the system's answer: the
// calls between two calls of platform_wait_events wait PLATFORM_WATCH_START_WAIT_NANOSECONDS
// together (the thread wakes up to a millisecond after that), and a call does not wait at all
// while an earlier watch still waits for its answer. So the calls of one frame cost at most about
// 3 ms together and a few microseconds each, however many they are.
// - Started within the wait: the watch reports every change after the call, and the answer is
//   not reported.
// - Started later: the watch then reports one DirectoryChange with empty text and
//   is_subtree_changed, which stands for whatever changed since the call, and from then on every
//   change.
// - Refused, within the wait or later: the watch stays, reports nothing and asks again every
//   PLATFORM_WATCH_RETRY_NANOSECONDS for as long as it exists (platform_watch_is_refused). When
//   it is started after all, it reports like one that is started later. A watch is refused when
//   the system refuses it, and when starting it would leave the process fewer than
//   PLATFORM_WATCH_DESCRIPTOR_RESERVE free file descriptors, so that watches never take the
//   descriptors that a save needs.
// So a caller that reads the directory after the call misses no change in any case: whatever
// changes after that reading is followed by a DirectoryChange at or above it, at the latest when
// the watch is started. The system may also report a change that was made up to a second before
// it was asked.
//
// A watch holds one file descriptor for every directory from "/" down to `path` and 3 more:
// PLATFORM_WATCH_LIMIT watches of directories 12 levels below "/" hold 1024. The free descriptors
// are counted before every start on the thread that asks the system, by listing the descriptors
// of the process: 1 microsecond for 20 of them, 5 for 1000, 13 for 4000.
uint32_t platform_watch_directory(String path);
// Whether the watch reports nothing because its last start was refused; false for an id that
// names no watch. It becomes true within the call of platform_watch_directory or later, when
// platform_wait_events returns with a Wake, and false when the watch is started after all, of
// which the DirectoryChange of its start tells. Costs one acquisition of the mutex.
bool platform_watch_is_refused(uint32_t watch_id);
// When this returns, no DirectoryChange of the watch is delivered any more, pending ones included,
// and its id is free for the next platform_watch_directory. An id that names no watch is ignored.
// Never waits for the system, whatever the state of the watch: one that has not asked the system
// yet never does, and what the system holds for the others is given back on a thread of the
// platform. PLATFORM_WATCH_LIMIT counts the watches that exist. For a moment after this call, and
// after platform_destroy, the removed watches still hold their file descriptors, and one that was
// removed while the system was asked holds them until the system has answered.
void platform_unwatch_directory(uint32_t watch_id);
