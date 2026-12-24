#include <sys/stat.h>

#include "test_app_side_panel_changes.h"

// The side panel and the changed files of a project: the colors and marks of the files tree and
// the changes tree, against what the git program says about fixture repositories.

// A repository with one commit: directories, files, and room for every kind of change.
static void make_repository(const char *name) {
    project_directory = test_path(&files, name);
    CHECK(mkdir(test_c_string(project_directory), 0755) == 0);
    make_directory("docs");
    make_directory("src");
    make_directory("src/app");
    make_directory("src/base");
    make_directory("tests");
    make_file(".gitignore", "build/\n*.log\n");
    make_file("CMakeLists.txt", "project(x)\n");
    make_file("README.md", "# x\n");
    make_file("docs/guide.md", "guide\n");
    make_file("src/main.cpp", "int main() {}\n");
    make_file("src/app/app.cpp", "// app\n");
    make_file("src/app/app.h", "// app\n");
    make_file("src/base/base.h", "// base\n");
    make_file("tests/test_app.cpp", "// test\n");
    run_in_project("git init -q -b main . && git add -A && git commit -q -m one");
    String resolved = {};
    CHECK(file_path_resolve(project_directory, &files.arena, &resolved) == FileResult::Ok);
    project_directory = resolved;
}

static void begin_repository(uint32_t width, uint32_t height, float scale_factor) {
    app_begin(width, height, scale_factor, &project_directory, 1);
    CHECK(app.active_project_index != INVALID_INDEX);
    model_reset();
    model_change_count = 0;
}

// Lists the files and the changed files of the project again, as its watch would have them
// listed, and reads what the git program says.
static void refresh() {
    uint32_t project_index = app.active_project_index;
    project_files_rebuild(&app, project_index);
    project_git_request_check(&app, project_index);
    project_git_request_changed_files(&app, project_index);
    app_run_until_idle(&app);
    CHECK(!project_git_changed_files(&app, project_index).is_listing);
    model_read_changes();
}

static uint32_t row_of(SidePanelTreeKind kind, const char *path) {
    uint32_t row_count = 0;
    side_panel_rows(&app, app.active_project_index, kind, &row_count);
    uint8_t bytes[PROJECT_FILE_PATH_SIZE_LIMIT];
    for (uint32_t row_index = 0; row_index < row_count; row_index += 1) {
        uint64_t size = 0;
        CHECK(side_panel_row_path(&app, app.active_project_index, kind, row_index, bytes, sizeof(bytes), &size));
        if (string_equals({bytes, size}, string_from_c_string(path))) return row_index;
    }
    return INVALID_INDEX;
}

static void expand(const char *path) {
    CHECK(side_panel_path_set_insert(&files_tree()->toggled, string_from_c_string(path)));
    model_expand(string_from_c_string(path));
}

// The color the name of a row of the files tree is drawn in, by reading its first cluster back.
static bool files_name_has_color(const char *path, ThemeColor color) {
    uint32_t row_index = row_of(SidePanelTreeKind::Files, path);
    if (row_index == INVALID_INDEX) return false;
    const UiMetrics *metrics = &app.ui.metrics;
    ListView view = list_view(panel_row_count());
    if (!row_is_in_view(&view, row_index)) return false;
    uint32_t row_count = 0;
    const SidePanelRow *row =
        &side_panel_rows(&app, app.active_project_index, SidePanelTreeKind::Files, &row_count)[row_index];
    String name = project_file_index_name(files_index(), row->item_index);
    float x =
        view.rows.x + floorf(metrics->cell_width / 2.0f) + (float)(row_indent(&view, row->depth) + 2) * metrics->cell_width;
    bool is_active = panel()->active_item == row->item_index;
    return has_text(x, row_y(&view, row_index) + metrics->padding_y, name, is_active ? FontStyle::Bold : FontStyle::Regular,
                    theme_color(color));
}

static void test_file_colors() {
    make_repository("colors");
    make_file("src/main.cpp", "int main() { return 1; }\n");
    make_file("src/app/untracked.cpp", "// new\n");
    make_file("src/base/added.h", "// added\n");
    make_file("notes.log", "ignored\n");
    run_in_project("git add src/base/added.h && rm tests/test_app.cpp");
    begin_repository(1400, 1200, 2.0f);
    expand("src");
    expand("src/app");
    expand("src/base");
    expand("docs");
    expand("tests");
    refresh();
    CHECK(model_change_count == 4 && panel_equals_model());
    CHECK(files_name_has_color("src/main.cpp", ThemeColor::DiffModifiedText));
    CHECK(files_name_has_color("src/app/untracked.cpp", ThemeColor::DiffAddedText));
    CHECK(files_name_has_color("src/base/added.h", ThemeColor::DiffAddedText));
    CHECK(files_name_has_color("src/app/app.cpp", ThemeColor::Text) && files_name_has_color("src", ThemeColor::Text));
    CHECK(files_name_has_color("notes.log", ThemeColor::TextDim) && files_name_has_color("docs", ThemeColor::Text));
    CHECK(model_directory_has_changes(string_literal("src")) && model_directory_has_changes(string_literal("src/app")));
    CHECK(model_directory_has_changes(string_literal("tests")) && !model_directory_has_changes(string_literal("docs")));
    uint64_t count = 0;
    CHECK(side_panel_changed_file_count(&app, app.active_project_index, &count) && count == 4);

    // The colors follow the list: a file changed beside the editor, one put back, a commit.
    make_file("docs/guide.md", "guide, second edition\n");
    make_file("src/main.cpp", "int main() {}\n");
    refresh();
    CHECK(model_change_count == 4 && panel_equals_model());
    CHECK(files_name_has_color("docs/guide.md", ThemeColor::DiffModifiedText));
    CHECK(files_name_has_color("src/main.cpp", ThemeColor::Text));
    run_in_project("git add -A && git commit -q -m two");
    refresh();
    CHECK(model_change_count == 0 && panel_equals_model());
    CHECK(files_name_has_color("docs/guide.md", ThemeColor::Text));
    CHECK(side_panel_changed_file_count(&app, app.active_project_index, &count) && count == 0);

    // A tracked file that an ignore rule matches is dim until it changes.
    make_file("kept.log", "tracked\n");
    run_in_project("git add -f kept.log && git commit -q -m three");
    refresh();
    CHECK(model_change_count == 0 && panel_equals_model() && files_name_has_color("kept.log", ThemeColor::TextDim));
    make_file("kept.log", "tracked and changed\n");
    refresh();
    CHECK(model_change_count == 1 && files_name_has_color("kept.log", ThemeColor::DiffModifiedText));
    app_end();
}

// Every kind of change, a chain of directories, and an untracked directory that is listed as a whole.
static void make_changes() {
    run_in_project("git checkout -q -b other && echo other > README.md && git commit -qam other && git checkout -q main && "
                   "echo main > README.md && git commit -qam main && (git merge -q other || true)");
    make_file("src/main.cpp", "int main() { return 1; }\n");
    make_file("src/app/untracked.cpp", "// new\n");
    make_file("src/base/added.h", "// added\n");
    make_directory("docs/deep");
    make_directory("docs/deep/er");
    make_file("docs/deep/er/notes.md", "notes\n");
    run_in_project("git add src/base/added.h && rm tests/test_app.cpp && mkdir generated && "
                   "for n in $(seq 1 300); do touch generated/f$n; done");
}

static void refresh_changes() {
    refresh();
    if (model_find_change(string_literal("generated/f1")) != nullptr) model_fold_untracked_directory("generated");
}

static uint32_t changes_row(const char *path) {
    return row_of(SidePanelTreeKind::Changes, path);
}

static bool changes_selected_is(const char *path) {
    return changes_tree()->selected_row != INVALID_INDEX && changes_tree()->selected_row == changes_row(path);
}

static void toggle_in_model(const char *path) {
    String directory = string_from_c_string(path);
    if (model_find_expanded(directory) == INVALID_INDEX) {
        model_expand(directory);
    } else {
        model_collapse(directory);
    }
}

static void test_changes_tree() {
    make_repository("changes");
    make_changes();
    begin_repository(1400, 1200, 2.0f);
    refresh_changes();
    CHECK(model_change_count == 7);
    press_key(Key::K, MODIFIER_SHIFT | MODIFIER_COMMAND);
    CHECK(panel()->shown_tree == SidePanelTreeKind::Changes && app.focus == Focus::SidePanel);
    CHECK(changes_equal_model() && changes_model_row_count == 12);
    // The order of the files tree: directories first, an untracked directory among them, then the files.
    CHECK(changes_row("docs/deep/er") == 0 && changes_row("docs/deep/er/notes.md") == 1 && changes_row("generated/") == 2);
    CHECK(changes_row("src") == 3 && changes_row("src/app") == 4 && changes_row("src/base") == 6);
    CHECK(changes_row("src/main.cpp") == 8 && changes_row("tests") == 9 && changes_row("tests/test_app.cpp") == 10);
    CHECK(changes_row("README.md") == 11 && changes_selected_is("docs/deep/er"));
    CHECK(button_has_label(changes_button_rectangle(), "Changes 7") &&
          button_has_label(base_button_rectangle(), "base: HEAD"));

    // A press on a directory collapses and expands it; what is collapsed inside stays so.
    press_row(changes_row("src/app"));
    toggle_in_model("src/app");
    CHECK(changes_equal_model() && changes_model_row_count == 11 && changes_selected_is("src/app"));
    press_row(changes_row("src"));
    toggle_in_model("src");
    CHECK(changes_equal_model() && changes_model_row_count == 7 && app.focus == Focus::SidePanel);
    press_row(changes_row("src"));
    toggle_in_model("src");
    CHECK(changes_equal_model() && changes_model_row_count == 11 && changes_row("src/app/untracked.cpp") == INVALID_INDEX);
    press_row(changes_row("docs/deep/er"));
    toggle_in_model("docs/deep/er");
    CHECK(changes_equal_model() && changes_model_row_count == 10 && changes_row("docs/deep/er/notes.md") == INVALID_INDEX);

    // The keys.
    press_key(Key::Right, 0);
    toggle_in_model("docs/deep/er");
    CHECK(changes_equal_model() && changes_model_row_count == 11 && changes_selected_is("docs/deep/er"));
    press_key(Key::Right, 0);
    CHECK(changes_selected_is("docs/deep/er/notes.md"));
    press_key(Key::Right, 0);
    CHECK(changes_selected_is("docs/deep/er/notes.md"));
    press_key(Key::Left, 0);
    CHECK(changes_selected_is("docs/deep/er"));
    press_key(Key::Left, 0);
    toggle_in_model("docs/deep/er");
    CHECK(changes_equal_model() && changes_model_row_count == 10 && changes_selected_is("docs/deep/er"));
    press_key(Key::Return, 0);
    toggle_in_model("docs/deep/er");
    CHECK(changes_equal_model() && changes_model_row_count == 11 && changes_selected_is("docs/deep/er"));
    press_key(Key::End, 0);
    CHECK(changes_selected_is("README.md"));
    press_key(Key::Up, 0);
    CHECK(changes_selected_is("tests/test_app.cpp"));
    press_key(Key::Up, 0);
    press_key(Key::Up, 0);
    CHECK(changes_selected_is("src/main.cpp"));
    press_key(Key::Left, 0);
    CHECK(changes_selected_is("src"));
    press_key(Key::Down, 0);
    CHECK(changes_selected_is("src/app"));
    press_key(Key::Right, 0);
    toggle_in_model("src/app");
    CHECK(changes_equal_model() && changes_model_row_count == 12);
    press_key(Key::PageDown, 0);
    CHECK(changes_selected_is("README.md"));
    press_key(Key::PageUp, 0);
    CHECK(changes_selected_is("docs/deep/er"));
    press_key(Key::Home, 0);
    press_key(Key::End, 0);
    CHECK(changes_selected_is("README.md") && changes_equal_model());

    // Return and a press open a file; its row is marked while its tab is the active one.
    press_key(Key::Return, 0);
    CHECK(active_file_is("README.md") && app.focus == Focus::EditorArea && changes_equal_model());
    press_row(changes_row("src/main.cpp"));
    CHECK(active_file_is("main.cpp") && app.focus == Focus::SidePanel && changes_selected_is("src/main.cpp"));
    CHECK(changes_equal_model());
    uint32_t tab_count = app.projects[app.active_project_index].tab_count;
    press_row(changes_row("README.md"));
    CHECK(active_file_is("README.md") && app.projects[app.active_project_index].tab_count == tab_count);
    press_row(changes_row("src/app/untracked.cpp"));
    CHECK(active_file_is("untracked.cpp") && changes_equal_model());
    // A removed file opens as ghost rows: an empty read-only document whose base has the lines.
    press_row(changes_row("tests/test_app.cpp"));
    uint32_t removed_tab = app_active_tab(&app);
    CHECK(active_file_is("test_app.cpp") && app.documents[active_document()].is_removed_file);
    CHECK(app.documents[active_document()].document.size == 0 && app.tabs[removed_tab].diff.has_hunks);
    CHECK(app.tabs[removed_tab].diff.hunks.count == 1 && app.tabs[removed_tab].diff.hunks.items[0].base_line_count == 1);
    CHECK(changes_equal_model() && app.focus == Focus::SidePanel);
    // An untracked directory that is listed as a whole is no file to open.
    press_row(changes_row("generated/"));
    CHECK(message_starts_with("generated/ is a directory of untracked files") && app.focus == Focus::SidePanel);
    CHECK(active_file_is("test_app.cpp"));
    // A key that moves the selected row to that row shows nothing and says nothing.
    press_key(Key::Up, 0);
    uint32_t shown_document = active_document();
    CHECK(!changes_selected_is("generated/") && status_line_message(&app).size == 0);
    press_key(Key::Down, 0);
    CHECK(changes_selected_is("generated/") && active_document() == shown_document && app.focus == Focus::SidePanel);
    CHECK(status_line_message(&app).size == 0);

    // The button above the tree opens the base picker.
    press_item(ui_id(string_literal("side panel base"), 0), PointerButton::Left);
    CHECK(app.focus == Focus::BasePicker && app.git_tables.base_picker.is_open);
    press_key(Key::Escape, 0);
    CHECK(app.focus == Focus::SidePanel && !app.git_tables.base_picker.is_open);

    // A new list keeps the selected row and the collapsed directories by their paths.
    press_key(Key::K, MODIFIER_SHIFT | MODIFIER_COMMAND);
    press_row(changes_row("tests"));
    toggle_in_model("tests");
    press_row(changes_row("src/base"));
    toggle_in_model("src/base");
    press_row(changes_row("src/main.cpp"));
    uint64_t generation = project_git_changed_files(&app, app.active_project_index).generation;
    make_file("CMakeLists.txt", "project(y)\n");
    make_file("src/base/base.h", "// base, changed\n");
    make_file("tests/new_test.cpp", "// test\n");
    refresh_changes();
    CHECK(project_git_changed_files(&app, app.active_project_index).generation != generation && model_change_count == 10);
    CHECK(changes_equal_model() && changes_model_row_count == 11 && changes_selected_is("src/main.cpp"));
    CHECK(changes_row("tests/new_test.cpp") == INVALID_INDEX && changes_row("src/base/base.h") == INVALID_INDEX);
    CHECK(button_has_label(changes_button_rectangle(), "Changes 10"));
    // A chain that parts: the directory that was collapsed as a whole chain is found again in it.
    press_key(Key::K, MODIFIER_SHIFT | MODIFIER_COMMAND);
    press_row(changes_row("docs/deep/er"));
    toggle_in_model("docs/deep/er");
    make_file("docs/deep/other.md", "other\n");
    refresh_changes();
    CHECK(changes_equal_model() && changes_row("docs/deep") != INVALID_INDEX &&
          changes_row("docs/deep/other.md") != INVALID_INDEX);
    CHECK(changes_row("docs/deep/er") != INVALID_INDEX && changes_row("docs/deep/er/notes.md") == INVALID_INDEX);
    // And a directory that was collapsed alone keeps the chain it becomes a part of collapsed.
    press_row(changes_row("docs/deep/er"));
    toggle_in_model("docs/deep/er");
    press_row(changes_row("docs/deep"));
    toggle_in_model("docs/deep");
    CHECK(changes_equal_model() && changes_row("docs/deep/other.md") == INVALID_INDEX);
    run_in_project("rm docs/deep/other.md");
    refresh_changes();
    CHECK(changes_equal_model() && changes_row("docs/deep/er") != INVALID_INDEX &&
          changes_row("docs/deep") == INVALID_INDEX);
    CHECK(changes_row("docs/deep/er/notes.md") == INVALID_INDEX);
    // Expanding the chain takes every directory of it out of the set.
    press_row(changes_row("docs/deep/er"));
    toggle_in_model("docs/deep");
    CHECK(changes_equal_model() && changes_row("docs/deep/er/notes.md") != INVALID_INDEX);
    CHECK(!side_panel_path_set_contains(&changes_tree()->toggled, string_literal("docs/deep")));

    // Escape gives the focus back; the files tree is as it was.
    press_key(Key::K, MODIFIER_SHIFT | MODIFIER_COMMAND);
    press_key(Key::Escape, 0);
    CHECK(app.focus == Focus::EditorArea && panel()->shown_tree == SidePanelTreeKind::Changes);
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    model_reset();
    model_read_changes();
    CHECK(panel()->shown_tree == SidePanelTreeKind::Files && app.focus == Focus::SidePanel);
    app_end();
}

static String written_session(Arena *arena) {
    StringBuilder text = string_builder_create(SESSION_PART_TEXT_SIZE_LIMIT, arena);
    side_panel_append_session_text(&app, app.active_project_index, &text);
    CHECK(!text.is_truncated);
    return string_builder_string(&text);
}

static uint64_t session_file_serial_number() {
    struct stat status;
    if (stat(test_c_string(test_user_path(&files, "state/session")), &status) != 0) return 0;
    return (uint64_t)status.st_ino;
}

// What the session keeps of both trees and of the base comes back in the next run of the
// application, and that run finds nothing to write.
static void test_session() {
    make_repository("session");
    make_changes();
    make_directory("many");
    run_in_project("git tag v1 HEAD~1 && for n in $(seq -w 1 60); do echo x > many/file_$n.txt; done");
    begin_repository(1400, 700, 2.0f);
    refresh_changes();
    CHECK(string_equals(written_session(&files.arena), {}));
    uint32_t project_index = app.active_project_index;
    static ProjectGitBaseChoice choice;
    choice = {};
    choice.kind = ProjectGitBaseKind::RefTip;
    choice.ref_kind = GitRefKind::Tag;
    memcpy(choice.ref_name, "v1", 2);
    choice.ref_name_size = 2;
    CHECK(project_git_set_base_choice(&app, project_index, &choice));
    app_run_until_idle(&app);
    press_row(row_of(SidePanelTreeKind::Files, "src"));
    press_row(row_of(SidePanelTreeKind::Files, "src/app"));
    press_row(row_of(SidePanelTreeKind::Files, "src/app/app.h"));
    press_key(Key::K, MODIFIER_SHIFT | MODIFIER_COMMAND);
    model_reset();
    refresh_changes();
    CHECK(model_change_count == 67 && changes_equal_model());
    scroll_list(-100.0f * app.ui.metrics.row_height);
    press_row(changes_row("src/app"));
    toggle_in_model("src/app");
    scroll_list(100.0f * app.ui.metrics.row_height);
    press_row(changes_row("docs/deep/er"));
    toggle_in_model("docs/deep/er");
    scroll_list(-25.0f * app.ui.metrics.row_height - 3.0f);
    press_row(changes_row("many/file_30.txt"));
    tab_keep(&app, app_active_tab(&app));
    press_key(Key::K, MODIFIER_SHIFT | MODIFIER_COMMAND);
    press_key(Key::Up, 0);
    CHECK(changes_selected_is("many/file_29.txt") && active_file_is("file_29.txt") && app.focus == Focus::SidePanel);
    // The selected row is not the row of the active file: both come back.
    press_key(Key::Tab, MODIFIER_CONTROL | MODIFIER_SHIFT);
    CHECK(changes_equal_model() && changes_selected_is("many/file_29.txt") && active_file_is("file_30.txt"));
    CHECK(changes_tree()->scroll_y == 25.0 * app.ui.metrics.row_height + 3.0);
    const char *const saved_text = "tree = changes\n"
                                   "files.selected = src/app/app.h\n"
                                   "changes.selected = many/file_29.txt\n"
                                   "changes.top = many/file_23.txt\n"
                                   "changes.collapsed = src/app\n"
                                   "changes.collapsed = docs/deep/er\n"
                                   "files.expanded = src\n"
                                   "files.expanded = src/app\n";
    String saved = written_session(&files.arena);
    CHECK(string_equals(saved, string_from_c_string(saved_text)));
    uint32_t selected_row = changes_tree()->selected_row;
    uint32_t row_count = changes_model_row_count;
    app_end();
    uint64_t serial_number = session_file_serial_number();
    CHECK(serial_number != 0);

    app_begin_again(1400, 700, 2.0f, nullptr, 0);
    CHECK(app.project_count == 1 && string_equals(project_path(&app, app.active_project_index), project_directory));
    project_index = app.active_project_index;
    const ProjectGit *git = &app.projects[project_index].git;
    CHECK(git->base_choice.kind == ProjectGitBaseKind::RefTip && git->base_choice.ref_kind == GitRefKind::Tag);
    CHECK(string_equals({git->base_choice.ref_name, git->base_choice.ref_name_size}, string_literal("v1")));
    CHECK(git->base_state == ProjectGitBaseState::Resolved && git->has_base_commit);
    CHECK(panel()->shown_tree == SidePanelTreeKind::Changes && active_file_is("file_30.txt"));
    CHECK(changes_equal_model() && changes_model_row_count == row_count && changes_tree()->selected_row == selected_row);
    CHECK(changes_selected_is("many/file_29.txt") && changes_row("src/app/untracked.cpp") == INVALID_INDEX);
    // The row at the top comes back; the pixels of it that were scrolled out do not.
    CHECK(changes_tree()->scroll_y == 25.0 * app.ui.metrics.row_height);
    CHECK(button_has_label(base_button_rectangle(), "base: v1"));
    CHECK(string_equals(written_session(&files.arena), saved));
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    model_reset();
    model_expand(string_literal("src"));
    model_expand(string_literal("src/app"));
    refresh_changes();
    CHECK(panel_equals_model() && files_tree()->selected_row == row_of(SidePanelTreeKind::Files, "src/app/app.h"));
    press_key(Key::K, MODIFIER_SHIFT | MODIFIER_COMMAND);
    press_key(Key::Escape, 0);
    CHECK(string_equals(written_session(&files.arena), saved));
    app_end();
    CHECK(session_file_serial_number() == serial_number);

    // Lines of the changes tree that name nothing are harmless, and bytes that are no text come back.
    app_begin_again(1400, 700, 2.0f, nullptr, 0);
    side_panel_restore_session_text(&app, app.active_project_index,
                                    string_literal("tree = changes\nchanges.selected = gone/file\nchanges.top = gone\n"
                                                   "changes.collapsed = %FF%00/%e9\nchanges.collapsed = \n"
                                                   "changes.collapsed = many\n"));
    // What a text names joins what the panel has: here what the session file gave it.
    model_reset();
    model_expand(string_literal("many"));
    model_expand(string_literal("src/app"));
    model_expand(string_literal("docs/deep/er"));
    refresh_changes();
    // A row at the top that is gone leaves the list where it was, as far as the fewer rows allow.
    CHECK(changes_equal_model() && changes_tree()->selected_row == INVALID_INDEX);
    CHECK(changes_tree()->scroll_y < app.ui.metrics.row_height);
    CHECK(side_panel_path_set_contains(&changes_tree()->toggled, string_literal("\xFF\0/\xE9")));
    CHECK(string_find(written_session(&files.arena), string_literal("changes.collapsed = %FF%00/%E9\n"), 0) !=
          INVALID_OFFSET);
    app_end();
}

static uint32_t used_list_count() {
    uint32_t count = 0;
    for (uint32_t index = 0; index < PROJECT_GIT_CHANGED_LIST_LIMIT; index += 1) {
        count += app.git_tables.changed_lists[index].is_used ? 1 : 0;
    }
    return count;
}

// Two repositories: each project has its own changes tree, with its own collapsed directories,
// selected row and place; a tree that is not shown gives up rows that are out of date, and a
// project that is closed gives back the list its tree held.
static void test_several_projects() {
    make_repository("first");
    make_changes();
    String first_directory = project_directory;
    make_repository("second");
    make_file("src/main.cpp", "int main() { return 2; }\n");
    make_file("src/app/more.cpp", "// more\n");
    String second_directory = project_directory;
    String paths[] = {first_directory, second_directory};
    app_begin(1400, 1200, 2.0f, paths, 2);
    uint32_t first = app.project_order[0];
    uint32_t second = app.project_order[1];
    CHECK(app.active_project_index == second);
    model_reset();
    refresh();
    press_key(Key::K, MODIFIER_SHIFT | MODIFIER_COMMAND);
    CHECK(changes_equal_model() && changes_model_row_count == 4 && used_list_count() == 2);
    CHECK(button_has_label(changes_button_rectangle(), "Changes 2"));
    press_row(changes_row("src/app"));
    toggle_in_model("src/app");
    CHECK(changes_equal_model() && changes_model_row_count == 3 && changes_selected_is("src/app"));

    // The other project still shows its files; its changes tree has rows when it is shown.
    press_key(Key::Digit1, MODIFIER_COMMAND);
    project_directory = first_directory;
    CHECK(app.active_project_index == first && panel()->shown_tree == SidePanelTreeKind::Files);
    CHECK(!changes_tree()->has_shown_rows);
    press_key(Key::K, MODIFIER_SHIFT | MODIFIER_COMMAND);
    model_reset();
    refresh_changes();
    CHECK(changes_equal_model() && changes_model_row_count == 12 && changes_selected_is("docs/deep/er"));
    CHECK(button_has_label(changes_button_rectangle(), "Changes 7") && used_list_count() == 2);
    press_row(changes_row("docs/deep/er"));
    toggle_in_model("docs/deep/er");
    press_key(Key::Down, 0);
    CHECK(changes_equal_model() && changes_model_row_count == 11 && changes_selected_is("generated/"));

    // While the first project is not shown its changed files change: the rows it showed are given
    // up, and the ones it shows next are those of the list of then, with what the user left.
    press_key(Key::Digit2, MODIFIER_COMMAND);
    project_directory = second_directory;
    model_reset();
    model_expand(string_literal("src/app"));
    refresh();
    CHECK(app.active_project_index == second && panel()->shown_tree == SidePanelTreeKind::Changes);
    CHECK(changes_equal_model() && changes_model_row_count == 3 && changes_selected_is("src/app"));
    const SidePanelTree *first_tree = &app.projects[first].side_panel.trees[(uint32_t)SidePanelTreeKind::Changes];
    CHECK(first_tree->has_shown_rows && first_tree->shown_changes != nullptr);
    CHECK(test_file_write(join(first_directory, "docs/guide.md"), string_literal("guide, changed\n")));
    project_git_request_changed_files(&app, first);
    app_run_until_idle(&app);
    CHECK(!first_tree->has_shown_rows && first_tree->shown_changes == nullptr && used_list_count() == 2);
    press_key(Key::Digit1, MODIFIER_COMMAND);
    project_directory = first_directory;
    model_reset();
    model_expand(string_literal("docs/deep/er"));
    refresh_changes();
    CHECK(changes_equal_model() && changes_model_row_count == 13 && changes_selected_is("generated/"));
    CHECK(changes_row("docs/guide.md") != INVALID_INDEX && changes_row("docs/deep/er/notes.md") == INVALID_INDEX);

    // Closed while its tree holds the list it shows.
    CHECK(changes_tree()->shown_changes != nullptr && used_list_count() == 2);
    CHECK(project_close(&app, first));
    app_run_until_idle(&app);
    project_directory = second_directory;
    model_reset();
    model_expand(string_literal("src/app"));
    refresh();
    CHECK(app.project_count == 1 && used_list_count() == 1 && changes_equal_model() && changes_model_row_count == 3);
    app_end();
}

static void write_settings(const char *text) {
    String directory = {};
    CHECK(user_directory_path(UserDirectory::Settings, &files.arena, &directory) == FileResult::Ok);
    test_git_run(&files.arena, files.directory, "mkdir -p '%s'", (const char *)directory.data);
    CHECK(test_file_write(path_join(directory, string_literal("settings"), &files.arena), string_from_c_string(text)));
}

static void save_named_frame(const char *what, const char *theme, uint32_t scale) {
    char name[96];
    snprintf(name, sizeof(name), "side_panel_%s_%s_%ux", what, theme, scale);
    run_idle();
    save_frame(name);
}

// Frames for the eye: both themes, both scales, a narrow and a wide panel, both trees of a
// project with every kind of change, the focus in each, and the lines that stand for no rows.
static void test_pictures() {
    make_repository("pictures");
    make_changes();
    make_directory("build");
    make_file("build/cx", "binary\n");
    String clean_directory = project_directory;
    String plain_directory = test_path(&files, "plain");
    CHECK(mkdir(test_c_string(plain_directory), 0755) == 0);
    CHECK(test_file_write(join(plain_directory, "notes.txt"), string_literal("notes\n")));
    const char *const themes[] = {"dark", "light"};
    for (uint32_t theme = 0; theme < 2; theme += 1) {
        write_settings(theme == 0 ? "theme = dark\n" : "theme = light\n");
        for (uint32_t scale = 1; scale <= 2; scale += 1) {
            begin_repository(640 * scale, 480 * scale, (float)scale);
            CHECK(app.theme.is_dark == (theme == 0));
            expand("src");
            expand("src/app");
            expand("docs");
            refresh_changes();
            press_row(row_of(SidePanelTreeKind::Files, "src/main.cpp"));
            model_reset();
            model_expand(string_literal("src"));
            model_expand(string_literal("src/app"));
            model_expand(string_literal("docs"));
            refresh_changes();
            CHECK(panel_equals_model());
            save_named_frame("changed_files", themes[theme], scale);
            press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
            press_key(Key::Up, 0);
            save_named_frame("changed_files_focus", themes[theme], scale);
            press_key(Key::K, MODIFIER_SHIFT | MODIFIER_COMMAND);
            model_reset();
            refresh_changes();
            CHECK(changes_equal_model());
            save_named_frame("changes_tree_focus", themes[theme], scale);
            press_key(Key::Escape, 0);
            send_pointer(PlatformEventKind::PointerMove, 60.0f * (float)scale, 230.0f * (float)scale);
            save_named_frame("changes_tree", themes[theme], scale);
            app.side_panel_cell_count = 16;
            CHECK(changes_equal_model());
            save_named_frame("changes_tree_narrow", themes[theme], scale);
            press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
            press_key(Key::Escape, 0);
            save_named_frame("changed_files_narrow", themes[theme], scale);
            app.side_panel_cell_count = 60;
            save_named_frame("changed_files_wide", themes[theme], scale);
            press_key(Key::K, MODIFIER_SHIFT | MODIFIER_COMMAND);
            save_named_frame("changes_tree_wide", themes[theme], scale);
            app_end();

            app_begin(640 * scale, 480 * scale, (float)scale, &plain_directory, 1);
            press_key(Key::K, MODIFIER_SHIFT | MODIFIER_COMMAND);
            run_idle();
            CHECK(list_says("no repository") && base_button_rectangle().height == 0.0f);
            save_named_frame("changes_no_repository", themes[theme], scale);
            app_end();
        }
    }
    // Nothing changed: the same repository with everything committed.
    project_directory = clean_directory;
    run_in_project("git add -A && git commit -q -m all");
    for (uint32_t theme = 0; theme < 2; theme += 1) {
        write_settings(theme == 0 ? "theme = dark\n" : "theme = light\n");
        begin_repository(640 * (theme + 1), 480 * (theme + 1), (float)(theme + 1));
        press_key(Key::K, MODIFIER_SHIFT | MODIFIER_COMMAND);
        refresh();
        run_idle();
        CHECK(model_change_count == 0 && list_says("no changed files"));
        CHECK(button_has_label(changes_button_rectangle(), "Changes 0") &&
              button_has_label(base_button_rectangle(), "base: HEAD"));
        save_named_frame("changes_empty", themes[theme], theme + 1);
        app_end();
    }
    write_settings("");
}

int main() {
    app_tests_begin();
    test_git_environment_set(files.user_directory);
    test_file_colors();
    test_changes_tree();
    test_session();
    test_several_projects();
    test_pictures();
    test_files_end(&files);
    return test_finish("app_side_panel_changes");
}
