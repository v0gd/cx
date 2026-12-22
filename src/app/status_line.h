#pragma once

#include "app/command.h"
#include "app/theme.h"
#include "base/base.h"
#include "base/string.h"
#include "render/draw.h"

struct App;

// The status line is the bottom row of the window. Left: the latest message, in the text, warning
// or error color. Right, each item separated from the next by a border, for the active tab:
//   - what project_git adds (project_git_add_status_items), also when there is no tab;
//   - the progress of the job the user waits for: "loading 43%", "saving 80%";
//   - line and column of the main caret, "line 12, column 5". The column counts the clusters in front
//     of the caret; where the caret is more than SEGMENT_SIZE_LIMIT bytes into its line it counts
//     bytes instead, "line 1, byte 1048577", so that a huge line costs nothing;
//   - the number of selections when there is more than one, "3 selections";
//   - the selected bytes when anything is selected, "120 bytes selected";
//   - the encoding ("UTF-8", "UTF-8 BOM", "UTF-16 LE", "UTF-16 BE"), the line terminator ("LF",
//     "CRLF"), the indentation ("4 spaces", "tab characters") and the language.
// The message comes first: it gets the room it needs, up to STATUS_MESSAGE_WIDTH_SHARE of the row.
// Items that do not fit into the rest are left out, from the left.
//
// A message stays until the next one replaces it; a warning or an error also goes away with the
// next command the user gives. Messages are built in a fixed buffer: one that is longer is cut, and the row
// shows as much of it as fits in front of the items, ending in "…".

constexpr uint32_t STATUS_MESSAGE_SIZE_LIMIT = 1024;
constexpr float STATUS_MESSAGE_WIDTH_SHARE = 0.6f;
constexpr uint32_t STATUS_MESSAGE_PATH_SIZE_LIMIT = 256;

enum struct MessageKind : uint8_t {
    Information,
    Warning,
    Error,
};

constexpr uint32_t STATUS_ITEM_LIMIT = 16;
constexpr uint32_t STATUS_ITEM_SIZE_LIMIT = 64;

struct StatusItem {
    uint8_t text[STATUS_ITEM_SIZE_LIMIT];
    uint32_t text_size;
    ThemeColor color;
    Command command;           // what a press on the item asks for; None for an item that only shows text
    bool is_continuation;      // stands beside the item before it, without a border between the two
};

struct StatusLine {
    uint8_t message[STATUS_MESSAGE_SIZE_LIMIT];
    uint32_t message_size;
    MessageKind message_kind;
    // Counts the messages from 1, so that who wrote one can tell later whether it is still shown.
    uint32_t message_sequence;
    // The items of the frame that is being drawn, from left to right.
    StatusItem items[STATUS_ITEM_LIMIT];
    uint32_t item_count;
};

// A message is written in two steps, so that it can name files and numbers without other memory:
//     StringBuilder message = status_line_begin_message(app, MessageKind::Error);
//     string_builder_append(&message, ...);
//     status_line_end_message(app, &message);
// Between the two the status line holds no message. Bytes that cannot be shown as text are drawn
// as escapes, so a file name may be appended as it is.
StringBuilder status_line_begin_message(App *app, MessageKind kind);
void status_line_end_message(App *app, const StringBuilder *message);
void status_line_set_message(App *app, MessageKind kind, String text);
// Appends a path to a message. Of a path longer than STATUS_MESSAGE_PATH_SIZE_LIMIT bytes only the
// end is appended, behind "…", so that a long path leaves room for the reason behind it.
void status_line_append_path(StringBuilder *message, String path);
// Removes the message when it is a warning or an error: called for every command the user gives.
void status_line_dismiss_problem(App *app);
String status_line_message(const App *app);

// Adds an item to the status line of this frame. For the parts that are asked for their items
// while the status line is drawn. Text beyond STATUS_ITEM_SIZE_LIMIT bytes is cut; an item beyond
// STATUS_ITEM_LIMIT is dropped.
void status_line_add_item(App *app, String text, ThemeColor color);
// Adds an item that is a button: a press on it executes `command` when the frame is complete
// (app_defer_command). It is drawn like the other items, and as a control while the pointer is
// over it.
void status_line_add_button_item(App *app, String text, ThemeColor color, Command command);
// Continues the item added last with text in another color: the two are one item with one border,
// kept or left out together. Does nothing when no item was added in this frame.
void status_line_continue_item(App *app, String text, ThemeColor color);

// Draws the status line into `rectangle`. O(cells of the row + selections of the active view),
// plus at most SEGMENT_SIZE_LIMIT bytes of the caret's line for the column.
void status_line_draw(App *app, Rectangle rectangle);
