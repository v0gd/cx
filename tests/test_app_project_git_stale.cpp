#include "test_app_project_git_model.h"

// Results of jobs that nobody waits for any more, and jobs that cannot start: a tab whose entry of
// the tab table was taken by a tab of another file, one document in two projects with two bases,
// a job table without a free job, an application that ends while its jobs run.

// True when the tab compares with what `revision` has at `path`, its hunks turn that into the
// document, and nothing of the part is under way for it.
static bool tab_is_settled_at(uint32_t tab_index, String directory, const char *revision, const char *path) {
    const Tab *tab = &app.tabs[tab_index];
    bool is_settled = tab->git.load_job_index == INVALID_INDEX && tab->git.compute_job_index == INVALID_INDEX &&
                      tab->git.next_diff_base_index == INVALID_INDEX && !tab->diff.needs_compute;
    bool is_right = is_settled && tab_matches_base(tab_index, directory, revision, path);
    if (!is_right) fprintf(stderr, "the tab of %s does not compare with %s\n", path, revision);
    return is_right;
}

static void write_numbered_lines(String directory, const char *name, const char *word, uint32_t line_count) {
    git(directory, "awk 'BEGIN { for (i = 0; i < %u; i++) printf \"%s %%06d\\n\", i }' > '%s'", line_count, word, name);
}

static void run_frames(uint32_t frame_count) {
    for (uint32_t frame = 0; frame < frame_count; frame += 1) {
        static PlatformEvent events[8];
        uint32_t event_count = 0;
        // A frame per finished job, as far as they finish in time.
        if (app.jobs.started_count > 0) event_count = platform_wait_events(events, 8, 0.02);
        app_run_frame(&app, events, event_count);
    }
}

// A tab is closed at every step of its way, and its entry is taken at once by a tab of the other
// file: what the jobs of the closed tab bring is not for the tab that is there now.
static void test_tab_entry_taken_by_another_file() {
    String directory = repository_create("entries", "");
    uint32_t line_count = (uint32_t)test_git_scale(60000, 4000);
    write_numbered_lines(directory, "a.txt", "first", line_count);
    write_numbered_lines(directory, "b.txt", "second", line_count);
    commit_all(directory, "first");
    git(directory, "sed -i '' -e '5s/$/ changed in a/' -e '100,120d' a.txt && echo 'added to a' >> a.txt");
    git(directory, "sed -i '' -e '7s/$/ changed in b/' -e '300,340d' b.txt && echo 'added to b' >> b.txt");
    const char *names[2] = {"a.txt", "b.txt"};

    app_begin(900, 500, 1.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    uint32_t entry_index = INVALID_INDEX;
    uint32_t closed_early_count = 0;
    for (uint32_t round = 0; round < 28; round += 1) {
        const char *name = names[round % 2];
        const char *other_name = names[(round + 1) % 2];
        uint32_t tab_index = tab_open(&app, project_index, path_in(directory, name));
        CHECK(tab_index != INVALID_INDEX && (entry_index == INVALID_INDEX || tab_index == entry_index));
        entry_index = tab_index;
        run_frames(round / 2);
        const DocumentDiff *diff = &app.tabs[tab_index].diff;
        if (!(diff->has_hunks && !diff->needs_compute)) closed_early_count += 1;
        CHECK(tab_close(&app, tab_index));

        uint32_t other_tab_index = tab_open(&app, project_index, path_in(directory, other_name));
        CHECK(other_tab_index == entry_index);
        app_run_until_idle(&app);
        CHECK(tab_is_settled_at(other_tab_index, directory, "HEAD", other_name));
        CHECK(tab_hunks_equal_git_diff(other_tab_index, directory, "HEAD", other_name));
        CHECK(tab_close(&app, other_tab_index));
        // Every other round leaves the jobs of both tabs to the round that follows.
        if (round % 4 < 2) app_run_until_idle(&app);
    }
    app_run_until_idle(&app);
    CHECK(closed_early_count >= 4);
    CHECK(used_diff_base_count() == 0 && used_document_count() == 0 && app.jobs.started_count == 0);
    app_end();
    end_test("tab_entry_taken_by_another_file");
}

// One document in the tabs of two projects that compare with two commits: each tab has the hunks
// against the base of its own project, whatever the other one does.
static void test_one_document_in_two_projects() {
    String directory = repository_create("shared", "");
    CHECK(mkdir(test_c_string(path_in(directory, "below")), 0755) == 0);
    write_numbered_lines(directory, "a.txt", "line", 300);
    write_file(directory, "below/b.txt", "b\n");
    commit_all(directory, "first");
    git(directory, "git tag v1 && sed -i '' -e '10,19d' -e '200s/$/ second/' a.txt");
    commit_all(directory, "second");
    git(directory, "git tag v2 && sed -i '' -e '250s/$/ third/' a.txt && echo 'end of third' >> a.txt");
    commit_all(directory, "third");

    String below = path_in(directory, "below");
    String paths[2] = {directory, below};
    app_begin(900, 500, 1.0f, paths, 2);
    uint32_t top_index = project_of(directory);
    uint32_t below_index = project_of(below);
    CHECK(top_index != below_index);
    CHECK(choose_base(below_index, ProjectGitBaseKind::RefTip, GitRefKind::Tag, "v1"));
    String path = path_in(directory, "a.txt");
    uint32_t top_tab_index = tab_open(&app, top_index, path);
    uint32_t below_tab_index = tab_open(&app, below_index, path);
    CHECK(top_tab_index != INVALID_INDEX && below_tab_index != INVALID_INDEX && top_tab_index != below_tab_index);
    CHECK(app.tabs[top_tab_index].document_index == app.tabs[below_tab_index].document_index);
    app_run_until_idle(&app);
    const char *below_revision = "v1";
    const char *steps[] = {
        "key Command+Down\ntext typed at the end\nkey Return",
        "key Command+Up\nkey Shift+Down\nkey Shift+Down\nkey Backspace",
        "key Command+Z",
        "key Command+A\ntext everything replaced\nkey Return",
        "key Command+Z\nkey Command+Z",
        "key Command+S",
    };
    for (uint32_t index = 0; index < sizeof(steps) / sizeof(steps[0]); index += 1) {
        // The edits go through the tab of one project, in turn; the other tab is looked at afterwards.
        uint32_t edited_project_index = index % 2 == 0 ? top_index : below_index;
        project_select(&app, edited_project_index);
        CHECK(run("wait") && app_active_tab(&app) == (index % 2 == 0 ? top_tab_index : below_tab_index));
        CHECK(run(steps[index]) && run("wait"));
        CHECK(tab_is_settled_at(app_active_tab(&app), directory, index % 2 == 0 ? "HEAD" : below_revision, "a.txt"));
        project_select(&app, edited_project_index == top_index ? below_index : top_index);
        CHECK(run("wait"));
        CHECK(tab_is_settled_at(top_tab_index, directory, "HEAD", "a.txt"));
        CHECK(tab_is_settled_at(below_tab_index, directory, below_revision, "a.txt"));
        if (index == 2) {
            // Another base for one of them in between.
            below_revision = "v2";
            CHECK(choose_base(below_index, ProjectGitBaseKind::RefTip, GitRefKind::Tag, "v2"));
            CHECK(tab_is_settled_at(below_tab_index, directory, "v2", "a.txt"));
            CHECK(tab_is_settled_at(top_tab_index, directory, "HEAD", "a.txt"));
        }
    }
    // Saved: each tab has the hunks git finds against its commit.
    CHECK(tab_hunks_equal_git_diff(top_tab_index, directory, "HEAD", "a.txt"));
    CHECK(tab_hunks_equal_git_diff(below_tab_index, directory, "v2", "a.txt"));
    app_end();
    end_test("one_document_in_two_projects");
}

// No job is free: the part waits without asking for frames, and goes on when jobs are given back.
static void test_no_free_job() {
    String directory = repository_create("full", "");
    write_numbered_lines(directory, "a.txt", "line", 200);
    commit_all(directory, "first");
    git(directory, "sed -i '' -e '50s/$/ committed/' a.txt");
    commit_all(directory, "second");
    // The work tree of the first commit, which HEAD names for now.
    git(directory, "git branch other && git tag v1 && git checkout -q --detach HEAD~1");
    app_begin(900, 500, 1.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    uint32_t tab_index = open_file(directory, "a.txt");
    CHECK(tab_is_settled_at(tab_index, directory, "HEAD", "a.txt"));

    static uint32_t taken_jobs[JOB_LIMIT];
    uint32_t taken_count = 0;
    for (;;) {
        uint32_t job_index = job_allocate(&app, 0);
        if (job_index == INVALID_INDEX) break;
        taken_jobs[taken_count] = job_index;
        taken_count += 1;
    }
    CHECK(taken_count > 0 && taken_count <= JOB_LIMIT);

    // Everything the part starts jobs for: a commit beside the editor, an edit, the changed files,
    // the refs of the base picker, another base.
    git(directory, "git update-ref --no-deref HEAD main");
    project_git_request_check(&app, project_index);
    project_git_request_changed_files(&app, project_index);
    CHECK(run("key Command+Down\ntext typed\nkey Return"));
    CHECK(run("key Shift+Command+B") && app.git_tables.base_picker.is_open);
    for (uint32_t frame = 0; frame < 2000; frame += 1) app_run_frame(&app, nullptr, 0);
    CHECK(app.jobs.started_count == 0 && !app.is_work_outstanding);
    CHECK(app.git_tables.base_picker.is_open && app.git_tables.base_picker.ref_count == 0);
    // What is shown meanwhile is what was there, and it still describes the document.
    CHECK(tab_matches_base(tab_index, directory, "HEAD~1", "a.txt"));

    for (uint32_t index = 0; index < taken_count; index += 1) job_discard(&app, taken_jobs[index]);
    // The frame that a finished job brings.
    app_run_frame(&app, nullptr, 0);
    CHECK(run("wait") && app.git_tables.base_picker.ref_count == 3);
    CHECK(run("key Escape\nwait") && base_commit_is(project_index, directory, "HEAD"));
    CHECK(tab_is_settled_at(tab_index, directory, "HEAD", "a.txt"));
    CHECK(run("key Command+S\nwait") && tab_hunks_equal_git_diff(tab_index, directory, "HEAD", "a.txt"));
    project_git_request_changed_files(&app, project_index);
    notice();
    CHECK(changed_files_equal_status(project_index, directory, "."));
    app_end();
    end_test("no_free_job");
}

// The application ends at every step of the way of a project with a tab, a changed files run and
// a base picker: nothing below the git directory is touched, and every table is given back.
static void test_application_ends_while_jobs_run() {
    String directory = repository_create("ending", "");
    uint32_t line_count = (uint32_t)test_git_scale(50000, 3000);
    write_numbered_lines(directory, "a.txt", "line", line_count);
    commit_all(directory, "first");
    git(directory, "git branch other && sed -i '' -e '9s/$/ changed/' a.txt");
    static Arena before_arena;
    static Arena after_arena;
    String listing = model_listing(path_in(directory, ".git"), &before_arena);
    for (uint32_t frame_count = 0; frame_count < 16; frame_count += 1) {
        app_begin(900, 500, 1.0f, &directory, 1);
        CHECK(app_open_path(&app, path_in(directory, "a.txt")));
        project_git_request_changed_files(&app, project_of(directory));
        run_frames(frame_count);
        if (frame_count % 3 == 2) CHECK(run("key Shift+Command+B"));
        if (frame_count % 4 == 3) CHECK(run("text typed"));
        app_end();
        CHECK(used_repository_count() == 0 && used_base_count() == 0 && used_diff_base_count() == 0 &&
              used_changed_list_count() == 0 && app.git_tables.base_picker.arena.memory == nullptr);
        CHECK(model_listings_equal(listing, model_listing(path_in(directory, ".git"), &after_arena),
                                   "ending the application"));
    }
    end_test("application_ends_while_jobs_run");
}

int main() {
    project_git_tests_begin();
    test_tab_entry_taken_by_another_file();
    test_one_document_in_two_projects();
    test_no_free_job();
    test_application_ends_while_jobs_run();
    project_git_tests_end();
    return test_finish("app_project_git_stale");
}
