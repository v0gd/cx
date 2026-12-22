#include "app/project_git_internal.h"
#include "test_app_project_git_fixture.h"

// Failures, limits and pathological input, each with its timing; and the measurements, which are
// taken in the plain run of the optimized build.

static void print_time(const char *label, uint64_t start_nanoseconds) {
    test_git_print_time(label, time_now_nanoseconds() - start_nanoseconds);
}

static bool tables_are_empty() {
    return used_repository_count() == 0 && used_base_count() == 0 && used_diff_base_count() == 0;
}

// A version at the base that is too large, has too many lines or is not in the repository, and a
// document with too many lines: each is said once and leaves the tab without hunks.
static void test_base_limits() {
    String directory = repository_create("limits", "");
    // The large versions go into the repository without ever being files.
    git(directory,
        "git update-index --add --cacheinfo 100644,$(head -c %llu /dev/zero | tr '\\0' 'a' | "
        "git hash-object -w --stdin),large.txt",
        (unsigned long long)PROJECT_GIT_BASE_SIZE_LIMIT + 1);
    git(directory,
        "git update-index --add --cacheinfo 100644,$(head -c %llu /dev/zero | tr '\\0' '\\n' | "
        "git hash-object -w --stdin),long.txt",
        (unsigned long long)DOCUMENT_DIFF_LINE_LIMIT);
    write_file(directory, "short.txt", "short\n");
    write_file(directory, "missing.txt", "this version will be missing\n");
    git(directory, "git add short.txt missing.txt && git commit -q -m first");
    String missing_id = git(directory, "git rev-parse HEAD:missing.txt");
    git(directory, "rm -f .git/objects/%.2s/%.*s", (const char *)missing_id.data, (int)missing_id.size - 2,
        (const char *)missing_id.data + 2);
    write_file(directory, "large.txt", "small now\n");
    write_file(directory, "long.txt", "short now\n");

    app_begin(800, 480, 2.0f, &directory, 1);
    uint64_t start_nanoseconds = time_now_nanoseconds();
    uint32_t tab_index = open_file(directory, "large.txt");
    print_time("a base version above the size limit is refused in", start_nanoseconds);
    CHECK(app.tabs[tab_index].diff.base_kind == DiffBaseKind::None &&
          app.tabs[tab_index].git.problem == ProjectGitProblem::TooLarge);
    CHECK(message_is("large.txt: no diff, the base version is too large, more than 256 MB"));
    CHECK(app.status_line.message_kind == MessageKind::Warning && used_diff_base_count() == 0);

    start_nanoseconds = time_now_nanoseconds();
    tab_index = open_file(directory, "long.txt");
    print_time("a base version with too many lines is refused in", start_nanoseconds);
    CHECK(app.tabs[tab_index].diff.base_kind == DiffBaseKind::None);
    CHECK(app.tabs[tab_index].git.problem == ProjectGitProblem::TooManyLines);
    CHECK(message_is("long.txt: no diff, too many lines to compare, more than 16777216") && used_diff_base_count() == 0);

    tab_index = open_file(directory, "missing.txt");
    CHECK(app.tabs[tab_index].diff.base_kind == DiffBaseKind::None);
    CHECK(app.tabs[tab_index].git.problem == ProjectGitProblem::ObjectMissing);
    CHECK(message_is("missing.txt: no diff, an object of the base is missing from the repository"));
    status_line_set_message(&app, MessageKind::Information, string_literal(""));
    notice();
    CHECK(run("text typed\nwait") && message_is("") && app.tabs[tab_index].diff.base_kind == DiffBaseKind::None);

    // The document has too many lines: the base is there, hunks are not, and nothing is computed
    // again until the document changes.
    git(directory, "head -c %llu /dev/zero | tr '\\0' '\\n' > short.txt", (unsigned long long)DOCUMENT_DIFF_LINE_LIMIT);
    start_nanoseconds = time_now_nanoseconds();
    tab_index = open_file(directory, "short.txt");
    print_time("a document with too many lines is loaded and refused in", start_nanoseconds);
    const Tab *tab = &app.tabs[tab_index];
    CHECK(tab->diff.base_kind == DiffBaseKind::Present && !tab->diff.has_hunks &&
          tab->git.problem == ProjectGitProblem::TooManyLines);
    CHECK(message_is("short.txt: no diff, too many lines to compare, more than 16777216"));
    CHECK(project_git_tab_diff_base(&app, tab_index) != nullptr && app.jobs.started_count == 0);
    status_line_set_message(&app, MessageKind::Information, string_literal(""));
    CHECK(run("wait\nwait") && app.jobs.started_count == 0 && message_is(""));
    // One line less and it is compared.
    CHECK(run("key Delete\nwait") && tab->diff.has_hunks && tab->git.problem == ProjectGitProblem::None);
    CHECK(tab->diff.hunks.count == 1 && tab->diff.hunks.items[0].document_line_count == DOCUMENT_DIFF_LINE_LIMIT - 1);
    CHECK(tab_matches_base(tab_index, directory, "HEAD", "short.txt") && message_is(""));
    CHECK(run("key Return\nwait") && !tab->diff.has_hunks && tab->git.problem == ProjectGitProblem::TooManyLines);
    CHECK(message_is("short.txt: no diff, too many lines to compare, more than 16777216") && app.jobs.started_count == 0);

    // The project lets go of its repository in the frame that takes the next refusal, as it does
    // when a look at HEAD fails: the words for the refusal need no repository.
    CHECK(run("key Delete\nwait") && tab->git.problem == ProjectGitProblem::None);
    CHECK(run("key Return"));
    for (uint32_t frame = 0; frame < 20000 && tab->git.compute_job_index == INVALID_INDEX; frame += 1) {
        app_run_frame(&app, nullptr, 0);
    }
    CHECK(tab->git.compute_job_index != INVALID_INDEX);
    while (job_queue_unfinished_count(&app.jobs.queue) > 0) usleep(500);
    project_git_reopen(&app, project_of(directory));
    CHECK(run("wait") && tab->git.problem == ProjectGitProblem::TooManyLines);
    CHECK(message_is("short.txt: no diff, too many lines to compare, more than 16777216"));
    app_end();
}

// A shallow clone: the merge base lies behind the boundary of what was fetched.
static void test_shallow_clone() {
    String origin = repository_create("shallow-origin", "");
    write_file(origin, "a.txt", "one\n");
    commit_all(origin, "first");
    git(origin, "git checkout -q -b side");
    write_file(origin, "a.txt", "one\nside\n");
    commit_all(origin, "side");
    git(origin, "git checkout -q main");
    write_file(origin, "a.txt", "one\nmain\n");
    commit_all(origin, "main");
    git(files.directory, "git clone -q --depth 1 --no-single-branch 'file://%s' shallow", test_c_string(origin));
    String directory = {};
    CHECK(file_path_resolve(test_path(&files, "shallow"), &git_arena, &directory) == FileResult::Ok);

    app_begin(800, 480, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    const ProjectGit *project_git = &app.projects[project_index].git;
    const GitRepository *repository = project_repository(project_index);
    CHECK(repository != nullptr && repository->is_shallow);
    uint32_t tab_index = open_file(directory, "a.txt");
    CHECK(app.tabs[tab_index].diff.base_kind == DiffBaseKind::Present && app.tabs[tab_index].diff.hunks.count == 0);
    CHECK(choose_base(project_index, ProjectGitBaseKind::RefTip, GitRefKind::RemoteBranch, "origin/side"));
    CHECK(base_commit_is(project_index, directory, "origin/side") && app.tabs[tab_index].diff.hunks.count == 1);
    CHECK(choose_base(project_index, ProjectGitBaseKind::MergeBase, GitRefKind::RemoteBranch, "origin/side"));
    CHECK(project_git->base_state == ProjectGitBaseState::Failed &&
          project_git->problem == ProjectGitProblem::ObjectMissing);
    CHECK(message_is("shallow: no diff, an object of the base is missing because the clone is shallow"));
    CHECK(app.tabs[tab_index].diff.base_kind == DiffBaseKind::None);
    CHECK(project_close(&app, project_index));
    app_run_until_idle(&app);
    CHECK(tables_are_empty());
    app_end();
}

// As app_run_until_idle; returns the CPU time the main loop thread spent in the longest frame.
static uint64_t run_until_idle_measured() {
    static PlatformEvent events[64];
    uint64_t longest_nanoseconds = 0;
    while (!app.should_quit) {
        double timeout_seconds = app_wait_timeout_seconds(&app);
        bool has_jobs = app.jobs.started_count > 0;
        if (timeout_seconds < 0.0 && !has_jobs) break;
        if (timeout_seconds > 0.0 && !has_jobs) {
            app.headless_time_nanoseconds = maximum(app.headless_time_nanoseconds, app.next_due_nanoseconds);
        }
        double wait_seconds = timeout_seconds != 0.0 && has_jobs ? -1.0 : 0.0;
        uint32_t event_count = platform_wait_events(events, minimum<uint32_t>(app_event_capacity(&app), 64), wait_seconds);
        app_run_frame(&app, events, event_count);
        const AppFrameTimes *times = &app.frame_times;
        longest_nanoseconds = maximum(longest_nanoseconds, times->events_nanoseconds + times->update_nanoseconds +
                                                               times->draw_nanoseconds + times->render_nanoseconds);
    }
    return longest_nanoseconds;
}

static String long_repository;
static uint64_t long_line_count;
static const char *LONG_NAME = "long.txt";

// A file of many lines whose every other line differs from the base.
static void long_repository_create() {
    long_line_count = test_git_scale(1000000, 20000);
    long_repository = repository_create("long", "");
    git(long_repository, "awk 'BEGIN { for (i = 0; i < %llu; i++) printf \"line %%07d of the long file\\n\", i }' > %s",
        (unsigned long long)long_line_count, LONG_NAME);
    write_file(long_repository, "small.txt", "small\n");
    commit_all(long_repository, "first");
    git(long_repository, "awk '{ if (NR %% 2 == 0) print $0 \" changed\"; else print $0 }' %s > changed && mv changed %s",
        LONG_NAME, LONG_NAME);
}

static void test_million_lines() {
    app_begin(800, 480, 2.0f, &long_repository, 1);
    uint64_t start_nanoseconds = time_now_nanoseconds();
    CHECK(app_open_path(&app, path_in(long_repository, LONG_NAME)));
    uint64_t longest_nanoseconds = run_until_idle_measured();
    printf("  %llu lines, every other line changed:\n", (unsigned long long)long_line_count);
    print_time("from opening the file to its hunks on screen", start_nanoseconds);
    test_git_print_time("the longest frame on the way (CPU of the main loop thread)", longest_nanoseconds);
    uint32_t tab_index = tab_of(path_in(long_repository, LONG_NAME));
    const Tab *tab = &app.tabs[tab_index];
    CHECK(tab->diff.has_hunks && tab->diff.hunks.count == long_line_count / 2);
    CHECK(tab_matches_base(tab_index, long_repository, "HEAD", LONG_NAME));
    CHECK(tab_hunks_equal_git_diff(tab_index, long_repository, "HEAD", LONG_NAME));

    // One typed character: followed in its frame, computed again once the document is quiet.
    CHECK(run("text x"));
    CHECK(tab->diff.needs_compute && tab_matches_base(tab_index, long_repository, "HEAD", LONG_NAME));
    start_nanoseconds = time_now_nanoseconds();
    longest_nanoseconds = run_until_idle_measured();
    print_time("a compute job with its snapshot and its result installed", start_nanoseconds);
    test_git_print_time("the longest frame on the way (CPU of the main loop thread)", longest_nanoseconds);
    CHECK(!tab->diff.needs_compute && tab->diff.hunks.count == long_line_count / 2);
    CHECK(tab->diff.hunks.items[0].document_first_line == 0 && tab->diff.hunks.items[0].document_line_count == 2);
    CHECK(tab_matches_base(tab_index, long_repository, "HEAD", LONG_NAME));

    // Typing while a compute job runs: every frame has hunks that describe the document, and the
    // result is installed with what was typed meanwhile applied to it.
    String base_text = base_file_bytes(long_repository, "HEAD", LONG_NAME);
    CHECK(run("key Command+Down\ntext y"));
    for (uint32_t frame = 0; frame < 8 && tab->git.compute_job_index == INVALID_INDEX; frame += 1) {
        app.headless_time_nanoseconds += PROJECT_GIT_COMPUTE_QUIET_NANOSECONDS;
        app_run_frame(&app, nullptr, 0);
    }
    CHECK(tab->git.compute_job_index != INVALID_INDEX);
    uint32_t typed_count = 0;
    uint64_t typed_nanoseconds = 0;
    uint64_t longest_typed_nanoseconds = 0;
    while (tab->git.compute_job_index != INVALID_INDEX && typed_count < 100000) {
        CHECK(run(typed_count % 16 == 15 ? "key Return" : "text z"));
        const AppFrameTimes *times = &app.frame_times;
        uint64_t frame_nanoseconds = times->events_nanoseconds + times->update_nanoseconds + times->draw_nanoseconds;
        typed_nanoseconds += frame_nanoseconds;
        longest_typed_nanoseconds = maximum(longest_typed_nanoseconds, frame_nanoseconds);
        typed_count += 1;
        if (typed_count == 3) CHECK(tab_hunks_are_exact(tab_index, base_text));
    }
    // The result was installed in the last of these frames, with everything typed since its
    // snapshot applied to it.
    CHECK(tab_hunks_are_exact(tab_index, base_text) && tab->diff.needs_compute);
    printf("  %u keys were typed while a compute job ran; such a frame took %.3f ms, the longest %.3f ms\n", typed_count,
           typed_count > 0 ? (double)typed_nanoseconds / typed_count / 1e6 : 0.0, (double)longest_typed_nanoseconds / 1e6);
    if (long_line_count >= 1000000) CHECK(typed_count > 4);
    CHECK(run("wait") && !tab->diff.needs_compute && tab_matches_base(tab_index, long_repository, "HEAD", LONG_NAME));
    const ProjectGitDiffBase *diff_base = &app.git_tables.diff_bases[tab->git.diff_base_index];
    printf("  the base of the tab takes %.1f MB of text and %.1f MB of line hashes\n",
           (double)diff_base->arena.used_size / 1048576.0, (double)diff_base->base.hashes.count * 8.0 / 1048576.0);
    app_end();
}

// A tab closed while its jobs run, at every point of its way to its first hunks: what the jobs
// were lent is kept until they are taken, and then everything is given back.
static void test_tab_closed_while_jobs_run() {
    app_begin(800, 480, 2.0f, &long_repository, 1);
    uint32_t project_index = project_of(long_repository);
    String path = path_in(long_repository, LONG_NAME);
    uint64_t start_nanoseconds = time_now_nanoseconds();
    uint32_t round_count = 0;
    bool has_reached_hunks = false;
    for (uint32_t frame_count = 0; frame_count < 64 && !has_reached_hunks; frame_count += 1) {
        uint32_t tab_index = tab_open(&app, project_index, path);
        CHECK(tab_index != INVALID_INDEX);
        // Frames are run as jobs finish, so each round closes the tab one finished job later.
        for (uint32_t frame = 0; frame < frame_count; frame += 1) {
            static PlatformEvent events[8];
            uint32_t event_count = 0;
            if (app.jobs.started_count > 0) event_count = platform_wait_events(events, 8, 0.05);
            app_run_frame(&app, events, event_count);
        }
        const DocumentDiff *diff = &app.tabs[tab_index].diff;
        has_reached_hunks = diff->base_kind == DiffBaseKind::Present && diff->has_hunks && !diff->needs_compute;
        CHECK(tab_close(&app, tab_index));
        round_count += 1;
        // The next tab opens while the jobs of this one still run in every other round.
        if (frame_count % 2 == 0) app_run_until_idle(&app);
    }
    app_run_until_idle(&app);
    print_time("a tab closed while its jobs run, at every step of its way", start_nanoseconds);
    CHECK(has_reached_hunks && round_count > 2);
    CHECK(used_diff_base_count() == 0 && used_base_count() == 1 && used_document_count() == 0);
    CHECK(app.jobs.started_count == 0 &&
          app.git_tables.repositories[app.projects[project_index].git.repository_index].job_count == 0);
    CHECK(app.git_tables.bases[app.projects[project_index].git.base_index].job_count == 0);

    // The project closed while the jobs of its tabs run.
    for (uint32_t frame_count = 0; frame_count < 6; frame_count += 1) {
        CHECK(app_open_path(&app, path));
        for (uint32_t frame = 0; frame < frame_count; frame += 1) app_run_frame(&app, nullptr, 0);
        CHECK(project_close(&app, project_of(long_repository)));
    }
    app_run_until_idle(&app);
    CHECK(tables_are_empty() && used_document_count() == 0 && app.jobs.started_count == 0);
    app_end();
}

// The base changes again and again while the jobs of the bases before it run.
// A diff base beyond PROJECT_GIT_INLINE_RELEASE_SIZE_LIMIT is destroyed by a job that holds its
// entry until it is taken; a smaller one, and every one while no job is free or the application
// closes, by the frame that lets go of it.
static void test_large_base_released_by_job() {
    String directory = repository_create("released", "");
    git(directory, "head -c %llu /dev/zero | tr '\\0' 'a' > large.txt",
        (unsigned long long)PROJECT_GIT_INLINE_RELEASE_SIZE_LIMIT + 1);
    write_file(directory, "small.txt", "small\n");
    commit_all(directory, "first");

    app_begin(800, 480, 2.0f, &directory, 1);
    uint32_t small_tab_index = open_file(directory, "small.txt");
    CHECK(app.tabs[small_tab_index].diff.base_kind == DiffBaseKind::Present && used_diff_base_count() == 1);
    CHECK(tab_close(&app, small_tab_index) && used_diff_base_count() == 0);

    uint32_t tab_index = open_file(directory, "large.txt");
    CHECK(app.tabs[tab_index].diff.base_kind == DiffBaseKind::Present && used_diff_base_count() == 1);
    const ProjectGitDiffBase *diff_base = &app.git_tables.diff_bases[app.tabs[tab_index].git.diff_base_index];
    CHECK(diff_base->arena.used_size > PROJECT_GIT_INLINE_RELEASE_SIZE_LIMIT);
    CHECK(tab_close(&app, tab_index));
    CHECK(diff_base->is_used && diff_base->is_released && diff_base->job_count == 1 && app.jobs.started_count > 0);
    app_run_until_idle(&app);
    CHECK(used_diff_base_count() == 0 && app.jobs.started_count == 0);

    tab_index = open_file(directory, "large.txt");
    CHECK(app.tabs[tab_index].diff.base_kind == DiffBaseKind::Present && used_diff_base_count() == 1);
    uint32_t held_jobs[JOB_LIMIT];
    uint32_t held_count = 0;
    while (held_count < JOB_LIMIT) {
        uint32_t job_index = job_allocate(&app, JOB_KIND_NONE);
        if (job_index == INVALID_INDEX) break;
        held_jobs[held_count] = job_index;
        held_count += 1;
    }
    CHECK(held_count > 0 && tab_close(&app, tab_index) && used_diff_base_count() == 0);
    for (uint32_t index = 0; index < held_count; index += 1) job_discard(&app, held_jobs[index]);
    app_run_until_idle(&app);

    // The application closes while the job holds the entry.
    tab_index = open_file(directory, "large.txt");
    CHECK(app.tabs[tab_index].diff.base_kind == DiffBaseKind::Present && used_diff_base_count() == 1);
    CHECK(tab_close(&app, tab_index) && used_diff_base_count() == 1);
    app_end();
    CHECK(tables_are_empty());
}

static void test_base_changes_while_jobs_run() {
    String directory = repository_create("restless", "");
    uint64_t line_count = test_git_scale(200000, 5000);
    git(directory, "awk 'BEGIN { for (i = 0; i < %llu; i++) printf \"line %%07d\\n\", i }' > a.txt && cp a.txt b.txt",
        (unsigned long long)line_count);
    commit_all(directory, "first");
    // Commits that are ready before the editor starts: each changes both files.
    constexpr uint32_t COMMIT_COUNT = 12;
    for (uint32_t index = 1; index <= COMMIT_COUNT; index += 1) {
        git(directory,
            "echo 'added by commit %u' >> a.txt && sed -i '' '%us/$/ changed/' b.txt && git commit -q -a -m c%u && "
            "git tag c%u",
            index, index * 3, index, index);
    }
    git(directory, "git checkout -q --detach c1");

    app_begin(800, 480, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    uint32_t a_tab_index = open_file(directory, "a.txt");
    uint32_t b_tab_index = open_file(directory, "b.txt");
    CHECK(run("text typed \nwait"));
    uint64_t start_nanoseconds = time_now_nanoseconds();
    for (uint32_t index = 2; index <= COMMIT_COUNT; index += 1) {
        // HEAD moves without the work tree; the documents stay as they are.
        git(directory, "git update-ref --no-deref HEAD c%u", index);
        project_git_request_check(&app, project_index);
        for (uint32_t frame = 0; frame < index % 4; frame += 1) app_run_frame(&app, nullptr, 0);
        if (index % 5 == 0) CHECK(run("text more "));
        CHECK(tab_hunks_are_exact(a_tab_index,
                                  document_bytes(&project_git_tab_diff_base(&app, a_tab_index)->document, &git_arena)));
    }
    notice();
    print_time("the base changed 11 times while the jobs of the bases before ran", start_nanoseconds);
    CHECK(base_commit_is(project_index, directory, "c12") && base_files_are(project_index, directory, "c12"));
    CHECK(tab_matches_base(a_tab_index, directory, "c12", "a.txt") &&
          tab_matches_base(b_tab_index, directory, "c12", "b.txt"));
    CHECK(used_base_count() == 1 && used_diff_base_count() == 2 && app.jobs.started_count == 0);
    CHECK(run("key Command+S\nwait") && project_close(&app, project_index));
    app_run_until_idle(&app);
    CHECK(tables_are_empty());
    app_end();
}

// More tabs at once than there are jobs: the documents take the job table, and the part gets its
// jobs as they are given back.
static void test_hundred_tabs() {
    String directory = repository_create("hundred", "");
    constexpr uint32_t FILE_COUNT = 250;
    git(directory, "for i in $(seq 1 %u); do printf 'file %%s\\nsecond line\\n' $i > file$i.txt; done", FILE_COUNT);
    commit_all(directory, "first");
    git(directory, "for i in $(seq 1 %u); do printf 'file %%s\\nsecond line, changed\\n' $i > file$i.txt; done", FILE_COUNT);

    app_begin(800, 480, 2.0f, nullptr, 0);
    uint64_t start_nanoseconds = time_now_nanoseconds();
    CHECK(app_open_path(&app, directory));
    uint32_t project_index = project_of(directory);
    uint32_t opened_count = 0;
    for (uint32_t index = 1; index <= FILE_COUNT; index += 1) {
        char name[32];
        snprintf(name, sizeof(name), "file%u.txt", index);
        if (tab_open(&app, project_index, path_in(directory, name)) != INVALID_INDEX) opened_count += 1;
    }
    CHECK(opened_count == FILE_COUNT && app.jobs.started_count == FILE_COUNT);
    // The job table is full with a few more: the repository cannot even be opened yet.
    uint32_t held_jobs[JOB_LIMIT];
    uint32_t held_count = 0;
    while (held_count < JOB_LIMIT) {
        uint32_t job_index = job_allocate(&app, JOB_KIND_NONE);
        if (job_index == INVALID_INDEX) break;
        held_jobs[held_count] = job_index;
        held_count += 1;
    }
    CHECK(held_count == JOB_LIMIT - FILE_COUNT);
    app_run_frame(&app, nullptr, 0);
    for (uint32_t index = 0; index < held_count; index += 1) job_discard(&app, held_jobs[index]);
    uint64_t longest_nanoseconds = run_until_idle_measured();
    print_time("250 tabs opened at once have their hunks after", start_nanoseconds);
    test_git_print_time("the longest frame on the way (CPU of the main loop thread)", longest_nanoseconds);
    const Project *project = &app.projects[project_index];
    CHECK(project->tab_count == FILE_COUNT && used_diff_base_count() == FILE_COUNT);
    uint32_t exact_count = 0;
    for (uint32_t position = 0; position < project->tab_count; position += 1) {
        const Tab *tab = &app.tabs[project->tab_indices[position]];
        const DiffHunk *hunk = &tab->diff.hunks.items[0];
        bool is_exact = tab->diff.base_kind == DiffBaseKind::Present && tab->diff.has_hunks && tab->diff.hunks.count == 1 &&
                        hunk->base_first_line == 1 && hunk->base_line_count == 1 && hunk->document_first_line == 1 &&
                        hunk->document_line_count == 1;
        exact_count += is_exact ? 1 : 0;
    }
    CHECK(exact_count == FILE_COUNT && message_is(""));
    CHECK(tab_matches_base(project->tab_indices[FILE_COUNT - 1], directory, "HEAD", "file250.txt"));
    app_end();
}

// A repository of many files: the files of the base are listed in a job, and a tab finds its file
// among them.
static void test_many_files() {
    uint64_t file_count = test_git_scale(100000, 4000);
    String directory = repository_create("many", "");
    // The tree is built from a listing: no file of it is ever in the work tree.
    git(directory,
        "blob=$(echo content | git hash-object -w --stdin); "
        "awk -v blob=$blob 'BEGIN { for (i = 0; i < %llu; i++) "
        "printf \"100644 blob %%s\\tdir%%03d/sub%%02d/file%%06d.txt\\n\", blob, i %% 500, i %% 37, i }' | "
        "git update-index --add --index-info",
        (unsigned long long)file_count);
    write_file(directory, "edited.txt", "one\ntwo\n");
    git(directory, "git add edited.txt && git commit -q -m many");

    app_begin(800, 480, 2.0f, nullptr, 0);
    uint64_t start_nanoseconds = time_now_nanoseconds();
    CHECK(app_open_path(&app, directory));
    uint64_t longest_nanoseconds = run_until_idle_measured();
    printf("  a repository of %llu files:\n", (unsigned long long)file_count + 1);
    print_time("from opening the project to the files of its base", start_nanoseconds);
    test_git_print_time("the longest frame on the way (CPU of the main loop thread)", longest_nanoseconds);
    uint32_t project_index = project_of(directory);
    const ProjectGitBase *base = project_base(project_index);
    CHECK(base != nullptr && base->file_count == file_count + 1);
    CHECK(base_files_are(project_index, directory, "HEAD"));
    if (base != nullptr) printf("  the files of the base take %.1f MB\n", (double)base->arena.used_size / 1048576.0);

    start_nanoseconds = time_now_nanoseconds();
    uint32_t tab_index = open_file(directory, "edited.txt");
    print_time("a file opened in it has its hunks after", start_nanoseconds);
    CHECK(run("text typed \nwait") && app.tabs[tab_index].diff.hunks.count == 1);
    CHECK(tab_matches_base(tab_index, directory, "HEAD", "edited.txt"));

    // A commit beside the editor with the same tree keeps the files; one with another tree lists
    // them again.
    start_nanoseconds = time_now_nanoseconds();
    git(directory, "git commit -q --allow-empty -m again");
    uint64_t git_nanoseconds = time_now_nanoseconds() - start_nanoseconds;
    start_nanoseconds = time_now_nanoseconds();
    notice();
    print_time("a commit with the same tree is noticed and taken in", start_nanoseconds);
    CHECK(project_base(project_index) == base && base_commit_is(project_index, directory, "HEAD"));
    CHECK(run("key Command+S\nwait"));
    git(directory, "git commit -q -m edited edited.txt");
    start_nanoseconds = time_now_nanoseconds();
    notice();
    print_time("a commit with another tree is noticed and taken in", start_nanoseconds);
    test_git_print_time("(git itself took this long for a commit)", git_nanoseconds);
    CHECK(base_commit_is(project_index, directory, "HEAD") && base_files_are(project_index, directory, "HEAD"));
    CHECK(app.tabs[tab_index].diff.hunks.count == 0 && used_base_count() == 1);
    app_end();
}

// The numbers of the report: a file of ten thousand lines, a typed character, an idle frame.
static void test_measurements() {
    String directory = repository_create("measured", "");
    git(directory,
        "awk 'BEGIN { for (i = 0; i < 10000; i++) printf \"    value_%%05d = compute(%%d, argument);\\n\", i, i }' "
        "> ten.cpp");
    commit_all(directory, "first");
    git(directory,
        "awk '{ if (NR %% 100 == 50) print $0 \" // changed\"; else print $0 }' ten.cpp > changed && mv changed ten.cpp");

    app_begin(800, 480, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    uint64_t start_nanoseconds = time_now_nanoseconds();
    CHECK(app_open_path(&app, path_in(directory, "ten.cpp")));
    uint64_t longest_nanoseconds = run_until_idle_measured();
    print_time("a file of 10000 lines: from opening it to its hunks on screen", start_nanoseconds);
    test_git_print_time("the longest frame on the way (CPU of the main loop thread)", longest_nanoseconds);
    uint32_t tab_index = tab_of(path_in(directory, "ten.cpp"));
    const Tab *tab = &app.tabs[tab_index];
    CHECK(tab->diff.hunks.count == 100 && tab_hunks_equal_git_diff(tab_index, directory, "HEAD", "ten.cpp"));

    // A typed character is in the hunks of the frame that applied it, before any job ran.
    uint64_t typed_nanoseconds = 0;
    uint32_t same_frame_count = 0;
    constexpr uint32_t TYPED_COUNT = 50;
    String base_text = base_file_bytes(directory, "HEAD", "ten.cpp");
    for (uint32_t index = 0; index < TYPED_COUNT; index += 1) {
        CHECK(run(index % 10 == 9 ? "key Return" : "text q"));
        const AppFrameTimes *times = &app.frame_times;
        typed_nanoseconds += times->events_nanoseconds + times->update_nanoseconds + times->draw_nanoseconds;
        // The hunks turn the base into the document, which holds the character: they hold it too.
        bool is_reflected = tab->diff.hunks.count == 101 && tab->diff.hunks.items[0].document_first_line == 0 &&
                            tab_hunks_are_exact(tab_index, base_text);
        same_frame_count += is_reflected ? 1 : 0;
    }
    CHECK(same_frame_count == TYPED_COUNT && tab->git.compute_job_index == INVALID_INDEX && tab->diff.needs_compute);
    CHECK(tab_matches_base(tab_index, directory, "HEAD", "ten.cpp"));
    printf("  a typed character is in the hunks of its own frame: %u of %u; such a frame takes %.3f ms\n", same_frame_count,
           TYPED_COUNT, (double)typed_nanoseconds / TYPED_COUNT / 1e6);
    start_nanoseconds = time_now_nanoseconds();
    app_run_until_idle(&app);
    print_time("the compute job after the typing, to its result installed", start_nanoseconds);
    CHECK(!tab->diff.needs_compute && tab_matches_base(tab_index, directory, "HEAD", "ten.cpp"));

    // Nothing changes: what the part does in a frame.
    constexpr uint32_t IDLE_COUNT = 20000;
    start_nanoseconds = test_thread_time_nanoseconds();
    for (uint32_t index = 0; index < IDLE_COUNT; index += 1) project_git_update(&app);
    uint64_t idle_nanoseconds = test_thread_time_nanoseconds() - start_nanoseconds;
    printf("  project_git_update when nothing changes: %.0f ns per frame\n", (double)idle_nanoseconds / IDLE_COUNT);
    CHECK(app.jobs.started_count == 0 && !tab->diff.needs_compute);
    CHECK(idle_nanoseconds / IDLE_COUNT < 100000);

    const ProjectGitDiffBase *diff_base = &app.git_tables.diff_bases[tab->git.diff_base_index];
    const ProjectGitBase *base = project_base(project_index);
    printf("  memory: the base of the tab takes %.2f MB (text %.2f MB of a %.2f MB file, line hashes %.2f MB); the files of "
           "the base %.2f MB\n",
           (double)(diff_base->arena.used_size + diff_base->base.hashes.count * 8) / 1048576.0,
           (double)diff_base->arena.used_size / 1048576.0,
           (double)app.documents[tab->document_index].document.size / 1048576.0,
           (double)diff_base->base.hashes.count * 8.0 / 1048576.0,
           base != nullptr ? (double)base->arena.used_size / 1048576.0 : 0.0);
    app_end();
}

int main() {
    project_git_tests_begin();

    test_base_limits();
    end_test("base_limits");
    long_repository_create();
    test_million_lines();
    end_test("million_lines");
    test_tab_closed_while_jobs_run();
    end_test("tab_closed_while_jobs_run");
    test_large_base_released_by_job();
    end_test("large_base_released_by_job");
    test_base_changes_while_jobs_run();
    end_test("base_changes_while_jobs_run");
    test_hundred_tabs();
    end_test("hundred_tabs");
    test_many_files();
    end_test("many_files");
    test_measurements();
    end_test("measurements");
    test_shallow_clone();
    end_test("shallow_clone");

    project_git_tests_end();
    return test_finish("app_project_git_limits");
}
