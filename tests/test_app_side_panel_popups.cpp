#include <math.h>
#include <sys/stat.h>

#include "platform/platform_test.h"
#include "test_app_side_panel_changes.h"

// The side panel together with what takes the focus or covers it: quick open in a window so
// narrow that its popup lies over the panel, the base picker, and the find strip. While another
// part has the focus no key and no text reaches a tree, a row under a popup neither reacts to
// the pointer nor to a press, and what the panel did not take never reaches the document.

static uint32_t row_of(const char *path) {
    uint32_t row_count = 0;
    SidePanelTreeKind kind = panel()->shown_tree;
    side_panel_rows(&app, app.active_project_index, kind, &row_count);
    static uint8_t bytes[8192];
    for (uint32_t row_index = 0; row_index < row_count; row_index += 1) {
        uint64_t size = 0;
        bool has_path = side_panel_row_path(&app, app.active_project_index, kind, row_index, bytes, sizeof(bytes), &size);
        if (has_path && string_equals({bytes, size}, string_from_c_string(path))) return row_index;
    }
    return INVALID_INDEX;
}

static void send_text(const char *text) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::TextInput;
    event.text = string_from_c_string(text);
    app_run_frame(&app, &event, 1);
    app_run_until_idle(&app);
}

// What of a tree a key, a press or a scroll could change.
struct TreeState {
    uint32_t selected_row;
    double scroll_y;
    uint64_t change_count;
    uint32_t row_count;
    SidePanelTreeKind shown_tree;
};

static TreeState tree_state() {
    const SidePanelTree *tree = shown_tree();
    return {tree->selected_row, tree->scroll_y, tree->toggled.change_count, panel_row_count(), panel()->shown_tree};
}

static bool tree_state_is(TreeState expected) {
    TreeState state = tree_state();
    return state.selected_row == expected.selected_row && state.scroll_y == expected.scroll_y &&
           state.change_count == expected.change_count && state.row_count == expected.row_count &&
           state.shown_tree == expected.shown_tree;
}

static String document_text() {
    return document_bytes(&app.documents[active_document()].document, &files.arena);
}

static void make_popup_project(const char *name) {
    project_directory = test_path(&files, name);
    CHECK(mkdir(test_c_string(project_directory), 0755) == 0);
    make_directory("alpha");
    make_directory("beta");
    make_file("alpha/inner.txt", "inner\n");
    make_file("beta/other.txt", "other\n");
    make_file("main.txt", "main\n");
    make_file("notes.txt", "notes\n");
    for (uint32_t file = 0; file < 40; file += 1) {
        char path[64];
        snprintf(path, sizeof(path), "beta/file%02u.txt", file);
        make_file(path, "x\n");
    }
    run_in_project("git init -q -b main . && git add -A && git commit -q -m one");
    make_file("alpha/inner.txt", "inner, changed\n");
    make_file("alpha/untracked.txt", "new\n");
    make_file("notes.txt", "notes, changed\n");
}

// Every key that means something to a tree, and text: none of them may change `expected`.
static void send_tree_keys() {
    static const Key KEYS[] = {Key::Down, Key::Up,     Key::Right, Key::Left, Key::PageDown,
                               Key::End,  Key::PageUp, Key::Home,  Key::Down, Key::Down};
    for (uint32_t index = 0; index < sizeof(KEYS) / sizeof(KEYS[0]); index += 1) {
        PlatformEvent key = key_event(KEYS[index], 0);
        app_run_frame(&app, &key, 1);
    }
    app_run_until_idle(&app);
}

static void test_quick_open_over_the_panel(SidePanelTreeKind kind) {
    make_popup_project(kind == SidePanelTreeKind::Files ? "quick-files" : "quick-changes");
    // A window of 44 cells: the popup is as wide as the window and lies over the panel.
    app_begin(400, 520, 1.0f, &project_directory, 1);
    app_run_until_idle(&app);
    bool is_files = kind == SidePanelTreeKind::Files;
    press_key(is_files ? Key::E : Key::K, MODIFIER_SHIFT | MODIFIER_COMMAND);
    if (is_files) press_row(row_of("beta"));
    press_key(Key::Down, 0);
    CHECK(app.focus == Focus::SidePanel && panel()->shown_tree == kind && panel_row_count() >= (is_files ? 45u : 4u));
    TreeState before = tree_state();
    uint32_t tab_count = app.projects[app.active_project_index].tab_count;

    press_key(Key::P, MODIFIER_COMMAND);
    run_idle();
    CHECK(app.focus == Focus::QuickOpen);
    save_frame(is_files ? "side_panel_quick_open_over_files" : "side_panel_quick_open_over_changes");
    Rectangle side = app.layout.side_panel;
    Rectangle list = list_rectangle();
    // Keys and text are the popup's.
    send_tree_keys();
    send_text("zzzz-no-such-file");
    press_key(Key::Return, 0);
    CHECK(tree_state_is(before) && app.focus == Focus::QuickOpen);
    CHECK(app.projects[app.active_project_index].tab_count == tab_count);
    // The pointer over a row of the panel, which lies under the popup or under what the popup
    // dims: the status line does not show its path, and a scroll there does not move the list.
    float x = side.x + side.width / 2.0f;
    float y = list.y + 2.5f * app.ui.metrics.row_height;
    send_pointer(PlatformEventKind::PointerMove, x, y);
    run_idle();
    CHECK(panel()->hover_message_sequence == 0);
    PlatformEvent scroll = {};
    scroll.kind = PlatformEventKind::Scroll;
    scroll.x = x;
    scroll.y = list.y + list.height - 4.0f;
    scroll.delta_y = -200.0f;
    app_run_frame(&app, &scroll, 1);
    app_run_until_idle(&app);
    CHECK(tree_state_is(before));
    // A press below the popup, on a row of the panel: it closes the popup and does nothing else.
    // The focus is the panel's again, and the next press is the row's.
    float below_y = list.y + list.height - 4.0f;
    send_pointer(PlatformEventKind::PointerMove, x, below_y);
    send_pointer(PlatformEventKind::PointerPress, x, below_y);
    send_pointer(PlatformEventKind::PointerRelease, x, below_y);
    app_run_until_idle(&app);
    CHECK(app.focus == Focus::SidePanel && !app.quick_open.is_open && tree_state_is(before));
    CHECK(app.projects[app.active_project_index].tab_count == tab_count);
    press_key(Key::Down, 0);
    CHECK(shown_tree()->selected_row == before.selected_row + 1);

    // A file that quick open opens: the editor area has the focus, the files tree goes to its
    // row, and the changes tree marks the row of a changed file as the active one.
    press_key(Key::P, MODIFIER_COMMAND);
    send_text("inner");
    app_run_until_idle(&app);
    press_key(Key::Return, 0);
    app_run_until_idle(&app);
    run_idle();
    CHECK(app.focus == Focus::EditorArea && active_file_is("inner.txt") && !app.quick_open.is_open);
    if (is_files) {
        CHECK(shown_tree()->selected_row == row_of("alpha/inner.txt") && row_of("alpha/inner.txt") != INVALID_INDEX);
    } else {
        model_reset();
        model_read_changes();
        CHECK(changes_equal_model());
    }
    // Text and keys are the document's now, not a tree's.
    TreeState open_state = tree_state();
    send_text("typed ");
    press_key(Key::Down, 0);
    CHECK(tree_state_is(open_state) && string_starts_with(document_text(), string_literal("typed inner")));
    app_end();
}

// The find strip has the focus: the trees take nothing. The panel has it: the find strip and
// the document take nothing, whatever is typed.
static void test_find_strip_and_panel() {
    make_popup_project("find");
    app_begin(1200, 700, 1.0f, &project_directory, 1);
    app_run_until_idle(&app);
    CHECK(app_open_path(&app, join(project_directory, "main.txt")));
    app_run_until_idle(&app);
    press_row(row_of("beta"));
    press_key(Key::Down, 0);
    CHECK(app.focus == Focus::SidePanel && active_file_is("file00.txt"));
    TreeState before = tree_state();
    Rectangle list_before = list_rectangle();

    press_key(Key::F, MODIFIER_COMMAND);
    run_idle();
    CHECK(app.focus == Focus::FindStrip && app.find_strip.is_open);
    save_frame("side_panel_with_find_strip");
    // The strip stands below the editor area: the panel loses no row to it that it would not
    // lose to a strip of the core.
    CHECK(list_rectangle().x == list_before.x && list_rectangle().width == list_before.width);
    send_tree_keys();
    send_text("main");
    CHECK(tree_state_is(before) && app.focus == Focus::FindStrip);
    CHECK(active_file_is("file00.txt") && string_equals(document_text(), string_literal("x\n")));

    // A press on a directory row takes the focus for the panel; text is dropped, a key moves
    // the selected row and shows its file, and neither the pattern nor a document changes.
    uint32_t find_text_size = app.find_strip.pattern_field.size;
    press_row(row_of("alpha"));
    CHECK(app.focus == Focus::SidePanel && row_of("alpha/inner.txt") != INVALID_INDEX);
    send_text("dropped");
    press_key(Key::Down, 0);
    press_key(Key::Delete, 0);
    press_key(Key::Tab, 0);
    press_key(Key::A, 0);
    CHECK(shown_tree()->selected_row == row_of("alpha/inner.txt") && app.focus == Focus::SidePanel);
    CHECK(app.find_strip.pattern_field.size == find_text_size && active_file_is("inner.txt"));
    // main.txt and the file of the preview tab, which was file00.txt before the key.
    CHECK(string_equals(document_text(), string_literal("inner, changed\n")) && used_document_count() == 2);
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 1) {
        CHECK(!app.documents[index].is_used || !app_document_is_unsaved(&app, index));
    }
    // Escape gives the focus to the editor area; the strip stays open and takes it back by its key.
    press_key(Key::Escape, 0);
    CHECK(app.focus == Focus::EditorArea && app.find_strip.is_open);
    press_key(Key::F, MODIFIER_COMMAND);
    CHECK(app.focus == Focus::FindStrip);
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    CHECK(app.focus == Focus::SidePanel);
    // Return on a file row opens it, with the strip open: the focus goes to the editor area.
    press_key(Key::Return, 0);
    app_run_until_idle(&app);
    CHECK(app.focus == Focus::EditorArea && active_file_is("inner.txt") && app.find_strip.is_open);
    app_end();
}

// The base picker is opened by the button of the changes tree and has the focus until it is
// closed; the tree under it takes neither keys nor presses.
static void test_base_picker_over_the_panel() {
    make_popup_project("picker");
    app_begin(400, 520, 1.0f, &project_directory, 1);
    app_run_until_idle(&app);
    press_key(Key::K, MODIFIER_SHIFT | MODIFIER_COMMAND);
    press_key(Key::Down, 0);
    model_reset();
    model_read_changes();
    CHECK(changes_equal_model() && app.focus == Focus::SidePanel);
    TreeState before = tree_state();
    uint32_t tab_count = app.projects[app.active_project_index].tab_count;
    Rectangle button = base_button_rectangle();
    CHECK(button.height > 0.0f);
    float x = button.x + button.width / 2.0f;
    float y = button.y + button.height / 2.0f;
    send_pointer(PlatformEventKind::PointerMove, x, y);
    send_pointer(PlatformEventKind::PointerPress, x, y);
    send_pointer(PlatformEventKind::PointerRelease, x, y);
    app_run_until_idle(&app);
    run_idle();
    CHECK(app.focus == Focus::BasePicker);
    save_frame("side_panel_base_picker_over_changes");
    send_tree_keys();
    send_text("zz");
    CHECK(tree_state_is(before) && app.focus == Focus::BasePicker);
    Rectangle list = list_rectangle();
    float below_y = list.y + list.height - 4.0f;
    send_pointer(PlatformEventKind::PointerMove, list.x + list.width / 2.0f, below_y);
    send_pointer(PlatformEventKind::PointerPress, list.x + list.width / 2.0f, below_y);
    send_pointer(PlatformEventKind::PointerRelease, list.x + list.width / 2.0f, below_y);
    app_run_until_idle(&app);
    CHECK(app.focus != Focus::BasePicker && tree_state_is(before));
    CHECK(app.projects[app.active_project_index].tab_count == tab_count);
    app_end();
}

int main() {
    app_tests_begin();
    test_git_environment_set(files.user_directory);
    platform_test_silence_watches(true);
    test_quick_open_over_the_panel(SidePanelTreeKind::Files);
    test_quick_open_over_the_panel(SidePanelTreeKind::Changes);
    test_find_strip_and_panel();
    test_base_picker_over_the_panel();
    test_files_end(&files);
    return test_finish("app_side_panel_popups");
}
