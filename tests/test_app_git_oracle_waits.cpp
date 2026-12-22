#include <time.h>

#include "test_app_git_oracle.h"

// What waits for what, and for how long, in a repository that is large: the refs of the base
// picker beside a run of the changed files, and a run that is no longer wanted.

static bool is_soak() {
    return getenv("CX_SOAK") != nullptr;
}

// `file_count` tracked files in directories of 100, every one written again since git looked at
// it: a run of the changed files has to read them all.
static String wide_repository_create(const char *name, uint32_t file_count) {
    String directory = repository_create(name, "");
    git(directory,
        "git config gc.auto 0 && awk -v count=%u 'BEGIN { for (i = 0; i < count; i += 1) { "
        "data = sprintf(\"file %%d\\nwith a second line\\n\", i); "
        "printf \"blob\\nmark :%%d\\ndata %%d\\n%%s\\n\", i + 1, length(data), data } "
        "printf \"commit refs/heads/main\\ncommitter Test Committer <committer@example.com> 1700000000 +0000\\n"
        "data 5\\nfirst\\n\"; "
        "for (i = 0; i < count; i += 1) printf \"M 100644 :%%d directory%%04d/file%%07d.txt\\n\", i + 1, int(i / 100), i "
        "}' | git fast-import --quiet && git reset -q --hard && git branch old && git tag v1",
        file_count);
    git(directory, "find . -name 'file*.txt' -exec touch {} +");
    return directory;
}

// Runs frames until the refs job of the base picker (`is_picker`) or the run of the changed files
// of the project was taken; false when that takes more than ten minutes.
static bool run_until_taken(uint32_t project_index, bool is_picker) {
    static PlatformEvent events[8];
    uint64_t start_nanoseconds = time_now_nanoseconds();
    while (is_picker ? app.git_tables.base_picker.is_listing
                     : app.projects[project_index].git.list_job_index != INVALID_INDEX) {
        if (time_now_nanoseconds() - start_nanoseconds > 600000000000ull) return false;
        // A job that ends wakes the wait; the frames in between are the ones an idle window has.
        uint32_t event_count = platform_wait_events(events, 8, 0.05);
        app_run_frame(&app, events, event_count);
    }
    return true;
}

// The user opens the base picker while the changed files are listed: the refs come from the other
// lane of the repository and are there long before the run ends.
static void test_picker_beside_changed_files() {
    uint32_t file_count = is_soak() ? 200000 : (uint32_t)test_git_scale(20000, 4000);
    String directory = wide_repository_create("wide", file_count);
    app_begin(900, 500, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    const ProjectGit *project_git = &app.projects[project_index].git;
    const ProjectGitBasePicker *picker = &app.git_tables.base_picker;
    app_run_until_idle(&app);

    // Alone, for comparison.
    uint64_t start_nanoseconds = time_now_nanoseconds();
    CHECK(run("key Shift+Command+B\nwait") && picker->is_open && picker->ref_count == 3);
    uint64_t alone_nanoseconds = time_now_nanoseconds() - start_nanoseconds;
    CHECK(run("key Escape\nwait") && !picker->is_open);

    git(directory, "find . -name 'file*.txt' -exec touch {} +");
    project_git_request_changed_files(&app, project_index);
    app_run_frame(&app, nullptr, 0);
    CHECK(project_git->list_job_index != INVALID_INDEX);
    start_nanoseconds = time_now_nanoseconds();
    CHECK(run("key Shift+Command+B") && picker->is_open);
    CHECK(picker->is_listing);
    CHECK(run_until_taken(project_index, true));
    uint64_t beside_nanoseconds = time_now_nanoseconds() - start_nanoseconds;
    bool is_run_under_way = project_git->list_job_index != INVALID_INDEX;
    CHECK(is_run_under_way);
    CHECK(picker->ref_count == 3 && picker->list_result == GitResult::Ok);
    CHECK(run_until_taken(project_index, false));
    uint64_t run_nanoseconds = time_now_nanoseconds() - start_nanoseconds;
    printf("  the refs of the base picker, %u files to read: alone %.1f ms, beside a run of the changed files %.1f ms "
           "(the run: %.1f ms, %s when the refs were there)\n",
           file_count, (double)alone_nanoseconds / 1e6, (double)beside_nanoseconds / 1e6, (double)run_nanoseconds / 1e6,
           is_run_under_way ? "under way" : "over");
    CHECK(run("key Escape\nwait") && !picker->is_open);
    app_run_until_idle(&app);
    CHECK(oracle_changed_files_are_expected(project_index, directory, oracle_revision(directory, ORACLE_HEAD), "."));
    app_end();
}

// The price of that: a tab that is opened while the refs are listed waits for them, as it waits
// for nothing else. As many refs as the picker lists, packed and each in a file of its own.
static void test_tab_beside_refs(bool is_packed) {
    uint32_t ref_count = is_packed ? (uint32_t)test_git_scale(GIT_REF_LIMIT, 5000)
                                   : (is_soak() ? GIT_REF_LIMIT : (uint32_t)test_git_scale(10000, 1000));
    String directory = repository_create(is_packed ? "packed-refs" : "loose-refs", "");
    write_file(directory, "notes.txt", "one\n");
    commit_all(directory, "first");
    git(directory,
        "git config gc.auto 0 && id=$(git rev-parse HEAD) && mkdir -p .git/refs/tags && "
        "awk -v count=%u -v id=$id -v packed=%u 'BEGIN { "
        "if (packed) print \"# pack-refs with: peeled fully-peeled sorted \" > \".git/packed-refs\"; "
        "for (i = 0; i < count; i += 1) { name = sprintf(\"release-%%06d\", i); "
        "if (packed) print id \" refs/tags/\" name > \".git/packed-refs\"; "
        "else { file = \".git/refs/tags/\" name; print id > file; close(file) } } }'",
        ref_count, is_packed ? 1 : 0);
    write_file(directory, "notes.txt", "one\ntwo\n");
    app_begin(900, 500, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    const ProjectGitBasePicker *picker = &app.git_tables.base_picker;
    app_run_until_idle(&app);
    uint64_t start_nanoseconds = time_now_nanoseconds();
    CHECK(run("key Shift+Command+B") && picker->is_open && picker->is_listing);
    CHECK(app_open_path(&app, path_in(directory, "notes.txt")));
    uint32_t tab_index = tab_of(path_in(directory, "notes.txt"));
    CHECK(tab_index != INVALID_INDEX);
    static PlatformEvent events[8];
    while (tab_index != INVALID_INDEX && !app.tabs[tab_index].diff.has_hunks &&
           time_now_nanoseconds() - start_nanoseconds < 60000000000ull) {
        uint32_t event_count = platform_wait_events(events, 8, 0.002);
        app_run_frame(&app, events, event_count);
    }
    uint64_t tab_nanoseconds = time_now_nanoseconds() - start_nanoseconds;
    CHECK(run_until_taken(project_index, true));
    uint64_t refs_nanoseconds = time_now_nanoseconds() - start_nanoseconds;
    CHECK(picker->ref_count == minimum<uint32_t>(ref_count + 1, GIT_REF_LIMIT));
    CHECK(tab_index != INVALID_INDEX && app.tabs[tab_index].diff.hunks.count == 1);
    printf("  %6u refs %s: listed after %.1f ms; a tab opened with the picker has its hunks after %.1f ms\n", ref_count,
           is_packed ? "in packed-refs" : "in files of their own", (double)refs_nanoseconds / 1e6,
           (double)tab_nanoseconds / 1e6);
    CHECK(run("wait\nkey Escape\nwait") && !picker->is_open);
    app_end();
}

static uint64_t main_cpu_nanoseconds() {
    return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
}

// Starts a run of the changed files and runs frames until it was taken. Returns the time it took;
// `*cpu_nanoseconds` is what the main loop thread spent meanwhile.
static uint64_t time_a_run(uint32_t project_index, uint64_t *cpu_nanoseconds) {
    uint64_t start_nanoseconds = time_now_nanoseconds();
    uint64_t start_cpu_nanoseconds = main_cpu_nanoseconds();
    project_git_request_changed_files(&app, project_index);
    app_run_frame(&app, nullptr, 0);
    CHECK(run_until_taken(project_index, false));
    *cpu_nanoseconds = main_cpu_nanoseconds() - start_cpu_nanoseconds;
    return time_now_nanoseconds() - start_nanoseconds;
}

// Chooses another base while a run of the changed files is `delay_nanoseconds` old, which cancels
// the run, and returns how long the new base takes to be there: the cancelled run stands in its way
// for as long as it does not notice.
static uint64_t time_a_base_behind_a_run(uint32_t project_index, uint64_t delay_nanoseconds, bool is_old) {
    static PlatformEvent events[8];
    const ProjectGit *project_git = &app.projects[project_index].git;
    if (delay_nanoseconds != UINT64_MAX) {
        project_git_request_changed_files(&app, project_index);
        app_run_frame(&app, nullptr, 0);
        uint64_t run_start_nanoseconds = time_now_nanoseconds();
        while (time_now_nanoseconds() - run_start_nanoseconds < delay_nanoseconds &&
               project_git->list_job_index != INVALID_INDEX) {
            uint32_t event_count = platform_wait_events(events, 8, 0.0005);
            app_run_frame(&app, events, event_count);
        }
    }
    static ProjectGitBaseChoice choice;
    choice = {};
    choice.kind = is_old ? ProjectGitBaseKind::RefTip : ProjectGitBaseKind::Head;
    choice.ref_kind = GitRefKind::LocalBranch;
    memcpy(choice.ref_name, "old", 3);
    choice.ref_name_size = is_old ? 3 : 0;
    uint64_t generation = project_git->base_generation;
    uint64_t start_nanoseconds = time_now_nanoseconds();
    CHECK(project_git_set_base_choice(&app, project_index, &choice));
    while (project_git->base_generation == generation && time_now_nanoseconds() - start_nanoseconds < 60000000000ull) {
        uint32_t event_count = platform_wait_events(events, 8, 0.0005);
        app_run_frame(&app, events, event_count);
    }
    uint64_t elapsed_nanoseconds = time_now_nanoseconds() - start_nanoseconds;
    CHECK(project_git->base_state == ProjectGitBaseState::Resolved);
    app_run_until_idle(&app);
    return elapsed_nanoseconds;
}

// A git index of very many entries, none of which the run has to look at on disk (all are skipped
// in the work tree): a run that is cancelled ends late by what it cannot interrupt, the reading of
// the git index, which takes no JobControl.
static void test_cancelled_run_with_many_entries() {
    uint32_t entry_count = is_soak() ? 1000000 : (uint32_t)test_git_scale(200000, 20000);
    String directory = repository_create("many-entries", "");
    git(directory,
        "git config gc.auto 0 && awk -v count=%u 'BEGIN { "
        "printf \"blob\\nmark :1\\ndata 5\\nsame\\n\\n\"; "
        "printf \"commit refs/heads/main\\ncommitter Test Committer <committer@example.com> 1700000000 +0000\\n"
        "data 5\\nfirst\\n\"; "
        "for (i = 0; i < count; i += 1) printf \"M 100644 :1 directory%%04d/sub%%02d/file%%07d.txt\\n\", int(i / 1000), "
        "int(i / 100) %% 10, i }' | git fast-import --quiet && git branch old && git read-tree HEAD && "
        "git ls-files | git update-index --skip-worktree --stdin && echo kept > kept.txt && git add kept.txt && "
        "git commit -q -m second",
        entry_count);
    app_begin(900, 500, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    app_run_until_idle(&app);
    uint64_t cpu_nanoseconds = 0;
    uint64_t run_nanoseconds = time_a_run(project_index, &cpu_nanoseconds);
    CHECK(project_git_changed_files(&app, project_index).generation != 0 &&
          project_git_changed_files(&app, project_index).count == 0);
    uint64_t alone_nanoseconds = time_a_base_behind_a_run(project_index, UINT64_MAX, true);
    uint64_t worst_nanoseconds = 0;
    constexpr uint32_t TRIAL_COUNT = 12;
    for (uint32_t trial = 0; trial < TRIAL_COUNT; trial += 1) {
        uint64_t delay_nanoseconds = run_nanoseconds * trial / TRIAL_COUNT;
        worst_nanoseconds =
            maximum(worst_nanoseconds, time_a_base_behind_a_run(project_index, delay_nanoseconds, trial % 2 != 0));
    }
    printf("  %u entries in the git index: a run takes %.1f ms (%.2f ms of them on the main loop thread); another base "
           "is there after %.1f ms alone and after at most %.1f ms when it cancels a run\n",
           entry_count, (double)run_nanoseconds / 1e6, (double)cpu_nanoseconds / 1e6, (double)alone_nanoseconds / 1e6,
           (double)worst_nanoseconds / 1e6);
    app_end();
}

// Untracked directories that hold nothing: git lists none of them, and each has to be opened to
// know that. The run is a job; the main loop thread spends nothing on it.
static void test_empty_directories() {
    uint32_t directory_count = is_soak() ? 1000000 : (uint32_t)test_git_scale(20000, 2000);
    String directory = repository_create("empty-directories", "");
    write_file(directory, "kept.txt", "kept\n");
    commit_all(directory, "first");
    git(directory,
        "awk -v count=%u 'BEGIN { for (i = 0; i < count; i += 1) "
        "printf \"empty/d%%04d/e%%04d\\n\", int(i / 1000), i %% 1000 }' | xargs mkdir -p",
        directory_count);
    uint64_t start_nanoseconds = time_now_nanoseconds();
    CHECK(git(directory, "git status --porcelain").size == 0);
    uint64_t git_nanoseconds = time_now_nanoseconds() - start_nanoseconds;
    app_begin(900, 500, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    app_run_until_idle(&app);
    uint64_t cpu_nanoseconds = 0;
    uint64_t run_nanoseconds = time_a_run(project_index, &cpu_nanoseconds);
    ProjectGitChangedFiles changed = project_git_changed_files(&app, project_index);
    CHECK(changed.generation != 0 && changed.count == 0 && !changed.is_truncated);
    // The main loop thread starts the job and takes it.
    CHECK(cpu_nanoseconds < 50000000);
    printf("  %u empty directories: a run of the changed files takes %.1f ms (%.2f ms of them on the main loop "
           "thread); git status takes %.1f ms\n",
           directory_count, (double)run_nanoseconds / 1e6, (double)cpu_nanoseconds / 1e6, (double)git_nanoseconds / 1e6);
    app_end();
}

int main() {
    platform_test_silence_watches(true);
    project_git_tests_begin();
    test_picker_beside_changed_files();
    end_test("the base picker beside a run of the changed files");
    test_tab_beside_refs(true);
    test_tab_beside_refs(false);
    end_test("a tab beside the refs of the base picker");
    test_cancelled_run_with_many_entries();
    end_test("a cancelled run with many entries");
    test_empty_directories();
    end_test("empty directories");
    project_git_tests_end();
    return test_finish("app_git_oracle_waits");
}
