#pragma once

#include "base/base.h"
#include "platform/platform.h"
#include "view/view.h"

struct App;

// Everything the user can ask for with a key is a command. The key table maps a key with its
// modifiers to a command; whoever has the keyboard focus sees a key first (see the frame in
// app/app.h), and what nobody took is looked up here.

// clang-format off
enum struct Command : uint8_t {
    None,

    // The commands of a view, in the order of ViewCommand; they act on the active tab.
    MoveLeft, MoveRight, MoveWordLeft, MoveWordRight, MoveUp, MoveDown, MovePageUp, MovePageDown,
    MoveRowStart, MoveRowEnd, MoveLineStart, MoveLineEnd, MoveDocumentStart, MoveDocumentEnd,
    SelectAll, SelectLines, SelectWord, AddCaretAbove, AddCaretBelow, KeepMainSelection,
    DeleteLeft, DeleteRight, DeleteWordLeft, DeleteWordRight, DeleteToRowStart, DeleteToLineEnd,
    InsertLineTerminator, Indent, Outdent, ToggleLineComment, MoveLinesUp, MoveLinesDown, DuplicateLines,
    Undo, Redo,

    Cut, Copy, Paste,

    Save,
    SaveAs,
    CloseTab,
    CloseProject,         // the active project, as a press on the x of its button does
    Open,                 // a file or a directory, through the system panel
    AddProject,
    NewDocument,
    NextTab,
    PreviousTab,
    SelectProject1, SelectProject2, SelectProject3, SelectProject4, SelectProject5,
    SelectProject6, SelectProject7, SelectProject8, SelectProject9,
    ToggleSidePanel,
    ToggleSoftWrap,
    IncreaseFontSize,
    DecreaseFontSize,
    ResetFontSize,
    OpenSettings,

    // find_strip
    Find,
    FindNext,
    FindPrevious,
    Replace,
    GoToLine,
    // quick_open
    QuickOpen,
    // project_git
    ChooseBase,
    NextHunk,
    PreviousHunk,
    ToggleGhostRows,
    // side_panel
    ShowFiles,
    ShowChanges,
    // key_list
    ShowKeyList,
    Count,
};
// clang-format on

struct KeyBinding {
    Key key;
    uint8_t modifiers;
    Command command;
    bool should_extend_selection;   // for the movement commands of a view: Shift is held
};

// The name of a command for messages: "save as", "next hunk".
String command_name(Command command);
// The key table: every binding of the application, `binding_count` of them. It is fixed: there is
// no setting that changes it. A key that produces a character is bound only with Command or
// Control, because without them the platform delivers its character as text (KeyPress in
// platform/platform.h): Option with a letter types a character of the keyboard layout.
const KeyBinding *command_key_bindings(uint32_t *binding_count);
// The binding of a key with exactly these modifiers, or null.
const KeyBinding *command_find_key_binding(Key key, uint8_t modifiers);
// False for a command that is not one of a view.
bool command_view_command(Command command, ViewCommand *view_command);

// Executes a command: dismisses a warning or an error in the status line, then acts. The commands
// of a view and Cut, Copy and Paste act on the active tab and only while the editor area has the
// focus (Focus::EditorArea); the others act whoever has it. A command of a later part goes to that
// part's <part>_handle_command. A command that cannot be carried out says why in the
// status line. `should_extend_selection` matters to the movement commands only.
void command_execute(App *app, Command command, bool should_extend_selection);
