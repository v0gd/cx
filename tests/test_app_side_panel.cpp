#include "test_app_side_panel_fixture.h"
#include "test_git_fixture.h"

// A small project: directories, files, a name that does not fit into the panel.
static void make_project(const char *name) {
    project_directory = test_path(&files, name);
    CHECK(mkdir(test_c_string(project_directory), 0755) == 0);
    make_directory("src");
    make_directory("src/app");
    make_directory("src/base");
    make_directory("tests");
    make_directory("empty");
    make_file("CMakeLists.txt", "project(x)\n");
    make_file("README.md", "# x\n");
    make_file("src/main.cpp", "int main() {}\n");
    make_file("src/app/app.cpp", "// app\n");
    make_file("src/app/app.h", "// app\n");
    make_file("src/app/a_file_with_a_very_long_name_that_does_not_fit_into_the_panel.cpp", "// long\n");
    make_file("src/base/base.h", "// base\n");
    make_file("tests/test_app.cpp", "// test\n");
}

static void begin_project(const char *name, uint32_t width, uint32_t height, float scale_factor) {
    make_project(name);
    app_begin(width, height, scale_factor, &project_directory, 1);
    CHECK(app.active_project_index != INVALID_INDEX);
    model_reset();
}

// The row whose path is `path`, or INVALID_INDEX when no row shows it.
static uint32_t row_of(const char *path) {
    uint32_t row_count = 0;
    side_panel_rows(&app, app.active_project_index, SidePanelTreeKind::Files, &row_count);
    uint8_t bytes[PROJECT_FILE_PATH_SIZE_LIMIT];
    for (uint32_t row_index = 0; row_index < row_count; row_index += 1) {
        uint64_t size = 0;
        CHECK(side_panel_row_path(&app, app.active_project_index, SidePanelTreeKind::Files, row_index, bytes, sizeof(bytes),
                                  &size));
        if (string_equals({bytes, size}, string_from_c_string(path))) return row_index;
    }
    return INVALID_INDEX;
}

static bool selected_is(const char *path) {
    return files_tree()->selected_row != INVALID_INDEX && files_tree()->selected_row == row_of(path);
}

static void test_tree_and_presses() {
    begin_project("presses", 1400, 900, 2.0f);
    CHECK(panel_equals_model());
    CHECK(model.row_count == 5 && row_of("empty") == 0 && row_of("README.md") == 4);
    CHECK(panel()->shown_tree == SidePanelTreeKind::Files && app.focus == Focus::EditorArea);

    press_row(row_of("src"));
    model_expand(string_literal("src"));
    CHECK(panel_equals_model() && model.row_count == 8);
    CHECK(app.focus == Focus::SidePanel && selected_is("src"));
    press_row(row_of("src/app"));
    model_expand(string_literal("src/app"));
    CHECK(panel_equals_model() && model.row_count == 11 && selected_is("src/app"));
    // Collapsing the outer directory keeps what is expanded inside it.
    press_row(row_of("src"));
    model_collapse(string_literal("src"));
    CHECK(panel_equals_model() && model.row_count == 5);
    press_row(row_of("src"));
    model_expand(string_literal("src"));
    CHECK(panel_equals_model() && model.row_count == 11);
    press_row(row_of("empty"));
    model_expand(string_literal("empty"));
    CHECK(panel_equals_model() && model.row_count == 11);

    // A press on a file shows it and marks its row; the panel keeps the focus. The next file
    // that a press shows takes the same tab, the preview tab (test_app_tab_preview.cpp).
    press_row(row_of("src/app/app.h"));
    CHECK(active_file_is("app.h") && app.focus == Focus::SidePanel && selected_is("src/app/app.h"));
    CHECK(panel_equals_model());
    CHECK(panel()->active_item == files_tree()->rows[files_tree()->shown_list].items[row_of("src/app/app.h")].item_index);
    uint32_t tab_count = app.projects[app.active_project_index].tab_count;
    press_row(row_of("src/main.cpp"));
    CHECK(active_file_is("main.cpp") && app.projects[app.active_project_index].tab_count == tab_count);
    press_row(row_of("src/app/app.h"));
    CHECK(active_file_is("app.h") && app.projects[app.active_project_index].tab_count == tab_count);
    CHECK(panel_equals_model());
    app_end();
}

static void test_keys() {
    begin_project("keys", 1400, 900, 2.0f);
    // ShowFiles gives the panel the focus and selects the first row.
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    CHECK(app.focus == Focus::SidePanel && selected_is("empty") && panel_equals_model());
    press_key(Key::Down, 0);
    CHECK(selected_is("src"));
    press_key(Key::Up, 0);
    press_key(Key::Up, 0);
    CHECK(selected_is("empty"));
    press_key(Key::End, 0);
    CHECK(selected_is("README.md"));
    press_key(Key::Down, 0);
    CHECK(selected_is("README.md"));
    press_key(Key::Home, 0);
    CHECK(selected_is("empty"));
    press_key(Key::Down, 0);

    // Right expands, then goes to the first row inside; Left goes to the directory, then collapses.
    press_key(Key::Right, 0);
    model_expand(string_literal("src"));
    CHECK(panel_equals_model() && selected_is("src") && model.row_count == 8);
    press_key(Key::Right, 0);
    CHECK(selected_is("src/app"));
    press_key(Key::Return, 0);
    model_expand(string_literal("src/app"));
    CHECK(panel_equals_model() && selected_is("src/app") && model.row_count == 11);
    press_key(Key::Down, 0);
    press_key(Key::Down, 0);
    CHECK(selected_is("src/app/app.cpp"));
    press_key(Key::Right, 0);
    CHECK(selected_is("src/app/app.cpp"));
    press_key(Key::Left, 0);
    CHECK(selected_is("src/app"));
    press_key(Key::Left, 0);
    model_collapse(string_literal("src/app"));
    CHECK(panel_equals_model() && selected_is("src/app") && model.row_count == 8);
    press_key(Key::Left, 0);
    CHECK(selected_is("src"));
    press_key(Key::Left, 0);
    model_collapse(string_literal("src"));
    CHECK(panel_equals_model() && selected_is("src") && model.row_count == 5);
    press_key(Key::Left, 0);
    CHECK(selected_is("src"));
    // On an empty directory Right expands and then has nowhere to go.
    press_key(Key::Up, 0);
    press_key(Key::Right, 0);
    press_key(Key::Right, 0);
    model_expand(string_literal("empty"));
    CHECK(panel_equals_model() && selected_is("empty"));

    // Return opens a file and gives the focus to the editor area; the keys are the editor's again.
    press_key(Key::End, 0);
    press_key(Key::Return, 0);
    CHECK(active_file_is("README.md") && app.focus == Focus::EditorArea && selected_is("README.md"));
    press_key(Key::Up, 0);
    CHECK(selected_is("README.md"));

    // Keys with a modifier and keys the panel has no use for stay commands; text is dropped.
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    CHECK(app.focus == Focus::SidePanel);
    PlatformEvent text = {};
    text.kind = PlatformEventKind::TextInput;
    text.text = string_literal("x");
    app_run_frame(&app, &text, 1);
    uint32_t document_index = active_document();
    CHECK(!app_document_is_unsaved(&app, document_index));
    press_key(Key::K, MODIFIER_SHIFT | MODIFIER_COMMAND);
    CHECK(app.focus == Focus::SidePanel && panel()->shown_tree == SidePanelTreeKind::Changes);
    press_key(Key::Down, 0);
    press_key(Key::Return, 0);
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    CHECK(panel()->shown_tree == SidePanelTreeKind::Files && selected_is("README.md"));
    press_key(Key::Escape, 0);
    CHECK(app.focus == Focus::EditorArea);

    // The commands show a hidden panel; hiding it takes the focus from it.
    press_key(Key::B, MODIFIER_COMMAND);
    CHECK(!app.is_side_panel_visible);
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    CHECK(app.is_side_panel_visible && app.focus == Focus::SidePanel);
    press_key(Key::B, MODIFIER_COMMAND);
    CHECK(!app.is_side_panel_visible && app.focus == Focus::EditorArea);
    press_key(Key::B, MODIFIER_COMMAND);
    CHECK(panel_equals_model());
    app_end();

    // Without a project the commands say what is missing.
    app_begin(800, 480, 2.0f, nullptr, 0);
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    CHECK(app.focus == Focus::EditorArea && message_starts_with("the side panel needs a project"));
    app_end();
}

// More rows than fit: page keys, the scrollbar, scrolling, and the selected row kept in view.
static void test_scrolling() {
    make_project("scrolling");
    make_directory("many");
    for (uint32_t index = 0; index < 200; index += 1) {
        char name[64];
        snprintf(name, sizeof(name), "many/file_%03u.txt", index);
        make_file(name, "x\n");
    }
    app_begin(1400, 700, 2.0f, &project_directory, 1);
    model_reset();
    press_row(row_of("many"));
    model_expand(string_literal("many"));
    CHECK(panel_equals_model() && model.row_count == 206);
    ListView view = list_view(model.row_count);
    uint32_t page_row_count = (uint32_t)(view.list.height / view.row_height);
    CHECK(panel()->page_row_count == page_row_count && page_row_count > 4);
    // The scrollbar: a track right of the rows with a thumb.
    Rectangle track = {view.rows.x + view.rows.width, view.list.y, view.list.width - view.rows.width, view.list.height};
    CHECK(has_rectangle(track, theme_color(ThemeColor::ScrollbarTrack)));

    CHECK(selected_is("many") && files_tree()->scroll_y == 0.0);
    press_key(Key::PageDown, 0);
    CHECK(files_tree()->selected_row == 1 + page_row_count - 1);
    view = list_view(model.row_count);
    CHECK(row_is_in_view(&view, files_tree()->selected_row) && panel_equals_model());
    press_key(Key::PageDown, 0);
    view = list_view(model.row_count);
    CHECK(files_tree()->selected_row == 1 + 2 * (page_row_count - 1) && row_is_in_view(&view, files_tree()->selected_row));
    CHECK(files_tree()->scroll_y > 0.0 && panel_equals_model());
    press_key(Key::End, 0);
    view = list_view(model.row_count);
    CHECK(files_tree()->selected_row == 205 && row_is_in_view(&view, 205) && panel_equals_model());
    double scroll_limit = 206.0 * view.row_height - view.list.height;
    CHECK(files_tree()->scroll_y == scroll_limit);
    press_key(Key::PageUp, 0);
    view = list_view(model.row_count);
    CHECK(files_tree()->selected_row == 205 - (page_row_count - 1) && row_is_in_view(&view, files_tree()->selected_row));
    press_key(Key::Home, 0);
    CHECK(files_tree()->selected_row == 0 && files_tree()->scroll_y == 0.0 && panel_equals_model());

    // Every row of the list is drawn as the model has it: a page at a time to the end.
    float page_height = view.list.height - 7.0f;
    for (double scroll_y = 0.0; scroll_y < scroll_limit; scroll_y += (double)page_height) {
        scroll_list(-page_height);
        CHECK(panel_equals_model());
    }
    CHECK(files_tree()->scroll_y == scroll_limit);
    scroll_list(1.0e9f);
    CHECK(files_tree()->scroll_y == 0.0 && files_tree()->selected_row == 0);

    // Scroll events move by pixels and never past the ends; the selected row may leave the view.
    scroll_list(-37.0f);
    CHECK(files_tree()->scroll_y == 37.0 && panel_equals_model());
    scroll_list(10.0f);
    CHECK(files_tree()->scroll_y == 27.0 && panel_equals_model());
    scroll_list(1000.0f);
    CHECK(files_tree()->scroll_y == 0.0);
    scroll_list(-1.0e9f);
    CHECK(files_tree()->scroll_y == scroll_limit && panel_equals_model());
    CHECK(files_tree()->selected_row == 0);
    // A key brings the selected row back.
    press_key(Key::Down, 0);
    view = list_view(model.row_count);
    CHECK(files_tree()->selected_row == 1 && row_is_in_view(&view, 1));

    // Dragging the thumb of the scrollbar to the end of the track scrolls to the end. The pointer
    // is below the panel by then: the panel, which has the focus from a press, keeps it while the
    // button is held and gives it back with the release.
    float track_x = track.x + track.width / 2.0f;
    float below_y = track.y + track.height + 50.0f;
    send_pointer(PlatformEventKind::PointerMove, track_x, track.y + 2.0f);
    send_pointer(PlatformEventKind::PointerPress, track_x, track.y + 2.0f);
    send_pointer(PlatformEventKind::PointerMove, track_x, below_y);
    app_run_until_idle(&app);
    CHECK(app.focus == Focus::SidePanel && !rectangle_contains(app.layout.side_panel, track_x, below_y));
    send_pointer(PlatformEventKind::PointerRelease, track_x, below_y);
    app_run_until_idle(&app);
    CHECK(files_tree()->scroll_y == scroll_limit && panel_equals_model() && app.focus == Focus::EditorArea);

    // Collapsing takes the rows away, and the list is back at its start.
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    press_key(Key::Left, 0);
    press_key(Key::Left, 0);
    model_collapse(string_literal("many"));
    CHECK(panel_equals_model() && model.row_count == 6 && files_tree()->scroll_y == 0.0);
    app_end();
}

// When another tab becomes active the tree expands to its file and brings the row into view.
static void test_active_file() {
    make_project("active");
    make_directory("deep");
    make_directory("deep/er");
    for (uint32_t index = 0; index < 100; index += 1) {
        char name[64];
        snprintf(name, sizeof(name), "deep/er/file_%03u.txt", index);
        make_file(name, "x\n");
    }
    app_begin(1400, 700, 2.0f, &project_directory, 1);
    model_reset();
    CHECK(panel_equals_model() && panel()->active_item == INVALID_INDEX);
    CHECK(app_open_path(&app, join(project_directory, "deep/er/file_077.txt")));
    model_expand(string_literal("deep"));
    model_expand(string_literal("deep/er"));
    CHECK(panel_equals_model() && model.row_count == 107);
    uint32_t row = row_of("deep/er/file_077.txt");
    ListView view = list_view(model.row_count);
    CHECK(row == 79 && selected_is("deep/er/file_077.txt") && row_is_in_view(&view, row));
    CHECK(panel()->active_item == files_tree()->rows[files_tree()->shown_list].items[row].item_index);
    CHECK(app.focus == Focus::EditorArea);

    // A file whose row is in view does not move the list.
    double scroll_y = files_tree()->scroll_y;
    CHECK(app_open_path(&app, join(project_directory, "deep/er/file_078.txt")));
    CHECK(panel_equals_model() && files_tree()->scroll_y == scroll_y && selected_is("deep/er/file_078.txt"));
    // The user collapses a directory above the file: the next active tab expands it again.
    scroll_list(1.0e6f);
    press_row(row_of("deep"));
    model_collapse(string_literal("deep"));
    CHECK(panel_equals_model() && model.row_count == 6);
    press_key(Key::Tab, MODIFIER_CONTROL);
    CHECK(active_file_is("file_077.txt"));
    model_expand(string_literal("deep"));
    view = list_view(107);
    CHECK(panel_equals_model() && selected_is("deep/er/file_077.txt") &&
          row_is_in_view(&view, row_of("deep/er/file_077.txt")));

    // A file outside the project, a document without a file: no row is marked.
    String outside = test_path(&files, "outside.txt");
    CHECK(test_file_write(outside, string_literal("x\n")));
    CHECK(tab_open(&app, app.active_project_index, outside) != INVALID_INDEX);
    app_run_until_idle(&app);
    CHECK(panel_equals_model() && panel()->active_item == INVALID_INDEX);
    press_key(Key::N, MODIFIER_COMMAND);
    CHECK(panel_equals_model() && panel()->active_item == INVALID_INDEX);
    app_end();
}

static String written_session(Arena *arena) {
    StringBuilder text = string_builder_create(SESSION_PART_TEXT_SIZE_LIMIT, arena);
    side_panel_append_session_text(&app, app.active_project_index, &text);
    CHECK(!text.is_truncated);
    return string_builder_string(&text);
}

static void read_session(String text) {
    side_panel_restore_session_text(&app, app.active_project_index, text);
}

// What the session keeps is text that gives the same panel back, whatever bytes the names hold.
// Quick open over the panel: its keys are not the panel's, a press on a row behind it is not a
// press on the row, and the file it opens is shown in the tree like any other active file.
static void test_quick_open() {
    make_project("quick");
    make_directory("deep");
    make_directory("deep/er");
    for (uint32_t index = 0; index < 100; index += 1) {
        char name[64];
        snprintf(name, sizeof(name), "deep/er/file_%03u.txt", index);
        make_file(name, "x\n");
    }
    // Wide enough for the popup to stand beside the panel.
    app_begin(3600, 1400, 2.0f, &project_directory, 1);
    model_reset();
    CHECK(panel_equals_model() && model.row_count == 6);
    press_row(row_of("src"));
    model_expand(string_literal("src"));
    CHECK(app.focus == Focus::SidePanel && selected_is("src") && panel_equals_model());
    uint32_t row_count = model.row_count;

    press_key(Key::P, MODIFIER_COMMAND);
    CHECK(app.quick_open.is_open && app.focus == Focus::QuickOpen);
    press_key(Key::Down, 0);
    press_key(Key::Right, 0);
    press_key(Key::End, 0);
    CHECK(selected_is("src") && panel_equals_model() && model.row_count == row_count);
    // The press closes the popup and is nothing else: the focus is back where it was.
    press_row(row_of("deep"));
    CHECK(!app.quick_open.is_open && app.focus == Focus::SidePanel);
    CHECK(selected_is("src") && panel_equals_model() && model.row_count == row_count);

    press_key(Key::P, MODIFIER_COMMAND);
    PlatformEvent text = {};
    text.kind = PlatformEventKind::TextInput;
    text.text = string_literal("file_077");
    app_run_frame(&app, &text, 1);
    app_run_until_idle(&app);
    CHECK(app.quick_open.is_open && selected_is("src"));
    press_key(Key::Return, 0);
    CHECK(!app.quick_open.is_open && app.focus == Focus::EditorArea && active_file_is("file_077.txt"));
    model_expand(string_literal("deep"));
    model_expand(string_literal("deep/er"));
    CHECK(panel_equals_model() && selected_is("deep/er/file_077.txt"));
    ListView view = list_view(model.row_count);
    CHECK(row_is_in_view(&view, row_of("deep/er/file_077.txt")));
    app_end();
}

static void test_session() {
    make_project("session");
    make_directory("many");
    make_directory("odd \n name%");
    make_directory("odd \n name%/caf\xC3\xA9 x");
    make_file("odd \n name%/caf\xC3\xA9 x/inside.txt", "x\n");
    for (uint32_t index = 0; index < 100; index += 1) {
        char name[64];
        snprintf(name, sizeof(name), "many/file_%03u.txt", index);
        make_file(name, "x\n");
    }
    app_begin(1400, 700, 2.0f, &project_directory, 1);
    model_reset();
    String fresh = written_session(&files.arena);
    CHECK(fresh.size == 0);

    press_row(row_of("odd \n name%"));
    press_row(row_of("odd \n name%/caf\xC3\xA9 x"));
    press_row(row_of("many"));
    model_expand(string_literal("many"));
    model_expand(string_literal("odd \n name%"));
    model_expand(string_literal("odd \n name%/caf\xC3\xA9 x"));
    scroll_list(-10.0f * app.ui.metrics.row_height - 5.0f);
    CHECK(panel_equals_model());
    press_item(ui_id(string_literal("side panel changes"), 0), PointerButton::Left);
    CHECK(panel()->shown_tree == SidePanelTreeKind::Changes);
    String saved = written_session(&files.arena);
    const char *const saved_text = "tree = changes\n"
                                   "files.selected = many\n"
                                   "files.top = many/file_008.txt\n"
                                   "files.expanded = odd%20%0A%20name%25\n"
                                   "files.expanded = odd%20%0A%20name%25/caf%C3%A9%20x\n"
                                   "files.expanded = many\n";
    CHECK(string_equals(saved, string_from_c_string(saved_text)));
    uint32_t selected_row = files_tree()->selected_row;
    app_end();

    // The next start, without arguments: the session opens the project again and gives the panel
    // its text before the first index is there.
    app_begin_again(1400, 700, 2.0f, nullptr, 0);
    CHECK(app.project_count == 1 && string_equals(project_path(&app, app.active_project_index), project_directory));
    CHECK(panel()->shown_tree == SidePanelTreeKind::Changes);
    press_item(ui_id(string_literal("side panel files"), 0), PointerButton::Left);
    CHECK(panel_equals_model() && files_tree()->selected_row == selected_row);
    CHECK(files_tree()->scroll_y == 10.0 * app.ui.metrics.row_height);
    saved = string_from_c_string(saved_text);
    String again = written_session(&files.arena);
    CHECK(string_starts_with(again, string_literal("files.selected = many\nfiles.top = many/file_008.txt\n")));
    CHECK(again.size == saved.size - string_literal("tree = changes\n").size);

    // A restored panel shows what the session had, not the active tab's file: a file opened in
    // the run before stays where the user left the list, and the next one opened is shown.
    app_end();
    app_begin(1400, 700, 2.0f, &project_directory, 1);
    model_reset();
    press_row(row_of("many"));
    model_expand(string_literal("many"));
    // More tabs than the session opens in its first frame, the active one the last: the panel
    // sees the active tab change while the session is being restored.
    for (uint32_t file = 0; file < 9; file += 1) {
        char name[64];
        snprintf(name, sizeof(name), "many/file_%03u.txt", file);
        press_row(row_of(name));
        tab_keep(&app, app_active_tab(&app));
    }
    CHECK(app.projects[app.active_project_index].tab_count == 9 && SESSION_RESTORE_TABS_PER_FRAME < 9);
    scroll_list(-40.0f * app.ui.metrics.row_height);
    press_row(row_of("many/file_045.txt"));
    CHECK(active_file_is("file_045.txt"));
    scroll_list(40.0f * app.ui.metrics.row_height);
    CHECK(panel_equals_model() && files_tree()->scroll_y == 0.0);
    app_end();
    app_begin_again(1400, 700, 2.0f, nullptr, 0);
    CHECK(active_file_is("file_045.txt") && panel_equals_model());
    CHECK(files_tree()->scroll_y == 0.0 && selected_is("many/file_045.txt"));
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    CHECK(panel_equals_model() && files_tree()->scroll_y > 30.0 * app.ui.metrics.row_height);

    // Restored into a panel that shows rows already: the same result.
    press_key(Key::Home, 0);
    press_key(Key::Down, 0);
    press_key(Key::Left, 0);
    press_key(Key::Down, 0);
    model_collapse(string_literal("many"));
    CHECK(panel_equals_model() && files_tree()->scroll_y == 0.0 && files_tree()->selected_row == selected_row + 1);
    read_session(saved);
    // What was restored is the text until something changes: the session sees no difference.
    CHECK(string_equals(written_session(&files.arena), saved));
    CHECK(panel()->shown_tree == SidePanelTreeKind::Changes);
    press_item(ui_id(string_literal("side panel files"), 0), PointerButton::Left);
    model_expand(string_literal("many"));
    model_expand(string_literal("odd \n name%"));
    model_expand(string_literal("odd \n name%/caf\xC3\xA9 x"));
    CHECK(panel_equals_model() && files_tree()->selected_row == selected_row);
    CHECK(files_tree()->scroll_y == 10.0 * app.ui.metrics.row_height);

    // Lines that are not the panel's, or that name nothing, are passed over.
    uint64_t change_count = files_tree()->toggled.change_count;
    StringBuilder odd = string_builder_create(8192, &files.arena);
    string_builder_append(&odd, string_literal("tree = both\n"
                                               "files.expanded = \n"
                                               "files.expanded = a%2\n"
                                               "files.expanded = a%zz\n"
                                               "files.expanded = a b\n"
                                               "files.color = red\n"
                                               "no equals sign\n"
                                               "files.expanded = "));
    for (uint32_t size = 0; size < PROJECT_FILE_PATH_SIZE_LIMIT + 1; size += 1) string_builder_append_byte(&odd, 'a');
    string_builder_append(&odd, string_literal("\nfiles.expanded = "));
    for (uint32_t size = 0; size < PROJECT_FILE_PATH_SIZE_LIMIT; size += 1) string_builder_append_byte(&odd, 'a');
    string_builder_append(&odd, string_literal("\n\xFF\xFE\n"));
    read_session(string_builder_string(&odd));
    CHECK(files_tree()->toggled.change_count == change_count + 1 && panel()->shown_tree == SidePanelTreeKind::Files);
    read_session({});
    // Paths that are in no index are harmless, and so is a selected or top row that is gone.
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    read_session(string_literal("files.selected = gone\nfiles.top = gone/too\n"));
    // The panel has the focus, so the first row is selected instead.
    CHECK(app.focus == Focus::SidePanel && panel_equals_model() && files_tree()->selected_row == 0);
    press_key(Key::Escape, 0);
    read_session(string_literal("files.selected = gone\n"));
    CHECK(app.focus == Focus::EditorArea && panel_equals_model() && files_tree()->selected_row == INVALID_INDEX);

    // Bytes that are no text come back as they were.
    read_session(string_literal("files.expanded = %FF%00/%e9\n"));
    CHECK(side_panel_path_set_contains(&files_tree()->toggled, string_literal("\xFF\0/\xE9")));
    CHECK(string_find(written_session(&files.arena), string_literal("files.expanded = %FF%00/%E9\n"), 0) != INVALID_OFFSET);

    // More expanded directories than the text has room for: the ones whose rows are shown come
    // first, whole lines only, and the text is one the session keeps.
    for (uint32_t number = 0; number < 2000; number += 1) {
        char name[64];
        int32_t size = snprintf(name, sizeof(name), "a/directory/that/is/gone/%04u", number);
        CHECK(side_panel_path_set_insert(&files_tree()->toggled, {(const uint8_t *)name, (uint64_t)size}));
    }
    String full = written_session(&files.arena);
    CHECK(full.size <= SESSION_PART_TEXT_SIZE_LIMIT && full.size > SESSION_PART_TEXT_SIZE_LIMIT - 64);
    CHECK(full.data[full.size - 1] == '\n');
    CHECK(string_starts_with(full, string_literal("files.top = many\n"
                                                  "files.expanded = odd%20%0A%20name%25\n"
                                                  "files.expanded = odd%20%0A%20name%25/caf%C3%A9%20x\n"
                                                  "files.expanded = many\n"
                                                  "files.expanded = ")));
    uint8_t small_bytes[20];
    StringBuilder small = {small_bytes, 0, sizeof(small_bytes), false};
    side_panel_append_session_text(&app, app.active_project_index, &small);
    CHECK(!small.is_truncated && string_equals(string_builder_string(&small), string_literal("files.top = many\n")));
    CHECK(panel_equals_model());
    uint32_t row_count = model.row_count;
    // And the session does keep it.
    app_end();
    app_begin_again(1400, 700, 2.0f, nullptr, 0);
    CHECK(panel_equals_model() && model.row_count == row_count && row_count > 100);
    CHECK(side_panel_path_set_contains(&files_tree()->toggled, string_literal("a/directory/that/is/gone/0000")));
    CHECK(!side_panel_path_set_contains(&files_tree()->toggled, string_literal("a/directory/that/is/gone/1999")));
    app_end();
}

// More tabs than the session opens before the first frame, the active one the last of them: the
// panel sees the active tab change while the session is still being restored, and stays where the
// session had it all the same.
static void test_session_with_many_tabs() {
    make_project("many-tabs");
    make_directory("many");
    constexpr uint32_t FILE_COUNT = 240;
    CHECK(FILE_COUNT > JOB_LIMIT - SESSION_JOB_RESERVE_COUNT);
    for (uint32_t index = 0; index < FILE_COUNT; index += 1) {
        char name[64];
        snprintf(name, sizeof(name), "many/file_%03u.txt", index);
        make_file(name, "x\n");
    }
    app_begin(1400, 700, 2.0f, &project_directory, 1);
    model_reset();
    String resolved = {};
    CHECK(file_path_resolve(project_directory, &files.arena, &resolved) == FileResult::Ok);
    for (uint32_t index = 0; index < FILE_COUNT; index += 1) {
        char name[64];
        snprintf(name, sizeof(name), "many/file_%03u.txt", index);
        CHECK(tab_open(&app, app.active_project_index, join(resolved, name)) != INVALID_INDEX);
        if (index % 32 == 31) app_run_until_idle(&app);
    }
    run_idle();
    model_expand(string_literal("many"));
    // The panel went to the active tab's file; the user goes back to the top of the list.
    CHECK(active_file_is("file_239.txt") && panel_equals_model() && files_tree()->scroll_y > 0.0);
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    press_key(Key::Home, 0);
    press_key(Key::Escape, 0);
    CHECK(files_tree()->scroll_y == 0.0 && files_tree()->selected_row == 0);
    app_end();
    app_begin_again(1400, 700, 2.0f, nullptr, 0);
    CHECK(app.projects[app.active_project_index].tab_count == FILE_COUNT && active_file_is("file_239.txt"));
    CHECK(panel_equals_model() && files_tree()->scroll_y == 0.0 && files_tree()->selected_row == 0);
    // The next tab the user chooses is followed as ever.
    CHECK(tab_open(&app, app.active_project_index, join(resolved, "many/file_120.txt")) != INVALID_INDEX);
    run_idle();
    CHECK(panel_equals_model() && files_tree()->scroll_y > 0.0 && selected_is("many/file_120.txt"));
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    press_key(Key::Home, 0);
    press_key(Key::Escape, 0);
    CHECK(files_tree()->scroll_y == 0.0 && files_tree()->selected_row == 0);
    app_end();
    // A file of the command line comes on top of the session: nobody restored that tab, and the
    // panel goes to it.
    String argument = join(resolved, "many/file_200.txt");
    app_begin_again(1400, 700, 2.0f, &argument, 1);
    CHECK(app.projects[app.active_project_index].tab_count == FILE_COUNT && active_file_is("file_200.txt"));
    CHECK(panel_equals_model() && files_tree()->scroll_y > 0.0 && selected_is("many/file_200.txt"));
    app_end();
    // And a start that restores few tabs at once, with and without such a file.
    app_begin_again(1400, 700, 2.0f, nullptr, 0);
    for (uint32_t index = 0; index + 3 < FILE_COUNT; index += 1) {
        CHECK(tab_close(&app, app.projects[app.active_project_index].tab_indices[0]));
    }
    CHECK(app.projects[app.active_project_index].tab_count == 3);
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    press_key(Key::Home, 0);
    press_key(Key::Escape, 0);
    String active_name = string_copy(path_file_name(app_document_path(&app, active_document())), &files.arena);
    app_end();
    app_begin_again(1400, 700, 2.0f, nullptr, 0);
    CHECK(string_equals(path_file_name(app_document_path(&app, active_document())), active_name));
    CHECK(panel_equals_model() && files_tree()->scroll_y == 0.0 && files_tree()->selected_row == 0);
    app_end();
    argument = join(resolved, "many/file_100.txt");
    app_begin_again(1400, 700, 2.0f, &argument, 1);
    CHECK(active_file_is("file_100.txt") && app.projects[app.active_project_index].tab_count == 4);
    CHECK(panel_equals_model() && files_tree()->scroll_y > 0.0 && selected_is("many/file_100.txt"));
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    press_key(Key::Home, 0);
    press_key(Key::Escape, 0);
    app_end();
    // The directory of the project on the command line names no file: the panel stays.
    app_begin_again(1400, 700, 2.0f, &resolved, 1);
    CHECK(active_file_is("file_100.txt") && app.projects[app.active_project_index].tab_count == 4);
    CHECK(panel_equals_model() && files_tree()->scroll_y == 0.0 && files_tree()->selected_row == 0);
    app_end();
    // The file of the command line is the one the session left active: the user asked for it, and
    // the panel goes to it although no other tab became the active one.
    app_begin_again(1400, 700, 2.0f, &argument, 1);
    CHECK(active_file_is("file_100.txt") && app.projects[app.active_project_index].tab_count == 4);
    CHECK(panel_equals_model() && files_tree()->scroll_y > 0.0 && selected_is("many/file_100.txt"));
    // A session that kept the panel and no tab of the project: the file of the command line is
    // the only tab, and the panel goes to it.
    while (app.projects[app.active_project_index].tab_count > 0) {
        CHECK(tab_close(&app, app.projects[app.active_project_index].tab_indices[0]));
    }
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    press_key(Key::Home, 0);
    press_key(Key::Escape, 0);
    CHECK(files_tree()->scroll_y == 0.0 && files_tree()->selected_row == 0);
    app_end();
    argument = join(resolved, "many/file_150.txt");
    app_begin_again(1400, 700, 2.0f, &argument, 1);
    CHECK(active_file_is("file_150.txt") && app.projects[app.active_project_index].tab_count == 1);
    CHECK(panel_equals_model() && files_tree()->scroll_y > 0.0 && selected_is("many/file_150.txt"));
    app_end();
}

static bool status_shows(const char *expected) {
    return string_equals(status_line_message(&app), string_from_c_string(expected));
}

// Ignored entries are dim; an ignored directory is listed when the user expands it.
static void test_ignored_directories() {
    make_project("ignored");
    make_directory("build");
    make_directory("build/objects");
    make_file("build/cx", "binary\n");
    make_file("build/objects/a.o", "object\n");
    make_file("notes.log", "log\n");
    make_file(".gitignore", "build/\nout/\n*.log\n");
    test_git_run(&files.arena, project_directory,
                 "git init -q . && for n in $(seq -w 0 63); do mkdir -p out/d$n && touch out/d$n/file; done && "
                 "git add -A && git commit -q -m one");
    app_begin(1400, 900, 2.0f, &project_directory, 1);
    model_reset();
    const ProjectFileIndex *index = files_index();
    CHECK(index->has_ignore_rules && panel_equals_model() && model.row_count == 9);
    uint32_t build_row = row_of("build");
    CHECK(build_row == 0 && model.rows[build_row].is_ignored && !model.rows[build_row].is_expanded);
    CHECK(model.rows[row_of("notes.log")].is_ignored && !model.rows[row_of("src")].is_ignored);
    CHECK(!index->entries[model.rows[build_row].item_index].is_listed);

    // The press requests the directory; until the next index is there the row below says "listing".
    ListView view = list_view(model.row_count);
    float x = view.rows.x + view.rows.width / 2.0f;
    float y = row_y(&view, build_row) + view.row_height / 2.0f;
    send_pointer(PlatformEventKind::PointerMove, x, y);
    send_pointer(PlatformEventKind::PointerPress, x, y);
    CHECK(project_files_is_directory_requested(&app, app.active_project_index, string_literal("build")));
    model_expand(string_literal("build"));
    // One frame without a finished job: the rows are derived from the index that is still in use.
    app_run_frame(&app, nullptr, 0);
    if (files_index()->generation == index->generation) {
        model_derive_rows(files_index());
        CHECK(rows_equal_model() && model.row_count == 10 && model.rows[1].kind == SidePanelRowKind::Listing);
    }
    send_pointer(PlatformEventKind::PointerRelease, x, y);
    CHECK(panel_equals_model() && model.row_count == 11);
    CHECK(row_of("build/objects") == 1 && row_of("build/cx") == 2 && model.rows[2].is_ignored);
    // A directory below it is requested on its own.
    press_row(row_of("build/objects"));
    model_expand(string_literal("build/objects"));
    CHECK(panel_equals_model() && model.row_count == 12 && row_of("build/objects/a.o") == 2);
    CHECK(project_files_is_directory_requested(&app, app.active_project_index, string_literal("build/objects")));

    // Collapsing gives the request back, and the next index does not list the directory.
    press_row(row_of("build"));
    model_collapse(string_literal("build"));
    CHECK(!project_files_is_directory_requested(&app, app.active_project_index, string_literal("build")));
    CHECK(panel_equals_model() && model.row_count == 9);
    CHECK(!files_index()->entries[model.rows[0].item_index].is_listed);
    // Expanded again: what was expanded inside is expanded again.
    press_row(row_of("build"));
    model_expand(string_literal("build"));
    CHECK(panel_equals_model() && model.row_count == 12);

    // More requests than project_files takes: the directory stays collapsed and the status line says why.
    press_row(row_of("build"));
    model_collapse(string_literal("build"));
    press_row(row_of("out"));
    model_expand(string_literal("out"));
    CHECK(panel_equals_model() && model.row_count == 9 + 64);
    for (uint32_t number = 0; number < PROJECT_FILE_REQUESTED_DIRECTORY_LIMIT - 1; number += 1) {
        char name[64];
        snprintf(name, sizeof(name), "out/d%02u", number);
        CHECK(project_files_add_requested_directory(&app, app.active_project_index, string_from_c_string(name)));
    }
    CHECK(panel_equals_model() && model.row_count == 9 + 64);
    scroll_list(-1.0e6f);
    press_row(row_of("out/d63"));
    CHECK(message_starts_with("cannot list out/d63: too many ignored directories are listed"));
    CHECK(panel_equals_model() && model.row_count == 9 + 64);
    CHECK(!side_panel_path_set_contains(&files_tree()->toggled, string_literal("out/d63")));
    // One that is requested already expands.
    press_row(row_of("out/d62"));
    model_expand(string_literal("out/d62"));
    CHECK(panel_equals_model() && model.row_count == 9 + 64 + 1 && row_of("out/d62/file") != INVALID_INDEX);
    app_end();

    // The next start has the expanded directories of the session and no requests: ignored
    // directories come back collapsed, and one press lists one again.
    app_begin_again(1400, 900, 2.0f, nullptr, 0);
    CHECK(side_panel_path_set_contains(&files_tree()->toggled, string_literal("out")));
    CHECK(side_panel_path_set_contains(&files_tree()->toggled, string_literal("out/d62")));
    CHECK(!project_files_is_directory_requested(&app, app.active_project_index, string_literal("out")));
    CHECK(panel_equals_model() && model.row_count == 9);
    press_row(row_of("out"));
    CHECK(project_files_is_directory_requested(&app, app.active_project_index, string_literal("out")));
    CHECK(panel_equals_model() && model.row_count == 9 + 64 && row_of("out/d62/file") == INVALID_INDEX);
    scroll_list(-1.0e6f);
    press_row(row_of("out/d62"));
    CHECK(panel_equals_model() && model.row_count == 9 + 64 + 1 && row_of("out/d62/file") != INVALID_INDEX);
    app_end();
}

// The tree follows the directory: new and removed entries, with the top row and the selected row
// staying where they are.
static void test_changes_on_disk() {
    make_project("disk");
    make_directory("many");
    for (uint32_t index = 0; index < 100; index += 1) {
        char name[64];
        snprintf(name, sizeof(name), "many/file_%03u.txt", index);
        make_file(name, "x\n");
    }
    app_begin(1400, 700, 2.0f, &project_directory, 1);
    model_reset();
    press_row(row_of("many"));
    model_expand(string_literal("many"));
    press_key(Key::End, 0);
    for (uint32_t step = 0; step < 30; step += 1) press_key(Key::Up, 0);
    scroll_list(7.0f);
    CHECK(panel_equals_model() && model.row_count == 106);
    double row_height = app.ui.metrics.row_height;
    double scroll_y = files_tree()->scroll_y;
    uint64_t generation = files_index()->generation;
    CHECK(selected_is("many/file_073.txt") && scroll_y > 40.0 * row_height);

    // Entries appear above what is in view: the same rows stay in view, by the same pixels.
    make_directory("aaa");
    make_file("many/file_000a.txt", "x\n");
    make_file("many/file_001a.txt", "x\n");
    rebuild_and_wait();
    CHECK(files_index()->generation != generation && panel_equals_model() && model.row_count == 109);
    CHECK(files_tree()->scroll_y == scroll_y + 3.0 * row_height && selected_is("many/file_073.txt"));
    // Entries above are removed.
    CHECK(unlink(test_c_string(join(project_directory, "many/file_000a.txt"))) == 0);
    CHECK(rmdir(test_c_string(join(project_directory, "aaa"))) == 0);
    rebuild_and_wait();
    CHECK(panel_equals_model() && model.row_count == 107);
    CHECK(files_tree()->scroll_y == scroll_y + row_height && selected_is("many/file_073.txt"));

    // The file at the top and the selected file right behind it are removed: the row behind them
    // is the selected one and stays where it is drawn, so the list is scrolled two rows less.
    scroll_y = files_tree()->scroll_y;
    uint32_t selected_row = files_tree()->selected_row;
    uint32_t top_row = (uint32_t)(scroll_y / row_height);
    uint8_t top_path[PROJECT_FILE_PATH_SIZE_LIMIT + 1] = {};
    uint64_t top_path_size = 0;
    CHECK(side_panel_row_path(&app, app.active_project_index, SidePanelTreeKind::Files, top_row, top_path,
                              PROJECT_FILE_PATH_SIZE_LIMIT, &top_path_size));
    CHECK(unlink(test_c_string(join(project_directory, (const char *)top_path))) == 0);
    CHECK(unlink(test_c_string(join(project_directory, "many/file_073.txt"))) == 0);
    rebuild_and_wait();
    CHECK(panel_equals_model() && model.row_count == 105);
    CHECK(selected_row == top_row + 1 && files_tree()->scroll_y == scroll_y - 2.0 * row_height);
    CHECK(files_tree()->selected_row == selected_row - 1);
    CHECK(selected_is("many/file_074.txt"));

    // The watch reports a change by itself, and the rows follow without a command.
    generation = files_index()->generation;
    make_file("zzz.txt", "x\n");
    PlatformEvent change = {};
    change.kind = PlatformEventKind::DirectoryChange;
    change.watch_id = app.projects[app.active_project_index].watch_id;
    app_run_frame(&app, &change, 1);
    app_run_until_idle(&app);
    CHECK(files_index()->generation != generation && panel_equals_model() && model.row_count == 106);
    CHECK(row_of("zzz.txt") == 105 && selected_is("many/file_074.txt"));

    // The expanded directory is removed and comes back: it is expanded again.
    test_git_run(&files.arena, project_directory, "mv many elsewhere-many && mv elsewhere-many ../disk-many");
    rebuild_and_wait();
    CHECK(panel_equals_model() && model.row_count == 6 && files_tree()->scroll_y == 0.0);
    test_git_run(&files.arena, project_directory, "mv ../disk-many many");
    rebuild_and_wait();
    CHECK(panel_equals_model() && model.row_count == 106);

    // The file of a row is gone when it is pressed: a message, no tab. Without the watch, or a
    // new index could take the row away before the press.
    stop_watch();
    scroll_list(1.0e6f);
    CHECK(unlink(test_c_string(join(project_directory, "many/file_003.txt"))) == 0);
    uint32_t tab_count = app.projects[app.active_project_index].tab_count;
    press_row(row_of("many/file_003.txt"));
    CHECK(app.projects[app.active_project_index].tab_count == tab_count);
    CHECK(status_shows("cannot open many/file_003.txt: file not found") ||
          message_starts_with("cannot open many/file_003.txt: "));
    app_end();
}

// The path of the row under the pointer stands in the status line; a name that does not fit is cut.
static void test_hover_and_long_names() {
    begin_project("hover", 1400, 900, 2.0f);
    press_row(row_of("src"));
    press_row(row_of("src/app"));
    model_expand(string_literal("src"));
    model_expand(string_literal("src/app"));
    CHECK(panel_equals_model());
    // A directory is named with a slash at its end, in this tree as in the Changes tree.
    CHECK(status_shows("src/app/"));
    ListView view = list_view(model.row_count);
    const UiMetrics *metrics = &app.ui.metrics;
    uint32_t long_row = row_of("src/app/a_file_with_a_very_long_name_that_does_not_fit_into_the_panel.cpp");
    float x = view.rows.x + view.rows.width / 2.0f;
    send_pointer(PlatformEventKind::PointerMove, x, row_y(&view, long_row) + 3.0f);
    app_run_until_idle(&app);
    CHECK(status_shows("src/app/a_file_with_a_very_long_name_that_does_not_fit_into_the_panel.cpp"));
    // The cut name: as many cells as the row has, the last one an ellipsis, nothing beyond.
    uint32_t indent = 2 * SIDE_PANEL_INDENT_CELL_COUNT;
    uint32_t name_cell_count = view.cell_count - indent - 2;
    float name_x = view.rows.x + floorf(metrics->cell_width / 2.0f) + (float)(indent + 2) * metrics->cell_width;
    float text_y = row_y(&view, long_row) + metrics->padding_y;
    String name = string_literal("a_file_with_a_very_long_name_that_does_not_fit_into_the_panel.cpp");
    CHECK(name_cell_count < name.size);
    CHECK(has_text(name_x, text_y, string_slice(name, 0, name_cell_count - 1), FontStyle::Regular,
                   theme_color(ThemeColor::Text)));
    CHECK(has_text(name_x + (float)(name_cell_count - 1) * metrics->cell_width, text_y, string_literal("\xE2\x80\xA6"),
                   FontStyle::Regular, theme_color(ThemeColor::Text)));
    CHECK(glyph_count_in({view.rows.x, row_y(&view, long_row), view.rows.width, view.row_height}) == name_cell_count);

    // The pointer over another row, over no row, outside the panel.
    send_pointer(PlatformEventKind::PointerMove, x, row_y(&view, row_of("src/main.cpp")) + 3.0f);
    app_run_until_idle(&app);
    CHECK(status_shows("src/main.cpp"));
    send_pointer(PlatformEventKind::PointerMove, x, view.list.y + view.list.height - 3.0f);
    app_run_until_idle(&app);
    CHECK(status_shows(""));
    send_pointer(PlatformEventKind::PointerMove, x, row_y(&view, 0) + 3.0f);
    app_run_until_idle(&app);
    CHECK(status_shows("empty/"));
    send_pointer(PlatformEventKind::PointerMove, app.layout.editor_area.x + 50.0f, app.layout.editor_area.y + 50.0f);
    app_run_until_idle(&app);
    CHECK(status_shows(""));

    // A warning or an error is not replaced by a path, and a message that came later is not taken away.
    status_line_set_message(&app, MessageKind::Error, string_literal("something failed"));
    send_pointer(PlatformEventKind::PointerMove, x, row_y(&view, 0) + 3.0f);
    app_run_until_idle(&app);
    CHECK(status_shows("something failed"));
    send_pointer(PlatformEventKind::PointerMove, x, row_y(&view, 1) + 3.0f);
    app_run_until_idle(&app);
    CHECK(status_shows("something failed"));
    status_line_set_message(&app, MessageKind::Information, {});
    send_pointer(PlatformEventKind::PointerMove, x, row_y(&view, 0) + 3.0f);
    app_run_until_idle(&app);
    CHECK(status_shows("empty/"));
    status_line_set_message(&app, MessageKind::Information, string_literal("saved"));
    send_pointer(PlatformEventKind::PointerLeave, 0.0f, 0.0f);
    app_run_until_idle(&app);
    CHECK(status_shows("saved"));
    // Also not one of another part that says the same as the panel did.
    send_pointer(PlatformEventKind::PointerMove, x, row_y(&view, 0) + 3.0f);
    app_run_until_idle(&app);
    CHECK(status_shows("empty/"));
    status_line_set_message(&app, MessageKind::Information, string_literal("empty/"));
    send_pointer(PlatformEventKind::PointerLeave, 0.0f, 0.0f);
    app_run_until_idle(&app);
    CHECK(status_shows("empty/"));
    status_line_set_message(&app, MessageKind::Information, {});

    // The row under a pointer that rests gets another file: the status line follows.
    send_pointer(PlatformEventKind::PointerMove, x, row_y(&view, 0) + 3.0f);
    app_run_until_idle(&app);
    CHECK(status_shows("empty/"));
    make_directory("an earlier directory");
    project_files_rebuild(&app, app.active_project_index);
    app_run_until_idle(&app);
    CHECK(row_of("an earlier directory") == 0 && status_shows("an earlier directory/"));
    app_end();
}

// The model takes the expanded directories from the panel's own set: for runs in which the test
// does not predict what each event does and only checks that the rows follow from the set.
static void model_take_expanded_set() {
    const SidePanelPathSet *set = &files_tree()->toggled;
    model.expanded_count = 0;
    for (uint64_t index = 0; index < set->paths.count; index += 1) {
        const SidePanelPath *path = &set->paths.items[index];
        if (!path->is_removed) model_expand({set->text.items + path->text_offset, path->size});
    }
    CHECK(model.expanded_count == set->path_count);
}

static bool view_is_consistent() {
    uint32_t row_count = 0;
    side_panel_rows(&app, app.active_project_index, SidePanelTreeKind::Files, &row_count);
    ListView view = list_view(row_count);
    double scroll_limit = maximum((double)row_count * view.row_height - (double)view.list.height, 0.0);
    const SidePanelTree *tree = files_tree();
    bool is_selection_valid = tree->selected_row == INVALID_INDEX || tree->selected_row < row_count;
    return is_selection_valid && tree->scroll_y >= 0.0 && tree->scroll_y <= scroll_limit;
}

static String random_entry_path(uint64_t *seed, bool should_be_directory, Arena *arena) {
    const ProjectFileIndex *index = files_index();
    uint8_t *path = arena_allocate(arena, PROJECT_FILE_PATH_SIZE_LIMIT + 1, 1);
    for (uint32_t attempt = 0; attempt < 64; attempt += 1) {
        uint32_t entry_index = (uint32_t)(random_next(seed) % index->entry_count);
        if ((index->entries[entry_index].kind == ProjectFileKind::Directory) != should_be_directory) continue;
        uint64_t size = 0;
        CHECK(project_file_index_path(index, entry_index, path, PROJECT_FILE_PATH_SIZE_LIMIT, &size));
        if (!should_be_directory || size > 0 || random_next(seed) % 4 == 0) return {path, size};
    }
    return {};
}

// Random presses, keys, scrolls, panel widths and changes on disk; after every one the rows and
// what is drawn are what the model derives.
static void test_random_events(uint64_t seed, uint32_t step_count) {
    char name[32];
    snprintf(name, sizeof(name), "random%llu", (unsigned long long)seed);
    begin_project(name, 1400, 700, 2.0f);
    Arena arena = arena_create(1 << 20);
    uint32_t created_count = 0;
    for (uint32_t step = 0; step < step_count; step += 1) {
        arena_rewind(&arena, 0);
        uint32_t row_count = model.row_count;
        const SidePanelTree *tree = files_tree();
        uint32_t action = (uint32_t)(random_next(&seed) % 100);
        panel()->row_budget = 1 + (uint32_t)(random_next(&seed) % 40);
        if (action < 30 && row_count > 0) {
            ListView view = list_view(row_count);
            uint32_t first_row = (uint32_t)ceil((double)view.scroll_y / view.row_height);
            uint32_t visible_count = minimum((uint32_t)(view.list.height / view.row_height), row_count - first_row);
            if (visible_count == 0) continue;
            uint32_t row_index = first_row + (uint32_t)(random_next(&seed) % visible_count);
            const ModelRow *row = &model.rows[row_index];
            uint8_t path[PROJECT_FILE_PATH_SIZE_LIMIT];
            uint64_t path_size = 0;
            CHECK(side_panel_row_path(&app, app.active_project_index, SidePanelTreeKind::Files, row_index, path,
                                      sizeof(path), &path_size));
            press_row(row_index);
            if (row->kind == SidePanelRowKind::Item && row->is_directory) {
                row->is_expanded ? model_collapse({path, path_size}) : model_expand({path, path_size});
            }
            CHECK(row->kind != SidePanelRowKind::Item || tree->selected_row == row_index);
        } else if (action < 65) {
            if (app.focus != Focus::SidePanel) press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
            const Key keys[] = {Key::Up,   Key::Down, Key::Down,  Key::PageUp, Key::PageDown,
                                Key::Home, Key::End,  Key::Right, Key::Left,   Key::Return};
            Key key = keys[random_next(&seed) % 10];
            uint32_t selected_row = tree->selected_row;
            if (selected_row != INVALID_INDEX && selected_row < row_count) {
                const ModelRow *row = &model.rows[selected_row];
                uint8_t path[PROJECT_FILE_PATH_SIZE_LIMIT];
                uint64_t path_size = 0;
                CHECK(side_panel_row_path(&app, app.active_project_index, SidePanelTreeKind::Files, selected_row, path,
                                          sizeof(path), &path_size));
                bool is_directory = row->kind == SidePanelRowKind::Item && row->is_directory;
                if (is_directory && !row->is_expanded && (key == Key::Right || key == Key::Return)) {
                    model_expand({path, path_size});
                } else if (is_directory && row->is_expanded && (key == Key::Left || key == Key::Return)) {
                    model_collapse({path, path_size});
                }
            }
            press_key(key, 0);
            run_idle();
            uint32_t new_row_count = 0;
            side_panel_rows(&app, app.active_project_index, SidePanelTreeKind::Files, &new_row_count);
            ListView view = list_view(new_row_count);
            CHECK(tree->selected_row == INVALID_INDEX || row_is_in_view(&view, tree->selected_row));
        } else if (action < 80) {
            scroll_list((float)((int64_t)(random_next(&seed) % 600) - 300));
        } else if (action < 85) {
            app.side_panel_cell_count = 16 + (uint32_t)(random_next(&seed) % 50);
        } else if (action < 93) {
            String directory = random_entry_path(&seed, true, &arena);
            StringBuilder path = string_builder_create(4096, &arena);
            string_builder_append(&path, project_directory);
            string_builder_append_byte(&path, '/');
            string_builder_append(&path, directory);
            string_builder_append(&path, directory.size > 0 ? string_literal("/new") : string_literal("new"));
            string_builder_append_uint64(&path, created_count);
            string_builder_append_byte(&path, 0);
            created_count += 1;
            if (random_next(&seed) % 2 == 0) {
                mkdir((const char *)path.data, 0755);
            } else {
                test_file_write({path.data, path.size - 1}, string_literal("x\n"));
            }
            rebuild_and_wait();
        } else {
            String path = random_entry_path(&seed, random_next(&seed) % 3 == 0, &arena);
            if (path.size > 0)
                test_git_run(&arena, project_directory, "rm -rf '%.*s'", (int)path.size, (const char *)path.data);
            rebuild_and_wait();
        }
        bool is_equal = panel_equals_model() && view_is_consistent();
        CHECK(is_equal);
        if (!is_equal) {
            fprintf(stderr, "seed %llu step %u action %u\n", (unsigned long long)seed, step, action);
            break;
        }
    }
    arena_destroy(&arena);
    app_end();
}

// Events without a pause while rows are derived a few items per frame and the index is replaced:
// the panel never shows a row that its index does not have, and ends with the rows of the model.
static void test_events_while_deriving(uint64_t seed) {
    make_project("storm");
    make_directory("many");
    for (uint32_t index = 0; index < 300; index += 1) {
        char name[64];
        snprintf(name, sizeof(name), "many/d%03u", index);
        make_directory(name);
        snprintf(name, sizeof(name), "many/d%03u/file", index);
        make_file(name, "x\n");
    }
    app_begin(1400, 700, 2.0f, &project_directory, 1);
    model_reset();
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    uint64_t step_count = panel()->derive_step_count;
    panel()->row_budget = 7;
    uint8_t path[PROJECT_FILE_PATH_SIZE_LIMIT];
    for (uint32_t step = 0; step < 3000; step += 1) {
        uint32_t action = (uint32_t)(random_next(&seed) % 100);
        PlatformEvent event = {};
        if (action < 60) {
            const Key keys[] = {Key::Up,     Key::Down,  Key::Down,  Key::PageDown,
                                Key::PageUp, Key::Right, Key::Right, Key::Left};
            event.kind = PlatformEventKind::KeyPress;
            event.key = keys[random_next(&seed) % 8];
        } else if (action < 80) {
            Rectangle list = list_rectangle();
            event.kind = action < 70 ? PlatformEventKind::PointerPress : PlatformEventKind::PointerRelease;
            event.press_count = 1;
            event.x = list.x + 40.0f;
            event.y = list.y + (float)(random_next(&seed) % (uint64_t)list.height);
        } else if (action < 90) {
            event.kind = PlatformEventKind::Scroll;
            event.x = app.ui.pointer_x;
            event.y = app.ui.pointer_y;
            event.delta_y = (float)((int64_t)(random_next(&seed) % 400) - 200);
        } else if (action < 95) {
            project_files_rebuild(&app, app.active_project_index);
        }
        app_run_frame(&app, &event, event.kind != PlatformEventKind::None ? 1 : 0);
        if (app.focus != Focus::SidePanel) side_panel_handle_command(&app, Command::ShowFiles);
        // Whatever is shown belongs to the index the panel holds.
        const SidePanelTree *tree = files_tree();
        uint32_t row_count = 0;
        const SidePanelRow *rows = side_panel_rows(&app, app.active_project_index, SidePanelTreeKind::Files, &row_count);
        bool is_valid = tree->selected_row == INVALID_INDEX || tree->selected_row < row_count;
        for (uint32_t row_index = 0; row_index < row_count && is_valid; row_index += 37) {
            uint64_t path_size = 0;
            is_valid = rows[row_index].item_index < tree->shown_index->entry_count &&
                       side_panel_row_path(&app, app.active_project_index, SidePanelTreeKind::Files, row_index, path,
                                           sizeof(path), &path_size);
        }
        CHECK(is_valid);
        if (!is_valid) break;
    }
    // Rows took many steps, and none of them stopped the frames.
    CHECK(panel()->derive_step_count > step_count + 500);
    panel()->row_budget = SIDE_PANEL_ROW_BUDGET;
    run_idle();
    model_take_expanded_set();
    CHECK(model.expanded_count > 1 && panel_equals_model() && view_is_consistent());
    app_end();
}

static void write_settings(const char *text) {
    String directory = {};
    CHECK(user_directory_path(UserDirectory::Settings, &files.arena, &directory) == FileResult::Ok);
    test_git_run(&files.arena, files.directory, "mkdir -p '%s'", (const char *)directory.data);
    CHECK(test_file_write(path_join(directory, string_literal("settings"), &files.arena), string_from_c_string(text)));
}

// Frames for the eye: both themes, both scales, a narrow and a wide panel, the focus in the panel.
static void test_pictures() {
    make_project("pictures");
    make_directory("build");
    make_directory("build/objects");
    make_file("build/cx", "binary\n");
    make_file("build/objects/a.o", "object\n");
    make_file("notes.log", "log\n");
    make_file(".gitignore", "build/\n*.log\n");
    test_git_run(&files.arena, project_directory, "git init -q . && git add -A && git commit -q -m one");
    const char *const themes[] = {"dark", "light"};
    for (uint32_t theme = 0; theme < 2; theme += 1) {
        write_settings(theme == 0 ? "theme = dark\n" : "theme = light\n");
        for (uint32_t scale = 1; scale <= 2; scale += 1) {
            app_begin(640 * scale, 420 * scale, (float)scale, &project_directory, 1);
            model_reset();
            CHECK(app.theme.is_dark == (theme == 0));
            char name[96];
            press_row(row_of("src"));
            press_row(row_of("src/app"));
            press_row(row_of("build"));
            press_row(row_of("src/app/app.h"));
            model_expand(string_literal("src"));
            model_expand(string_literal("src/app"));
            model_expand(string_literal("build"));
            CHECK(panel_equals_model());
            snprintf(name, sizeof(name), "side_panel_files_%s_%ux", themes[theme], scale);
            save_frame(name);
            press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
            press_key(Key::Up, 0);
            press_key(Key::Up, 0);
            send_pointer(PlatformEventKind::PointerMove, 60.0f * (float)scale, 300.0f * (float)scale);
            CHECK(panel_equals_model());
            snprintf(name, sizeof(name), "side_panel_focus_%s_%ux", themes[theme], scale);
            save_frame(name);
            app.side_panel_cell_count = 16;
            CHECK(panel_equals_model());
            snprintf(name, sizeof(name), "side_panel_narrow_%s_%ux", themes[theme], scale);
            save_frame(name);
            app.side_panel_cell_count = 60;
            CHECK(panel_equals_model());
            snprintf(name, sizeof(name), "side_panel_wide_%s_%ux", themes[theme], scale);
            save_frame(name);
            press_key(Key::K, MODIFIER_SHIFT | MODIFIER_COMMAND);
            run_idle();
            snprintf(name, sizeof(name), "side_panel_nothing_changed_%s_%ux", themes[theme], scale);
            save_frame(name);
            app_end();
        }
    }
    write_settings("");
}

// The sources of this editor as a project, for frames of a tree of real size. Only when frames
// are asked for: nothing is checked that the other tests do not check.
static void test_real_project_pictures() {
    if (frame_directory.size == 0) return;
    char source_directory[1024];
    struct stat status;
    // Run from the directory of the sources, or there is nothing to show.
    if (getcwd(source_directory, sizeof(source_directory)) == nullptr || stat("src/app/side_panel.h", &status) != 0) return;
    project_directory = join(files.directory, "cx-sources");
    CHECK(mkdir(test_c_string(project_directory), 0755) == 0);
    test_git_run(&files.arena, project_directory,
                 "cp -R '%s/src' '%s/tests' '%s/CMakeLists.txt' . && mkdir build && touch build/cx", source_directory,
                 source_directory, source_directory);
    make_file(".gitignore", "build/\n");
    // Committed, and then changed as an afternoon of work changes it.
    test_git_run(&files.arena, project_directory,
                 "git init -q -b main . && git add -A && git commit -q -m sources && "
                 "echo '// changed' >> src/app/side_panel.cpp && echo '// changed' >> src/app/ui.cpp && "
                 "echo '// changed' >> src/base/memory.h && echo '# changed' >> CMakeLists.txt && "
                 "echo '// new' > src/app/side_panel_notes.h && echo '// new' > tests/test_app_side_panel_more.cpp && "
                 "git add tests/test_app_side_panel_more.cpp && rm src/app/key_value.h && git rm -q tests/test.h && "
                 "mkdir notes && echo idea > notes/ideas.md");
    const char *const themes[] = {"dark", "light"};
    for (uint32_t theme = 0; theme < 2; theme += 1) {
        write_settings(theme == 0 ? "theme = dark\n" : "theme = light\n");
        uint32_t scale = theme == 0 ? 2 : 1;
        app_begin(1000 * scale, 700 * scale, (float)scale, &project_directory, 1);
        model_reset();
        press_row(row_of("src"));
        press_row(row_of("src/app"));
        press_row(row_of("build"));
        uint32_t row = row_of("src/app/side_panel.cpp");
        CHECK(row != INVALID_INDEX);
        scroll_list(-((float)row - 8.0f) * app.ui.metrics.row_height);
        press_row(row);
        press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
        press_key(Key::Down, 0);
        press_key(Key::Down, 0);
        char name[96];
        snprintf(name, sizeof(name), "side_panel_real_project_%s_%ux", themes[theme], scale);
        save_frame(name);
        press_key(Key::K, MODIFIER_SHIFT | MODIFIER_COMMAND);
        run_idle();
        snprintf(name, sizeof(name), "side_panel_real_project_changes_%s_%ux", themes[theme], scale);
        save_frame(name);
        app_end();
    }
    write_settings("");
}

static String literal_name(const char *name) {
    return string_from_c_string(name);
}

// What an index says it left out stands in rows of its own.
static void test_rows_for_what_is_left_out() {
    begin_project("left-out", 1400, 900, 2.0f);
    stop_watch();
    MadeIndex made;
    made_index_begin(&made, 64, 4096);
    uint32_t unreadable = made_index_add(&made, 0, literal_name("a-unreadable"), ProjectFileKind::Directory);
    made.entries[unreadable].is_listed = false;
    made.entries[unreadable].is_unreadable = true;
    uint32_t cut = made_index_add(&made, 0, literal_name("b-cut"), ProjectFileKind::Directory);
    made.entries[cut].is_truncated = true;
    uint32_t inner_cut = made_index_add(&made, cut, literal_name("inner-cut"), ProjectFileKind::Directory);
    made.entries[inner_cut].is_truncated = true;
    made_index_add(&made, inner_cut, literal_name("one"), ProjectFileKind::File);
    made_index_add(&made, cut, literal_name("two"), ProjectFileKind::File);
    uint32_t deep = made_index_add(&made, 0, literal_name("c-too-deep"), ProjectFileKind::Directory);
    made.entries[deep].is_listed = false;
    made.entries[deep].is_truncated = true;
    uint32_t unreached = made_index_add(&made, 0, literal_name("d-not-reached"), ProjectFileKind::Directory);
    made.entries[unreached].is_listed = false;
    uint32_t ignored = made_index_add(&made, 0, literal_name("e-ignored"), ProjectFileKind::Directory);
    made.entries[ignored].is_listed = false;
    made.entries[ignored].is_ignored = true;
    made_index_add(&made, 0, literal_name("f-link"), ProjectFileKind::SymbolicLink);
    made.index.is_complete = false;
    made_index_install(&made);
    // Collapsed, only the end of the tree says something: the index is cut.
    CHECK(panel_equals_model() && model.row_count == 7 && model.rows[6].kind == SidePanelRowKind::MoreEntries);
    const char *const directories[] = {"a-unreadable", "b-cut", "b-cut/inner-cut", "c-too-deep", "d-not-reached"};
    for (uint32_t index = 0; index < 5; index += 1) {
        CHECK(side_panel_path_set_insert(&files_tree()->toggled, literal_name(directories[index])));
        model_expand(literal_name(directories[index]));
    }
    CHECK(panel_equals_model() && model.row_count == 15);
    const SidePanelRowKind kinds[] = {
        SidePanelRowKind::Item, SidePanelRowKind::Unreadable,  SidePanelRowKind::Item,        SidePanelRowKind::Item,
        SidePanelRowKind::Item, SidePanelRowKind::MoreEntries, SidePanelRowKind::Item,        SidePanelRowKind::MoreEntries,
        SidePanelRowKind::Item, SidePanelRowKind::MoreEntries, SidePanelRowKind::Item,        SidePanelRowKind::Listing,
        SidePanelRowKind::Item, SidePanelRowKind::Item,        SidePanelRowKind::MoreEntries,
    };
    for (uint32_t row = 0; row < 15; row += 1) CHECK(model.rows[row].kind == kinds[row]);
    save_frame("side_panel_left_out_2x");

    // The rows that are no entries can be selected and passed, and do nothing.
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    for (uint32_t row = 0; row < 14; row += 1) {
        CHECK(files_tree()->selected_row == row);
        // Not on the ignored directory: the request would start a build of the real directory.
        if (row != 12) press_key(Key::Return, 0);
        if (row != 12) press_key(Key::Return, 0);
        CHECK(app.focus == Focus::SidePanel && panel_equals_model() && model.row_count == 15);
        press_key(Key::Down, 0);
    }
    // Left on such a row goes to the directory it speaks about.
    press_key(Key::Up, 0);
    press_key(Key::Up, 0);
    press_key(Key::Up, 0);
    CHECK(files_tree()->selected_row == 11);
    press_key(Key::Left, 0);
    CHECK(files_tree()->selected_row == 10 && selected_is("d-not-reached"));
    press_row(5);
    CHECK(files_tree()->selected_row == 5 && panel_equals_model() && model.row_count == 15);
    // An ignored directory that was not requested shows collapsed, whatever the set says.
    CHECK(side_panel_path_set_insert(&files_tree()->toggled, literal_name("e-ignored")));
    model_expand(literal_name("e-ignored"));
    CHECK(panel_equals_model() && model.row_count == 15 && !model.rows[12].is_expanded);
    // A symbolic link that points nowhere: a message, no tab.
    press_row(13);
    CHECK(message_starts_with("cannot open f-link: ") && app_active_tab(&app) == INVALID_INDEX);

    // The selected row that is no entry is found again in the rows of the next index.
    press_row(9);
    made_index_begin(&made, 64, 4096);
    made_index_add(&made, 0, literal_name("a-new"), ProjectFileKind::File);
    deep = made_index_add(&made, 0, literal_name("c-too-deep"), ProjectFileKind::Directory);
    made.entries[deep].is_listed = false;
    made.entries[deep].is_truncated = true;
    made_index_install(&made);
    CHECK(panel_equals_model() && model.row_count == 4 && files_tree()->selected_row == 2);
    CHECK(model.rows[2].kind == SidePanelRowKind::MoreEntries);

    // A project directory that cannot be read; one without entries; and no index at all.
    made_index_begin(&made, 4, 16);
    made.entries[0].is_unreadable = true;
    made_index_install(&made);
    CHECK(panel_equals_model() && model.row_count == 1 && model.rows[0].kind == SidePanelRowKind::Unreadable);
    made_index_begin(&made, 4, 16);
    made_index_install(&made);
    CHECK(panel_equals_model() && model.row_count == 0 && files_tree()->selected_row == INVALID_INDEX);
    Rectangle list = list_rectangle();
    float text_x = list.x + floorf(app.ui.metrics.cell_width / 2.0f);
    float text_y = list.y + app.ui.metrics.padding_y;
    CHECK(has_text(text_x, text_y, string_literal("no files"), FontStyle::Regular, theme_color(ThemeColor::TextDim)));
    press_key(Key::Down, 0);
    press_key(Key::Return, 0);
    press_key(Key::End, 0);
    CHECK(files_tree()->selected_row == INVALID_INDEX);

    // Before the first index is there the panel says that it is listing.
    ProjectFiles *project_files = &app.projects[app.active_project_index].files;
    uint32_t pool_index = project_files->pool_index;
    uint32_t holder_count = pool_holder_count();
    project_files->pool_index = INVALID_INDEX;
    run_idle();
    uint32_t row_count = 1;
    side_panel_rows(&app, app.active_project_index, SidePanelTreeKind::Files, &row_count);
    CHECK(row_count == 0 && files_tree()->shown_index == nullptr && pool_holder_count() == holder_count - 1);
    CHECK(has_text(text_x, text_y, string_literal("listing"), FontStyle::Regular, theme_color(ThemeColor::TextDim)));
    press_key(Key::Down, 0);
    project_files->pool_index = pool_index;
    CHECK(panel_equals_model() && pool_holder_count() == holder_count);
    app_end();
}

// Each project has its own panel; the panel of a project that is not shown gives up rows that
// are out of date, with the index they hold, and derives them again when it is shown.
// The rows a session names are looked for until an index is complete: the first index of a large
// project is one that its build left incomplete, and the rows may arrive with the next.
static void test_session_with_incomplete_index() {
    begin_project("incomplete", 1400, 500, 2.0f);
    stop_watch();
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        bool is_complete = pass == 1;
        MadeIndex made;
        made_index_begin(&made, 256, 8192);
        uint32_t deep = made_index_add(&made, 0, literal_name("deep"), ProjectFileKind::Directory);
        made.entries[deep].is_listed = is_complete;
        for (uint32_t index = 0; is_complete && index < 100; index += 1) {
            char name[32];
            snprintf(name, sizeof(name), "file_%03u.txt", index);
            made_index_add(&made, deep, literal_name(name), ProjectFileKind::File);
        }
        made_index_add(&made, 0, literal_name("top.txt"), ProjectFileKind::File);
        made.index.is_complete = is_complete;
        made_index_install(&made);
        if (pass == 0) {
            read_session(string_literal("files.selected = deep/file_050.txt\nfiles.top = deep/file_040.txt\n"
                                        "files.expanded = deep\n"));
        }
        run_idle();
        CHECK(!side_panel_is_deriving(&app, app.active_project_index));
        if (!is_complete) {
            CHECK(panel_row_count() == 4 && files_tree()->selected_row == INVALID_INDEX);
            String waiting = written_session(&files.arena);
            CHECK(string_starts_with(waiting,
                                     string_literal("files.selected = deep/file_050.txt\nfiles.top = deep/file_040.txt\n")));
        }
    }
    CHECK(panel_row_count() == 102 && selected_is("deep/file_050.txt"));
    CHECK(files_tree()->scroll_y == 41.0 * app.ui.metrics.row_height);

    // A row that is not there in a complete index is given up, and so is a place the user left.
    read_session(string_literal("files.selected = deep/gone.txt\nfiles.top = deep/gone.txt\n"));
    run_idle();
    CHECK(files_tree()->selected_row == INVALID_INDEX && !files_tree()->has_top);
    CHECK(files_tree()->scroll_y == 41.0 * app.ui.metrics.row_height);
    app_end();
}

static void test_several_projects() {
    make_project("first");
    make_directory("many");
    for (uint32_t index = 0; index < 100; index += 1) {
        char name[64];
        snprintf(name, sizeof(name), "many/file_%03u.txt", index);
        make_file(name, "x\n");
    }
    String first_directory = project_directory;
    make_project("second");
    String second_directory = project_directory;
    String paths[] = {first_directory, second_directory};
    app_begin(1400, 700, 2.0f, paths, 2);
    model_reset();
    uint32_t first = app.project_order[0];
    uint32_t second = app.project_order[1];
    CHECK(app.active_project_index == second && panel_equals_model() && model.row_count == 5);
    // The project that was never shown has no rows and holds no index.
    CHECK(!app.projects[first].side_panel.trees[0].has_shown_rows && pool_holder_count() == 3);
    press_row(row_of("src"));
    press_key(Key::K, MODIFIER_SHIFT | MODIFIER_COMMAND);

    press_key(Key::Digit1, MODIFIER_COMMAND);
    CHECK(app.active_project_index == first && panel()->shown_tree == SidePanelTreeKind::Files);
    CHECK(panel_equals_model() && model.row_count == 6 && pool_holder_count() == 4);
    press_row(row_of("many"));
    model_expand(string_literal("many"));
    press_key(Key::End, 0);
    for (uint32_t step = 0; step < 40; step += 1) press_key(Key::Up, 0);
    CHECK(panel_equals_model() && selected_is("many/file_063.txt"));
    double scroll_y = files_tree()->scroll_y;
    CHECK(scroll_y == 65.0 * app.ui.metrics.row_height);

    // Not shown and unchanged, the rows stay; a new index while not shown, and they are given up.
    press_key(Key::Digit2, MODIFIER_COMMAND);
    CHECK(app.active_project_index == second && panel()->shown_tree == SidePanelTreeKind::Changes);
    CHECK(app.projects[first].side_panel.trees[0].has_shown_rows && pool_holder_count() == 4);
    CHECK(test_file_write(join(first_directory, "many/file_000a.txt"), string_literal("x\n")));
    CHECK(test_file_write(join(first_directory, "aaa.txt"), string_literal("x\n")));
    project_files_rebuild(&app, first);
    app_run_until_idle(&app);
    const SidePanelTree *first_tree = &app.projects[first].side_panel.trees[0];
    CHECK(!first_tree->has_shown_rows && first_tree->shown_index == nullptr && pool_holder_count() == 3);
    CHECK(first_tree->rows[0].count == 0 && first_tree->rows[1].count == 0);
    // Shown again, with keys for the panel in the frame that shows it, when its rows are not
    // there yet: the same directories expanded, the same row at the top, and the selected row
    // where the keys took it from where it was.
    side_panel_handle_command(&app, Command::ShowFiles);
    PlatformEvent keys[4] = {};
    for (uint32_t index = 0; index < 4; index += 1) keys[index].kind = PlatformEventKind::KeyPress;
    keys[0].key = Key::Digit1;
    keys[0].modifiers = MODIFIER_COMMAND;
    keys[1].key = Key::Down;
    keys[2].key = Key::Right;
    keys[3].key = Key::Return;
    app_run_frame(&app, keys, 4);
    app_run_until_idle(&app);
    CHECK(app.active_project_index == first && app.focus == Focus::SidePanel);
    CHECK(panel_equals_model() && model.row_count == 108 && selected_is("many/file_063.txt"));
    CHECK(files_tree()->scroll_y == scroll_y + app.ui.metrics.row_height && pool_holder_count() == 4);

    // A hidden panel derives nothing, and catches up when it is shown.
    press_key(Key::B, MODIFIER_COMMAND);
    CHECK(test_file_write(join(first_directory, "many/file_000b.txt"), string_literal("x\n")));
    project_files_rebuild(&app, first);
    app_run_until_idle(&app);
    // The rows of the other project are not out of date: its panel keeps them and their index.
    CHECK(!files_tree()->has_shown_rows && app.projects[second].side_panel.trees[0].has_shown_rows);
    CHECK(pool_holder_count() == 3);
    press_key(Key::B, MODIFIER_COMMAND);
    CHECK(panel_equals_model() && model.row_count == 109 && selected_is("many/file_063.txt"));
    CHECK(files_tree()->scroll_y == scroll_y + 2.0 * app.ui.metrics.row_height);

    // Closing a project gives back what its panel holds; the other panel is as it was.
    CHECK(project_close(&app, first));
    app_run_until_idle(&app);
    CHECK(app.active_project_index == second && pool_holder_count() == 2);
    CHECK(!app.projects[first].side_panel.is_created);
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    model_reset();
    model_expand(string_literal("src"));
    project_directory = second_directory;
    CHECK(panel_equals_model() && model.row_count == 8 && selected_is("src"));
    CHECK(project_close(&app, second));
    app_run_until_idle(&app);
    CHECK(app.active_project_index == INVALID_INDEX && pool_holder_count() == 0 && app.focus == Focus::EditorArea);
    side_panel_destroy(&app, second);
    app_end();
}

int main() {
    app_tests_begin();
    test_git_environment_set(files.user_directory);
    test_tree_and_presses();
    test_keys();
    test_scrolling();
    test_active_file();
    test_quick_open();
    test_session();
    test_session_with_many_tabs();
    test_ignored_directories();
    test_changes_on_disk();
    test_hover_and_long_names();
    test_random_events(1, 400);
    test_random_events(20261221, 400);
    test_events_while_deriving(7);
    test_pictures();
    test_real_project_pictures();
    test_rows_for_what_is_left_out();
    test_session_with_incomplete_index();
    test_several_projects();
    test_files_end(&files);
    return test_finish("app_side_panel");
}
