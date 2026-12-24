#include <cstdio>
#include <sys/stat.h>
#include <unistd.h>

#include "platform/platform_test.h"
#include "test_app_side_panel_fixture.h"

// The preview tab (app/project.h): a file that a single press on its row or a key only shows goes
// into the one preview tab of the project, whose place the next such file takes. An edit, a
// double press on the row or on the tab, Return on the row, save as and everything else that
// opens the file keep the tab; the next file that is shown then gets a preview tab of its own.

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

// The tabs of the active project in their order: the name of each, the preview tab in brackets,
// a star behind the active one. "alpha.txt [beta.txt]*"
static bool tabs_are(const char *expected) {
    uint8_t bytes[4096];
    StringBuilder text = {bytes, 0, sizeof(bytes), false};
    const Project *project = &app.projects[app.active_project_index];
    for (uint32_t position = 0; position < project->tab_count; position += 1) {
        const Tab *tab = &app.tabs[project->tab_indices[position]];
        if (position > 0) string_builder_append_byte(&text, ' ');
        if (tab->is_preview) string_builder_append_byte(&text, '[');
        string_builder_append(&text, app_document_name(&app, tab->document_index));
        if (tab->is_preview) string_builder_append_byte(&text, ']');
        if (position == project->active_tab_position) string_builder_append_byte(&text, '*');
    }
    bool is_expected = string_equals(string_builder_string(&text), string_from_c_string(expected));
    if (!is_expected) fprintf(stderr, "the tabs are: %.*s\n", (int)text.size, (const char *)text.data);
    return is_expected;
}

static uint32_t tab_of(const char *name) {
    const Project *project = &app.projects[app.active_project_index];
    for (uint32_t position = 0; position < project->tab_count; position += 1) {
        uint32_t tab_index = project->tab_indices[position];
        if (string_equals(app_document_name(&app, app.tabs[tab_index].document_index), string_from_c_string(name))) {
            return tab_index;
        }
    }
    return INVALID_INDEX;
}

static PlatformEvent button_event(PlatformEventKind kind, float x, float y, uint8_t press_count) {
    PlatformEvent event = {};
    event.kind = kind;
    event.x = x;
    event.y = y;
    event.button = PointerButton::Left;
    event.press_count = press_count;
    return event;
}

// Presses and releases the left button `press_count` times at one place, a frame for each event.
static void press_at(float x, float y, uint8_t press_count) {
    send_pointer(PlatformEventKind::PointerMove, x, y);
    for (uint8_t count = 1; count <= press_count; count += 1) {
        PlatformEvent press = button_event(PlatformEventKind::PointerPress, x, y, count);
        app_run_frame(&app, &press, 1);
        PlatformEvent release = button_event(PlatformEventKind::PointerRelease, x, y, count);
        app_run_frame(&app, &release, 1);
    }
    app_run_until_idle(&app);
}

static void row_center(uint32_t row_index, float *x, float *y) {
    run_idle();
    ListView view = list_view(panel_row_count());
    CHECK(row_index < panel_row_count() && row_is_in_view(&view, row_index));
    *x = view.rows.x + view.rows.width / 2.0f;
    *y = row_y(&view, row_index) + view.row_height / 2.0f;
}

static void double_press_row(uint32_t row_index) {
    float x = 0.0f;
    float y = 0.0f;
    row_center(row_index, &x, &y);
    press_at(x, y, 2);
}

static void press_tab(const char *name, uint8_t press_count) {
    run_idle();
    float x = 0.0f;
    float y = 0.0f;
    uint32_t tab_index = tab_of(name);
    CHECK(tab_index != INVALID_INDEX && item_center(ui_id(string_literal("tab"), tab_index), &x, &y));
    press_at(x, y, press_count);
}

// The pointer leaves the side panel: the focus that a press gave the panel goes to the editor area.
static void move_to_editor_area() {
    Rectangle area = app.layout.editor_area;
    send_pointer(PlatformEventKind::PointerMove, area.x + area.width / 2.0f, area.y + area.height / 2.0f);
    app_run_until_idle(&app);
}

static String project_file(const char *name) {
    return join(project_directory, name);
}

// alpha.txt, beta.txt, gamma.txt and zeta.txt, each a changed file; omega.txt is removed, so only
// the changes tree has a row for it, between gamma.txt and zeta.txt.
static void begin_preview_project(const char *name, SidePanelTreeKind kind) {
    project_directory = test_path(&files, name);
    CHECK(mkdir(test_c_string(project_directory), 0755) == 0);
    make_file("alpha.txt", "alpha one\nalpha two\nalpha three\n");
    make_file("beta.txt", "beta one\nbeta two\nbeta three\n");
    make_file("gamma.txt", "gamma one\ngamma two\ngamma three\n");
    make_file("omega.txt", "omega one\nomega two\n");
    make_file("zeta.txt", "zeta one\nzeta two\nzeta three\n");
    run_in_project("git init -q -b main . && git add -A && git commit -q -m one && rm omega.txt");
    make_file("alpha.txt", "alpha one\nalpha 2\nalpha three\n");
    make_file("beta.txt", "beta one\nbeta 2\nbeta three\n");
    make_file("gamma.txt", "gamma one\ngamma 2\ngamma three\n");
    make_file("zeta.txt", "zeta one\nzeta 2\nzeta three\n");
    app_begin(1200, 700, 1.0f, &project_directory, 1);
    app_run_until_idle(&app);
    if (kind == SidePanelTreeKind::Changes) {
        press_key(Key::K, MODIFIER_SHIFT | MODIFIER_COMMAND);
        press_key(Key::Escape, 0);
    }
    run_idle();
    CHECK(app.focus == Focus::EditorArea && panel()->shown_tree == kind && tabs_are(""));
    CHECK(row_of("alpha.txt") + 1 == row_of("beta.txt") && row_of("beta.txt") + 1 == row_of("gamma.txt"));
    CHECK((row_of("omega.txt") != INVALID_INDEX) == (kind == SidePanelTreeKind::Changes));
    CHECK(row_of("zeta.txt") + 1 == panel_row_count());
}

// Presses and keys that only show files leave one tab, and one document, behind.
static void test_shown_files_share_one_tab(SidePanelTreeKind kind) {
    bool is_files = kind == SidePanelTreeKind::Files;
    begin_preview_project(is_files ? "one-files" : "one-changes", kind);
    press_row(row_of("beta.txt"));
    CHECK(tabs_are("[beta.txt]*") && app.focus == Focus::SidePanel && used_document_count() == 1);
    press_row(row_of("gamma.txt"));
    CHECK(tabs_are("[gamma.txt]*") && selected_is("gamma.txt") && used_document_count() == 1);
    press_key(Key::Up, 0);
    CHECK(tabs_are("[beta.txt]*") && selected_is("beta.txt") && app.focus == Focus::SidePanel);
    press_key(Key::Up, 0);
    CHECK(tabs_are("[alpha.txt]*") && used_document_count() == 1);
    press_key(Key::End, 0);
    CHECK(tabs_are("[zeta.txt]*") && selected_is("zeta.txt"));
    press_key(Key::Home, 0);
    CHECK(tabs_are("[alpha.txt]*") && selected_is("alpha.txt") && used_document_count() == 1);
    // The row of the file that the preview tab shows: nothing changes.
    press_row(row_of("alpha.txt"));
    CHECK(tabs_are("[alpha.txt]*"));
    save_frame(is_files ? "tab_preview_files" : "tab_preview_changes");

    // A held key passes rows without showing them; the file at which it rests takes the tab.
    PlatformEvent held = key_event(Key::Down, 0);
    held.is_repeat = true;
    app_run_frame(&app, &held, 1);
    app_run_frame(&app, &held, 1);
    CHECK(selected_is("gamma.txt") && tabs_are("[alpha.txt]*"));
    app_run_until_idle(&app);
    CHECK(selected_is("gamma.txt") && tabs_are("[gamma.txt]*") && used_document_count() == 1);

    // Keys that come faster than files load: a tab whose document is still loading gives its
    // place away like any other, and a file that is shown again right after it was passed is
    // loaded anew.
    status_line_set_message(&app, MessageKind::Information, {});
    press_key(Key::Home, 0);
    uint32_t last_row = panel_row_count() - 1;
    for (uint32_t round = 0; round < 6; round += 1) {
        PlatformEvent key = key_event(round % 2 == 0 ? Key::Down : Key::Up, 0);
        for (uint32_t step = 0; step < last_row; step += 1) app_run_frame(&app, &key, 1);
        key = key_event(round % 2 == 0 ? Key::Up : Key::Down, 0);
        app_run_frame(&app, &key, 1);
        key = key_event(round % 2 == 0 ? Key::Down : Key::Up, 0);
        app_run_frame(&app, &key, 1);
    }
    app_run_until_idle(&app);
    CHECK(selected_is("alpha.txt") && tabs_are("[alpha.txt]*") && used_document_count() == 1);
    CHECK(status_line_message(&app).size == 0 && app.documents[active_document()].is_loaded);
    String shown = document_bytes(&app.documents[active_document()].document, &files.arena);
    CHECK(string_equals(shown, string_literal("alpha one\nalpha 2\nalpha three\n")));
    app_end();
}

static void test_double_press_on_a_row() {
    begin_preview_project("double-row", SidePanelTreeKind::Files);
    press_row(row_of("alpha.txt"));
    CHECK(tabs_are("[alpha.txt]*"));
    double_press_row(row_of("alpha.txt"));
    CHECK(tabs_are("alpha.txt*") && app.focus == Focus::SidePanel && selected_is("alpha.txt"));
    press_row(row_of("beta.txt"));
    CHECK(tabs_are("alpha.txt [beta.txt]*"));
    // The first press of a double press shows the file in the preview tab, the second keeps it.
    double_press_row(row_of("gamma.txt"));
    CHECK(tabs_are("alpha.txt gamma.txt*") && used_document_count() == 2);
    press_row(row_of("beta.txt"));
    CHECK(tabs_are("alpha.txt gamma.txt [beta.txt]*"));
    // Both presses in one frame: the file is opened and not only shown, and the preview tab stays.
    float x = 0.0f;
    float y = 0.0f;
    row_center(row_of("zeta.txt"), &x, &y);
    send_pointer(PlatformEventKind::PointerMove, x, y);
    PlatformEvent events[4] = {
        button_event(PlatformEventKind::PointerPress, x, y, 1),
        button_event(PlatformEventKind::PointerRelease, x, y, 1),
        button_event(PlatformEventKind::PointerPress, x, y, 2),
        button_event(PlatformEventKind::PointerRelease, x, y, 2),
    };
    app_run_frame(&app, events, 4);
    app_run_until_idle(&app);
    CHECK(tabs_are("alpha.txt gamma.txt [beta.txt] zeta.txt*") && app.focus == Focus::SidePanel);
    // A press on the row of a kept tab shows that tab, and the preview tab stays.
    press_row(row_of("alpha.txt"));
    CHECK(tabs_are("alpha.txt* gamma.txt [beta.txt] zeta.txt"));
    app_end();
}

static void test_edit_keeps() {
    begin_preview_project("edit", SidePanelTreeKind::Files);
    press_row(row_of("alpha.txt"));
    move_to_editor_area();
    CHECK(app.focus == Focus::EditorArea && tabs_are("[alpha.txt]*"));
    // A caret that moves, a selection and a search are no edit.
    press_key(Key::Down, 0);
    press_key(Key::Right, MODIFIER_SHIFT);
    CHECK(run("key Command+F\ntext alpha\nwait\nkey Escape\nwait") && tabs_are("[alpha.txt]*"));
    CHECK(run("text x\nwait") && tabs_are("alpha.txt*") && app_document_is_unsaved(&app, active_document()));
    // Undone, it is still the tab of a file that was edited.
    press_key(Key::Z, MODIFIER_COMMAND);
    CHECK(tabs_are("alpha.txt*") && !app_document_is_unsaved(&app, active_document()));
    press_row(row_of("beta.txt"));
    CHECK(tabs_are("alpha.txt [beta.txt]*"));

    // An edit and the key that shows the next file in one frame: the edited tab is not closed.
    move_to_editor_area();
    CHECK(app.focus == Focus::EditorArea);
    PlatformEvent events[3] = {};
    events[0].kind = PlatformEventKind::TextInput;
    events[0].text = string_literal("y");
    events[1] = key_event(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    events[2] = key_event(Key::Down, 0);
    app_run_frame(&app, events, 3);
    app_run_until_idle(&app);
    CHECK(tabs_are("alpha.txt beta.txt [gamma.txt]*") && app.focus == Focus::SidePanel);
    uint32_t beta_document = app.tabs[tab_of("beta.txt")].document_index;
    CHECK(app_document_is_unsaved(&app, beta_document));
    String bytes = document_bytes(&app.documents[beta_document].document, &files.arena);
    CHECK(string_starts_with(bytes, string_literal("ybeta one\n")));
    app_end();
}

static void test_double_press_on_a_tab() {
    begin_preview_project("double-tab", SidePanelTreeKind::Files);
    press_row(row_of("alpha.txt"));
    press_tab("alpha.txt", 1);
    CHECK(tabs_are("[alpha.txt]*") && app.focus == Focus::EditorArea);
    press_tab("alpha.txt", 2);
    CHECK(tabs_are("alpha.txt*") && app.focus == Focus::EditorArea);
    press_row(row_of("beta.txt"));
    CHECK(tabs_are("alpha.txt [beta.txt]*"));
    // On a tab that is kept already, and on one that is not the active tab.
    press_tab("alpha.txt", 2);
    CHECK(tabs_are("alpha.txt* [beta.txt]"));
    press_tab("beta.txt", 2);
    CHECK(tabs_are("alpha.txt beta.txt*"));
    press_row(row_of("gamma.txt"));
    CHECK(tabs_are("alpha.txt beta.txt [gamma.txt]*"));
    // Another tab that becomes the active one leaves the preview tab what it is, and so does closing one.
    press_key(Key::Tab, MODIFIER_CONTROL);
    CHECK(tabs_are("alpha.txt* beta.txt [gamma.txt]"));
    press_key(Key::W, MODIFIER_COMMAND);
    CHECK(tabs_are("beta.txt* [gamma.txt]"));
    press_row(row_of("zeta.txt"));
    CHECK(tabs_are("beta.txt [zeta.txt]*"));
    press_key(Key::W, MODIFIER_COMMAND);
    CHECK(tabs_are("beta.txt*"));
    press_row(row_of("alpha.txt"));
    CHECK(tabs_are("beta.txt [alpha.txt]*"));
    app_end();
}

static void test_opening_keeps() {
    begin_preview_project("opening", SidePanelTreeKind::Files);
    press_row(row_of("alpha.txt"));
    CHECK(tabs_are("[alpha.txt]*") && app_open_path(&app, project_file("alpha.txt")));
    app_run_until_idle(&app);
    CHECK(tabs_are("alpha.txt*"));
    // Return on the row of the file that a key showed.
    press_row(row_of("beta.txt"));
    press_key(Key::Down, 0);
    CHECK(tabs_are("alpha.txt [gamma.txt]*") && app.focus == Focus::SidePanel);
    press_key(Key::Return, 0);
    CHECK(tabs_are("alpha.txt gamma.txt*") && app.focus == Focus::EditorArea);
    // Quick open of the file that the preview tab shows, and of another one beside the preview tab.
    press_row(row_of("zeta.txt"));
    CHECK(tabs_are("alpha.txt gamma.txt [zeta.txt]*"));
    CHECK(run("key Command+P\ntext zeta\nwait\nkey Return\nwait") && tabs_are("alpha.txt gamma.txt zeta.txt*"));
    press_row(row_of("beta.txt"));
    CHECK(tabs_are("alpha.txt gamma.txt zeta.txt [beta.txt]*"));
    CHECK(run("key Command+P\ntext alpha\nwait\nkey Return\nwait"));
    CHECK(tabs_are("alpha.txt* gamma.txt zeta.txt [beta.txt]"));
    // Save as: the tab shows the file that was written through it.
    press_row(row_of("beta.txt"));
    CHECK(tabs_are("alpha.txt gamma.txt zeta.txt [beta.txt]*"));
    char script[2048];
    snprintf(script, sizeof(script), "choose %s\nkey Shift+Command+S\nwait", test_c_string(project_file("copy.txt")));
    CHECK(run(script) && tabs_are("alpha.txt gamma.txt zeta.txt copy.txt*"));
    app_end();
}

// The file that is shown next takes the place of the preview tab in the tab strip.
static void test_place_of_the_preview_tab() {
    begin_preview_project("place", SidePanelTreeKind::Files);
    press_row(row_of("beta.txt"));
    CHECK(app_open_path(&app, project_file("gamma.txt")) && app_open_path(&app, project_file("zeta.txt")));
    app_run_until_idle(&app);
    CHECK(tabs_are("[beta.txt] gamma.txt zeta.txt*"));
    press_row(row_of("alpha.txt"));
    CHECK(tabs_are("[alpha.txt]* gamma.txt zeta.txt") && used_document_count() == 3);
    press_row(row_of("gamma.txt"));
    CHECK(tabs_are("[alpha.txt] gamma.txt* zeta.txt"));
    press_key(Key::Down, 0);
    CHECK(tabs_are("[alpha.txt] gamma.txt zeta.txt*"));
    press_key(Key::Up, 0);
    press_key(Key::Up, 0);
    CHECK(tabs_are("[beta.txt]* gamma.txt zeta.txt") && selected_is("beta.txt") && used_document_count() == 3);
    // The preview tab in the middle and at the end.
    press_tab("beta.txt", 2);
    press_row(row_of("alpha.txt"));
    CHECK(tabs_are("beta.txt gamma.txt zeta.txt [alpha.txt]*"));
    press_key(Key::W, MODIFIER_COMMAND);
    press_key(Key::Tab, MODIFIER_CONTROL | MODIFIER_SHIFT);
    CHECK(tabs_are("beta.txt gamma.txt* zeta.txt"));
    app_end();
}

// A preview tab whose closing would ask is kept instead of replaced: its file is gone from disk,
// and the document holds the only bytes there are.
static void test_unsaved_preview_tab_stays() {
    begin_preview_project("unsaved", SidePanelTreeKind::Files);
    press_row(row_of("beta.txt"));
    CHECK(tabs_are("[beta.txt]*"));
    String path = project_file("beta.txt");
    CHECK(unlink(test_c_string(path)) == 0);
    app_report_change(path);
    app_run_platform_frame(0.0);
    app_run_until_idle(&app);
    run_idle();
    uint32_t beta_document = active_document();
    CHECK(app.documents[beta_document].is_file_missing && app_document_is_unsaved(&app, beta_document));
    CHECK(tabs_are("[beta.txt]*") && row_of("beta.txt") == INVALID_INDEX);
    press_row(row_of("gamma.txt"));
    CHECK(tabs_are("beta.txt [gamma.txt]*") && app.documents[beta_document].is_used);
    String bytes = document_bytes(&app.documents[beta_document].document, &files.arena);
    CHECK(string_equals(bytes, string_literal("beta one\nbeta 2\nbeta three\n")));
    app_end();
}

// A file that changed on disk is loaded again, which is no edit: its tab stays the preview tab.
static void test_reloaded_preview_tab() {
    begin_preview_project("reload", SidePanelTreeKind::Files);
    press_row(row_of("alpha.txt"));
    CHECK(tabs_are("[alpha.txt]*"));
    String path = project_file("alpha.txt");
    CHECK(test_file_write(path, string_literal("alpha, written by another program\n")));
    app_report_change(path);
    app_run_platform_frame(0.0);
    app_run_until_idle(&app);
    run_idle();
    String bytes = document_bytes(&app.documents[active_document()].document, &files.arena);
    CHECK(string_equals(bytes, string_literal("alpha, written by another program\n")) && tabs_are("[alpha.txt]*"));
    press_row(row_of("beta.txt"));
    CHECK(tabs_are("[beta.txt]*") && used_document_count() == 1);
    app_end();
}

// The session keeps which tab is the preview tab.
static void test_session_keeps_the_preview_tab() {
    begin_preview_project("session", SidePanelTreeKind::Files);
    press_row(row_of("alpha.txt"));
    double_press_row(row_of("alpha.txt"));
    press_row(row_of("beta.txt"));
    CHECK(tabs_are("alpha.txt [beta.txt]*"));
    app_end();
    app_begin_again(1200, 700, 1.0f, nullptr, 0);
    app_run_until_idle(&app);
    CHECK(app.project_count == 1 && tabs_are("alpha.txt [beta.txt]*"));
    press_row(row_of("gamma.txt"));
    CHECK(tabs_are("alpha.txt [gamma.txt]*"));
    double_press_row(row_of("gamma.txt"));
    CHECK(tabs_are("alpha.txt gamma.txt*"));
    app_end();
    app_begin_again(1200, 700, 1.0f, nullptr, 0);
    app_run_until_idle(&app);
    CHECK(tabs_are("alpha.txt gamma.txt*"));
    app_end();
}

// A removed file, which the changes tree shows as ghost rows, is shown in the preview tab too.
static void test_removed_file() {
    begin_preview_project("removed", SidePanelTreeKind::Changes);
    press_row(row_of("omega.txt"));
    CHECK(tabs_are("[omega.txt]*") && app.documents[active_document()].is_removed_file);
    press_row(row_of("alpha.txt"));
    CHECK(tabs_are("[alpha.txt]*") && used_document_count() == 1);
    press_key(Key::End, 0);
    press_key(Key::Up, 0);
    CHECK(tabs_are("[omega.txt]*") && selected_is("omega.txt") && used_document_count() == 1);
    double_press_row(row_of("omega.txt"));
    CHECK(tabs_are("omega.txt*") && app.documents[active_document()].is_removed_file);
    press_row(row_of("beta.txt"));
    CHECK(tabs_are("omega.txt [beta.txt]*"));
    // Return on the row of the removed file while the preview tab shows it.
    press_key(Key::W, MODIFIER_COMMAND);
    press_key(Key::W, MODIFIER_COMMAND);
    CHECK(tabs_are(""));
    press_row(row_of("omega.txt"));
    press_key(Key::Return, 0);
    CHECK(tabs_are("omega.txt*") && app.focus == Focus::EditorArea);
    app_end();
}

int main() {
    app_tests_begin();
    test_git_environment_set(files.user_directory);
    platform_test_silence_watches(true);
    test_shown_files_share_one_tab(SidePanelTreeKind::Files);
    test_shown_files_share_one_tab(SidePanelTreeKind::Changes);
    test_double_press_on_a_row();
    test_edit_keeps();
    test_double_press_on_a_tab();
    test_opening_keeps();
    test_place_of_the_preview_tab();
    test_unsaved_preview_tab_stays();
    test_reloaded_preview_tab();
    test_session_keeps_the_preview_tab();
    test_removed_file();
    test_files_end(&files);
    return test_finish("app_tab_preview");
}
