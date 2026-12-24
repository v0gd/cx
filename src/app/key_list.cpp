#include "app/key_list.h"

#include <math.h>

#include "app/app.h"

// The cells the name of a row keeps beside the group; a row with less room shows no group.
constexpr uint32_t KEY_LIST_NAME_CELL_MINIMUM = 30;
constexpr uint32_t KEY_LIST_COLUMN_GAP_CELL_COUNT = 2;
// The rows of the popup beside those of the list: the field, the line below the rows, and half a
// row above and below the rows.
constexpr uint32_t KEY_LIST_OTHER_ROW_COUNT = 3;

// clang-format off
static const char *const KEY_LIST_GROUP_NAMES[(uint32_t)KeyListGroup::Count] = {
    "files and tabs", "diff", "find", "moving", "selecting", "editing", "view",
    "in quick open", "in the base picker", "in the find strip", "in a popup", "in the side panel", "in a question",
    "pointer",
};

// A row of the list: a command, whose keys and name the key table has, or the two texts of a hint.
struct KeyListEntry {
    KeyListGroup group;
    Command command;
    const char *keys;
    const char *name;
};

constexpr KeyListGroup FILES_AND_TABS = KeyListGroup::FilesAndTabs;
constexpr KeyListGroup DIFF = KeyListGroup::Diff;
constexpr KeyListGroup FIND = KeyListGroup::Find;
constexpr KeyListGroup MOVING = KeyListGroup::Moving;
constexpr KeyListGroup SELECTING = KeyListGroup::Selecting;
constexpr KeyListGroup EDITING = KeyListGroup::Editing;
constexpr KeyListGroup VIEW = KeyListGroup::View;
constexpr KeyListGroup QUICK_OPEN = KeyListGroup::QuickOpen;
constexpr KeyListGroup BASE_PICKER = KeyListGroup::BasePicker;
constexpr KeyListGroup FIND_STRIP = KeyListGroup::FindStrip;
constexpr KeyListGroup POPUP = KeyListGroup::Popup;
constexpr KeyListGroup SIDE_PANEL = KeyListGroup::SidePanel;
constexpr KeyListGroup QUESTION = KeyListGroup::Question;
constexpr KeyListGroup POINTER = KeyListGroup::Pointer;

static const KeyListEntry KEY_LIST_ENTRIES[] = {
    {FILES_AND_TABS, Command::Open,              nullptr, nullptr},
    {FILES_AND_TABS, Command::AddProject,        nullptr, nullptr},
    {FILES_AND_TABS, Command::NewDocument,       nullptr, nullptr},
    {FILES_AND_TABS, Command::Save,              nullptr, nullptr},
    {FILES_AND_TABS, Command::SaveAs,            nullptr, nullptr},
    {FILES_AND_TABS, Command::CloseTab,          nullptr, nullptr},
    {FILES_AND_TABS, Command::CloseProject,      nullptr, nullptr},
    {FILES_AND_TABS, Command::QuickOpen,         nullptr, nullptr},
    {QUICK_OPEN,     Command::None,              "name:12", "the file at line 12"},
    {QUICK_OPEN,     Command::None,              "name:12:5", "the file at line 12, column 5"},
    {QUICK_OPEN,     Command::None,              ":12", "line 12 of the active tab"},
    {FILES_AND_TABS, Command::NextTab,           nullptr, nullptr},
    {FILES_AND_TABS, Command::PreviousTab,       nullptr, nullptr},
    {FILES_AND_TABS, Command::SelectProject1,    nullptr, nullptr},
    {FILES_AND_TABS, Command::SelectProject2,    nullptr, nullptr},
    {FILES_AND_TABS, Command::SelectProject3,    nullptr, nullptr},
    {FILES_AND_TABS, Command::SelectProject4,    nullptr, nullptr},
    {FILES_AND_TABS, Command::SelectProject5,    nullptr, nullptr},
    {FILES_AND_TABS, Command::SelectProject6,    nullptr, nullptr},
    {FILES_AND_TABS, Command::SelectProject7,    nullptr, nullptr},
    {FILES_AND_TABS, Command::SelectProject8,    nullptr, nullptr},
    {FILES_AND_TABS, Command::SelectProject9,    nullptr, nullptr},
    {FILES_AND_TABS, Command::ToggleSidePanel,   nullptr, nullptr},
    {FILES_AND_TABS, Command::ShowFiles,         nullptr, nullptr},
    {FILES_AND_TABS, Command::ShowChanges,       nullptr, nullptr},
    {SIDE_PANEL,     Command::None,              "Up, Down", "move the selected row and show its file"},
    {SIDE_PANEL,     Command::None,              "Left, Right", "collapse or expand a directory"},
    {SIDE_PANEL,     Command::None,              "Return", "open the file; the focus goes to the editor"},
    {SIDE_PANEL,     Command::None,              "Escape", "give the focus back to the editor"},

    {DIFF,           Command::ChooseBase,        nullptr, nullptr},
    {BASE_PICKER,    Command::None,              "Tab", "switch between the merge base and the tip"},
    {DIFF,           Command::NextHunk,          nullptr, nullptr},
    {DIFF,           Command::PreviousHunk,      nullptr, nullptr},
    {DIFF,           Command::ToggleGhostRows,   nullptr, nullptr},

    {FIND,           Command::Find,              nullptr, nullptr},
    {FIND,           Command::Replace,           nullptr, nullptr},
    {FIND,           Command::FindNext,          nullptr, nullptr},
    {FIND,           Command::FindPrevious,      nullptr, nullptr},
    {FIND_STRIP,     Command::None,              "Return, Shift+Return", "next and previous match"},
    {FIND_STRIP,     Command::None,              "Command+Return", "replace the selected match and go to the next"},
    {FIND_STRIP,     Command::None,              "Option+Command+Return", "replace all"},
    {FIND_STRIP,     Command::None,              "Option+Command+C", "toggle match case"},
    {FIND_STRIP,     Command::None,              "Option+Command+W", "toggle whole word"},
    {FIND_STRIP,     Command::None,              "Tab", "move between pattern and replacement"},
    {FIND_STRIP,     Command::None,              "Escape", "close the strip"},
    {FIND,           Command::GoToLine,          nullptr, nullptr},

    {MOVING,         Command::MoveLeft,          nullptr, nullptr},
    {MOVING,         Command::MoveRight,         nullptr, nullptr},
    {MOVING,         Command::MoveWordLeft,      nullptr, nullptr},
    {MOVING,         Command::MoveWordRight,     nullptr, nullptr},
    {MOVING,         Command::MoveUp,            nullptr, nullptr},
    {MOVING,         Command::MoveDown,          nullptr, nullptr},
    {MOVING,         Command::MovePageUp,        nullptr, nullptr},
    {MOVING,         Command::MovePageDown,      nullptr, nullptr},
    {MOVING,         Command::MoveRowStart,      nullptr, nullptr},
    {MOVING,         Command::MoveRowEnd,        nullptr, nullptr},
    {MOVING,         Command::MoveLineStart,     nullptr, nullptr},
    {MOVING,         Command::MoveLineEnd,       nullptr, nullptr},
    {MOVING,         Command::MoveDocumentStart, nullptr, nullptr},
    {MOVING,         Command::MoveDocumentEnd,   nullptr, nullptr},
    {MOVING,         Command::None,              "Shift", "with a key that moves: extend the selection"},

    {SELECTING,      Command::SelectAll,         nullptr, nullptr},
    {SELECTING,      Command::SelectLines,       nullptr, nullptr},
    {SELECTING,      Command::SelectWord,        nullptr, nullptr},
    {SELECTING,      Command::AddCaretAbove,     nullptr, nullptr},
    {SELECTING,      Command::AddCaretBelow,     nullptr, nullptr},
    {SELECTING,      Command::KeepMainSelection, nullptr, nullptr},

    {EDITING,        Command::InsertLineTerminator, nullptr, nullptr},
    {EDITING,        Command::DeleteLeft,        nullptr, nullptr},
    {EDITING,        Command::DeleteRight,       nullptr, nullptr},
    {EDITING,        Command::DeleteWordLeft,    nullptr, nullptr},
    {EDITING,        Command::DeleteWordRight,   nullptr, nullptr},
    {EDITING,        Command::DeleteToRowStart,  nullptr, nullptr},
    {EDITING,        Command::DeleteToLineEnd,   nullptr, nullptr},
    {EDITING,        Command::Indent,            nullptr, nullptr},
    {EDITING,        Command::Outdent,           nullptr, nullptr},
    {EDITING,        Command::ToggleLineComment, nullptr, nullptr},
    {EDITING,        Command::MoveLinesUp,       nullptr, nullptr},
    {EDITING,        Command::MoveLinesDown,     nullptr, nullptr},
    {EDITING,        Command::DuplicateLines,    nullptr, nullptr},
    {EDITING,        Command::Undo,              nullptr, nullptr},
    {EDITING,        Command::Redo,              nullptr, nullptr},
    {EDITING,        Command::Cut,               nullptr, nullptr},
    {EDITING,        Command::Copy,              nullptr, nullptr},
    {EDITING,        Command::Paste,             nullptr, nullptr},

    {VIEW,           Command::ToggleSoftWrap,    nullptr, nullptr},
    {VIEW,           Command::IncreaseFontSize,  nullptr, nullptr},
    {VIEW,           Command::DecreaseFontSize,  nullptr, nullptr},
    {VIEW,           Command::ResetFontSize,     nullptr, nullptr},
    {VIEW,           Command::OpenSettings,      nullptr, nullptr},
    {VIEW,           Command::ShowKeyList,       nullptr, nullptr},

    {POPUP,          Command::None,              "Up, Down, PageUp, PageDown", "move the selected row"},
    {POPUP,          Command::None,              "Command+Up, Command+Down", "go to the first and the last row"},
    {POPUP,          Command::None,              "Return", "take the selected row"},
    {POPUP,          Command::None,              "Escape", "close the popup"},
    {QUESTION,       Command::None,              "Return", "the default button"},
    {QUESTION,       Command::None,              "Escape", "the last button"},
    {QUESTION,       Command::None,              "first letter", "the button whose label starts with it"},

    {POINTER,        Command::None,              "press", "place the caret"},
    {POINTER,        Command::None,              "Shift+press", "extend the selection"},
    {POINTER,        Command::None,              "Option+press", "add a caret"},
    {POINTER,        Command::None,              "double press", "select the word"},
    {POINTER,        Command::None,              "triple press", "select the line"},
    {POINTER,        Command::None,              "drag", "select from the place of the press"},
    {POINTER,        Command::None,              "press in the gutter", "select the line; a drag selects lines"},
    {POINTER,        Command::None,              "press in the side panel", "show the file; Up and Down go on from its row"},
    {POINTER,        Command::None,              "double press in the side panel", "open the file: its tab is kept"},
    {POINTER,        Command::None,              "double press on a tab", "keep the preview tab (the name in italics)"},
    {POINTER,        Command::None,              "pointer out of the side panel", "give the focus of a press back to the editor"},
};
// clang-format on

static_assert(sizeof(KEY_LIST_ENTRIES) / sizeof(KEY_LIST_ENTRIES[0]) <= KEY_LIST_ROW_LIMIT);

String key_list_group_name(KeyListGroup group) {
    uint32_t index = (uint32_t)group < (uint32_t)KeyListGroup::Count ? (uint32_t)group : 0;
    return string_from_c_string(KEY_LIST_GROUP_NAMES[index]);
}

uint32_t key_list_build_rows(KeyListRow *rows, uint32_t row_capacity, uint8_t *keys_text, uint64_t keys_capacity) {
    uint32_t binding_count = 0;
    const KeyBinding *bindings = command_key_bindings(&binding_count);
    StringBuilder keys = {keys_text, 0, keys_capacity, false};
    uint32_t row_count = 0;
    for (const KeyListEntry &entry : KEY_LIST_ENTRIES) {
        row_count += 1;
        if (row_count > row_capacity) continue;
        KeyListRow *row = &rows[row_count - 1];
        *row = {};
        row->group = entry.group;
        row->command = entry.command;
        if (entry.command == Command::None) {
            row->keys = string_from_c_string(entry.keys);
            row->name = string_from_c_string(entry.name);
            continue;
        }
        uint64_t start_offset = keys.size;
        for (uint32_t index = 0; index < binding_count; index += 1) {
            const KeyBinding *binding = &bindings[index];
            if (binding->command != entry.command || binding->should_extend_selection) continue;
            if (keys.size > start_offset) string_builder_append(&keys, string_literal(", "));
            script_append_key(&keys, binding->key, binding->modifiers);
        }
        row->keys = {keys_text + start_offset, keys.size - start_offset};
        row->name = command_name(entry.command);
    }
    return row_count;
}

// True when `text` contains `pattern`, which is in lower case, ASCII letters compared without
// case. O(text.size * pattern.size), and O(1) for a pattern longer than the text.
static bool key_list_text_contains(String text, String pattern) {
    if (pattern.size > text.size) return false;
    for (uint64_t start = 0; start + pattern.size <= text.size; start += 1) {
        uint64_t size = 0;
        while (size < pattern.size) {
            uint8_t byte = text.data[start + size];
            if (byte >= 'A' && byte <= 'Z') byte = (uint8_t)(byte + 32);
            if (byte != pattern.data[size]) break;
            size += 1;
        }
        if (size == pattern.size) return true;
    }
    return false;
}

static void key_list_filter(KeyList *key_list) {
    String text = ui_text_field_text(&key_list->field);
    uint8_t pattern_bytes[UI_TEXT_FIELD_SIZE_LIMIT];
    for (uint64_t offset = 0; offset < text.size; offset += 1) {
        uint8_t byte = text.data[offset];
        pattern_bytes[offset] = byte >= 'A' && byte <= 'Z' ? (uint8_t)(byte + 32) : byte;
    }
    String pattern = {pattern_bytes, text.size};
    key_list->match_count = 0;
    for (uint32_t index = 0; index < key_list->row_count; index += 1) {
        const KeyListRow *row = &key_list->rows[index];
        if (!key_list_text_contains(row->keys, pattern) && !key_list_text_contains(row->name, pattern) &&
            !key_list_text_contains(key_list_group_name(row->group), pattern)) {
            continue;
        }
        key_list->matches[key_list->match_count] = index;
        key_list->match_count += 1;
    }
    key_list->filtered_text_generation = key_list->field.text_generation;
    key_list->selected_match_index = 0;
    key_list->scroll_y = 0.0;
    key_list->should_show_selection = true;
}

// The rows the popup shows at once in the window as it was laid out last (KEY_LIST_VISIBLE_ROW_LIMIT).
static uint32_t key_list_visible_row_count(const App *app) {
    const UiMetrics *metrics = &app->ui.metrics;
    Rectangle window = app->layout.window;
    Rectangle tab_strip = app->layout.tab_strip;
    // The popup hangs from the tab strip, and its edge reaches one border beyond its box.
    float room_height = window.y + window.height - (tab_strip.y + tab_strip.height) - metrics->border -
                        2.0f * (metrics->border + floorf(metrics->row_height / 2.0f));
    float room_row_count = metrics->row_height > 0.0f ? floorf(room_height / metrics->row_height) : 0.0f;
    return (uint32_t)clamp(room_row_count - (float)KEY_LIST_OTHER_ROW_COUNT, (float)KEY_LIST_VISIBLE_ROW_MINIMUM,
                           (float)KEY_LIST_VISIBLE_ROW_LIMIT);
}

// The cells of a row of the popup in the window as it was laid out last (KEY_LIST_CELL_COUNT).
static uint32_t key_list_cell_count(const App *app) {
    const UiMetrics *metrics = &app->ui.metrics;
    // The edge of the popup reaches one border beyond its box at each side.
    float room_width = app->layout.window.width - 2.0f * (2.0f * metrics->border + metrics->padding_x);
    float room_cell_count = metrics->cell_width > 0.0f ? floorf(room_width / metrics->cell_width) : 0.0f;
    return (uint32_t)clamp(room_cell_count, 1.0f, (float)KEY_LIST_CELL_COUNT);
}

static void key_list_follow_field(KeyList *key_list) {
    if (key_list->filtered_text_generation != key_list->field.text_generation) key_list_filter(key_list);
}

static void key_list_close(App *app) {
    KeyList *key_list = &app->key_list;
    if (!key_list->is_open) return;
    key_list->is_open = false;
    if (key_list->field.composition_size > 0) platform_end_text_composition();
    ui_text_field_set_composition(&key_list->field, {});
    if (app->focus == Focus::KeyList) {
        Focus focus = key_list->focus_before;
        bool can_take = (focus == Focus::SidePanel && app->is_side_panel_visible) ||
                        (focus == Focus::FindStrip && app->find_strip.is_open);
        app->focus = can_take ? focus : Focus::EditorArea;
    }
    app->is_draw_needed = true;
}

void key_list_update(App *app) {
    if (!app->key_list.is_open) return;
    if (app->focus != Focus::KeyList && app->focus != Focus::Question) key_list_close(app);
}

bool key_list_handle_command(App *app, Command command) {
    KeyList *key_list = &app->key_list;
    if (command != Command::ShowKeyList) return false;
    if (key_list->is_open) {
        key_list_close(app);
        return true;
    }
    bool has_focus_of_popup =
        app->focus != Focus::EditorArea && app->focus != Focus::SidePanel && app->focus != Focus::FindStrip;
    if (has_focus_of_popup || app->question.is_open || app->quick_open.is_open || app->git_tables.base_picker.is_open ||
        app->find_strip.is_line_popup_open) {
        return false;
    }
    editing_end_composition(app);
    key_list->is_open = true;
    key_list->row_count =
        minimum(key_list_build_rows(key_list->rows, KEY_LIST_ROW_LIMIT, key_list->keys_text, KEY_LIST_KEYS_SIZE_LIMIT),
                KEY_LIST_ROW_LIMIT);
    key_list->keys_cell_count = 0;
    for (uint32_t index = 0; index < key_list->row_count; index += 1) {
        key_list->keys_cell_count = maximum(key_list->keys_cell_count, text_cell_count(key_list->rows[index].keys));
    }
    ui_text_field_set_text(&key_list->field, {});
    key_list_filter(key_list);
    key_list->focus_before = app->focus;
    app->focus = Focus::KeyList;
    app->is_draw_needed = true;
    return true;
}

static void key_list_choose(App *app, uint32_t match_index) {
    KeyList *key_list = &app->key_list;
    if (match_index >= key_list->match_count) return;
    Command command = key_list->rows[key_list->matches[match_index]].command;
    if (command == Command::None) {
        key_list->selected_match_index = match_index;
        key_list->should_show_selection = true;
        app->is_draw_needed = true;
        return;
    }
    key_list_close(app);
    if (command == Command::ShowKeyList) return;
    ViewCommand view_command = ViewCommand::Count;
    bool is_editing_command = command_view_command(command, &view_command) || command == Command::Cut ||
                              command == Command::Copy || command == Command::Paste;
    if (is_editing_command) app->focus = Focus::EditorArea;
    app_defer_command(app, command);
}

static void key_list_move_selection(KeyList *key_list, int64_t row_delta) {
    if (key_list->match_count == 0) return;
    int64_t last_index = (int64_t)key_list->match_count - 1;
    int64_t index = clamp((int64_t)key_list->selected_match_index + row_delta, (int64_t)0, last_index);
    key_list->selected_match_index = (uint32_t)index;
    key_list->should_show_selection = true;
}

static void key_list_handle_clipboard_key(App *app, Key key) {
    KeyList *key_list = &app->key_list;
    if (key == Key::V) {
        uint64_t used_size = app->frame_arena.used_size;
        String text = {};
        ClipboardResult result = platform_read_clipboard_text(&app->frame_arena, &text);
        if (result == ClipboardResult::Ok) {
            ui_text_field_insert_text(&key_list->field, text);
        } else if (result == ClipboardResult::TooLarge) {
            status_line_set_message(app, MessageKind::Warning,
                                    string_literal("the clipboard holds too much text for the field of the key list"));
        } else if (result == ClipboardResult::Failed) {
            status_line_set_message(app, MessageKind::Error, string_literal("the clipboard could not be read"));
        }
        arena_rewind(&app->frame_arena, used_size);
        return;
    }
    String selected_text = ui_text_field_selected_text(&key_list->field);
    if (selected_text.size == 0) return;
    if (platform_write_clipboard_text(selected_text) != ClipboardResult::Ok) {
        status_line_set_message(app, MessageKind::Error, string_literal("the clipboard did not take the text"));
    } else if (key == Key::X) {
        ui_text_field_insert_text(&key_list->field, {});
    }
}

bool key_list_handle_key(App *app, const PlatformEvent *event) {
    KeyList *key_list = &app->key_list;
    if (!key_list->is_open || app->focus != Focus::KeyList) return false;
    app->is_draw_needed = true;
    if (event->kind == PlatformEventKind::TextInput) {
        ui_text_field_insert_text(&key_list->field, event->text);
        return true;
    }
    if (event->kind == PlatformEventKind::TextComposition) {
        ui_text_field_set_composition_of_event(&key_list->field, event);
        return true;
    }
    if (event->kind != PlatformEventKind::KeyPress) return false;
    key_list_follow_field(key_list);
    Key key = event->key;
    bool is_plain = (event->modifiers & (MODIFIER_COMMAND | MODIFIER_CONTROL | MODIFIER_OPTION | MODIFIER_SHIFT)) == 0;
    bool is_command = event->modifiers == MODIFIER_COMMAND;
    int64_t page_row_count = (int64_t)key_list_visible_row_count(app) - 1;
    const KeyBinding *binding = command_find_key_binding(key, event->modifiers);
    if ((is_plain && key == Key::Escape) || (binding != nullptr && binding->command == Command::ShowKeyList)) {
        key_list_close(app);
    } else if (is_plain && key == Key::Return) {
        key_list_choose(app, key_list->selected_match_index);
    } else if (is_plain && key == Key::Up) {
        key_list_move_selection(key_list, -1);
    } else if (is_plain && key == Key::Down) {
        key_list_move_selection(key_list, 1);
    } else if (is_plain && key == Key::PageUp) {
        key_list_move_selection(key_list, -page_row_count);
    } else if (is_plain && key == Key::PageDown) {
        key_list_move_selection(key_list, page_row_count);
    } else if ((is_plain && key == Key::Home) || (is_command && key == Key::Up)) {
        key_list_move_selection(key_list, -(int64_t)KEY_LIST_ROW_LIMIT);
    } else if ((is_plain && key == Key::End) || (is_command && key == Key::Down)) {
        key_list_move_selection(key_list, KEY_LIST_ROW_LIMIT);
    } else if (is_command && (key == Key::V || key == Key::C || key == Key::X)) {
        key_list_handle_clipboard_key(app, key);
    } else {
        ui_text_field_handle_key(&key_list->field, key, event->modifiers);
    }
    return true;
}

// The rows that are visible. Returns the index in `matches` of a row that was chosen with the
// pointer, or INVALID_INDEX.
static uint32_t key_list_draw_rows(App *app, Rectangle list) {
    KeyList *key_list = &app->key_list;
    Ui *ui = &app->ui;
    const UiMetrics *metrics = &ui->metrics;
    uint64_t list_id = ui_id(string_literal("key list rows"), 0);
    uint64_t match_count = key_list->match_count;
    double content_height = (double)match_count * (double)metrics->row_height;
    double scroll_limit = maximum(content_height - (double)list.height, 0.0);

    ui_item(ui, list_id, list, true);
    float delta_x = 0.0f;
    float delta_y = 0.0f;
    if (ui_item_scroll(ui, list_id, &delta_x, &delta_y)) key_list->scroll_y -= (double)delta_y;
    if (key_list->should_show_selection && match_count > 0) {
        double row_y = (double)key_list->selected_match_index * (double)metrics->row_height;
        key_list->scroll_y = clamp(key_list->scroll_y, row_y + (double)metrics->row_height - (double)list.height, row_y);
    }
    key_list->should_show_selection = false;

    float scrollbar_width = floorf(metrics->cell_width * 1.5f);
    Rectangle track = {list.x + list.width - scrollbar_width, list.y, scrollbar_width, list.height};
    Rectangle rows = {list.x, list.y, list.width - scrollbar_width, list.height};
    double scroll_fraction = scroll_limit > 0.0 ? clamp(key_list->scroll_y / scroll_limit, 0.0, 1.0) : 0.0;
    double visible_fraction = content_height > 0.0 ? (double)list.height / content_height : 1.0;
    if (ui_scrollbar(ui, ui_id(string_literal("key list scrollbar"), 0), track, visible_fraction, &scroll_fraction)) {
        key_list->scroll_y = scroll_fraction * scroll_limit;
    }

    // One cell is kept free at each end of a row. The keys stand in a column as wide as the widest
    // of them, the name behind it, and the groups in a column at the right end where the names
    // keep KEY_LIST_NAME_CELL_MINIMUM cells beside it.
    uint32_t chosen_match_index = INVALID_INDEX;
    uint32_t cell_count = (uint32_t)maximum(rows.width / metrics->cell_width, 0.0f);
    uint32_t text_cell_limit = cell_count - minimum<uint32_t>(cell_count, 2);
    uint32_t keys_cell_limit = minimum(key_list->keys_cell_count, text_cell_limit);
    uint32_t name_cell_offset = keys_cell_limit + KEY_LIST_COLUMN_GAP_CELL_COUNT;
    uint32_t name_cell_limit = text_cell_limit - minimum(text_cell_limit, name_cell_offset);
    uint32_t group_cell_limit = 0;
    for (uint32_t index = 0; index < (uint32_t)KeyListGroup::Count; index += 1) {
        group_cell_limit = maximum(group_cell_limit, text_cell_count(key_list_group_name((KeyListGroup)index)));
    }
    bool has_group_column =
        name_cell_limit >= KEY_LIST_NAME_CELL_MINIMUM + KEY_LIST_COLUMN_GAP_CELL_COUNT + group_cell_limit;
    if (has_group_column) name_cell_limit -= KEY_LIST_COLUMN_GAP_CELL_COUNT + group_cell_limit;
    draw_list_push_clip(ui->draw_list, rows);
    UiListLayout layout = ui_list_layout(ui, rows, match_count, &key_list->scroll_y);
    for (uint32_t index = 0; index < layout.row_count; index += 1) {
        uint32_t match_index = (uint32_t)layout.first_row + index;
        uint32_t row_index = key_list->matches[match_index];
        const KeyListRow *row = &key_list->rows[row_index];
        Rectangle rectangle = {rows.x, layout.first_row_y + (float)index * metrics->row_height, rows.width,
                               metrics->row_height};
        UiItemState state = ui_list_row(ui, ui_id(string_literal("key list row"), row_index), rectangle,
                                        match_index == key_list->selected_match_index);
        if (state.was_activated) chosen_match_index = match_index;
        float text_x = rectangle.x + metrics->cell_width;
        float text_y = rectangle.y + metrics->padding_y;
        if (keys_cell_limit > 0) {
            app_draw_text(app, text_x, text_y, row->keys, ThemeColor::AccentText, FontStyle::Regular, keys_cell_limit);
        }
        if (name_cell_limit > 0) {
            app_draw_text(app, text_x + (float)name_cell_offset * metrics->cell_width, text_y, row->name, ThemeColor::Text,
                          FontStyle::Regular, name_cell_limit);
        }
        if (has_group_column) {
            float group_x = text_x + (float)(text_cell_limit - group_cell_limit) * metrics->cell_width;
            ui_text(ui, group_x, text_y, key_list_group_name(row->group), ThemeColor::TextDim, FontStyle::Regular,
                    group_cell_limit);
        }
    }
    draw_list_pop_clip(ui->draw_list);
    return chosen_match_index;
}

void key_list_draw(App *app, Rectangle) {
    KeyList *key_list = &app->key_list;
    if (!key_list->is_open) return;
    Ui *ui = &app->ui;
    const UiMetrics *metrics = &ui->metrics;
    key_list_follow_field(key_list);
    Rectangle popup =
        app_popup_rectangle(app, key_list_cell_count(app), key_list_visible_row_count(app) + KEY_LIST_OTHER_ROW_COUNT);

    bool was_pressed_outside = ui_popup_begin(ui, ui_id(string_literal("key list"), 0), popup);
    float margin_y = floorf(metrics->row_height / 2.0f);
    Rectangle inside = {popup.x + metrics->border + metrics->padding_x, popup.y + metrics->border + margin_y,
                        popup.width - 2.0f * (metrics->border + metrics->padding_x),
                        popup.height - 2.0f * (metrics->border + margin_y)};

    Rectangle field = {inside.x, inside.y, inside.width, metrics->row_height};
    bool is_focused = app->focus == Focus::KeyList;
    ui->is_caret_visible = app->is_caret_visible;
    if (ui_text_field(ui, ui_id(string_literal("key list field"), 0), field, &key_list->field, is_focused,
                      string_literal("key list: a part of a key, of a command or of where it applies"))) {
        app->focus = Focus::KeyList;
        app->is_draw_needed = true;
    }

    float bottom_y = inside.y + inside.height - metrics->row_height;
    float list_y = field.y + field.height + margin_y;
    Rectangle list = {inside.x, list_y, inside.width, maximum(bottom_y - margin_y - list_y, 0.0f)};
    uint32_t chosen_match_index = key_list_draw_rows(app, list);

    uint8_t note_bytes[STATUS_ITEM_SIZE_LIMIT];
    StringBuilder note = {note_bytes, 0, sizeof(note_bytes), false};
    string_builder_append_uint64(&note, key_list->match_count);
    string_builder_append(&note, string_literal(" of "));
    string_builder_append_uint64(&note, key_list->row_count);
    uint32_t note_cell_count = text_cell_count(string_builder_string(&note));
    String bottom_text = string_literal("no row contains the text");
    if (key_list->selected_match_index < key_list->match_count) {
        bool is_hint = key_list->rows[key_list->matches[key_list->selected_match_index]].command == Command::None;
        bottom_text = is_hint ? string_literal("the selected row is a hint: nothing to execute")
                              : string_literal("Return executes the selected command");
    }
    uint32_t inside_cell_count = (uint32_t)maximum(inside.width / metrics->cell_width, 0.0f);
    float bottom_text_y = bottom_y + metrics->padding_y;
    if (inside_cell_count >= note_cell_count) {
        ui_text(ui, inside.x + inside.width - (float)note_cell_count * metrics->cell_width, bottom_text_y,
                string_builder_string(&note), ThemeColor::TextDim, FontStyle::Regular, note_cell_count);
    }
    if (inside_cell_count >= text_cell_count(bottom_text) + KEY_LIST_COLUMN_GAP_CELL_COUNT + note_cell_count) {
        ui_text(ui, inside.x, bottom_text_y, bottom_text, ThemeColor::TextDim, FontStyle::Regular,
                text_cell_count(bottom_text));
    }
    ui_popup_end(ui);

    if (chosen_match_index != INVALID_INDEX) {
        key_list_choose(app, chosen_match_index);
    } else if (was_pressed_outside) {
        key_list_close(app);
    }
}
