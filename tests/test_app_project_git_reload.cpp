#include "test_app_project_git_fixture.h"

// A document that is loaded again after its file changed on disk, in every order with the jobs of
// the part; and which watch tells the part what git does.

static const char *FILE_NAME = "notes.txt";

static String file_bytes(String directory, const char *name) {
    char command[1024];
    snprintf(command, sizeof(command), "cat '%s'", name);
    return git_bytes(directory, command, 256ull << 20);
}

static bool tab_holds_file(uint32_t tab_index, String directory, const char *name) {
    uint64_t used_size = git_arena.used_size;
    String on_disk = file_bytes(directory, name);
    String in_memory = document_bytes(&app.documents[app.tabs[tab_index].document_index].document, &git_arena);
    bool is_equal = string_equals(on_disk, in_memory);
    arena_rewind(&git_arena, used_size);
    return is_equal;
}

// A checkout beside the editor changes the file and the base together. Without unsaved changes the
// document is loaded again and equals the new base; with unsaved changes it stays, and its hunks
// describe it against the new base.
static void test_checkout_reloads() {
    String directory = repository_create("checkout-reload", "");
    write_file(directory, FILE_NAME, "alpha\nbeta\ngamma\ndelta\nepsilon\n");
    commit_all(directory, "first");
    git(directory, "git checkout -q -b other");
    write_file(directory, FILE_NAME, "alpha\nBETA\ngamma\ndelta\nepsilon\nzeta\n");
    commit_all(directory, "other");
    git(directory, "git checkout -q main");

    app_begin(800, 480, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    uint32_t tab_index = open_file(directory, FILE_NAME);
    const Tab *tab = &app.tabs[tab_index];
    const AppDocument *entry = &app.documents[tab->document_index];
    uint32_t generation = entry->generation;
    CHECK(tab->diff.has_hunks && tab->diff.hunks.count == 0);

    git(directory, "git checkout -q other");
    notice();
    CHECK(entry->generation == generation + 1 && tab_holds_file(tab_index, directory, FILE_NAME));
    CHECK(base_commit_is(project_index, directory, "other") && tab->diff.base_kind == DiffBaseKind::Present);
    CHECK(tab->diff.has_hunks && tab->diff.hunks.count == 0 && tab_matches_base(tab_index, directory, "other", FILE_NAME));
    CHECK(message_is("reloaded notes.txt: it changed on disk"));
    CHECK(used_base_count() == 1 && used_diff_base_count() == 1);

    // A reload without a change of the base: the base is set again and the hunks come back.
    write_file(directory, FILE_NAME, "alpha\nBETA\ngamma\ndelta\nepsilon\nzeta\neta\n");
    notice();
    CHECK(entry->generation == generation + 2 && tab_holds_file(tab_index, directory, FILE_NAME));
    CHECK(tab->diff.has_hunks && tab->diff.hunks.count == 1 &&
          tab_hunks_equal_git_diff(tab_index, directory, "HEAD", FILE_NAME));
    git(directory, "git checkout -q -- %s", FILE_NAME);
    notice();
    CHECK(entry->generation == generation + 3 && tab->diff.has_hunks && tab->diff.hunks.count == 0);

    CHECK(run("key Command+Down\ntext unsaved\nwait") && app_document_is_unsaved(&app, tab->document_index));
    git(directory, "git checkout -q -f main");
    notice();
    CHECK(entry->generation == generation + 3 && app_document_is_unsaved(&app, tab->document_index));
    CHECK(base_commit_is(project_index, directory, "main") && tab_matches_base(tab_index, directory, "main", FILE_NAME));
    CHECK(tab->diff.hunks.count >= 1 && !tab_holds_file(tab_index, directory, FILE_NAME));
    CHECK(message_starts_with("notes.txt changed on disk and has unsaved changes here"));
    CHECK(used_base_count() == 1 && used_diff_base_count() == 1);
    app_end();
}

static String long_repository;
static uint64_t long_line_count;
static const char *LONG_NAME = "long.txt";

// Two commits of a long file: the branch `old` holds every line as it was, main every other line
// changed, which is what is on disk.
static void long_repository_create() {
    long_line_count = test_git_scale(1000000, 20000);
    long_repository = repository_create("long", "");
    git(long_repository, "awk 'BEGIN { for (i = 0; i < %llu; i++) printf \"line %%07d of the long file\\n\", i }' > %s",
        (unsigned long long)long_line_count, LONG_NAME);
    commit_all(long_repository, "first");
    git(long_repository, "git branch old");
    git(long_repository, "awk '{ if (NR %% 2 == 0) print $0 \" changed\"; else print $0 }' %s > changed && mv changed %s",
        LONG_NAME, LONG_NAME);
    commit_all(long_repository, "second");
}

enum struct JobPhase : uint8_t {
    BaseLoad,
    Compute,
};

// Runs frames as jobs finish until the tab has a job of `phase` running; false when everything
// came to rest before.
static bool run_until_phase(const Tab *tab, JobPhase phase) {
    static PlatformEvent events[8];
    for (uint32_t frame = 0; frame < 100000; frame += 1) {
        uint32_t job_index = phase == JobPhase::BaseLoad ? tab->git.load_job_index : tab->git.compute_job_index;
        if (job_index != INVALID_INDEX) return true;
        if (app.jobs.started_count == 0 && app_wait_timeout_seconds(&app) < 0.0) return false;
        uint32_t event_count = 0;
        if (app.jobs.started_count > 0 && app_wait_timeout_seconds(&app) != 0.0)
            event_count = platform_wait_events(events, 8, 0.05);
        app_run_frame(&app, events, event_count);
    }
    return false;
}

// The file changes on disk while a job of the tab runs: the document is replaced only when the job
// that reads it was taken, the base is set again, and the hunks describe the new document.
static void test_reload_during_jobs(JobPhase phase) {
    git(long_repository, "git checkout -q -f main");
    app_begin(800, 480, 2.0f, &long_repository, 1);
    uint32_t project_index = project_of(long_repository);
    uint32_t tab_index = open_file(long_repository, LONG_NAME);
    const Tab *tab = &app.tabs[tab_index];
    const AppDocument *entry = &app.documents[tab->document_index];
    uint32_t generation = entry->generation;
    CHECK(tab->diff.has_hunks && tab->diff.hunks.count == 0);

    static ProjectGitBaseChoice choice;
    choice = {};
    choice.kind = ProjectGitBaseKind::RefTip;
    choice.ref_kind = GitRefKind::LocalBranch;
    memcpy(choice.ref_name, "old", 3);
    choice.ref_name_size = 3;
    uint64_t start_nanoseconds = time_now_nanoseconds();
    CHECK(project_git_set_base_choice(&app, project_index, &choice));
    bool is_caught = run_until_phase(tab, phase);
    if (long_line_count >= 1000000) CHECK(is_caught);

    // The file loses its first line and gets a new last one.
    git(long_repository, "tail -n +2 %s > shorter && echo 'a new last line' >> shorter && mv shorter %s", LONG_NAME,
        LONG_NAME);
    notice();
    test_git_print_time(phase == JobPhase::BaseLoad ? "a reload while the base of the tab was loading, to its hunks"
                                                    : "a reload while a compute job ran, to its hunks",
                        time_now_nanoseconds() - start_nanoseconds);
    CHECK(entry->generation == generation + 1 && tab_holds_file(tab_index, long_repository, LONG_NAME));
    CHECK(base_commit_is(project_index, long_repository, "old") && tab->diff.base_kind == DiffBaseKind::Present);
    CHECK(tab->diff.has_hunks && !tab->diff.needs_compute && tab->git.compute_job_index == INVALID_INDEX);
    CHECK(tab_matches_base(tab_index, long_repository, "old", LONG_NAME));
    CHECK(tab_hunks_equal_git_diff(tab_index, long_repository, "old", LONG_NAME));
    CHECK(entry->job_count == 0 && used_base_count() == 1 && used_diff_base_count() == 1);
    app_end();
}

// The watch of the project covers the git directory: the part makes none of its own and takes the
// changes of the git directory from the events the core hands it.
static void test_project_watch() {
    String directory = repository_create("watched", "");
    write_file(directory, FILE_NAME, "alpha\nbeta\n");
    commit_all(directory, "first");
    app_begin(800, 480, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    const ProjectGit *project_git = &app.projects[project_index].git;
    CHECK(app.projects[project_index].watch_id != INVALID_INDEX && project_git->has_watches &&
          project_git->has_project_watch);
    CHECK(project_git->watch_ids[0] == INVALID_INDEX && project_git->watch_ids[1] == INVALID_INDEX);
    uint32_t tab_index = open_file(directory, FILE_NAME);
    const Tab *tab = &app.tabs[tab_index];
    CHECK(run("text typed \nkey Command+S\nwait") && tab->diff.hunks.count == 1);

    // A change of a file of the work tree is no reason to read HEAD again: the save above is
    // reported as the watch of the project reports it.
    app_report_change(path_in(directory, FILE_NAME));
    app_run_platform_frame(0.0);
    CHECK(!project_git->is_check_wanted && project_git->check_job_index == INVALID_INDEX);
    app_run_until_idle(&app);
    CHECK(!project_git->is_check_wanted && project_git->check_job_index == INVALID_INDEX);
    uint64_t base_generation = project_git->base_generation;
    commit_all(directory, "second");
    // What the watch of the project reports is told here, without the wait for the system.
    platform_test_add_watch_change(app.projects[project_index].watch_id, string_literal(".git/refs/heads"), false);
    for (uint32_t round = 0; round < WATCH_WAIT_ROUND_COUNT && tab->diff.hunks.count != 0; round += 1) pump_events(50);
    CHECK(tab->diff.hunks.count == 0 && base_commit_is(project_index, directory, "HEAD"));
    CHECK(project_git->base_generation == base_generation + 1);
    app_end();
}

// The project is a directory below the top of the work tree: the git directory lies outside it,
// and the part watches it itself.
static void test_git_directory_outside_project() {
    String top = repository_create("outside", "");
    git(top, "mkdir -p deep/below");
    write_file(top, "deep/below/notes.txt", "alpha\nbeta\n");
    commit_all(top, "first");
    String directory = path_in(top, "deep/below");
    app_begin(800, 480, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    const ProjectGit *project_git = &app.projects[project_index].git;
    CHECK(app.projects[project_index].watch_id != INVALID_INDEX && project_git->has_watches);
    CHECK(project_git->watch_ids[0] != INVALID_INDEX && project_git->watch_ids[1] == INVALID_INDEX);
    uint32_t tab_index = open_file(directory, FILE_NAME);
    const Tab *tab = &app.tabs[tab_index];
    CHECK(run("text typed \nkey Command+S\nwait") && tab->diff.hunks.count == 1);
    CHECK(tab_hunks_equal_git_diff(tab_index, top, "HEAD", "deep/below/notes.txt"));
    // What the commit changes in the git directory, reported to the watch of the part.
    commit_all_reported(top, "second");
    for (uint32_t round = 0; round < WATCH_WAIT_ROUND_COUNT && tab->diff.hunks.count != 0; round += 1) pump_events(50);
    CHECK(tab->diff.hunks.count == 0 && base_commit_is(project_index, top, "HEAD"));
    app_end();
}

int main() {
    project_git_tests_begin();

    test_checkout_reloads();
    end_test("checkout_reloads");
    long_repository_create();
    end_test("long_repository_create");
    test_reload_during_jobs(JobPhase::BaseLoad);
    end_test("reload_during_base_load");
    test_reload_during_jobs(JobPhase::Compute);
    end_test("reload_during_compute");
    test_project_watch();
    end_test("project_watch");
    test_git_directory_outside_project();
    end_test("git_directory_outside_project");

    project_git_tests_end();
    return test_finish("app_project_git_reload");
}
