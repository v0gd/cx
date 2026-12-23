#pragma once

#include "app/command.h"
#include "app/ui.h"
#include "base/base.h"
#include "base/string.h"
#include "platform/platform.h"
#include "render/draw.h"

struct App;
enum struct Focus : uint8_t;

// The key list: the popup that shows every key of the application, so that none has to be looked
// up outside of it. The `?` button at the right end of the status line opens it, and so does the
// key of the command ShowKeyList (F1): a text field and below it one row for each command, with
// its keys in front, as script_append_key writes them and several separated by ", ", then the name
// of the command (command_name), and at the right in dim text the group the row belongs to. The
// keys of a command are its bindings in the key table (command_key_bindings), in the order of the
// table and without those that extend the selection, which one row tells of for all of them. So a
// binding that is added, removed or changed shows here by itself.
//
// Between the rows of the commands stand hints, rows that only tell: the keys that a part takes
// for itself while it has the focus (the find strip, a popup, the side panel, a question), what
// the text of quick open may end in, and what the pointer does. Their group says where they apply.
// Hints are fixed text; tests/test_app_key_list.cpp does what each of them says and looks for its
// keys in README.md.
//
// The text of the field filters the rows: a row stays when its keys, its name or its group
// contains the text, ASCII letters compared without case. The first row that stays is selected.
// Rows beyond those that are visible (KEY_LIST_VISIBLE_ROW_LIMIT) scroll, with the wheel, the
// scrollbar and the selected row. Below the rows stands how many there are, "12 of 104".
//
// Keys while it is open: Up and Down move the selected row, PageUp and PageDown by one row less
// than are visible, Home, End, Command+Up and Command+Down go to the first and the last one.
// Return, or a press on a row, chooses the row. A row of a command closes the popup and executes
// the command when the frame is complete (app_defer_command), as its key would have with the
// focus where it was before the popup opened; a command that acts on the active tab only while
// the editor area has the focus (command_execute) finds the focus there. The row of ShowKeyList
// closes the popup, which is what its key does here. A hint is not chosen: Return does nothing
// with it, a press selects it, and the popup stays. The line below the rows says which of the two
// the selected row is. Escape, the key of ShowKeyList and a press beside the popup close it and
// execute nothing. Command+X, Command+C and Command+V are the clipboard of the field; a clipboard
// that cannot be read or written, or that holds more than the frame arena has room for, leaves
// the field as it is and a message in the status line. Every other key is the field's or does
// nothing, as in every popup (ui_popup_begin).
//
// The popup opens only while the editor area, the side panel or the find strip has the focus,
// that is, over no other popup. It closes by itself when another part takes the focus. A question
// that opens over it has the focus until it is answered.
//
// Cost. Opening builds the rows from the key table, O(commands * bindings), about 10,000
// comparisons. A change of the text filters all rows at once with a plain search of the text in the
// keys, the name and the group of each: O(bytes of a row * bytes of the text) for a row and nothing
// for a text that is longer than what it is searched in, which the texts of the rows, of some 50
// bytes each, keep below 200,000 byte comparisons, and a few thousand for a text of a few letters.
// A frame draws the visible rows. Command+V reads the clipboard into the frame arena for the time
// of the call, O(its size), which PLATFORM_CLIPBOARD_SIZE_LIMIT bounds; the field looks at no
// more of it than a text field does (app/ui.h). Nothing depends on a document or a project.
//
// State: KeyList, one for the application (App.key_list); all zero while the popup has never been
// opened. Only this part writes it. Of the core's state it writes App.focus: Focus::KeyList while
// the popup is open, and when it closes whoever had the focus before, when that part can still
// take it, and else the editor area.

// Rows of the popup that are visible at once: as many as have room between the tab strip and the
// lower edge of the window, at most the limit; at least the minimum, for which a window that is
// lower still cuts the popup as it cuts every popup (app_popup_rectangle).
constexpr uint32_t KEY_LIST_VISIBLE_ROW_LIMIT = 24;
constexpr uint32_t KEY_LIST_VISIBLE_ROW_MINIMUM = 4;
// The cells of a row of the popup, in which the keys, the name and the group of every row fit. A
// window that is narrower has as many as leave the edges of the popup inside it; the popup then
// leaves out the groups first and cuts the names after that.
constexpr uint32_t KEY_LIST_CELL_COUNT = 106;
// Rows the list has room for: one for each command and the hints.
constexpr uint32_t KEY_LIST_ROW_LIMIT = 160;
// The bytes of the keys of all rows of commands together.
constexpr uint32_t KEY_LIST_KEYS_SIZE_LIMIT = 4096;

// Where a row applies; the popup shows its name (key_list_group_name).
enum struct KeyListGroup : uint8_t {
    FilesAndTabs,
    Diff,
    Find,
    Moving,
    Selecting,
    Editing,
    View,
    QuickOpen,
    BasePicker,
    FindStrip,
    Popup,
    SidePanel,
    Question,
    Pointer,
    Count,
};

struct KeyListRow {
    KeyListGroup group;
    Command command;   // Command::None for a hint
    String keys;       // in KeyList.keys_text for a command, a literal otherwise
    String name;       // a literal
};

struct KeyList {
    bool is_open;
    Focus focus_before;   // who gets the keys back when the popup closes
    UiTextField field;
    // field.text_generation of the text that `matches` were found for.
    uint64_t filtered_text_generation;
    KeyListRow rows[KEY_LIST_ROW_LIMIT];
    uint32_t row_count;
    uint8_t keys_text[KEY_LIST_KEYS_SIZE_LIMIT];
    uint32_t keys_cell_count;   // of the row with the widest keys
    // The rows that the text of the field leaves, as indices into `rows`, ascending.
    uint32_t matches[KEY_LIST_ROW_LIMIT];
    uint32_t match_count;
    uint32_t selected_match_index;
    double scroll_y;              // pixels of the rows scrolled out at the top
    bool should_show_selection;   // the selected row moved: the next frame scrolls it into view
};

// "files and tabs", "in the find strip", "pointer".
String key_list_group_name(KeyListGroup group);
// The rows as the popup lists them without a filter, for the popup and for tests: `rows` receives
// at most `row_capacity` of them and `keys_text`, of `keys_capacity` bytes, the keys of the rows
// of commands. Returns the number of rows there are; rows beyond the capacity are left out, and so
// is what of the keys finds no room, which KEY_LIST_ROW_LIMIT rows and KEY_LIST_KEYS_SIZE_LIMIT
// bytes always have. O(commands * bindings).
uint32_t key_list_build_rows(KeyListRow *rows, uint32_t row_capacity, uint8_t *keys_text, uint64_t keys_capacity);

// As quick_open_update: closes the popup when another part took the focus. O(1).
void key_list_update(App *app);
// A KeyPress, TextInput or TextComposition, before the core looks at it. True when the part took
// it, which it does with every such event while App.focus is Focus::KeyList, and with none
// otherwise. A key acts on the rows that the text leaves as the events before it left the text.
bool key_list_handle_key(App *app, const PlatformEvent *event);
// ShowKeyList: opens the popup, or closes it when it is open. False when the command is not
// carried out, which is while another popup is open.
bool key_list_handle_command(App *app, Command command);
// The popup, when it is open: `rectangle` is the whole window, and the call comes after
// everything the popup covers was drawn (ui_popup_begin). O(visible rows * cells of a row), and
// one pass over the text of the field.
void key_list_draw(App *app, Rectangle rectangle);
