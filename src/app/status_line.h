#pragma once

#include "app/command.h"
#include "app/theme.h"
#include "base/base.h"
#include "base/string.h"
#include "render/draw.h"
#include "text/document.h"

struct App;

// The status line is the bottom row of the window. Left: the latest message, in the text, warning
// or error color. At the right end: the `?` button, which opens the key list (app/key_list.h); it
// looks and reacts as a button item does (status_line_add_button_item), is there with every
// window width and takes its room before anything else gets any. Left of it, each item separated
// from the next by a border, for the active tab:
//   - what project_git adds (project_git_add_status_items), also when there is no tab;
//   - the progress of the job the user waits for: "loading 43%", "saving 80%";
//   - line and column of the main caret, "line 12, column 5", both counted from 1. The column is
//     one more than the number of clusters in front of the caret in its line, whatever cells they
//     occupy: a tab character, a wide cluster and an escape are one column each. Where the caret is
//     more than SEGMENT_SIZE_LIMIT bytes into its line the bytes are counted instead, "line 1,
//     byte 1048577", so that a huge line costs nothing. This is the one meaning of line and column
//     in the application: what takes a place from the user takes these numbers
//     (status_line_place_offset);
//   - the number of selections when there is more than one, "3 selections";
//   - the selected bytes when anything is selected, "120 bytes selected";
//   - the encoding ("UTF-8", "UTF-8 BOM", "UTF-16 LE", "UTF-16 BE"), the line terminator ("LF",
//     "CRLF"), the indentation ("4 spaces", "tab characters") and the language. The line
//     terminator is the one that Return inserts and pasted text is given; a file that had both
//     when it was loaded shows both, that one first ("CRLF and LF"), and its lines keep the
//     line terminators they have.
// The message comes first: it gets the room it needs, up to STATUS_MESSAGE_WIDTH_SHARE of the row.
// A message that needs more gives up its path (status_line_append_path) before anything else of
// it: the path is shortened in the middle, at cluster boundaries, to a third of its room in front
// of "…" and the rest behind it (one that status_line_append_path cut at its start, to its end
// behind that "…"). With STATUS_MESSAGE_PATH_CELL_MINIMUM cells of its path the message takes what
// it still needs beyond its share from the items. Where the row has not even that much, the path
// gives way further, down to the "…" alone, and only then the end of the message is cut and ends
// in "…": what stands behind the path, the reason, is whole as long as a cell of the path is shown.
//
// Items that do not fit beside the message are left out one at a time, in this one order, those
// the user can do without first: the encoding, the line terminator, the indentation, the
// language; what project_git adds, from the right (the counts of the tab, the base, the branch);
// the selected bytes, the number of selections, the progress, and last the line and column. The
// line and column give way to a warning or an error, which the next thing the user does removes;
// a message that only informs is cut in front of them instead.
//
// A message stays until the next one replaces it; a warning or an error also goes away with the
// next thing the user does: a command, text, a press of a pointer button, the answer to a
// question. Until then only a message that weighs as much or more replaces it: an error stays
// under warnings and information, a warning under information, and the text of the lighter one
// is dropped. So a note of something that happens by itself never hides a failure the user has
// not seen; of two failures of the same weight the later one is shown. An empty message removes
// the one that is shown, whatever its kind. Messages are built in a fixed buffer: one that is
// longer is cut.

constexpr uint32_t STATUS_MESSAGE_SIZE_LIMIT = 1024;
constexpr float STATUS_MESSAGE_WIDTH_SHARE = 0.6f;
constexpr uint32_t STATUS_MESSAGE_PATH_SIZE_LIMIT = 256;
constexpr uint32_t STATUS_MESSAGE_PATH_CELL_MINIMUM = 16;

// From the lightest to the heaviest.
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
    bool is_left_out;          // the row had no room for it when it was drawn
};

struct StatusLine {
    uint8_t message[STATUS_MESSAGE_SIZE_LIMIT];
    uint32_t message_size;
    // The path in the message that gives way when the row is too narrow, the longest when
    // several were appended; size 0 without one.
    uint32_t message_path_offset;
    uint32_t message_path_size;
    MessageKind message_kind;
    // Counts the messages from 1, so that who wrote one can tell later whether it is still shown.
    uint32_t message_sequence;
    // The first message since the status line was empty last: each one after it took the place of
    // the one before it.
    uint32_t first_message_sequence;
    // The items of the frame that is being drawn, from left to right.
    StatusItem items[STATUS_ITEM_LIMIT];
    uint32_t item_count;
};

// A message is written in two steps, so that it can name files and numbers without other memory:
//     StringBuilder message = status_line_begin_message(app, MessageKind::Error);
//     string_builder_append(&message, ...);
//     status_line_end_message(app, &message);
// Between the two the status line holds no message, unless the message is one that is dropped:
// then the builder has no room, and the message that is shown stays.
// Bytes that cannot be shown as text are drawn as escapes, so a path is appended with the bytes it
// has (status_line_append_path).
StringBuilder status_line_begin_message(App *app, MessageKind kind);
void status_line_end_message(App *app, const StringBuilder *message);
void status_line_set_message(App *app, MessageKind kind, String text);
// Appends a path to a message: the one way a path or a file name of any length gets into a
// message, because it tells the status line which part gives way in a narrow row. Of a path longer
// than STATUS_MESSAGE_PATH_SIZE_LIMIT bytes only the end is appended, from a cluster boundary of
// the path on and behind "…", which costs O(path.size). The path is put
// between two 0 bytes, which no path contains; status_line_end_message and status_line_set_message
// take them out again, also from text that was built elsewhere and is set as a message later.
void status_line_append_path(StringBuilder *message, String path);
// The message as a row with `cell_limit` cells for it shows it, apart from the cut at its end:
// whole when it fits or has no path, else with its path shortened as said above. The result is
// the message itself or text in `bytes`; a buffer of STATUS_MESSAGE_FITTED_SIZE_LIMIT bytes holds
// every result, and with a smaller one that is too small the message is returned as it is.
// O(message size).
constexpr uint32_t STATUS_MESSAGE_FITTED_SIZE_LIMIT = STATUS_MESSAGE_SIZE_LIMIT + 3;
String status_line_fit_message(const StatusLine *line, uint32_t cell_limit, uint8_t *bytes, uint64_t capacity);
// Removes the message when it is a warning or an error: called for everything the user does.
void status_line_dismiss_problem(App *app);
// Whether the message with that sequence, one of `kind`, gave way to a heavier one and the status
// line has not been empty since: nothing the user did dismissed it, so whoever owes the user that
// message has not said it yet.
bool status_line_is_message_replaced(const App *app, uint32_t message_sequence, MessageKind kind);
String status_line_message(const App *app);

// Adds an item to the status line of this frame. For the parts that are asked for their items
// while the status line is drawn. Text beyond STATUS_ITEM_SIZE_LIMIT bytes is cut; an item beyond
// STATUS_ITEM_LIMIT is dropped.
void status_line_add_item(App *app, String text, ThemeColor color);
// Adds an item that is a button: a press on it executes `command` when the frame is complete
// (app_defer_command). It has the background of a control, which no other item has, and the
// one of a control under the pointer while the pointer is over it; its text is `color` at rest
// and the text of a control while it is under the pointer or pressed (ui_control_text_color).
void status_line_add_button_item(App *app, String text, ThemeColor color, Command command);
// Continues the item added last with text in another color: the two are one item with one border,
// kept or left out together. Does nothing when no item was added in this frame.
void status_line_continue_item(App *app, String text, ThemeColor color);

// The offset in `document` that the status line names with these two numbers, for the parts that
// take a place from the user: go to line and quick open. `line` and `column` count from 1, and 0
// counts as 1; a line behind the last one is the last one. The column counts the clusters that
// start within the first SEGMENT_SIZE_LIMIT bytes of the line and is a byte behind them, so that
// "line 12, column 5" and "line 1, byte 1048577" both lead back to where the caret was. A column
// behind the end of the line is the end of the line, in front of its line terminator. A byte may
// lie inside a cluster; view_select_range moves it outward.
// O(SEGMENT_SIZE_LIMIT), plus what document_line_range costs.
uint64_t status_line_place_offset(const Document *document, uint64_t line, uint64_t column);

// Draws the status line into `rectangle`. O(cells of the row + selections of the active view),
// plus at most SEGMENT_SIZE_LIMIT bytes of the caret's line for the column.
void status_line_draw(App *app, Rectangle rectangle);
