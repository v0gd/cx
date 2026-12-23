#include "app/key_list.h"
#include "app/script.h"
#include "test_app_project_git_fixture.h"

// Every binding of the key table, pressed once in a state in which its command has something to
// do: what the user sees of the application is different afterwards in the way the command
// promises, and no warning or error answers the key. The rows the run prints are the key table
// as the user gets it. And every command chosen once from the key list, in the same state: what
// the user sees afterwards is what the key of the command leaves.

enum struct Shown : uint8_t {
    Caret,
    Selections,
    Document,
    Clipboard,
    UnsavedMark,
    File,
    Tabs,
    ActiveTab,
    Projects,
    ActiveProject,
    SidePanel,
    SidePanelTree,
    SoftWrap,
    FontSize,
    GhostRows,
    FindStrip,
    ReplacementRow,
    LinePopup,
    QuickOpen,
    BasePicker,
    KeyList,
    Scroll,
    Focus,
    Count,
};

static const char *const SHOWN_NAMES[(uint32_t)Shown::Count] = {
    "caret",      "selections",  "document",   "clipboard",       "unsaved mark",    "file of the tab",
    "tabs",       "active tab",  "projects",   "active project",  "side panel",      "tree of the side panel",
    "soft wrap",  "font size",   "ghost rows", "find strip",      "replacement row", "go to line popup",
    "quick open", "base picker", "key list",   "scroll position", "focus",
};

struct ShownState {
    uint64_t values[(uint32_t)Shown::Count];
    bool has_selected_bytes;
};

constexpr uint32_t LINE_COUNT = 200;
constexpr uint32_t PLAIN_PROJECT_COUNT = 8;
static String repository_directory;
static String plain_directories[PLAIN_PROJECT_COUNT];
static String added_directory;

static uint64_t hash_bytes(String bytes) {
    uint64_t hash = 0xCBF29CE484222325ull;
    for (uint64_t index = 0; index < bytes.size; index += 1) hash = (hash ^ bytes.data[index]) * 0x100000001B3ull;
    return hash;
}

static uint64_t hash_value(uint64_t hash, uint64_t value) {
    return (hash ^ value) * 0x100000001B3ull + 1;
}

static ShownState shown_state() {
    ShownState state = {};
    uint64_t used_size = files.arena.used_size;
    uint32_t tab_count = 0;
    for (uint32_t index = 0; index < APP_TAB_LIMIT; index += 1) tab_count += app.tabs[index].is_used ? 1 : 0;
    uint32_t tab_index = app_active_tab(&app);
    if (tab_index != INVALID_INDEX) {
        const Tab *tab = &app.tabs[tab_index];
        const View *view = &tab->view;
        const AppDocument *entry = &app.documents[tab->document_index];
        uint64_t selections = view->selections.count;
        for (uint64_t index = 0; index < view->selections.count; index += 1) {
            selections = hash_value(selections, view->selections.items[index].anchor_offset);
            selections = hash_value(selections, view->selections.items[index].caret_offset);
            if (view->selections.items[index].anchor_offset != view->selections.items[index].caret_offset) {
                state.has_selected_bytes = true;
            }
        }
        state.values[(uint32_t)Shown::Caret] = view->selections.items[view->main_selection_index].caret_offset + 1;
        state.values[(uint32_t)Shown::Selections] = selections;
        state.values[(uint32_t)Shown::Document] = hash_bytes(document_bytes(&entry->document, &files.arena));
        state.values[(uint32_t)Shown::UnsavedMark] = app_document_is_unsaved(&app, tab->document_index) ? 1 : 0;
        state.values[(uint32_t)Shown::File] = hash_bytes(app_document_path(&app, tab->document_index));
        state.values[(uint32_t)Shown::Scroll] = view->scroll.top_offset + 1;
    }
    String clipboard = {};
    if (platform_read_clipboard_text(&files.arena, &clipboard) == ClipboardResult::Ok) {
        state.values[(uint32_t)Shown::Clipboard] = hash_bytes(clipboard);
    }
    state.values[(uint32_t)Shown::Tabs] = tab_count;
    state.values[(uint32_t)Shown::ActiveTab] = tab_index;
    state.values[(uint32_t)Shown::Projects] = app.project_count;
    state.values[(uint32_t)Shown::ActiveProject] = app.active_project_index;
    state.values[(uint32_t)Shown::SidePanel] = app.is_side_panel_visible ? 1 : 0;
    if (app.active_project_index != INVALID_INDEX) {
        state.values[(uint32_t)Shown::SidePanelTree] =
            (uint64_t)app.projects[app.active_project_index].side_panel.shown_tree;
    }
    state.values[(uint32_t)Shown::SoftWrap] = app.settings.should_wrap_lines ? 1 : 0;
    state.values[(uint32_t)Shown::FontSize] = (uint64_t)(app_font_size(&app) * 100.0f);
    if (tab_index != INVALID_INDEX) {
        state.values[(uint32_t)Shown::GhostRows] = project_git_tab_shows_ghost_rows(&app, tab_index) ? 1 : 0;
    }
    state.values[(uint32_t)Shown::FindStrip] = app.find_strip.is_open ? 1 : 0;
    state.values[(uint32_t)Shown::ReplacementRow] = app.find_strip.has_replacement_row ? 1 : 0;
    state.values[(uint32_t)Shown::LinePopup] = app.find_strip.is_line_popup_open ? 1 : 0;
    state.values[(uint32_t)Shown::QuickOpen] = app.quick_open.is_open ? 1 : 0;
    state.values[(uint32_t)Shown::BasePicker] = app.git_tables.base_picker.is_open ? 1 : 0;
    state.values[(uint32_t)Shown::KeyList] = app.key_list.is_open ? 1 : 0;
    state.values[(uint32_t)Shown::Focus] = (uint64_t)app.focus;
    arena_rewind(&files.arena, used_size);
    return state;
}

// What the command promises to change.
static Shown promised_change(const KeyBinding *binding) {
    Command command = binding->command;
    if (command <= Command::MoveDocumentEnd) return binding->should_extend_selection ? Shown::Selections : Shown::Caret;
    if (command >= Command::SelectProject1 && command <= Command::SelectProject9) return Shown::ActiveProject;
    switch (command) {
    case Command::SelectAll:
    case Command::SelectLines:
    case Command::SelectWord:
    case Command::AddCaretAbove:
    case Command::AddCaretBelow:
    case Command::KeepMainSelection:
    case Command::FindNext:
    case Command::FindPrevious: return Shown::Selections;
    case Command::Copy: return Shown::Clipboard;
    case Command::Save: return Shown::UnsavedMark;
    case Command::SaveAs: return Shown::File;
    case Command::CloseTab:
    case Command::Open:
    case Command::NewDocument:
    case Command::OpenSettings: return Shown::Tabs;
    case Command::CloseProject:
    case Command::AddProject: return Shown::Projects;
    case Command::NextTab:
    case Command::PreviousTab: return Shown::ActiveTab;
    case Command::ToggleSidePanel: return Shown::SidePanel;
    case Command::ToggleSoftWrap: return Shown::SoftWrap;
    case Command::IncreaseFontSize:
    case Command::DecreaseFontSize:
    case Command::ResetFontSize: return Shown::FontSize;
    case Command::Find: return Shown::FindStrip;
    case Command::Replace: return Shown::ReplacementRow;
    case Command::GoToLine: return Shown::LinePopup;
    case Command::QuickOpen: return Shown::QuickOpen;
    case Command::ChooseBase: return Shown::BasePicker;
    case Command::ShowKeyList: return Shown::KeyList;
    case Command::NextHunk:
    case Command::PreviousHunk: return Shown::Caret;
    case Command::ToggleGhostRows: return Shown::GhostRows;
    case Command::ShowFiles:
    case Command::ShowChanges: return Shown::SidePanelTree;
    default: return Shown::Document;
    }
}

// The steps that give the command something to do, after the state every binding starts from.
static void prepare(const KeyBinding *binding) {
    StringBuilder steps = string_builder_create(8192, &files.arena);
    switch (binding->command) {
    case Command::KeepMainSelection: string_builder_append(&steps, string_literal("key Option+Command+Down\n")); break;
    case Command::Undo:
    case Command::Save: string_builder_append(&steps, string_literal("text x\n")); break;
    case Command::Redo: string_builder_append(&steps, string_literal("text x\nkey Command+Z\n")); break;
    case Command::Cut:
    case Command::Copy: string_builder_append(&steps, string_literal("key Command+D\n")); break;
    case Command::SaveAs:
        string_builder_append(&steps, string_literal("choose "));
        string_builder_append(&steps, path_in(repository_directory, "saved_as.cpp"));
        string_builder_append(&steps, string_literal("\n"));
        break;
    case Command::Open:
        string_builder_append(&steps, string_literal("choose "));
        string_builder_append(&steps, path_in(repository_directory, "third.txt"));
        string_builder_append(&steps, string_literal("\n"));
        break;
    case Command::AddProject:
        string_builder_append(&steps, string_literal("choose "));
        string_builder_append(&steps, added_directory);
        string_builder_append(&steps, string_literal("\n"));
        break;
    case Command::SelectProject9: string_builder_append(&steps, string_literal("key Command+1\n")); break;
    case Command::ResetFontSize: string_builder_append(&steps, string_literal("key Command+=\n")); break;
    case Command::FindNext:
    case Command::FindPrevious:
        string_builder_append(&steps, string_literal("key Command+F\ntext value\nkey Escape\n"));
        break;
    case Command::ShowFiles: string_builder_append(&steps, string_literal("key Shift+Command+K\n")); break;
    default: break;
    }
    string_builder_append(&steps, string_literal("wait"));
    string_builder_append_byte(&steps, 0);
    CHECK(!steps.is_truncated && run((const char *)steps.data));
}

static String main_text(bool is_committed) {
    StringBuilder text = string_builder_create(LINE_COUNT * 64, &files.arena);
    for (uint32_t line = 0; line < LINE_COUNT; line += 1) {
        char bytes[64];
        bool is_changed = !is_committed && (line == 19 || line == 149);
        snprintf(bytes, sizeof(bytes), "    value_%03u = %s(%u); // note %u\n", line, is_changed ? "changed" : "compute",
                 line, line);
        string_builder_append(&text, string_from_c_string(bytes));
    }
    CHECK(!text.is_truncated);
    return string_builder_string(&text);
}

// The state every binding starts from: the project of the repository is the last and the active
// one, main.cpp is its active tab beside other.txt, the caret stands in a word in the middle of
// the document, between two hunks, and the clipboard holds a word.
static void begin_state(bool has_nine_projects) {
    CHECK(test_file_write(path_in(repository_directory, "main.cpp"), main_text(false)));
    write_file(repository_directory, "other.txt", "other\n");
    write_file(repository_directory, "third.txt", "third\n");
    unlink(test_c_string(path_in(repository_directory, "saved_as.cpp")));
    String paths[PLAIN_PROJECT_COUNT + 3];
    uint32_t path_count = 0;
    uint32_t plain_count = has_nine_projects ? PLAIN_PROJECT_COUNT : 1;
    for (uint32_t index = 0; index < plain_count; index += 1) paths[path_count++] = plain_directories[index];
    paths[path_count++] = repository_directory;
    paths[path_count++] = path_in(repository_directory, "other.txt");
    paths[path_count++] = path_in(repository_directory, "main.cpp");
    app_begin(1600, 1000, 1.0f, paths, path_count);
    CHECK(app.project_count == plain_count + 1 && active_file_is("main.cpp"));
    CHECK(app.active_project_index == project_of(repository_directory));
    uint32_t tab_index = app_active_tab(&app);
    if (tab_index == INVALID_INDEX) return;
    Tab *tab = &app.tabs[tab_index];
    const Document *document = &app.documents[tab->document_index].document;
    uint64_t offset = document_line_range(document, LINE_COUNT / 2).start_offset + 10;
    view_select_range(&tab->view, document, offset, offset);
    tab->should_scroll_to_caret = true;
    app.is_draw_needed = true;
    app_run_until_idle(&app);
    CHECK(tab->diff.hunks.count == 2 && app.focus == Focus::EditorArea);
    CHECK(platform_write_clipboard_text(string_literal("pasted ")) == ClipboardResult::Ok);
}

// "Shift+Command+G" as the scripts write it.
static void append_key_name(StringBuilder *name, const KeyBinding *binding) {
    static const char *const KEY_NAMES[] = {
        "A",
        "B",
        "C",
        "D",
        "E",
        "F",
        "G",
        "H",
        "I",
        "J",
        "K",
        "L",
        "M",
        "N",
        "O",
        "P",
        "Q",
        "R",
        "S",
        "T",
        "U",
        "V",
        "W",
        "X",
        "Y",
        "Z",
        "Digit0",
        "Digit1",
        "Digit2",
        "Digit3",
        "Digit4",
        "Digit5",
        "Digit6",
        "Digit7",
        "Digit8",
        "Digit9",
        "F1",
        "F2",
        "F3",
        "F4",
        "F5",
        "F6",
        "F7",
        "F8",
        "F9",
        "F10",
        "F11",
        "F12",
        "Escape",
        "Return",
        "Tab",
        "Space",
        "Backspace",
        "Delete",
        "Left",
        "Right",
        "Up",
        "Down",
        "Home",
        "End",
        "PageUp",
        "PageDown",
        "Minus",
        "Equal",
        "Plus",
        "LeftBracket",
        "RightBracket",
        "Backslash",
        "Semicolon",
        "Quote",
        "Comma",
        "Period",
        "Slash",
        "Grave",
    };
    if ((binding->modifiers & MODIFIER_CONTROL) != 0) string_builder_append(name, string_literal("Control+"));
    if ((binding->modifiers & MODIFIER_OPTION) != 0) string_builder_append(name, string_literal("Option+"));
    if ((binding->modifiers & MODIFIER_SHIFT) != 0) string_builder_append(name, string_literal("Shift+"));
    if ((binding->modifiers & MODIFIER_COMMAND) != 0) string_builder_append(name, string_literal("Command+"));
    bool is_named = false;
    for (const char *key_name : KEY_NAMES) {
        Key key = Key::None;
        uint8_t modifiers = 0;
        if (!script_parse_key(string_from_c_string(key_name), &key, &modifiers) || key != binding->key) continue;
        string_builder_append(name, string_from_c_string(key_name));
        is_named = true;
        break;
    }
    CHECK(is_named);
}

static void send_key_press(Key key, uint8_t modifiers) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::KeyPress;
    event.key = key;
    event.modifiers = modifiers;
    CHECK(app_event_capacity(&app) > 0);
    app_run_frame(&app, &event, 1);
}

static uint32_t chosen_command_count;

// The command of `binding` chosen from the key list, in the state in which test_binding pressed
// its key: what is shown afterwards is what the key left, `after_key`.
static void test_row_of_command(const KeyBinding *binding, ShownState after_key) {
    chosen_command_count += 1;
    static KeyListRow rows[KEY_LIST_ROW_LIMIT];
    static uint8_t keys_text[KEY_LIST_KEYS_SIZE_LIMIT];
    uint32_t row_count =
        minimum(key_list_build_rows(rows, KEY_LIST_ROW_LIMIT, keys_text, KEY_LIST_KEYS_SIZE_LIMIT), KEY_LIST_ROW_LIMIT);
    uint32_t row_index = 0;
    while (row_index < row_count && rows[row_index].command != binding->command) row_index += 1;
    CHECK(row_index < row_count);
    if (row_index == row_count) return;

    bool is_project_command = binding->command >= Command::SelectProject1 && binding->command <= Command::SelectProject9;
    begin_state(is_project_command);
    prepare(binding);
    uint32_t list_binding_count = 0;
    const KeyBinding *bindings = command_key_bindings(&list_binding_count);
    for (uint32_t index = 0; index < list_binding_count; index += 1) {
        if (bindings[index].command != Command::ShowKeyList) continue;
        send_key_press(bindings[index].key, bindings[index].modifiers);
        break;
    }
    CHECK(app.key_list.is_open && app.focus == Focus::KeyList);
    for (uint32_t step = 0; step < row_index; step += 1) send_key_press(Key::Down, 0);
    bool is_selected = app.key_list.selected_match_index == row_index;
    CHECK(is_selected);
    send_key_press(Key::Return, 0);
    app_run_until_idle(&app);
    ShownState after_row = shown_state();

    bool is_equal = is_selected && !app.key_list.is_open && after_row.has_selected_bytes == after_key.has_selected_bytes;
    String name = command_name(binding->command);
    for (uint32_t index = 0; index < (uint32_t)Shown::Count; index += 1) {
        if (after_row.values[index] == after_key.values[index]) continue;
        is_equal = false;
        printf("  '%.*s' chosen from the key list leaves another %s than its key\n", (int)name.size, (const char *)name.data,
               SHOWN_NAMES[index]);
    }
    CHECK(is_equal);
    bool is_quiet = app.status_line.message_size == 0 || app.status_line.message_kind == MessageKind::Information;
    CHECK(is_quiet);
    if (!is_quiet) message_is("");
    app_end();
}

static void test_binding(const KeyBinding *binding) {
    bool is_project_command = binding->command >= Command::SelectProject1 && binding->command <= Command::SelectProject9;
    begin_state(is_project_command);
    prepare(binding);
    ShownState before = shown_state();

    PlatformEvent event = {};
    event.kind = PlatformEventKind::KeyPress;
    event.key = binding->key;
    event.modifiers = binding->modifiers;
    CHECK(app_event_capacity(&app) > 0);
    app_run_frame(&app, &event, 1);
    app_run_until_idle(&app);
    ShownState after = shown_state();

    uint8_t bytes[512];
    StringBuilder row = {bytes, 0, sizeof(bytes), false};
    string_builder_append(&row, string_literal("| "));
    append_key_name(&row, binding);
    string_builder_append(&row, string_literal(" | "));
    string_builder_append(&row, command_name(binding->command));
    if (binding->should_extend_selection) string_builder_append(&row, string_literal(", extending the selection"));
    string_builder_append(&row, string_literal(" | "));
    uint32_t changed_count = 0;
    for (uint32_t index = 0; index < (uint32_t)Shown::Count; index += 1) {
        if (before.values[index] == after.values[index]) continue;
        if (changed_count > 0) string_builder_append(&row, string_literal(", "));
        string_builder_append(&row, string_from_c_string(SHOWN_NAMES[index]));
        changed_count += 1;
    }
    Shown promised = promised_change(binding);
    bool is_kept = before.values[(uint32_t)promised] != after.values[(uint32_t)promised];
    if (binding->should_extend_selection) is_kept = is_kept && after.has_selected_bytes;
    bool is_quiet = app.status_line.message_size == 0 || app.status_line.message_kind == MessageKind::Information;
    string_builder_append(&row, is_kept && is_quiet ? string_literal(" | works |") : string_literal(" | FAILS |"));
    printf("%.*s\n", (int)row.size, (const char *)row.data);
    CHECK(is_kept);
    CHECK(is_quiet);
    if (!is_quiet) message_is("");
    app_end();

    // Once for a command, by the first of its keys; the row of the key list itself only closes it.
    uint32_t binding_count = 0;
    const KeyBinding *bindings = command_key_bindings(&binding_count);
    bool is_first_key = !binding->should_extend_selection && binding->command != Command::ShowKeyList;
    for (const KeyBinding *earlier = bindings; earlier < binding && is_first_key; earlier += 1) {
        is_first_key = earlier->command != binding->command || earlier->should_extend_selection;
    }
    if (is_first_key) test_row_of_command(binding, after);
}

// A binding is of use only when the platform delivers its key as a KeyPress: a key that produces a
// character becomes text unless Command or Control is held.
static void test_bindings_arrive_as_key_presses() {
    uint32_t binding_count = 0;
    const KeyBinding *bindings = command_key_bindings(&binding_count);
    for (uint32_t index = 0; index < binding_count; index += 1) {
        const KeyBinding *binding = &bindings[index];
        Key key = binding->key;
        bool is_character_key =
            (key >= Key::A && key <= Key::Digit9) || key == Key::Space || (key >= Key::Minus && key <= Key::Grave);
        bool has_command_or_control = (binding->modifiers & (MODIFIER_COMMAND | MODIFIER_CONTROL)) != 0;
        CHECK(!is_character_key || has_command_or_control);
        if (is_character_key && !has_command_or_control) {
            String name = command_name(binding->command);
            printf("  the key of '%.*s' is typed as text\n", (int)name.size, (const char *)name.data);
        }
    }
    end_test("bindings arrive as key presses");
}

static bool asks(DocumentQuestion question) {
    return app.question.is_open && question_open_topic(&app, QuestionOwner::Core) == (uint32_t)question;
}

// Shift+Command+W is a press on the x of the active project's button: it asks before an unsaved
// document is lost and closes the project when the answer allows it.
static void test_close_project_asks_about_unsaved_documents() {
    begin_state(false);
    uint32_t project_index = app.active_project_index;
    CHECK(run("text unsaved\nwait\nkey Shift+Command+W\nwait"));
    CHECK(app.closing.kind == ClosingKind::Project && asks(DocumentQuestion::CloseUnsaved) && app.project_count == 2);
    CHECK(run("answer Cancel\nwait") && app.project_count == 2 && app.active_project_index == project_index);
    CHECK(app.projects[project_index].tab_count == 2 && active_file_is("main.cpp"));
    CHECK(run("key Shift+Command+W\nwait") && asks(DocumentQuestion::CloseUnsaved));
    CHECK(run("answer Discard\nwait") && app.project_count == 1 && app.active_project_index != project_index);
    CHECK(test_file_equals(path_in(repository_directory, "main.cpp"), main_text(false)));
    // The last project closes as every other; without a project the key does nothing.
    CHECK(run("key Shift+Command+W\nwait") && app.project_count == 0 && app.active_project_index == INVALID_INDEX);
    CHECK(run("key Shift+Command+W\nwait") && app.project_count == 0 && message_is(""));
    app_end();
    end_test("close project asks about unsaved documents");
}

// The key table of README.md names every binding of a letter key as append_key_name writes it;
// the bindings that extend the selection are its "with Shift". And the row of Shift+Command+W says
// what the key does.
static void test_readme_names_the_bindings() {
    // README.md lies beside the directory of this file.
    String path = string_from_c_string(__FILE__);
    for (uint32_t separator_count = 0; separator_count < 2 && path.size > 0;) {
        path.size -= 1;
        if (path.data[path.size] == '/') separator_count += 1;
    }
    String readme = {};
    test_file_read(path_join(path, string_literal("README.md"), &files.arena), &files.arena, &readme);
    CHECK(readme.data != nullptr);
    uint64_t start_offset = string_find(readme, string_literal("\n## Keys\n"), 0);
    uint64_t end_offset =
        start_offset == INVALID_OFFSET ? INVALID_OFFSET : string_find(readme, string_literal("\n## "), start_offset + 1);
    CHECK(end_offset != INVALID_OFFSET);
    if (end_offset == INVALID_OFFSET) return;
    String keys = string_slice(readme, start_offset, end_offset);

    uint32_t binding_count = 0;
    uint32_t named_count = 0;
    const KeyBinding *bindings = command_key_bindings(&binding_count);
    for (uint32_t index = 0; index < binding_count; index += 1) {
        const KeyBinding *binding = &bindings[index];
        if (binding->key < Key::A || binding->key > Key::Z || binding->should_extend_selection) continue;
        uint8_t bytes[64];
        StringBuilder name = {bytes, 0, sizeof(bytes), false};
        append_key_name(&name, binding);
        String wanted = string_builder_string(&name);
        bool is_named = false;
        for (uint64_t offset = string_find(keys, wanted, 0); offset != INVALID_OFFSET && !is_named;
             offset = string_find(keys, wanted, offset + 1)) {
            // "Command+W" is not named by "Shift+Command+W", nor "Control+G" by "Control+Go".
            uint8_t byte_behind = offset + wanted.size < keys.size ? keys.data[offset + wanted.size] : 0;
            bool is_whole = keys.data[offset - 1] != '+' && !(byte_behind >= 'a' && byte_behind <= 'z') &&
                            !(byte_behind >= 'A' && byte_behind <= 'Z');
            if (!is_whole) continue;
            is_named = true;
            if (binding->command != Command::CloseProject) continue;
            uint64_t row_end_offset = string_find_byte(keys, '\n', offset);
            CHECK(string_find(string_slice(keys, offset, row_end_offset), string_literal("close project"), 0) !=
                  INVALID_OFFSET);
        }
        CHECK(is_named);
        if (!is_named) printf("  README.md does not name %.*s\n", (int)wanted.size, (const char *)wanted.data);
        named_count += 1;
    }
    CHECK(named_count > 30);
    end_test("readme names the bindings");
}

int main() {
    project_git_tests_begin();
    repository_directory = repository_create("keys", "");
    CHECK(test_file_write(path_in(repository_directory, "main.cpp"), main_text(true)));
    write_file(repository_directory, "other.txt", "other\n");
    write_file(repository_directory, "third.txt", "third\n");
    commit_all(repository_directory, "first");
    for (uint32_t index = 0; index < PLAIN_PROJECT_COUNT; index += 1) {
        char name[32];
        snprintf(name, sizeof(name), "plain_%u", index + 1);
        plain_directories[index] = test_path(&files, name);
        CHECK(mkdir(test_c_string(plain_directories[index]), 0755) == 0);
    }
    added_directory = test_path(&files, "added");
    CHECK(mkdir(test_c_string(added_directory), 0755) == 0);

    uint32_t binding_count = 0;
    const KeyBinding *bindings = command_key_bindings(&binding_count);
    printf("| Key | Command | What changed | Verdict |\n|---|---|---|---|\n");
    for (uint32_t index = 0; index < binding_count; index += 1) test_binding(&bindings[index]);
    // Every command but the one that shows the key list.
    CHECK(chosen_command_count == (uint32_t)Command::Count - 2);
    end_test("every binding");
    test_bindings_arrive_as_key_presses();
    test_close_project_asks_about_unsaved_documents();
    test_readme_names_the_bindings();

    project_git_tests_end();
    return test_finish("app_key_table");
}
