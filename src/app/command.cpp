#include "app/command.h"

#include "app/app.h"
#include "app/editing.h"

// clang-format off
static const char *const COMMAND_NAMES[] = {
    "none",
    "move left", "move right", "move word left", "move word right", "move up", "move down", "move page up", "move page down",
    "move to row start", "move to row end", "move to line start", "move to line end",
    "move to document start", "move to document end",
    "select all", "select lines", "select word", "add caret above", "add caret below", "keep main selection",
    "delete left", "delete right", "delete word left", "delete word right", "delete to row start", "delete to line end",
    "insert line terminator", "indent", "outdent", "toggle line comment", "move lines up", "move lines down", "duplicate lines",
    "undo", "redo",
    "cut", "copy", "paste",
    "save", "save as", "close tab", "close project", "open", "add project", "new document", "next tab", "previous tab",
    "select project 1", "select project 2", "select project 3", "select project 4", "select project 5",
    "select project 6", "select project 7", "select project 8", "select project 9",
    "toggle side panel", "toggle soft wrap", "increase font size", "decrease font size", "reset font size", "open settings",
    "find", "find next", "find previous", "replace", "go to line",
    "quick open",
    "choose base", "next hunk", "previous hunk", "toggle ghost rows",
    "show files", "show changes",
    "show key list",
};

constexpr uint8_t SHIFT = MODIFIER_SHIFT;
constexpr uint8_t CONTROL = MODIFIER_CONTROL;
constexpr uint8_t OPTION = MODIFIER_OPTION;
constexpr uint8_t COMMAND = MODIFIER_COMMAND;

// The usual keys of macOS. A movement is listed twice, without and with Shift, which extends the
// selection.
static const KeyBinding KEY_BINDINGS[] = {
    {Key::Left,      0,                 Command::MoveLeft,          false},
    {Key::Left,      SHIFT,             Command::MoveLeft,          true},
    {Key::Right,     0,                 Command::MoveRight,         false},
    {Key::Right,     SHIFT,             Command::MoveRight,         true},
    {Key::Left,      OPTION,            Command::MoveWordLeft,      false},
    {Key::Left,      OPTION | SHIFT,    Command::MoveWordLeft,      true},
    {Key::Right,     OPTION,            Command::MoveWordRight,     false},
    {Key::Right,     OPTION | SHIFT,    Command::MoveWordRight,     true},
    {Key::Up,        0,                 Command::MoveUp,            false},
    {Key::Up,        SHIFT,             Command::MoveUp,            true},
    {Key::Down,      0,                 Command::MoveDown,          false},
    {Key::Down,      SHIFT,             Command::MoveDown,          true},
    {Key::PageUp,    0,                 Command::MovePageUp,        false},
    {Key::PageUp,    SHIFT,             Command::MovePageUp,        true},
    {Key::PageDown,  0,                 Command::MovePageDown,      false},
    {Key::PageDown,  SHIFT,             Command::MovePageDown,      true},
    {Key::Left,      COMMAND,           Command::MoveRowStart,      false},
    {Key::Left,      COMMAND | SHIFT,   Command::MoveRowStart,      true},
    {Key::Home,      0,                 Command::MoveRowStart,      false},
    {Key::Home,      SHIFT,             Command::MoveRowStart,      true},
    {Key::Right,     COMMAND,           Command::MoveRowEnd,        false},
    {Key::Right,     COMMAND | SHIFT,   Command::MoveRowEnd,        true},
    {Key::End,       0,                 Command::MoveRowEnd,        false},
    {Key::End,       SHIFT,             Command::MoveRowEnd,        true},
    {Key::A,         CONTROL,           Command::MoveLineStart,     false},
    {Key::A,         CONTROL | SHIFT,   Command::MoveLineStart,     true},
    {Key::E,         CONTROL,           Command::MoveLineEnd,       false},
    {Key::E,         CONTROL | SHIFT,   Command::MoveLineEnd,       true},
    {Key::Up,        COMMAND,           Command::MoveDocumentStart, false},
    {Key::Up,        COMMAND | SHIFT,   Command::MoveDocumentStart, true},
    {Key::Home,      COMMAND,           Command::MoveDocumentStart, false},
    {Key::Home,      COMMAND | SHIFT,   Command::MoveDocumentStart, true},
    {Key::Down,      COMMAND,           Command::MoveDocumentEnd,   false},
    {Key::Down,      COMMAND | SHIFT,   Command::MoveDocumentEnd,   true},
    {Key::End,       COMMAND,           Command::MoveDocumentEnd,   false},
    {Key::End,       COMMAND | SHIFT,   Command::MoveDocumentEnd,   true},

    {Key::A,         COMMAND,           Command::SelectAll,         false},
    {Key::L,         COMMAND,           Command::SelectLines,       false},
    {Key::D,         COMMAND,           Command::SelectWord,        false},
    {Key::Up,        OPTION | COMMAND,  Command::AddCaretAbove,     false},
    {Key::Down,      OPTION | COMMAND,  Command::AddCaretBelow,     false},
    {Key::Escape,    0,                 Command::KeepMainSelection, false},

    {Key::Backspace, 0,                 Command::DeleteLeft,        false},
    {Key::Backspace, SHIFT,             Command::DeleteLeft,        false},
    {Key::Delete,    0,                 Command::DeleteRight,       false},
    {Key::Backspace, OPTION,            Command::DeleteWordLeft,    false},
    {Key::Delete,    OPTION,            Command::DeleteWordRight,   false},
    {Key::Backspace, COMMAND,           Command::DeleteToRowStart,  false},
    {Key::Delete,    COMMAND,           Command::DeleteToLineEnd,   false},
    {Key::K,         CONTROL,           Command::DeleteToLineEnd,   false},
    {Key::Return,    0,                 Command::InsertLineTerminator, false},
    {Key::Return,    SHIFT,             Command::InsertLineTerminator, false},
    {Key::Tab,       0,                 Command::Indent,            false},
    {Key::Tab,       SHIFT,             Command::Outdent,           false},
    {Key::RightBracket, COMMAND,        Command::Indent,            false},
    {Key::LeftBracket,  COMMAND,        Command::Outdent,           false},
    {Key::Slash,     COMMAND,           Command::ToggleLineComment, false},
    {Key::Up,        OPTION,            Command::MoveLinesUp,       false},
    {Key::Down,      OPTION,            Command::MoveLinesDown,     false},
    {Key::D,         SHIFT | COMMAND,   Command::DuplicateLines,    false},
    {Key::Z,         COMMAND,           Command::Undo,              false},
    {Key::Z,         SHIFT | COMMAND,   Command::Redo,              false},

    {Key::X,         COMMAND,           Command::Cut,               false},
    {Key::C,         COMMAND,           Command::Copy,              false},
    {Key::V,         COMMAND,           Command::Paste,             false},

    {Key::S,         COMMAND,           Command::Save,              false},
    {Key::S,         SHIFT | COMMAND,   Command::SaveAs,            false},
    {Key::W,         COMMAND,           Command::CloseTab,          false},
    {Key::W,         SHIFT | COMMAND,   Command::CloseProject,      false},
    {Key::O,         COMMAND,           Command::Open,              false},
    {Key::O,         SHIFT | COMMAND,   Command::AddProject,        false},
    {Key::N,         COMMAND,           Command::NewDocument,       false},
    {Key::Tab,       CONTROL,           Command::NextTab,           false},
    {Key::Tab,       CONTROL | SHIFT,   Command::PreviousTab,       false},
    {Key::RightBracket, SHIFT | COMMAND, Command::NextTab,          false},
    {Key::LeftBracket,  SHIFT | COMMAND, Command::PreviousTab,      false},
    {Key::Digit1,    COMMAND,           Command::SelectProject1,    false},
    {Key::Digit2,    COMMAND,           Command::SelectProject2,    false},
    {Key::Digit3,    COMMAND,           Command::SelectProject3,    false},
    {Key::Digit4,    COMMAND,           Command::SelectProject4,    false},
    {Key::Digit5,    COMMAND,           Command::SelectProject5,    false},
    {Key::Digit6,    COMMAND,           Command::SelectProject6,    false},
    {Key::Digit7,    COMMAND,           Command::SelectProject7,    false},
    {Key::Digit8,    COMMAND,           Command::SelectProject8,    false},
    {Key::Digit9,    COMMAND,           Command::SelectProject9,    false},
    {Key::B,         COMMAND,           Command::ToggleSidePanel,   false},
    {Key::Z,         OPTION | COMMAND,  Command::ToggleSoftWrap,    false},
    {Key::Equal,     COMMAND,           Command::IncreaseFontSize,  false},
    {Key::Plus,      COMMAND,           Command::IncreaseFontSize,  false},
    {Key::Minus,     COMMAND,           Command::DecreaseFontSize,  false},
    {Key::Digit0,    COMMAND,           Command::ResetFontSize,     false},
    {Key::Comma,     COMMAND,           Command::OpenSettings,      false},

    {Key::F,         COMMAND,           Command::Find,              false},
    {Key::G,         COMMAND,           Command::FindNext,          false},
    {Key::G,         SHIFT | COMMAND,   Command::FindPrevious,      false},
    {Key::F,         OPTION | COMMAND,  Command::Replace,           false},
    {Key::G,         CONTROL,           Command::GoToLine,          false},
    {Key::P,         COMMAND,           Command::QuickOpen,         false},
    {Key::B,         SHIFT | COMMAND,   Command::ChooseBase,        false},
    {Key::E,         SHIFT | COMMAND,   Command::ShowFiles,         false},
    {Key::K,         SHIFT | COMMAND,   Command::ShowChanges,       false},
    {Key::F7,        0,                 Command::NextHunk,          false},
    {Key::F7,        SHIFT,             Command::PreviousHunk,      false},
    {Key::G,         OPTION | COMMAND,  Command::ToggleGhostRows,   false},
    {Key::F1,        0,                 Command::ShowKeyList,       false},
};
// clang-format on

constexpr uint32_t KEY_BINDING_COUNT = sizeof(KEY_BINDINGS) / sizeof(KEY_BINDINGS[0]);

static_assert(sizeof(COMMAND_NAMES) / sizeof(COMMAND_NAMES[0]) == (uint32_t)Command::Count);
static_assert((uint32_t)Command::MoveLeft == (uint32_t)ViewCommand::MoveLeft + 1);
static_assert((uint32_t)Command::Redo == (uint32_t)ViewCommand::Redo + 1);
static_assert((uint32_t)Command::Redo == (uint32_t)ViewCommand::Count);

String command_name(Command command) {
    uint32_t index = (uint32_t)command < (uint32_t)Command::Count ? (uint32_t)command : 0;
    return string_from_c_string(COMMAND_NAMES[index]);
}

const KeyBinding *command_key_bindings(uint32_t *binding_count) {
    *binding_count = KEY_BINDING_COUNT;
    return KEY_BINDINGS;
}

const KeyBinding *command_find_key_binding(Key key, uint8_t modifiers) {
    for (uint32_t index = 0; index < KEY_BINDING_COUNT; index += 1) {
        if (KEY_BINDINGS[index].key == key && KEY_BINDINGS[index].modifiers == modifiers) return &KEY_BINDINGS[index];
    }
    return nullptr;
}

bool command_view_command(Command command, ViewCommand *view_command) {
    if (command < Command::MoveLeft || command > Command::Redo) return false;
    *view_command = (ViewCommand)((uint32_t)command - 1);
    return true;
}

static void command_open_chosen_path(App *app) {
    Arena *arena = &app->frame_arena;
    uint64_t used_size = arena->used_size;
    String path = {};
    if (app_choose_open_path(app, arena, &path)) app_open_path(app, path);
    arena_rewind(arena, used_size);
}

void command_execute(App *app, Command command, bool should_extend_selection) {
    status_line_dismiss_problem(app);
    app->is_draw_needed = true;
    uint32_t tab_index = app_active_tab(app);
    ViewCommand view_command = ViewCommand::Count;
    bool is_view_command = command_view_command(command, &view_command);
    bool is_editing_command =
        is_view_command || command == Command::Cut || command == Command::Copy || command == Command::Paste;
    if (is_editing_command && app->focus != Focus::EditorArea) return;
    if (is_view_command) {
        editing_execute_view_command(app, view_command, should_extend_selection);
        return;
    }
    switch (command) {
    case Command::Cut: editing_cut(app); break;
    case Command::Copy: editing_copy(app); break;
    case Command::Paste: editing_paste(app); break;
    case Command::Save:
        if (tab_index != INVALID_INDEX) app_document_save(app, app->tabs[tab_index].document_index);
        break;
    case Command::CloseTab:
        if (tab_index != INVALID_INDEX) tab_close(app, tab_index);
        break;
    case Command::CloseProject:
        if (app->active_project_index != INVALID_INDEX) project_close(app, app->active_project_index);
        break;
    case Command::Open:
    case Command::AddProject: command_open_chosen_path(app); break;
    case Command::SaveAs:
        if (tab_index != INVALID_INDEX && app_document_save_as(app, app->tabs[tab_index].document_index)) {
            tab_keep(app, tab_index);
        }
        break;
    case Command::NewDocument:
        if (app->active_project_index != INVALID_INDEX) {
            tab_open_untitled(app, app->active_project_index);
        } else {
            status_line_set_message(app, MessageKind::Warning,
                                    string_literal("a new document needs a project: add one first (Shift+Command+O)"));
        }
        break;
    case Command::NextTab: tab_select_relative(app, 1); break;
    case Command::PreviousTab: tab_select_relative(app, -1); break;
    case Command::SelectProject1:
    case Command::SelectProject2:
    case Command::SelectProject3:
    case Command::SelectProject4:
    case Command::SelectProject5:
    case Command::SelectProject6:
    case Command::SelectProject7:
    case Command::SelectProject8:
    case Command::SelectProject9: {
        uint32_t position = (uint32_t)command - (uint32_t)Command::SelectProject1;
        if (position < app->project_count) project_select(app, app->project_order[position]);
        break;
    }
    case Command::ToggleSidePanel: app->is_side_panel_visible = !app->is_side_panel_visible; break;
    case Command::ToggleSoftWrap: app_toggle_soft_wrap(app); break;
    case Command::IncreaseFontSize: app_change_font_size(app, 1); break;
    case Command::DecreaseFontSize: app_change_font_size(app, -1); break;
    case Command::ResetFontSize: app_change_font_size(app, 0); break;
    case Command::OpenSettings: app_open_settings(app); break;
    case Command::Find:
    case Command::FindNext:
    case Command::FindPrevious:
    case Command::Replace:
    case Command::GoToLine: find_strip_handle_command(app, command); break;
    case Command::QuickOpen: quick_open_handle_command(app, command); break;
    case Command::ChooseBase:
    case Command::NextHunk:
    case Command::PreviousHunk:
    case Command::ToggleGhostRows: project_git_handle_command(app, command); break;
    case Command::ShowFiles:
    case Command::ShowChanges: side_panel_handle_command(app, command); break;
    case Command::ShowKeyList: key_list_handle_command(app, command); break;
    default: break;
    }
}
