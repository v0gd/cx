#include "test_app_project_git_fixture.h"

// The changed files of a project against the git program: `git status` for the base HEAD,
// `git diff --name-status` and the untracked files for another base.

// Every way a file can differ from HEAD, in one work tree.
static String repository_with_changes(const char *name) {
    String directory = repository_create(name, "");
    git(directory, "mkdir -p src docs/deep build");
    write_file(directory, ".gitignore", "build/\n*.log\n");
    write_file(directory, "modified.txt", "one\ntwo\n");
    write_file(directory, "staged.txt", "one\ntwo\n");
    write_file(directory, "gone.txt", "gone\n");
    write_file(directory, "removed.txt", "removed\n");
    write_file(directory, "old-name.txt", "this file gets another name\nand keeps its content\n");
    write_file(directory, "becomes-directory", "a file\n");
    write_file(directory, "touched.txt", "touched\n");
    write_file(directory, "unchanged.txt", "unchanged\n");
    write_file(directory, "src/main.c", "int main() { return 0; }\n");
    write_file(directory, "docs/deep/notes.md", "notes\n");
    commit_all(directory, "first");

    write_file(directory, "modified.txt", "one\ntwo\nthree\n");
    write_file(directory, "staged.txt", "one\nTWO\n");
    git(directory, "git add staged.txt");
    write_file(directory, "added.txt", "added to the index\n");
    git(directory, "git add added.txt");
    write_file(directory, "untracked.txt", "untracked\n");
    write_file(directory, "docs/deep/untracked.md", "untracked\n");
    git(directory, "rm gone.txt && git rm -q removed.txt && git mv old-name.txt new-name.txt");
    git(directory, "rm becomes-directory && mkdir becomes-directory");
    write_file(directory, "becomes-directory/inside.txt", "inside\n");
    write_file(directory, "build/output.o", "ignored\n");
    write_file(directory, "debug.log", "ignored\n");
    write_file(directory, "src/main.c", "int main() { return 1; }\n");
    git(directory, "touch -t 203001010000 touched.txt");
    return directory;
}

static void test_status_kinds() {
    String directory = repository_with_changes("kinds");
    app_begin(800, 480, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    const ProjectGit *project_git = &app.projects[project_index].git;
    ProjectGitChangedFiles shown = project_git_changed_files(&app, project_index);
    CHECK(shown.generation != 0 && !shown.is_listing && !shown.is_truncated && shown.directory_path.size == 0);
    CHECK(shown.count == 12 && shown.unverified_count == 0 && project_git->list_run_count >= 1);
    CHECK(changed_files_equal_status(project_index, directory, "."));
    CHECK(changed_files_equal_diff(project_index, directory, "HEAD", "."));
    CHECK(used_changed_list_count() == 1 && message_is(""));

    // A run that finds the same list keeps the list and its generation. There may be more runs
    // than the one asked for: `git status` above wrote the index, and the watch tells when it likes.
    uint64_t run_count = project_git->list_run_count;
    project_git_request_changed_files(&app, project_index);
    CHECK(project_git_changed_files(&app, project_index).is_listing);
    app_run_until_idle(&app);
    CHECK(project_git->list_run_count > run_count &&
          project_git_changed_files(&app, project_index).generation == shown.generation);
    CHECK(used_changed_list_count() == 1);
    app_end();
    CHECK(used_changed_list_count() == 0);
}

// What starts a run: a save, a change in the work tree, a change of the git index, a new base.
static void test_runs_again() {
    String directory = repository_with_changes("again");
    app_begin(800, 480, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    const ProjectGit *project_git = &app.projects[project_index].git;
    uint64_t generation = project_git_changed_files(&app, project_index).generation;
    uint64_t run_count = project_git->list_run_count;

    // The editor saves a file that was unchanged.
    open_file(directory, "unchanged.txt");
    CHECK(run("text changed \nkey Command+S"));
    for (uint32_t frame = 0; frame < 1000 && project_git->list_run_count == run_count; frame += 1) {
        static PlatformEvent events[8];
        uint32_t event_count = app.jobs.started_count > 0 ? platform_wait_events(events, 8, 0.05) : 0;
        app_run_frame(&app, events, event_count);
    }
    CHECK(project_git->list_run_count == run_count + 1);
    CHECK(project_git_changed_files(&app, project_index).generation > generation &&
          project_git_changed_files(&app, project_index).count == 13);
    app_run_until_idle(&app);
    CHECK(changed_files_equal_status(project_index, directory, "."));
    generation = project_git_changed_files(&app, project_index).generation;

    // A file written beside the editor: the watch of the project tells.
    write_file(directory, "src/new.c", "new\n");
    app_report_change(path_in(directory, "src/new.c"));
    CHECK(wait_for_changed_count(project_index, 14) &&
          project_git_changed_files(&app, project_index).generation > generation);
    CHECK(changed_files_equal_status(project_index, directory, "."));
    generation = project_git_changed_files(&app, project_index).generation;

    // git writes its index: a check finds another fingerprint. The watches are silent, so the
    // focus alone tells of it.
    git(directory, "git add src/new.c && git rm -q --cached added.txt");
    notice();
    CHECK(project_git_changed_files(&app, project_index).generation > generation);
    CHECK(changed_files_equal_status(project_index, directory, "."));
    generation = project_git_changed_files(&app, project_index).generation;

    // A commit: the base is resolved again, and the list is made against it.
    commit_all(directory, "second");
    notice();
    CHECK(base_commit_is(project_index, directory, "HEAD") &&
          project_git_changed_files(&app, project_index).generation > generation);
    CHECK(project_git_changed_files(&app, project_index).count == 0 &&
          changed_files_equal_status(project_index, directory, "."));
    CHECK(used_changed_list_count() == 1);
    app_end();
}

// Another base: what `git diff <base>` reports, and the untracked files.
static void test_other_base() {
    String directory = repository_create("other-base", "");
    write_file(directory, "kept.txt", "kept\n");
    write_file(directory, "changes.txt", "first\n");
    write_file(directory, "leaves.txt", "leaves\n");
    commit_all(directory, "first");
    git(directory, "git tag v1 && git checkout -q -b topic");
    write_file(directory, "changes.txt", "second\n");
    write_file(directory, "arrives.txt", "arrives\n");
    git(directory, "git rm -q leaves.txt");
    commit_all(directory, "second");
    git(directory, "git checkout -q main");
    write_file(directory, "only-main.txt", "main\n");
    commit_all(directory, "on main");
    git(directory, "git checkout -q topic");
    write_file(directory, "kept.txt", "kept, edited\n");
    write_file(directory, "untracked.txt", "untracked\n");

    app_begin(800, 480, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    CHECK(changed_files_equal_status(project_index, directory, ".") &&
          project_git_changed_files(&app, project_index).count == 2);
    CHECK(choose_base(project_index, ProjectGitBaseKind::RefTip, GitRefKind::Tag, "v1"));
    CHECK(changed_files_equal_diff(project_index, directory, "v1", ".") &&
          project_git_changed_files(&app, project_index).count == 5);
    CHECK(choose_base(project_index, ProjectGitBaseKind::RefTip, GitRefKind::LocalBranch, "main"));
    CHECK(changed_files_equal_diff(project_index, directory, "main", ".") &&
          project_git_changed_files(&app, project_index).count == 6);
    CHECK(choose_base(project_index, ProjectGitBaseKind::MergeBase, GitRefKind::LocalBranch, "main"));
    CHECK(changed_files_equal_diff(project_index, directory, "v1", "."));

    // A base that is gone: no list, and the list comes back with a base.
    CHECK(choose_base(project_index, ProjectGitBaseKind::RefTip, GitRefKind::LocalBranch, "nowhere"));
    CHECK(project_git_changed_files(&app, project_index).generation == 0 &&
          !project_git_changed_files(&app, project_index).is_listing);
    CHECK(used_changed_list_count() == 0);
    CHECK(choose_base(project_index, ProjectGitBaseKind::Head, GitRefKind::LocalBranch, ""));
    CHECK(changed_files_equal_status(project_index, directory, "."));
    app_end();
}

// A list that is lent to a job stays as it is while the project shows the next one, and when the
// project is closed.
static void test_lent_list() {
    String directory = repository_with_changes("lent");
    app_begin(800, 480, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    const ProjectGitChangedList *lent = project_git_lend_changed_list(&app, project_index);
    CHECK(lent != nullptr && lent->count == 12 &&
          lent->generation == project_git_changed_files(&app, project_index).generation);
    String first_path = string_copy(lent->items[0].path, &git_arena);
    write_file(directory, "another.txt", "another\n");
    project_git_request_changed_files(&app, project_index);
    app_run_until_idle(&app);
    CHECK(project_git_changed_files(&app, project_index).count == 13 && used_changed_list_count() == 2);
    CHECK(lent->count == 12 && string_equals(lent->items[0].path, first_path));
    const ProjectGitChangedList *lent_again = project_git_lend_changed_list(&app, project_index);
    CHECK(lent_again != lent && lent_again->count == 13);
    project_git_return_changed_list(&app, lent);
    CHECK(used_changed_list_count() == 1);
    CHECK(project_close(&app, project_index));
    app_run_until_idle(&app);
    CHECK(used_changed_list_count() == 1 && lent_again->count == 13 && lent_again->items[12].path.size > 0);
    project_git_return_changed_list(&app, lent_again);
    CHECK(used_changed_list_count() == 0);
    app_end();
}

// A repository without a commit: everything is added or untracked.
static void test_no_commit() {
    String directory = repository_create("no-commit", "");
    write_file(directory, "added.txt", "added\n");
    write_file(directory, "untracked.txt", "untracked\n");
    git(directory, "git add added.txt");
    app_begin(800, 480, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    CHECK(changed_files_equal_status(project_index, directory, ".") &&
          project_git_changed_files(&app, project_index).count == 2);
    app_end();
}

// The project is a directory below the top of the work tree: only what lies at or below it is
// listed, with paths relative to the work tree.
static void test_below_top() {
    String top = repository_with_changes("below");
    String directory = path_in(top, "docs");
    write_file(top, "docs/readme.md", "readme\n");
    write_file(top, "docs/deep/notes.md", "notes, edited\n");
    app_begin(800, 480, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    ProjectGitChangedFiles shown = project_git_changed_files(&app, project_index);
    CHECK(shown.count == 3 && string_equals(shown.directory_path, string_literal("docs")));
    CHECK(changed_files_equal_status(project_index, top, "docs"));
    CHECK(changed_files_equal_diff(project_index, top, "HEAD", "docs"));

    // A change beside the project directory is none of the project's.
    uint64_t generation = shown.generation;
    write_file(top, "modified.txt", "one\n");
    write_file(top, "docs/deep/more.md", "more\n");
    // What the watch of the project reports is told here, without the wait for the system.
    platform_test_add_watch_change(app.projects[project_index].watch_id, string_literal("deep"), false);
    CHECK(wait_for_changed_count(project_index, 4) &&
          project_git_changed_files(&app, project_index).generation > generation);
    CHECK(changed_files_equal_status(project_index, top, "docs"));
    app_end();
}

// A submodule is one entry: modified when the commit that is checked in for it changed, and its
// files belong to another repository.
static void test_submodule() {
    String library = repository_create("library", "");
    write_file(library, "library.c", "library\n");
    commit_all(library, "library");
    String directory = repository_create("with-submodule", "");
    write_file(directory, "main.c", "main\n");
    commit_all(directory, "first");
    git(directory, "git -c protocol.file.allow=always submodule --quiet add ../library vendor/library");
    app_begin(800, 480, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    CHECK(project_git_changed_files(&app, project_index).count == 2 &&
          changed_files_equal_status(project_index, directory, "."));
    app_end();

    commit_all(directory, "with the library");
    write_file(directory, "vendor/library/library.c", "library, moved on\n");
    git(directory, "git -C vendor/library commit -q -a -m 'moved on' && git add vendor/library");
    write_file(directory, "main.c", "main, edited\n");
    app_begin(800, 480, 2.0f, &directory, 1);
    project_index = project_of(directory);
    CHECK(project_git_changed_files(&app, project_index).count == 2 &&
          changed_files_equal_status(project_index, directory, "."));
    CHECK(changed_files_equal_diff(project_index, directory, "HEAD", "."));
    app_end();
}

// A merge that stopped at a conflict.
static void test_conflict() {
    String directory = repository_create("conflict", "");
    write_file(directory, "both.txt", "first\n");
    write_file(directory, "calm.txt", "calm\n");
    commit_all(directory, "first");
    git(directory, "git checkout -q -b side");
    write_file(directory, "both.txt", "side\n");
    write_file(directory, "from-side.txt", "side\n");
    commit_all(directory, "side");
    git(directory, "git checkout -q main");
    write_file(directory, "both.txt", "main\n");
    commit_all(directory, "main");
    git(directory, "git merge -q side > /dev/null 2>&1 || true");
    app_begin(800, 480, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    ProjectGitChangedFiles shown = project_git_changed_files(&app, project_index);
    CHECK(shown.count == 2 && shown.items[0].kind == GitChangeKind::Conflicted);
    CHECK(changed_files_equal_status(project_index, directory, "."));
    app_end();
}

// A file that git checked out with "\r\n" from "\n" and that was touched since is not changed.
static void test_line_terminators() {
    String directory = repository_create("terminators", "");
    write_file(directory, "text.txt", "one\ntwo\nthree\n");
    write_file(directory, "other.txt", "one\n");
    commit_all(directory, "first");
    git(directory, "git config core.autocrlf true && rm text.txt other.txt && git checkout -q -- text.txt other.txt");
    CHECK(string_equals(git_bytes(directory, "cat text.txt", 1024), string_literal("one\r\ntwo\r\nthree\r\n")));
    git(directory, "touch -t 203001010000 text.txt");
    write_file(directory, "other.txt", "one\r\ntwo\r\n");
    app_begin(800, 480, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    ProjectGitChangedFiles shown = project_git_changed_files(&app, project_index);
    CHECK(shown.count == 1 && string_equals(shown.items[0].path, string_literal("other.txt")));
    CHECK(changed_files_equal_status(project_index, directory, "."));
    app_end();
}

static ProjectGitPathState path_state(uint32_t project_index, const char *relative_path) {
    uint64_t used_size = app.frame_arena.used_size;
    ProjectGitPathState state =
        project_git_path_state(&app, project_index, string_from_c_string(relative_path), &app.frame_arena);
    CHECK(app.frame_arena.used_size == used_size);
    return state;
}

static uint32_t changed_file_index(uint32_t project_index, const char *path) {
    ProjectGitChangedFiles shown = project_git_changed_files(&app, project_index);
    for (uint32_t index = 0; index < shown.count; index += 1) {
        if (string_equals(shown.items[index].path, string_from_c_string(path))) return index;
    }
    return INVALID_INDEX;
}

// How a path of the files tree differs from the base.
static void test_path_states() {
    String directory = repository_with_changes("states");
    git(directory, "mkdir many src-old && for i in $(seq 1 300); do echo $i > many/file-$i.txt; done");
    write_file(directory, "src-old/kept.c", "kept\n");
    git(directory, "git add src-old && git commit -q -m 'src-old' -- src-old");
    write_file(directory, "docs/caf\xC3\xA9.md", "precomposed\n");
    app_begin(800, 480, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    ProjectGitChangedFiles shown = project_git_changed_files(&app, project_index);
    uint32_t many_index = changed_file_index(project_index, "many/");
    CHECK(many_index != INVALID_INDEX && shown.items[many_index].is_directory &&
          shown.items[many_index].kind == GitChangeKind::Untracked);
    CHECK(path_state(project_index, "") == ProjectGitPathState::HoldsChanges);
    CHECK(path_state(project_index, "modified.txt") == ProjectGitPathState::Modified);
    CHECK(path_state(project_index, "staged.txt") == ProjectGitPathState::Modified);
    CHECK(path_state(project_index, "added.txt") == ProjectGitPathState::Added);
    CHECK(path_state(project_index, "untracked.txt") == ProjectGitPathState::Untracked);
    CHECK(path_state(project_index, "gone.txt") == ProjectGitPathState::Removed);
    CHECK(path_state(project_index, "unchanged.txt") == ProjectGitPathState::Unchanged);
    CHECK(path_state(project_index, "touched.txt") == ProjectGitPathState::Unchanged);
    CHECK(path_state(project_index, "src") == ProjectGitPathState::HoldsChanges);
    CHECK(path_state(project_index, "src/main.c") == ProjectGitPathState::Modified);
    CHECK(path_state(project_index, "src-old") == ProjectGitPathState::Unchanged);
    CHECK(path_state(project_index, "src-old/kept.c") == ProjectGitPathState::Unchanged);
    CHECK(path_state(project_index, "sr") == ProjectGitPathState::Unchanged);
    CHECK(path_state(project_index, "docs") == ProjectGitPathState::HoldsChanges);
    CHECK(path_state(project_index, "docs/deep") == ProjectGitPathState::HoldsChanges);
    CHECK(path_state(project_index, "docs/deep/untracked.md") == ProjectGitPathState::Untracked);
    CHECK(path_state(project_index, "docs/deep/notes.md") == ProjectGitPathState::Unchanged);
    // As the disk may spell the name: decomposed.
    CHECK(path_state(project_index, "docs/cafe\xCC\x81.md") == ProjectGitPathState::Untracked);
    CHECK(path_state(project_index, "becomes-directory") == ProjectGitPathState::Modified);
    CHECK(path_state(project_index, "becomes-directory/inside.txt") == ProjectGitPathState::Untracked);
    CHECK(path_state(project_index, "build") == ProjectGitPathState::Unchanged);
    CHECK(path_state(project_index, "build/output.o") == ProjectGitPathState::Unchanged);
    CHECK(path_state(project_index, "many") == ProjectGitPathState::Untracked);
    CHECK(path_state(project_index, "many/file-7.txt") == ProjectGitPathState::Untracked);
    CHECK(path_state(project_index, "many/deeper/still") == ProjectGitPathState::Untracked);
    CHECK(path_state(project_index, "man") == ProjectGitPathState::Unchanged);
    CHECK(path_state(project_index, "many.txt") == ProjectGitPathState::Unchanged);
    CHECK(path_state(project_index, "zzz/nothing") == ProjectGitPathState::Unchanged);
    app_end();

    String below = path_in(directory, "docs");
    app_begin(800, 480, 2.0f, &below, 1);
    project_index = project_of(below);
    CHECK(path_state(project_index, "") == ProjectGitPathState::HoldsChanges);
    CHECK(path_state(project_index, "deep") == ProjectGitPathState::HoldsChanges);
    CHECK(path_state(project_index, "deep/untracked.md") == ProjectGitPathState::Untracked);
    CHECK(path_state(project_index, "deep/notes.md") == ProjectGitPathState::Unchanged);
    CHECK(path_state(project_index, "modified.txt") == ProjectGitPathState::Unchanged);
    app_end();
}

// Opening the changed files: a file like any other, a removed file as ghost rows.
static void test_open_changed_files() {
    String directory = repository_with_changes("open");
    app_begin(800, 480, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    CHECK(project_git_open_changed_file(&app, project_index, changed_file_index(project_index, "src/main.c"), false));
    app_run_until_idle(&app);
    uint32_t tab_index = tab_of(path_in(directory, "src/main.c"));
    CHECK(tab_index != INVALID_INDEX && app_active_tab(&app) == tab_index && app.tabs[tab_index].diff.hunks.count == 1);
    CHECK(tab_hunks_equal_git_diff(tab_index, directory, "HEAD", "src/main.c"));
    CHECK(project_git_open_changed_file(&app, project_index, changed_file_index(project_index, "untracked.txt"), false));
    app_run_until_idle(&app);
    tab_index = app_active_tab(&app);
    CHECK(active_file_is("untracked.txt") && app.tabs[tab_index].diff.base_kind == DiffBaseKind::Absent);

    // A removed file: an empty, read-only document whose base lines are ghost rows.
    CHECK(project_git_open_changed_file(&app, project_index, changed_file_index(project_index, "old-name.txt"), false));
    app_run_until_idle(&app);
    tab_index = app_active_tab(&app);
    const Tab *tab = &app.tabs[tab_index];
    const AppDocument *entry = &app.documents[tab->document_index];
    CHECK(tab_index == tab_of(path_in(directory, "old-name.txt")) && entry->is_removed_file && entry->is_read_only);
    CHECK(entry->is_loaded && entry->document.size == 0 && !app_document_is_unsaved(&app, tab->document_index));
    CHECK(tab->diff.base_kind == DiffBaseKind::Present && tab->diff.has_hunks && tab->diff.hunks.count == 1);
    CHECK(tab->diff.hunks.items[0].base_line_count == 2 && tab->diff.hunks.items[0].document_line_count == 0);
    CHECK(tab_matches_base(tab_index, directory, "HEAD", "old-name.txt") && message_is(""));
    save_frame("project_git_removed_file");
    CHECK(run("text typed") && entry->document.size == 0);
    CHECK(message_is("old-name.txt is removed from disk: what is shown is the file as the base has it"));
    CHECK(run("key Command+S\nwait") && !test_path_exists(path_in(directory, "old-name.txt")));
    CHECK(message_is("old-name.txt is removed from disk: there is nothing to save"));
    // Opened again: the same tab.
    uint32_t tab_count = app.projects[project_index].tab_count;
    CHECK(run("key Control+Tab\nwait") && app_active_tab(&app) != tab_index);
    CHECK(project_git_open_changed_file(&app, project_index, changed_file_index(project_index, "old-name.txt"), false));
    CHECK(app_active_tab(&app) == tab_index && app.projects[project_index].tab_count == tab_count);

    // The file is back on disk: the tab shows it like any other file.
    uint32_t generation = entry->generation;
    git(directory, "git mv new-name.txt old-name.txt");
    notice();
    CHECK(entry->generation == generation + 1 && !entry->is_removed_file && !entry->is_read_only);
    CHECK(tab->diff.has_hunks && tab->diff.hunks.count == 0 &&
          tab_matches_base(tab_index, directory, "HEAD", "old-name.txt"));
    CHECK(run("text typed") && entry->document.size > 5);

    // A file whose whole directory is gone, and what cannot be opened.
    git(directory, "rm -r docs");
    platform_test_add_watch_change(app.projects[project_index].watch_id, {}, false);
    for (uint32_t round = 0;
         round < WATCH_WAIT_ROUND_COUNT && changed_file_index(project_index, "docs/deep/notes.md") == INVALID_INDEX;
         round += 1) {
        pump_events(50);
    }
    uint32_t notes_index = changed_file_index(project_index, "docs/deep/notes.md");
    CHECK(notes_index != INVALID_INDEX && project_git_open_changed_file(&app, project_index, notes_index, false));
    app_run_until_idle(&app);
    tab = &app.tabs[app_active_tab(&app)];
    CHECK(app.documents[tab->document_index].is_removed_file && tab->diff.hunks.count == 1 &&
          tab->diff.hunks.items[0].base_line_count == 1);
    CHECK(!project_git_open_changed_file(&app, project_index, 100000, false));
    CHECK(tab_close(&app, app_active_tab(&app)));
    app_run_until_idle(&app);
    app_end();
    CHECK(used_diff_base_count() == 0 && used_document_count() == 0);
}

int main() {
    project_git_tests_begin();

    test_status_kinds();
    end_test("status_kinds");
    test_runs_again();
    end_test("runs_again");
    test_other_base();
    end_test("other_base");
    test_lent_list();
    end_test("lent_list");
    test_no_commit();
    end_test("no_commit");
    test_below_top();
    end_test("below_top");
    test_submodule();
    end_test("submodule");
    test_conflict();
    end_test("conflict");
    test_line_terminators();
    end_test("line_terminators");
    test_path_states();
    end_test("path_states");
    test_open_changed_files();
    end_test("open_changed_files");

    project_git_tests_end();
    return test_finish("app_project_git_changed_files");
}
