#include "test_app_project_git_model.h"

// The tab of a removed file shows the lines of the base as ghost rows of an empty document, and no
// key of the key table, no text and no save changes the document, makes a file or leaves the tab
// with anything else to show.

static String removed_directory;
static uint32_t removed_tab_index;
static const char *REMOVED_NAME = "gone/old.txt";

// True when the tab is what it was when it was opened.
static bool tab_is_untouched(const char *step) {
    const Tab *tab = &app.tabs[removed_tab_index];
    const AppDocument *entry = &app.documents[tab->document_index];
    uint64_t used_size = git_arena.used_size;
    String base_text = base_file_bytes(removed_directory, "HEAD", REMOVED_NAME);
    ModelLines base_lines = model_lines(base_text);
    const char *problem = nullptr;
    if (!tab->is_used || !entry->is_used || !entry->is_loaded) {
        problem = "the tab or its document is gone";
    } else if (!entry->is_removed_file || !entry->is_read_only) {
        problem = "the document is no longer that of a removed file";
    } else if (entry->document.size != 0 || app_document_is_unsaved(&app, tab->document_index)) {
        problem = "the document was changed";
    } else if (!string_equals(app_document_path(&app, tab->document_index), path_in(removed_directory, REMOVED_NAME))) {
        problem = "the document has another path";
    } else if (test_path_exists(path_in(removed_directory, REMOVED_NAME)) ||
               test_path_exists(path_in(removed_directory, "gone"))) {
        problem = "a file was made";
    } else if (tab->diff.base_kind != DiffBaseKind::Present || !tab->diff.has_hunks || tab->diff.hunks.count != 1) {
        problem = "the tab does not have its one hunk";
    } else if (tab->diff.hunks.items[0].document_line_count != 0 ||
               tab->diff.hunks.items[0].base_line_count != base_lines.count) {
        problem = "the hunk is not all lines of the base";
    } else if (!tab_matches_base(removed_tab_index, removed_directory, "HEAD", REMOVED_NAME)) {
        problem = "the base is not that of git";
    }
    arena_rewind(&git_arena, used_size);
    if (problem != nullptr) fprintf(stderr, "after %s: %s\n", step, problem);
    return problem == nullptr;
}

static bool command_leaves_the_tab(Command command) {
    switch (command) {
    case Command::CloseTab:
    case Command::CloseProject:
    case Command::Open:
    case Command::AddProject:
    case Command::NewDocument:
    case Command::NextTab:
    case Command::PreviousTab:
    case Command::OpenSettings:
    case Command::SelectProject1:
    case Command::SelectProject2:
    case Command::SelectProject3:
    case Command::SelectProject4:
    case Command::SelectProject5:
    case Command::SelectProject6:
    case Command::SelectProject7:
    case Command::SelectProject8:
    case Command::SelectProject9: return true;
    default: return false;
    }
}

static void press_key(Key key, uint8_t modifiers) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::KeyPress;
    event.key = key;
    event.modifiers = modifiers;
    if (app_event_capacity(&app) == 0) app_run_frame(&app, nullptr, 0);
    app_run_frame(&app, &event, 1);
    app_run_until_idle(&app);
}

static void test_no_key_changes_it() {
    String directory = repository_create("removed", "");
    removed_directory = directory;
    CHECK(mkdir(test_c_string(path_in(directory, "gone")), 0755) == 0);
    write_file(directory, REMOVED_NAME, "one\ntwo\nthree\nfour\n");
    write_file(directory, "kept.txt", "kept\n");
    commit_all(directory, "first");
    git(directory, "rm -r gone");
    String save_as_path = path_in(directory, "saved-as.txt");

    app_begin(1000, 500, 1.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    project_git_request_changed_files(&app, project_index);
    notice();
    CHECK(changed_files_equal_status(project_index, directory, "."));
    ProjectGitChangedFiles changed_files = project_git_changed_files(&app, project_index);
    uint32_t changed_file_index = INVALID_INDEX;
    for (uint32_t index = 0; index < changed_files.count; index += 1) {
        if (string_equals(changed_files.items[index].path, string_from_c_string(REMOVED_NAME))) changed_file_index = index;
    }
    CHECK(changed_file_index != INVALID_INDEX && changed_files.items[changed_file_index].kind == GitChangeKind::Removed);
    CHECK(project_git_open_changed_file(&app, project_index, changed_file_index, false));
    app_run_until_idle(&app);
    removed_tab_index = app_active_tab(&app);
    CHECK(removed_tab_index != INVALID_INDEX && tab_is_untouched("opening"));
    // The status line counts the lines as removed.
    app.is_draw_needed = true;
    app_run_frame(&app, nullptr, 0);
    CHECK(status_has_item("+0") && status_has_item(" ~0") && status_has_item(" -4"));

    CHECK(platform_write_clipboard_text(string_literal("pasted\ntext\n")) == ClipboardResult::Ok);
    uint32_t binding_count = 0;
    const KeyBinding *bindings = command_key_bindings(&binding_count);
    uint32_t pressed_count = 0;
    for (uint32_t index = 0; index < binding_count; index += 1) {
        const KeyBinding *binding = &bindings[index];
        if (command_leaves_the_tab(binding->command)) continue;
        // Whatever panel asks for a path gets one: nothing may be written there.
        char script[4200];
        snprintf(script, sizeof(script), "choose %.*s", (int)save_as_path.size, (const char *)save_as_path.data);
        CHECK(run(script));
        press_key(binding->key, binding->modifiers);
        pressed_count += 1;
        // A popup or a panel that took the focus gives it back.
        if (app.git_tables.base_picker.is_open || app.focus != Focus::EditorArea) press_key(Key::Escape, 0);
        if (app.focus != Focus::EditorArea) app.focus = Focus::EditorArea;
        String name = command_name(binding->command);
        char step[128];
        snprintf(step, sizeof(step), "the key of %.*s", (int)name.size, (const char *)name.data);
        bool is_untouched = app_active_tab(&app) == removed_tab_index && tab_is_untouched(step);
        CHECK(is_untouched);
        CHECK(!test_path_exists(save_as_path));
        if (!is_untouched) break;
    }
    CHECK(pressed_count > 60);

    // Text, and text of an input method.
    CHECK(run("text typed\nwait") && tab_is_untouched("typed text"));
    CHECK(message_is("old.txt is removed from disk: what is shown is the file as the base has it"));
    PlatformEvent composition = {};
    composition.kind = PlatformEventKind::TextComposition;
    composition.text = string_literal("ka");
    app_run_frame(&app, &composition, 1);
    app_run_until_idle(&app);
    CHECK(tab_is_untouched("a composition"));
    composition.text = {};
    app_run_frame(&app, &composition, 1);
    CHECK(run("text \xE3\x81\x8B\nwait") && tab_is_untouched("committed text of an input method"));

    // Saving, at its path and at another one.
    CHECK(run("key Command+S\nwait") && tab_is_untouched("save"));
    CHECK(message_is("old.txt is removed from disk: there is nothing to save"));
    char script[4200];
    snprintf(script, sizeof(script), "choose %.*s\nkey Shift+Command+S\nwait", (int)save_as_path.size,
             (const char *)save_as_path.data);
    CHECK(run(script) && tab_is_untouched("save as"));
    CHECK(!test_path_exists(save_as_path));
    CHECK(message_is("old.txt is removed from disk: there is nothing to save"));

    // The changed files still are what git lists, and closing the tab asks nothing.
    project_git_request_changed_files(&app, project_index);
    notice();
    CHECK(changed_files_equal_status(project_index, directory, "."));
    CHECK(tab_close(&app, removed_tab_index));
    app_run_until_idle(&app);
    CHECK(!app.question.is_open && used_diff_base_count() == 0 && used_document_count() == 0);
    app_end();
    end_test("no_key_changes_it");
}

int main() {
    project_git_tests_begin();
    test_no_key_changes_it();
    project_git_tests_end();
    return test_finish("app_project_git_removed_file");
}
