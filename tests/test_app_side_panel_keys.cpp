#include <math.h>
#include <sys/stat.h>

#include "app/command.h"
#include "platform/platform_test.h"
#include "test_app_side_panel_fixture.h"

// Keys and presses at the edges of the side panel. Every key there is with every
// combination of modifiers while the panel has the focus, against a document that must stay
// byte for byte as it is; the keys of the panel at the first and the last row, on every kind of
// row and in a panel without rows; a press on each part of a row; and a press that arrives in
// the frame in which other rows take the place of the ones it was aimed at.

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

static bool selected_is(const char *path) {
    uint32_t row_index = row_of(path);
    return row_index != INVALID_INDEX && shown_tree()->selected_row == row_index;
}

static bool row_is_expanded(const char *path) {
    uint32_t row_count = 0;
    const SidePanelRow *rows = side_panel_rows(&app, app.active_project_index, panel()->shown_tree, &row_count);
    uint32_t row_index = row_of(path);
    return row_index != INVALID_INDEX && rows[row_index].is_directory && rows[row_index].is_expanded;
}

static void send_event(const PlatformEvent *event) {
    app_run_frame(&app, event, 1);
    app_run_until_idle(&app);
}

// What of the active tab's document and view an editing command would change.
struct DocumentState {
    uint64_t size;
    uint64_t change_sequence;
    uint64_t anchor_offset;
    uint64_t caret_offset;
    uint32_t selection_count;
    uint32_t tab_count;
    uint32_t tab_index;
};

static DocumentState document_state() {
    uint32_t tab_index = app_active_tab(&app);
    const Tab *tab = &app.tabs[tab_index];
    const Document *document = &app.documents[tab->document_index].document;
    const Selection *selection = &tab->view.selections.items[tab->view.main_selection_index];
    return {document->size,
            document->change_sequence,
            selection->anchor_offset,
            selection->caret_offset,
            (uint32_t)tab->view.selections.count,
            app.projects[app.active_project_index].tab_count,
            tab_index};
}

static bool document_state_is(DocumentState expected) {
    DocumentState state = document_state();
    return state.size == expected.size && state.change_sequence == expected.change_sequence &&
           state.anchor_offset == expected.anchor_offset && state.caret_offset == expected.caret_offset &&
           state.selection_count == expected.selection_count && state.tab_count == expected.tab_count &&
           state.tab_index == expected.tab_index;
}

static String clipboard_text() {
    String text = {};
    ClipboardResult result = platform_read_clipboard_text(&files.arena, &text);
    return result == ClipboardResult::Ok ? text : String{};
}

static void make_keys_project(const char *name) {
    project_directory = test_path(&files, name);
    CHECK(mkdir(test_c_string(project_directory), 0755) == 0);
    make_directory("empty");
    make_directory("src");
    make_directory("src/deep");
    make_file("src/deep/inner.txt", "inner\n");
    make_file("src/one.txt", "one\n");
    make_file("src/two.txt", "two\n");
    make_file("main.txt", "main line\nsecond line\nthird line\n");
    make_file("zebra.txt", "zebra\n");
}

// The panel has the focus, the active tab has a selection and the clipboard a text: no key
// with any modifiers and no text changes the document, its selection or the clipboard. The keys
// that the key table gives to other parts are theirs; those are left out here.
static void test_no_key_reaches_the_document() {
    make_keys_project("keys");
    app_begin(1200, 700, 1.0f, &project_directory, 1);
    app_run_until_idle(&app);
    CHECK(app_open_path(&app, join(project_directory, "main.txt")));
    app_run_until_idle(&app);
    CHECK(app.focus == Focus::EditorArea);
    press_key(Key::Right, MODIFIER_SHIFT);
    press_key(Key::Right, MODIFIER_SHIFT);
    press_key(Key::Right, MODIFIER_SHIFT);
    CHECK(platform_write_clipboard_text(string_literal("kept")) == ClipboardResult::Ok);
    DocumentState before = document_state();
    CHECK(before.anchor_offset == 0 && before.caret_offset == 3 && before.size == 33);

    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    CHECK(app.focus == Focus::SidePanel && selected_is("main.txt"));
    uint32_t sent_count = 0;
    for (uint32_t key_index = 1; key_index < (uint32_t)Key::Count; key_index += 1) {
        Key key = (Key)key_index;
        for (uint8_t modifiers = 0; modifiers < 16; modifiers += 1) {
            const KeyBinding *binding = command_find_key_binding(key, modifiers);
            ViewCommand view_command = ViewCommand::Count;
            bool is_editing_command =
                binding != nullptr &&
                (command_view_command(binding->command, &view_command) || binding->command == Command::Cut ||
                 binding->command == Command::Copy || binding->command == Command::Paste);
            if (binding != nullptr && !is_editing_command) continue;
            // Return opens the file of the selected row, Escape gives the focus away, and the keys
            // that move the selected row show its file: the panel's own.
            bool is_row_key = key == Key::Up || key == Key::Down || key == Key::PageUp || key == Key::PageDown ||
                              key == Key::Home || key == Key::End || key == Key::Left || key == Key::Right;
            if (modifiers == 0 && (key == Key::Return || key == Key::Escape || is_row_key)) continue;
            PlatformEvent event = key_event(key, modifiers);
            app_run_frame(&app, &event, 1);
            sent_count += 1;
            if (app.focus != Focus::SidePanel || !document_state_is(before)) {
                fprintf(stderr, "key %u with modifiers %u reached the document or took the focus\n", key_index, modifiers);
                CHECK(false);
                press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
            }
        }
    }
    app_run_until_idle(&app);
    // More than the keys of the editing commands: every key without a meaning as well.
    CHECK(sent_count > 16 * 60);
    PlatformEvent text = {};
    text.kind = PlatformEventKind::TextInput;
    text.text = string_literal("typed");
    send_event(&text);
    PlatformEvent composition = {};
    composition.kind = PlatformEventKind::TextComposition;
    composition.text = string_literal("nihon");
    send_event(&composition);
    composition.text = {};
    send_event(&composition);
    CHECK(app.focus == Focus::SidePanel && document_state_is(before));
    CHECK(string_equals(clipboard_text(), string_literal("kept")));
    String bytes = document_bytes(&app.documents[active_document()].document, &files.arena);
    CHECK(string_equals(bytes, string_literal("main line\nsecond line\nthird line\n")));
    CHECK(!app_document_is_unsaved(&app, active_document()));

    // Escape gives the focus back, and the selection is where it was: typing replaces it.
    press_key(Key::Escape, 0);
    CHECK(app.focus == Focus::EditorArea);
    send_event(&text);
    bytes = document_bytes(&app.documents[active_document()].document, &files.arena);
    CHECK(string_equals(bytes, string_literal("typedn line\nsecond line\nthird line\n")));

    // The panel is hidden by its key while it has the focus, and text follows in the same
    // frame: the text is the document's, not dropped.
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    CHECK(app.focus == Focus::SidePanel && app.is_side_panel_visible);
    PlatformEvent events[2] = {key_event(Key::B, MODIFIER_COMMAND), text};
    events[1].text = string_literal("!");
    app_run_frame(&app, events, 2);
    app_run_until_idle(&app);
    CHECK(!app.is_side_panel_visible && app.focus == Focus::EditorArea);
    bytes = document_bytes(&app.documents[active_document()].document, &files.arena);
    CHECK(string_equals(bytes, string_literal("typed!n line\nsecond line\nthird line\n")));
    // Hidden, the panel takes no key: Down is the caret's.
    press_key(Key::Down, 0);
    CHECK(document_state().caret_offset == 19);
    app_end();
}

// The keys of the panel where there is nowhere to go, and on a directory without entries.
static void test_keys_at_the_ends() {
    make_keys_project("ends");
    app_begin(1200, 700, 1.0f, &project_directory, 1);
    app_run_until_idle(&app);
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    // empty/, src/, main.txt, zebra.txt
    CHECK(panel_row_count() == 4 && selected_is("empty") && app.focus == Focus::SidePanel);
    static const Key STAYING_AT_FIRST[] = {Key::Up, Key::PageUp, Key::Home, Key::Left};
    for (uint32_t index = 0; index < 4; index += 1) {
        press_key(STAYING_AT_FIRST[index], 0);
        CHECK(selected_is("empty") && panel_row_count() == 4 && files_tree()->toggled.path_count == 0);
    }
    // A directory without entries is expanded and has no row to go to: Right stays on it, and
    // does not go to the row behind it, which is not below it.
    press_key(Key::Right, 0);
    CHECK(selected_is("empty") && row_is_expanded("empty") && panel_row_count() == 4);
    press_key(Key::Right, 0);
    press_key(Key::Right, 0);
    CHECK(selected_is("empty") && row_is_expanded("empty") && panel_row_count() == 4);
    press_key(Key::Left, 0);
    CHECK(selected_is("empty") && !row_is_expanded("empty") && files_tree()->toggled.path_count == 0);
    press_key(Key::Return, 0);
    press_key(Key::Return, 0);
    CHECK(selected_is("empty") && !row_is_expanded("empty") && app.focus == Focus::SidePanel);

    // The key that reaches the row of a file shows it; one that then moves nothing opens nothing.
    press_key(Key::End, 0);
    CHECK(selected_is("zebra.txt") && active_file_is("zebra.txt"));
    static const Key STAYING_AT_LAST[] = {Key::Down, Key::PageDown, Key::End, Key::Right, Key::Left};
    for (uint32_t index = 0; index < 5; index += 1) {
        press_key(STAYING_AT_LAST[index], 0);
        CHECK(selected_is("zebra.txt") && panel_row_count() == 4 && app.projects[app.active_project_index].tab_count == 1);
        CHECK(app.focus == Focus::SidePanel);
    }

    // Right goes into a directory and its directories, Left back out row by row, collapsing
    // only the directory it stands on.
    press_key(Key::Up, 0);
    press_key(Key::Up, 0);
    CHECK(selected_is("src"));
    press_key(Key::Right, 0);
    CHECK(selected_is("src") && row_is_expanded("src") && panel_row_count() == 7);
    press_key(Key::Right, 0);
    CHECK(selected_is("src/deep"));
    press_key(Key::Right, 0);
    press_key(Key::Right, 0);
    CHECK(selected_is("src/deep/inner.txt") && panel_row_count() == 8);
    press_key(Key::Right, 0);
    CHECK(selected_is("src/deep/inner.txt"));
    press_key(Key::Left, 0);
    CHECK(selected_is("src/deep") && row_is_expanded("src/deep"));
    press_key(Key::Left, 0);
    CHECK(selected_is("src/deep") && !row_is_expanded("src/deep") && panel_row_count() == 7);
    press_key(Key::Left, 0);
    CHECK(selected_is("src") && row_is_expanded("src"));
    press_key(Key::Down, 0);
    press_key(Key::Down, 0);
    CHECK(selected_is("src/one.txt"));
    press_key(Key::Left, 0);
    CHECK(selected_is("src") && row_is_expanded("src") && panel_row_count() == 7);
    // Return on a file gives the focus to the editor area, and a key after it is the document's.
    press_key(Key::Down, 0);
    press_key(Key::Down, 0);
    press_key(Key::Return, 0);
    app_run_until_idle(&app);
    CHECK(active_file_is("one.txt") && app.focus == Focus::EditorArea);
    press_key(Key::Down, 0);
    CHECK(selected_is("src/one.txt") && document_state().caret_offset == 4);
    app_end();
}

// A project without a file: the tree has no row, and no key and no press finds one.
static void test_panel_without_rows() {
    project_directory = test_path(&files, "nothing");
    CHECK(mkdir(test_c_string(project_directory), 0755) == 0);
    app_begin(1200, 700, 1.0f, &project_directory, 1);
    app_run_until_idle(&app);
    for (uint32_t kind = 0; kind < 2; kind += 1) {
        press_key(kind == 0 ? Key::E : Key::K, MODIFIER_SHIFT | MODIFIER_COMMAND);
        CHECK(app.focus == Focus::SidePanel && panel_row_count() == 0 && shown_tree()->selected_row == INVALID_INDEX);
        static const Key KEYS[] = {Key::Up,   Key::Down, Key::Left,     Key::Right, Key::PageUp,
                                   Key::Home, Key::End,  Key::PageDown, Key::Return};
        for (uint32_t index = 0; index < sizeof(KEYS) / sizeof(KEYS[0]); index += 1) {
            press_key(KEYS[index], 0);
            CHECK(app.focus == Focus::SidePanel && shown_tree()->selected_row == INVALID_INDEX);
            CHECK(shown_tree()->scroll_y == 0.0 && app.projects[app.active_project_index].tab_count == 0);
        }
        run_idle();
        Rectangle list = list_rectangle();
        CHECK(has_text(list.x + floorf(app.ui.metrics.cell_width / 2.0f), list.y + app.ui.metrics.padding_y,
                       string_from_c_string(kind == 0 ? "no files" : "no repository"), FontStyle::Regular,
                       theme_color(ThemeColor::TextDim)));
        press_key(Key::Escape, 0);
        CHECK(app.focus == Focus::EditorArea);
        // A press and a scroll in the list without rows.
        float x = list.x + list.width / 2.0f;
        float y = list.y + list.height / 2.0f;
        send_pointer(PlatformEventKind::PointerMove, x, y);
        send_pointer(PlatformEventKind::PointerPress, x, y);
        send_pointer(PlatformEventKind::PointerRelease, x, y);
        PlatformEvent scroll = {};
        scroll.kind = PlatformEventKind::Scroll;
        scroll.x = x;
        scroll.y = y;
        scroll.delta_y = -300.0f;
        send_event(&scroll);
        CHECK(shown_tree()->selected_row == INVALID_INDEX && shown_tree()->scroll_y == 0.0);
        CHECK(app.projects[app.active_project_index].tab_count == 0);
    }
    app_end();
}

static void press_at(float x, float y, PointerButton button, uint8_t press_count, uint8_t modifiers) {
    send_pointer(PlatformEventKind::PointerMove, x, y);
    PlatformEvent event = {};
    event.kind = PlatformEventKind::PointerPress;
    event.x = x;
    event.y = y;
    event.button = button;
    event.press_count = press_count;
    event.modifiers = modifiers;
    send_event(&event);
    event.kind = PlatformEventKind::PointerRelease;
    send_event(&event);
}

// Every part of a row is the row: its indentation, its marker, its name and the room behind
// it. A second press in quick succession is a press like the first; the other buttons are none.
static void test_presses_on_the_parts_of_a_row() {
    make_keys_project("parts");
    app_begin(1200, 700, 1.0f, &project_directory, 1);
    app_run_until_idle(&app);
    press_row(row_of("src"));
    CHECK(row_is_expanded("src") && panel_row_count() == 7 && app.focus == Focus::SidePanel);
    run_idle();
    ListView view = list_view(panel_row_count());
    float cell_width = app.ui.metrics.cell_width;
    float left = view.rows.x + floorf(cell_width / 2.0f);
    uint32_t deep_row = row_of("src/deep");
    float deep_y = row_y(&view, deep_row) + view.row_height / 2.0f;
    // Indentation, marker, name, and the last pixel of the row.
    float xs[4] = {view.rows.x + 1.0f, left + 2.5f * cell_width, left + 5.5f * cell_width,
                   view.rows.x + view.rows.width - 1.0f};
    for (uint32_t part = 0; part < 4; part += 1) {
        bool was_expanded = row_is_expanded("src/deep");
        press_at(xs[part], deep_y, PointerButton::Left, 1, 0);
        CHECK(row_is_expanded("src/deep") == !was_expanded && selected_is("src/deep") && app.focus == Focus::SidePanel);
    }
    CHECK(!row_is_expanded("src/deep"));
    // The first and the last pixel row of the row belong to it, and to no other.
    float edge_ys[2] = {row_y(&view, deep_row), row_y(&view, deep_row) + view.row_height - 1.0f};
    for (uint32_t edge = 0; edge < 2; edge += 1) {
        bool was_expanded = row_is_expanded("src/deep");
        press_at(xs[2], edge_ys[edge], PointerButton::Left, 1, 0);
        CHECK(row_is_expanded("src/deep") == !was_expanded && selected_is("src/deep"));
    }
    // A press of the second and third count toggles like the first, and modifiers change nothing.
    press_at(xs[2], deep_y, PointerButton::Left, 2, 0);
    CHECK(row_is_expanded("src/deep"));
    press_at(xs[2], deep_y, PointerButton::Left, 3, MODIFIER_SHIFT);
    CHECK(!row_is_expanded("src/deep"));
    press_at(xs[2], deep_y, PointerButton::Left, 1, MODIFIER_COMMAND);
    CHECK(row_is_expanded("src/deep"));
    press_at(xs[2], deep_y, PointerButton::Left, 1, 0);
    CHECK(!row_is_expanded("src/deep"));
    // The other buttons neither toggle nor select nor take the focus.
    press_key(Key::Escape, 0);
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    press_key(Key::Home, 0);
    press_key(Key::Escape, 0);
    CHECK(app.focus == Focus::EditorArea && selected_is("empty"));
    static const PointerButton OTHER_BUTTONS[] = {PointerButton::Right, PointerButton::Middle};
    for (uint32_t button = 0; button < 2; button += 1) {
        press_at(xs[2], deep_y, OTHER_BUTTONS[button], 1, 0);
        float file_y = row_y(&view, row_of("main.txt")) + view.row_height / 2.0f;
        press_at(xs[2], file_y, OTHER_BUTTONS[button], 1, 0);
        CHECK(!row_is_expanded("src/deep") && selected_is("empty") && app.focus == Focus::EditorArea);
        CHECK(app.projects[app.active_project_index].tab_count == 0);
    }

    // A file row: each part opens the file; the tab is one however often.
    uint32_t file_row = row_of("src/one.txt");
    float file_y = row_y(&view, file_row) + view.row_height / 2.0f;
    for (uint32_t part = 0; part < 4; part += 1) {
        press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
        press_at(xs[part], file_y, PointerButton::Left, 1, 0);
        app_run_until_idle(&app);
        CHECK(active_file_is("one.txt") && app.focus == Focus::SidePanel && selected_is("src/one.txt"));
        CHECK(app.projects[app.active_project_index].tab_count == 1);
    }
    // Below the last row the list is empty: a press there takes the focus and opens nothing.
    float below_y = row_y(&view, panel_row_count()) + view.row_height * 1.5f;
    CHECK(below_y < view.list.y + view.list.height);
    press_at(xs[2], below_y, PointerButton::Left, 1, 0);
    CHECK(app.focus == Focus::SidePanel && selected_is("src/one.txt") && panel_row_count() == 7);
    CHECK(app.projects[app.active_project_index].tab_count == 1);
    app_end();
}

// The rows change in the frame a press arrives in. The press was aimed at what the frame before
// showed there: it reaches that row where it stands now, and no row when that row is gone, never
// the row that stands under the pointer by now.
static void test_press_while_rows_are_replaced() {
    begin_made_project("replaced", 1200, 700, 1.0f);
    make_file("b.txt", "b\n");
    make_file("c.txt", "c\n");
    make_file("d.txt", "d\n");
    static const char *const FIRST_NAMES[] = {"b.txt", "c.txt", "d.txt"};
    static const char *const SECOND_NAMES[] = {"a.txt", "b.txt", "c.txt", "d.txt"};
    static const char *const THIRD_NAMES[] = {"a.txt", "b.txt", "d.txt"};
    MadeIndex made;
    made_index_begin(&made, 8, 256);
    for (uint32_t index = 0; index < 3; index += 1) {
        made_index_add(&made, 0, string_from_c_string(FIRST_NAMES[index]), ProjectFileKind::File);
    }
    made_index_install(&made);
    run_until_rows_are_current(nullptr);
    run_idle();
    CHECK(panel_row_count() == 3 && row_of("c.txt") == 1);
    ListView view = list_view(3);
    float x = view.rows.x + view.rows.width / 2.0f;
    float y = row_y(&view, 1) + view.row_height / 2.0f;
    send_pointer(PlatformEventKind::PointerMove, x, y);
    app_run_until_idle(&app);

    // A file appears above: "b.txt" stands under the pointer when the press is drawn.
    made_index_begin(&made, 8, 256);
    for (uint32_t index = 0; index < 4; index += 1) {
        made_index_add(&made, 0, string_from_c_string(SECOND_NAMES[index]), ProjectFileKind::File);
    }
    made_index_install(&made);
    PlatformEvent press = {};
    press.kind = PlatformEventKind::PointerPress;
    press.x = x;
    press.y = y;
    press.button = PointerButton::Left;
    press.press_count = 1;
    PlatformEvent release = press;
    release.kind = PlatformEventKind::PointerRelease;
    app_run_frame(&app, &press, 1);
    app_run_frame(&app, &release, 1);
    app_run_until_idle(&app);
    CHECK(panel_row_count() == 4 && row_of("b.txt") == 1 && row_of("c.txt") == 2);
    CHECK(active_file_is("c.txt") && app.projects[app.active_project_index].tab_count == 1);

    // The row under the pointer, "b.txt" by now, goes in the frame of the press: nothing is opened.
    send_pointer(PlatformEventKind::PointerMove, x, y + view.row_height);
    app_run_until_idle(&app);
    made_index_begin(&made, 8, 256);
    for (uint32_t index = 0; index < 3; index += 1) {
        made_index_add(&made, 0, string_from_c_string(THIRD_NAMES[index]), ProjectFileKind::File);
    }
    made_index_install(&made);
    press.y = y + view.row_height;
    release.y = press.y;
    app_run_frame(&app, &press, 1);
    app_run_frame(&app, &release, 1);
    app_run_until_idle(&app);
    CHECK(panel_row_count() == 3 && row_of("d.txt") == 2 && row_of("c.txt") == INVALID_INDEX);
    CHECK(active_file_is("c.txt") && app.projects[app.active_project_index].tab_count == 1);
    // The next press, on what is drawn there now, is that row's.
    press_at(x, y + view.row_height, PointerButton::Left, 1, 0);
    app_run_until_idle(&app);
    CHECK(active_file_is("d.txt") && app.projects[app.active_project_index].tab_count == 2);
    app_end();
}

int main() {
    app_tests_begin();
    test_git_environment_set(files.user_directory);
    platform_test_silence_watches(true);
    test_no_key_reaches_the_document();
    test_keys_at_the_ends();
    test_panel_without_rows();
    test_presses_on_the_parts_of_a_row();
    test_press_while_rows_are_replaced();
    test_files_end(&files);
    return test_finish("app_side_panel_keys");
}
