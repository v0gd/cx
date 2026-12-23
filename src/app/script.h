#pragma once

#include "base/base.h"
#include "base/string.h"
#include "platform/platform.h"

struct App;

// Scripted headless runs, for tests and for screenshots:
//     cx --headless --size <width>x<height> --scale <factor> --script <file> [paths...]
//
// A script is text with one step per line. Empty lines and lines that start with '#' are skipped.
// Positions and sizes are pixels from the top-left corner of the window.
//
//     key <modifiers+key>         A KeyPress: "key Command+S", "key Shift+Left", "key Control+Shift+Tab".
//                                 Modifiers: Shift, Control, Option, Command. Keys: the names of
//                                 enum Key (A, Digit1, F7, Escape, Return, Left, PageDown, Slash, …),
//                                 a digit for a digit key, or the character of the key: - = [ ] \ ; ' , . / `
//                                 The key Plus is written "Plus".
//     text <text>                 A TextInput with the rest of the line (UTF-8, as it is).
//     press <x> <y> [count] [button] [modifiers]
//                                 A PointerPress: count 1 to 3, button left (default), right or middle.
//     release <x> <y> [button]    A PointerRelease.
//     move <x> <y>                A PointerMove.
//     scroll <delta_x> <delta_y> [phase]
//                                 A Scroll in pixels at the place of the last pointer step: one
//                                 that belongs to no gesture, or with the phase begin, continue,
//                                 end or momentum an event of a scroll gesture.
//     resize <width> <height>     A WindowResize at the scale of the run. The frame that is saved
//                                 keeps the size of the run: a larger window is cut off.
//     wait                        Runs frames until no job is unfinished, nothing is due and no
//                                 frame is owed (app_run_until_idle).
//     frame <path.png>            Draws a frame and saves it.
//     answer <button label>       Presses a button of the open question.
//     choose <path>               What the next system panel returns (app_choose_open_path,
//                                 app_choose_save_path): the panels of a headless platform return
//                                 false at once, so the application looks here first.
//
// Every step that is an event becomes a PlatformEvent and one app_run_frame call, so it goes
// through exactly the code that events of platform_wait_events go through. A step whose event the
// application cannot take (app_event_capacity is 0) first runs a frame without events.
//
// A run is deterministic: the caret stays in its visible phase, the glyph atlas has no
// rasterization budget, and time is a counter that every frame advances by
// APP_HEADLESS_FRAME_NANOSECONDS and `wait` advances to whatever is due next. What jobs do between
// two `wait` steps is not: a script waits before it looks. Neither is what the watches report, which
// a headless run asks the system for like any other: a `wait` that has a job to wait for takes the
// DirectoryChange events that have arrived by then, and no other step takes any.

constexpr uint64_t SCRIPT_SIZE_LIMIT = 16ull << 20;
constexpr uint32_t SCRIPT_CHOSEN_PATH_SIZE_LIMIT = 4096;

// What `choose` left for the next panel.
struct ScriptState {
    uint8_t chosen_path[SCRIPT_CHOSEN_PATH_SIZE_LIMIT];
    uint32_t chosen_path_size;
    bool has_chosen_path;
    // App.drawn_frame_count when a panel last took what `choose` left: tells a test whether the
    // frame in front of the panel was drawn.
    uint64_t panel_drawn_frame_count;
    float pointer_x;
    float pointer_y;
};

// Parses "<modifiers+key>". False when a part of it names nothing.
bool script_parse_key(String text, Key *key, uint8_t *modifiers);
// Appends a key as script_parse_key reads it and as the user is shown it: the modifiers in the
// order Control, Option, Shift, Command, then the key by its digit or character where the `key`
// step takes one and by its name otherwise: "Shift+Command+G", "Command+=", "Control+Shift+Tab".
void script_append_key(StringBuilder *text, Key key, uint8_t modifiers);

// Runs one step; `line` is without its line terminator. False when the step failed: `message`
// then says why. A step fails when it cannot be parsed, when its frame cannot be saved, when its
// event stays refused, and when `answer` finds no such button.
bool script_run_step(App *app, String line, StringBuilder *message);
// Runs the steps of `text` up to the first that fails, whose message is preceded by "line <n>: ".
// Stops without a failure when the application quits.
bool script_run(App *app, String text, StringBuilder *message);
// Reads `path` (at most SCRIPT_SIZE_LIMIT bytes) and runs it.
bool script_run_file(App *app, String path, StringBuilder *message);
