#pragma once

#include "base/base.h"
#include "base/memory.h"
#include "render/draw.h"
#include "render/glyph_atlas.h"

// Everything that needs AppKit or Metal: the window, input, drawing a DrawList, the clipboard,
// system panels and file system notifications. The rest of the program is plain C++ and never sees
// an Objective-C type.
//
// The application owns the main loop:
//
//     while (running) {
//         uint32_t count = platform_wait_events(events, capacity, timeout);
//         <update state from events, build a DrawList if anything changed>
//         platform_render(&draw_list, &atlas, background);
//     }
//
// AppKit delivers input through delegate methods; the platform layer only turns those into Event
// values and queues them. All functions are called from the main thread except platform_wake.

enum struct Key : uint8_t {
    None,
    A, B, C, D, E, F, G, H, I, J, K, L, M, N, O, P, Q, R, S, T, U, V, W, X, Y, Z,
    Digit0, Digit1, Digit2, Digit3, Digit4, Digit5, Digit6, Digit7, Digit8, Digit9,
    F1, F2, F3, F4, F5, F6, F7, F8, F9, F10, F11, F12,
    Escape, Return, Tab, Space, Backspace, Delete,
    Left, Right, Up, Down, Home, End, PageUp, PageDown,
    Minus, Equal, LeftBracket, RightBracket, Backslash, Semicolon, Quote, Comma, Period, Slash, Grave,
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

enum struct EventKind : uint8_t {
    // A key went down and did not become text: every key with Command or Control held, and keys
    // such as arrows, Return, Tab, Backspace and Escape. Letters and punctuation are identified by
    // the character the keyboard layout produces, so Command+Z is the key labelled Z.
    // Fields: key, modifiers, is_repeat.
    KeyPress,
    // Text was typed or committed by an input method. Fields: text.
    TextInput,
    // The uncommitted text of an input method changed; empty text means it ended. The text is not
    // part of the document. Fields: text.
    TextComposition,
    // Fields: button, x, y, modifiers, press_count.
    PointerPress,
    // Fields: button, x, y, modifiers.
    PointerRelease,
    // The pointer moved, with or without a button held. Fields: x, y, modifiers.
    PointerMove,
    // The pointer left the window.
    PointerLeave,
    // Fields: delta_x, delta_y, x, y, modifiers.
    Scroll,
    // The drawable area changed size or moved to a display with another scale. Fields: width, height, scale_factor.
    WindowResize,
    // Fields: is_focused.
    WindowFocus,
    // The user asked to close the window or quit; the application decides (unsaved documents).
    QuitRequest,
    // The user asked to open a file or directory: Finder, the Dock, or a drop on the window. Fields: text (a path).
    PathOpen,
    // Something changed at or below a watched directory. Fields: watch_id, text (the path that
    // changed; the watched directory itself when details were lost and everything must be rechecked).
    DirectoryChange,
    // Another thread called platform_wake.
    Wake,
};

struct Event {
    EventKind kind;
    Key key;
    uint8_t modifiers;
    PointerButton button;
    uint8_t press_count;   // 1, then 2 and 3 for presses in quick succession at the same place
    bool is_repeat;        // the key is being held down
    bool is_focused;
    float x;               // pointer position in pixels from the top-left corner of the window
    float y;
    float delta_x;         // pixels to move the content by; positive delta_y moves it down, toward its start
    float delta_y;
    uint32_t width;        // pixels
    uint32_t height;
    float scale_factor;    // pixels per point
    uint32_t watch_id;
    String text;           // valid until the next call of platform_wait_events
};

struct PlatformOptions {
    String window_title;
    // No window, no input: frames are rendered into an offscreen texture of the given size and the
    // clipboard is a private buffer. For tests and screenshots.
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
    // window buttons sit in that strip and cover this many pixels from the left edge.
    float window_buttons_width;
    float title_strip_height;        // the height the system would use for a title bar
};

bool platform_create(const PlatformOptions *options);
void platform_destroy();
WindowState platform_window_state();

// Waits until an event is available or `timeout_seconds` passed (0: do not wait; negative: wait
// without limit), then writes the events that are available, at most `event_capacity`, and returns
// their number. The first call delivers a WindowResize with the initial size.
uint32_t platform_wait_events(Event *events, uint32_t event_capacity, double timeout_seconds);

// Makes platform_wait_events return with a Wake event. Safe to call from any thread.
void platform_wake();

// While the user resizes the window, AppKit runs its own loop inside platform_wait_events. So that
// the window keeps redrawing, the platform layer calls this function with each WindowResize.
// Implemented by the application; must not call platform_wait_events.
void platform_frame_during_resize(const Event *event);

// Copies the changed atlas texels to the GPU, draws the list over `background` and presents the
// frame in step with the display. Blocks until the display can take another frame, which paces the
// main loop at the refresh rate while it keeps drawing.
void platform_render(const DrawList *draw_list, GlyphAtlas *atlas, Color background);
// Headless only: writes the frame rendered last as a PNG file.
bool platform_save_frame(String png_path);

// Empty when the clipboard holds no text or the text does not fit into `arena`.
String platform_clipboard_text(Arena *arena);
void platform_set_clipboard_text(String text);

enum struct PointerShape : uint8_t {
    Arrow,
    TextBeam,
    Hand,
    ResizeHorizontal,
};

void platform_set_pointer_shape(PointerShape shape);
// Where the caret is, so that an input method can place its candidate window next to it.
void platform_set_text_input_rectangle(Rectangle rectangle);
// Shown by the system in Mission Control and the Window menu.
void platform_set_window_title(String title);
void platform_set_window_is_dark(bool is_dark);
// Call on a PointerPress in an empty part of the title strip: the system moves the window with the
// pointer until release. A double press there zooms the window.
void platform_begin_window_drag();
void platform_zoom_window();

// System panels. Each blocks until the user answers and returns false when they cancel.
bool platform_choose_directory(Arena *arena, String *path);
bool platform_choose_save_path(String suggested_directory, String suggested_name, Arena *arena, String *path);

constexpr uint32_t PLATFORM_WATCH_LIMIT = 64;

// Starts reporting changes at or below `path` as DirectoryChange events, grouped over about a
// quarter of a second. Returns the watch id, or INVALID_INDEX when PLATFORM_WATCH_LIMIT is reached.
uint32_t platform_watch_directory(String path);
void platform_unwatch_directory(uint32_t watch_id);
