#include "test_app_project_git_fixture.h"

// What the system itself reports to the watches of the application, end to end, once for every part
// that follows a watch: the settings, an open document, the git state through the watch of the
// project and through the watches of its own. The files of a project have
// tests/test_app_project_files_watch.cpp. Every other test of the application has silent watches
// and reports its changes itself.
//
// The system answers a busy machine late, so nothing here is judged by the clock: each test waits
// first until its watch reports a change the test makes for that purpose, then makes the change it
// is about and waits for what the application must do with it, for TEST_PATIENCE_SECONDS at most.
// No event is made up: what the application shows it learned from the system.

static void test_settings_file() {
    String path = path_in(files.directory, "plain.txt");
    CHECK(test_file_write(path, string_literal("text\n")));
    String settings_directory = {};
    String resolved_directory = {};
    CHECK(user_directory_path(UserDirectory::Settings, &git_arena, &settings_directory) == FileResult::Ok);
    String settings_path = path_in(settings_directory, "settings");
    CHECK(file_write_all(settings_path, string_literal("tab_width = 3\n")) == FileResult::Ok);
    CHECK(file_path_resolve(settings_directory, &git_arena, &resolved_directory) == FileResult::Ok);
    app_begin(800, 480, 1.0f, &path, 1);
    CHECK(app.settings_watch_id != INVALID_INDEX && app.settings.tab_width == 3 && app.theme.is_dark);
    CHECK(app_system_watch_settle(app.settings_watch_id, resolved_directory));
    CHECK(app.settings.tab_width == 3 && app.theme.is_dark);

    CHECK(file_write_all(settings_path, string_literal("tab_width = 7\ntheme = light\n")) == FileResult::Ok);
    uint64_t start = time_now_nanoseconds();
    while (app.settings.tab_width != 7 && test_seconds_since(start) < TEST_PATIENCE_SECONDS) app_run_platform_frame(0.05);
    printf("  the settings file is read again %.0f ms after it was written\n", test_seconds_since(start) * 1e3);
    CHECK(app.settings.tab_width == 7 && !app.theme.is_dark);
    CHECK(file_write_all(settings_path, string_literal("")) == FileResult::Ok);
    app_end();
}

static void test_open_document() {
    String directory = {};
    git(files.directory, "mkdir -p reloaded/sub && printf 'as loaded\\n' > reloaded/sub/notes.txt");
    CHECK(file_path_resolve(path_in(files.directory, "reloaded"), &git_arena, &directory) == FileResult::Ok);
    String path = path_in(directory, "sub/notes.txt");
    app_begin(800, 480, 1.0f, &directory, 1);
    open_path(path);
    uint32_t project_index = project_of(directory);
    uint32_t document_index = active_document();
    CHECK(project_index != INVALID_INDEX && document_index != INVALID_INDEX && active_file_is("notes.txt"));
    const AppDocument *entry = &app.documents[document_index];
    app_watch_settle(project_index);
    CHECK(string_equals(document_bytes(&entry->document, &git_arena), string_literal("as loaded\n")));
    uint32_t generation = entry->generation;

    CHECK(test_file_write(path, string_literal("rewritten behind the editor\n")));
    uint64_t start = time_now_nanoseconds();
    while (entry->generation == generation && test_seconds_since(start) < TEST_PATIENCE_SECONDS)
        app_run_platform_frame(0.05);
    printf("  an open document is reloaded %.0f ms after its file was written\n", test_seconds_since(start) * 1e3);
    app_run_until_idle(&app);
    CHECK(entry->generation == generation + 1);
    CHECK(string_equals(document_bytes(&entry->document, &git_arena), string_literal("rewritten behind the editor\n")));
    CHECK(message_is("reloaded notes.txt: it changed on disk"));

    // The editor's own save is reported by the system like any other change: when all of it has
    // arrived, the document is the one that was saved, not one that was reloaded.
    generation = entry->generation;
    CHECK(run("text typed \nkey Command+S\nwait") && message_is("saved notes.txt"));
    app_watch_settle(project_index);
    CHECK(entry->generation == generation && message_is("saved notes.txt") &&
          !app_document_is_unsaved(&app, document_index));
    CHECK(test_file_equals(path, string_literal("typed rewritten behind the editor\n")));
    app_end();
}

// The git directory lies in the project's directory, where the project's watch covers it, or
// above it, where the git state has watches of its own.
static void test_commit(bool is_git_directory_in_project) {
    String top = repository_create(is_git_directory_in_project ? "commit-inside" : "commit-above", "");
    git(top, "mkdir sub && printf 'one\\n' > sub/notes.txt");
    commit_all(top, "first");
    String directory = is_git_directory_in_project ? top : path_in(top, "sub");
    app_begin(800, 480, 1.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    CHECK(project_index != INVALID_INDEX);
    const ProjectGit *project_git = &app.projects[project_index].git;
    CHECK(base_commit_is(project_index, top, "HEAD"));
    bool has_own_watch = project_git->watch_ids[0] != INVALID_INDEX;
    CHECK(has_own_watch == !is_git_directory_in_project && project_git->watch_ids[1] == INVALID_INDEX);
    CHECK(message_is(""));
    app_watch_settle(project_index);
    if (has_own_watch) CHECK(app_system_watch_settle(project_git->watch_ids[0], path_in(top, ".git")));
    CHECK(base_commit_is(project_index, top, "HEAD"));

    // A file of the work tree is written: the list of changed files follows.
    CHECK(wait_for_changed_count(project_index, 0));
    git(top, "printf 'two\\n' >> sub/notes.txt");
    uint64_t start = time_now_nanoseconds();
    CHECK(wait_for_changed_count(project_index, 1));
    printf("  a changed file is listed %.0f ms after it was written\n", test_seconds_since(start) * 1e3);
    if (is_git_directory_in_project) CHECK(changed_files_equal_status(project_index, top, "."));

    // A commit beside the editor: the base follows, and the file no longer differs from it.
    commit_all(top, "second");
    start = time_now_nanoseconds();
    while (!base_commit_is(project_index, top, "HEAD") && test_seconds_since(start) < TEST_PATIENCE_SECONDS) pump_events(50);
    printf("  a commit is noticed %.0f ms after it was made (git directory %s the project)\n",
           test_seconds_since(start) * 1e3, is_git_directory_in_project ? "in" : "above");
    CHECK(base_commit_is(project_index, top, "HEAD") && base_files_are(project_index, top, "HEAD"));
    CHECK(wait_for_changed_count(project_index, 0));
    app_end();
}

int main() {
    project_git_tests_begin();
    app_tests_watch_with_system();
    test_settings_file();
    end_test("settings_file");
    test_open_document();
    end_test("open_document");
    test_commit(true);
    end_test("commit, git directory in the project");
    test_commit(false);
    end_test("commit, git directory above the project");
    project_git_tests_end();
    return test_finish("app_system_watches");
}
