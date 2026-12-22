#include "test_app_project_git_fixture.h"

#include <time.h>

// Pathological inputs and measurements of the second half of project_git. Each test prints what
// it took; the full sizes are those of the plain run of the optimized build, and the repository of
// 100000 files is as large as that only with CX_MEASURE_FULL=1 there: its files are written five
// times, which takes minutes on a busy machine.

// The time the calling thread has run: what a frame costs, whatever else the machine is doing.
// Every "frame" time below is measured with it; the other times are elapsed times.
static uint64_t thread_run_nanoseconds() {
    return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
}

static uint64_t max_frame_nanoseconds;

// Runs frames as jobs finish until the project has finished `run_count` more runs of its list,
// and keeps the longest frame.
static bool run_until_listed(uint32_t project_index, uint64_t run_count) {
    static PlatformEvent events[8];
    const ProjectGit *project_git = &app.projects[project_index].git;
    uint64_t wanted_run_count = project_git->list_run_count + run_count;
    for (uint32_t frame = 0; frame < 10000000 && project_git->list_run_count < wanted_run_count; frame += 1) {
        if (app.jobs.started_count == 0 && app_wait_timeout_seconds(&app) < 0.0) return false;
        uint32_t event_count = 0;
        if (app.jobs.started_count > 0 && app_wait_timeout_seconds(&app) != 0.0)
            event_count = platform_wait_events(events, 8, 0.002);
        uint64_t start_nanoseconds = thread_run_nanoseconds();
        app_run_frame(&app, events, event_count);
        max_frame_nanoseconds = maximum(max_frame_nanoseconds, thread_run_nanoseconds() - start_nanoseconds);
    }
    return project_git->list_run_count >= wanted_run_count;
}

// `file_count` files of one line each, in directories of 500.
static void write_files(String directory, uint32_t file_count, const char *suffix) {
    char path[256];
    for (uint32_t index = 0; index < file_count; index += 1) {
        if (index % 500 == 0) {
            snprintf(path, sizeof(path), "%s/d%04u", test_c_string(directory), index / 500);
            mkdir(path, 0755);
        }
        snprintf(path, sizeof(path), "%s/d%04u/f%06u.txt", test_c_string(directory), index / 500, index);
        FILE *file = fopen(path, "w");
        ASSERT(file != nullptr);
        fprintf(file, "file %u%s\n", index, suffix);
        fclose(file);
    }
}

// Waits for the run that is under way, if there is one: it started with the limits it found, and
// on a busy machine the watch reports what the fixture wrote long after it was written.
static bool wait_for_run_end(uint32_t project_index) {
    const ProjectGit *project_git = &app.projects[project_index].git;
    while (project_git->list_job_index != INVALID_INDEX) {
        if (!run_until_listed(project_index, 1)) return false;
    }
    return true;
}

// Commits `file_count` files as write_files writes them and checks them out. The commit is made
// by `git fast-import`, which writes one pack: adding the files one by one costs a loose object each.
static void commit_files(String directory, uint32_t file_count) {
    uint64_t start_nanoseconds = time_now_nanoseconds();
    String stream_path = path_in(directory, ".git/fixture-stream");
    FILE *stream = fopen(test_c_string(stream_path), "w");
    ASSERT(stream != nullptr);
    fprintf(stream, "commit refs/heads/main\ncommitter Fixture <fixture@example.com> 1700000000 +0000\ndata 6\nfirst\n\n");
    for (uint32_t index = 0; index < file_count; index += 1) {
        char content[32];
        int32_t size = snprintf(content, sizeof(content), "file %u\n", index);
        fprintf(stream, "M 100644 inline d%04u/f%06u.txt\ndata %d\n%s", index / 500, index, size, content);
    }
    fclose(stream);
    git(directory, "git fast-import --quiet < .git/fixture-stream && rm .git/fixture-stream && git reset -q --hard main");
    test_git_print_time("(the fixture: committing the files and checking them out)",
                        time_now_nanoseconds() - start_nanoseconds);
}

static String big_repository;
static uint32_t big_file_count;

static uint64_t big_file_scale(uint64_t full_count, uint64_t reduced_count) {
    const char *value = getenv("CX_MEASURE_FULL");
    return value != nullptr && value[0] == '1' ? test_git_scale(full_count, reduced_count) : reduced_count;
}

// A repository of 100000 files: the first run, a run when nothing changed, and every file changed.
static void test_many_files() {
    big_file_count = (uint32_t)big_file_scale(100000, 2000);
    big_repository = repository_create("many-files", "");
    commit_files(big_repository, big_file_count);

    uint64_t start_nanoseconds = time_now_nanoseconds();
    app_begin(800, 480, 2.0f, &big_repository, 1);
    uint32_t project_index = project_of(big_repository);
    const ProjectGit *project_git = &app.projects[project_index].git;
    test_git_print_time("opening the project to its first list, nothing changed",
                        time_now_nanoseconds() - start_nanoseconds);
    // More than one run when the watch still reports what the fixture wrote.
    CHECK(project_git->list_run_count >= 1 && project_git_changed_files(&app, project_index).count == 0);
    CHECK(project_base(project_index)->file_count == big_file_count);

    max_frame_nanoseconds = 0;
    start_nanoseconds = time_now_nanoseconds();
    project_git_request_changed_files(&app, project_index);
    CHECK(run_until_listed(project_index, 1));
    test_git_print_time("a run when nothing changed", time_now_nanoseconds() - start_nanoseconds);
    test_git_print_time("the longest frame during it", max_frame_nanoseconds);
    app_end();

    // Every file changed: the content, and with it the size.
    start_nanoseconds = time_now_nanoseconds();
    write_files(big_repository, big_file_count, ", changed");
    test_git_print_time("(the fixture: writing every file)", time_now_nanoseconds() - start_nanoseconds);
    start_nanoseconds = time_now_nanoseconds();
    app_begin(800, 480, 2.0f, &big_repository, 1);
    project_index = project_of(big_repository);
    project_git = &app.projects[project_index].git;
    test_git_print_time("opening the project to its first list, every file changed",
                        time_now_nanoseconds() - start_nanoseconds);
    ProjectGitChangedFiles shown = project_git_changed_files(&app, project_index);
    CHECK(shown.count == big_file_count && !shown.is_truncated && shown.unverified_count == 0);
    start_nanoseconds = time_now_nanoseconds();
    CHECK(changed_files_equal_status(project_index, big_repository, "."));
    test_git_print_time("git status and the comparison with it", time_now_nanoseconds() - start_nanoseconds);

    max_frame_nanoseconds = 0;
    start_nanoseconds = time_now_nanoseconds();
    project_git_request_changed_files(&app, project_index);
    CHECK(run_until_listed(project_index, 1));
    test_git_print_time("a run that finds the same list", time_now_nanoseconds() - start_nanoseconds);
    test_git_print_time("the longest frame during it", max_frame_nanoseconds);
    // The watch may still report the files that were written: runs that change nothing either.
    app_run_until_idle(&app);
    CHECK(project_git_changed_files(&app, project_index).generation == shown.generation && used_changed_list_count() == 1);

    // How a path of the files tree differs from the base, for every file and every directory.
    char path[64];
    uint32_t wrong_count = 0;
    start_nanoseconds = time_now_nanoseconds();
    for (uint32_t index = 0; index < big_file_count; index += 1) {
        uint32_t size = (uint32_t)snprintf(path, sizeof(path), "d%04u/f%06u.txt", index / 500, index);
        wrong_count += project_git_path_state(&app, project_index, {(uint8_t *)path, size}, &app.frame_arena) !=
                               ProjectGitPathState::Modified
                           ? 1
                           : 0;
        if (index % 500 != 0) continue;
        wrong_count += project_git_path_state(&app, project_index, {(uint8_t *)path, 5}, &app.frame_arena) !=
                               ProjectGitPathState::HoldsChanges
                           ? 1
                           : 0;
    }
    uint64_t elapsed_nanoseconds = time_now_nanoseconds() - start_nanoseconds;
    CHECK(wrong_count == 0);
    test_git_print_time("project_git_path_state, for 1000 paths",
                        elapsed_nanoseconds * 1000 / (big_file_count + big_file_count / 500));
    CHECK(project_git_path_state(&app, project_index, string_literal("d0000/f999999.txt"), &app.frame_arena) ==
          ProjectGitPathState::Unchanged);

    // The cost of the part in a frame in which nothing changes.
    app_run_until_idle(&app);
    start_nanoseconds = thread_run_nanoseconds();
    for (uint32_t round = 0; round < 1000; round += 1) {
        project_git_update(&app);
        app.status_line.item_count = 0;
        project_git_add_status_items(&app);
    }
    test_git_print_time("update and status items, 1000 frames in which nothing changes",
                        thread_run_nanoseconds() - start_nanoseconds);
    app_end();
    CHECK(used_changed_list_count() == 0 && used_base_count() == 0 && used_repository_count() == 0);
}

// Every file was touched and holds what it held: each has to be read. The limits of a run hold,
// and what was not read is listed as unverified.
static void test_every_file_touched() {
    // Written again with what they held, and dated long ago, so that what a run reads of them is
    // kept for the next (GIT_HASH_RACY_MARGIN_NANOSECONDS).
    write_files(big_repository, big_file_count, "");
    git(big_repository, "find . -name 'f*.txt' -exec touch -t 200201010000 {} +");
    app_begin(800, 480, 2.0f, nullptr, 0);
    uint64_t start_nanoseconds = time_now_nanoseconds();
    CHECK(app_open_path(&app, big_repository));
    uint32_t project_index = project_of(big_repository);
    ProjectGit *project_git = &app.projects[project_index].git;
    // A file has 7 to 12 bytes: room for 1000 to 1715 of them.
    project_git->hashed_size_limit = 12000;
    CHECK(run_until_listed(project_index, 1));
    test_git_print_time("a run that may read 12000 bytes of touched files", time_now_nanoseconds() - start_nanoseconds);
    ProjectGitChangedFiles shown = project_git_changed_files(&app, project_index);
    uint32_t read_count = big_file_count - shown.count;
    printf("  %u of %u touched files were read, %u are listed as unverified\n", read_count, big_file_count,
           shown.unverified_count);
    CHECK(shown.count == shown.unverified_count && read_count >= 1000 && read_count <= 1715 && shown.count > 0);
    bool is_every_item_modified = true;
    for (uint32_t index = 0; index < shown.count; index += 1) {
        is_every_item_modified = is_every_item_modified && shown.items[index].kind == GitChangeKind::Modified;
    }
    CHECK(is_every_item_modified);
    // A file that is larger than the limit for one file is not read either; what the runs before
    // read is known.
    project_git->hashed_size_limit = PROJECT_GIT_HASHED_SIZE_LIMIT;
    project_git->hashed_file_size_limit = 4;
    CHECK(wait_for_run_end(project_index));
    shown = project_git_changed_files(&app, project_index);
    read_count = big_file_count - shown.count;
    CHECK(read_count >= 1000 && shown.count > 0);
    project_git_request_changed_files(&app, project_index);
    CHECK(run_until_listed(project_index, 1));
    shown = project_git_changed_files(&app, project_index);
    CHECK(shown.count == shown.unverified_count && shown.count == big_file_count - read_count);
    // With the limits of the application every file is read, and none is changed.
    project_git->hashed_file_size_limit = PROJECT_GIT_HASHED_FILE_SIZE_LIMIT;
    CHECK(wait_for_run_end(project_index));
    start_nanoseconds = time_now_nanoseconds();
    project_git_request_changed_files(&app, project_index);
    CHECK(run_until_listed(project_index, 1));
    test_git_print_time("a run that reads every touched file", time_now_nanoseconds() - start_nanoseconds);
    CHECK(project_git_changed_files(&app, project_index).count == 0);
    CHECK(changed_files_equal_status(project_index, big_repository, "."));
    app_end();
}

// The project is closed while its list runs.
static void test_closed_while_listing() {
    // Every file is touched once more, so that the run has all of them to read.
    git(big_repository, "find . -name 'f*.txt' -exec touch -t 200301010000 {} +");
    app_begin(800, 480, 2.0f, nullptr, 0);
    CHECK(app_open_path(&app, big_repository));
    uint32_t project_index = project_of(big_repository);
    const ProjectGit *project_git = &app.projects[project_index].git;
    static PlatformEvent events[8];
    for (uint32_t frame = 0; frame < 1000000 && project_git->list_job_index == INVALID_INDEX; frame += 1) {
        uint32_t event_count = app.jobs.started_count > 0 ? platform_wait_events(events, 8, 0.001) : 0;
        app_run_frame(&app, events, event_count);
    }
    CHECK(project_git->list_job_index != INVALID_INDEX && used_changed_list_count() == 1);
    uint64_t start_nanoseconds = time_now_nanoseconds();
    CHECK(project_close(&app, project_index));
    test_git_print_time("closing the project while its list runs", time_now_nanoseconds() - start_nanoseconds);
    app_run_until_idle(&app);
    test_git_print_time("until the job was taken", time_now_nanoseconds() - start_nanoseconds);
    CHECK(app.project_count == 0 && used_changed_list_count() == 0 && used_base_count() == 0 &&
          used_repository_count() == 0);
    // Opened again, the list is whole.
    CHECK(app_open_path(&app, big_repository));
    app_run_until_idle(&app);
    project_index = project_of(big_repository);
    CHECK(project_git_changed_files(&app, project_index).count == 0);
    CHECK(changed_files_equal_status(project_index, big_repository, "."));
    app_end();
}

// git has its index locked, and rewrites it, while the list runs: a list that may mix two states
// is not shown.
static void test_index_rewritten() {
    String directory = repository_create("rewritten", "");
    uint32_t file_count = (uint32_t)test_git_scale(20000, 1000);
    commit_files(directory, file_count);
    write_file(directory, "d0000/f000000.txt", "changed\n");
    app_begin(800, 480, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    const ProjectGit *project_git = &app.projects[project_index].git;
    ProjectGitChangedFiles shown = project_git_changed_files(&app, project_index);
    CHECK(shown.count == 1 && message_is(""));

    // A lock that stays: the runs are repeated, then the status line says why the list is old.
    git(directory, "touch .git/index.lock");
    write_file(directory, "d0000/f000001.txt", "changed too\n");
    uint64_t run_count = project_git->list_run_count;
    uint64_t start_nanoseconds = time_now_nanoseconds();
    project_git_request_changed_files(&app, project_index);
    app_run_until_idle(&app);
    test_git_print_time("the runs against a locked index, until they give up", time_now_nanoseconds() - start_nanoseconds);
    // A change the watch reports during these runs is a reason to begin again.
    CHECK(project_git->list_run_count >= run_count + PROJECT_GIT_LIST_RETRY_LIMIT + 1);
    CHECK(project_git->list_retry_count == PROJECT_GIT_LIST_RETRY_LIMIT + 1 && !project_git->is_list_wanted);
    CHECK(project_git_changed_files(&app, project_index).generation == shown.generation && used_changed_list_count() == 1);
    CHECK(message_is("rewritten: the changed files are not current: git keeps its index locked (index.lock); they are "
                     "listed again when that changes"));
    // Still locked at the next check: one run more, and nothing is said twice.
    status_line_set_message(&app, MessageKind::Information, {});
    run_count = project_git->list_run_count;
    notice();
    CHECK(project_git->list_run_count > run_count && message_is(""));
    CHECK(project_git_changed_files(&app, project_index).generation == shown.generation);
    git(directory, "rm .git/index.lock");
    notice();
    CHECK(project_git_changed_files(&app, project_index).count == 2 &&
          changed_files_equal_status(project_index, directory, "."));
    CHECK(project_git->list_retry_count == 0);

    // git adds and resets every file again and again while lists are asked for.
    char command[2048];
    snprintf(
        command, sizeof(command),
        "cd '%s' && (for i in 1 2 3 4 5 6 7 8; do git add -A . && git reset -q && git rm -q --cached d0001/f000500.txt && "
        "git reset -q; done; touch ../rewritten-done) > /dev/null 2>&1 &",
        test_c_string(directory));
    CHECK(system(command) == 0);
    String done_path = path_in(directory, "../rewritten-done");
    uint64_t stale_run_count = project_git->list_stale_run_count;
    run_count = project_git->list_run_count;
    start_nanoseconds = time_now_nanoseconds();
    while (!test_path_exists(done_path) && time_now_nanoseconds() - start_nanoseconds < 120ull * 1000000000) {
        project_git_request_changed_files(&app, project_index);
        pump_events(20);
        // Whatever is shown was current when its run ended: a list git could have printed.
        ProjectGitChangedFiles current = project_git_changed_files(&app, project_index);
        CHECK(current.generation != 0 && current.count >= 2 && current.count <= 3);
    }
    CHECK(test_path_exists(done_path));
    printf("  %llu runs while git rewrote its index, %llu of them seen as not current\n",
           (unsigned long long)(project_git->list_run_count - run_count),
           (unsigned long long)(project_git->list_stale_run_count - stale_run_count));
    notice();
    pump_events(700);
    CHECK(changed_files_equal_status(project_index, directory, ".") &&
          project_git_changed_files(&app, project_index).count == 2);
    app_end();
}

static String repository_with_packed_refs(const char *name, uint32_t tag_count) {
    String directory = repository_create(name, "");
    write_file(directory, "notes.txt", "one\n");
    commit_all(directory, "first");
    String commit_id = git(directory, "git rev-parse HEAD");
    String path = path_in(directory, ".git/packed-refs");
    FILE *file = fopen(test_c_string(path), "w");
    ASSERT(file != nullptr);
    fprintf(file, "# pack-refs with: peeled fully-peeled sorted \n");
    for (uint32_t index = 0; index < tag_count; index += 1) {
        fprintf(file, "%.*s refs/tags/release-%06u\n", (int)commit_id.size, (const char *)commit_id.data, index);
    }
    fclose(file);
    return directory;
}

static void send_key(Key key, uint8_t modifiers) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::KeyPress;
    event.key = key;
    event.modifiers = modifiers;
    uint64_t start_nanoseconds = thread_run_nanoseconds();
    app_run_frame(&app, &event, 1);
    max_frame_nanoseconds = maximum(max_frame_nanoseconds, thread_run_nanoseconds() - start_nanoseconds);
}

static void send_text(const char *text) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::TextInput;
    event.text = string_from_c_string(text);
    uint64_t start_nanoseconds = thread_run_nanoseconds();
    app_run_frame(&app, &event, 1);
    max_frame_nanoseconds = maximum(max_frame_nanoseconds, thread_run_nanoseconds() - start_nanoseconds);
}

// As many refs as the picker lists, and one more; a key press in every frame.
static void test_many_refs() {
    uint32_t tag_count = (uint32_t)test_git_scale(GIT_REF_LIMIT - 1, 3000);
    String directory = repository_with_packed_refs("many-refs", tag_count);
    String counted = git(directory, "git for-each-ref | wc -l");
    uint64_t git_ref_count = 0;
    CHECK(string_parse_uint64(string_trim(counted), &git_ref_count) && git_ref_count == tag_count + 1);
    app_begin(1400, 900, 2.0f, &directory, 1);
    const ProjectGitBasePicker *picker = &app.git_tables.base_picker;

    uint64_t start_nanoseconds = time_now_nanoseconds();
    CHECK(run("key Shift+Command+B\nwait") && picker->is_open);
    test_git_print_time("opening the base picker to its complete list", time_now_nanoseconds() - start_nanoseconds);
    CHECK(picker->ref_count == tag_count + 1 && picker->matches.count == tag_count + 2);
    CHECK(picker->list_result == GitResult::Ok && picker->filter_next_row == tag_count + 2);

    // A character in every frame, without waiting for the filter to finish.
    max_frame_nanoseconds = 0;
    start_nanoseconds = time_now_nanoseconds();
    const char *characters[] = {"e", "-", "0", "0", "1"};
    for (uint32_t index = 0; index < 5; index += 1) send_text(characters[index]);
    uint32_t frame_count = 5;
    while (picker->filter_next_row < picker->ref_count + 1) {
        uint64_t frame_start_nanoseconds = thread_run_nanoseconds();
        app_run_frame(&app, nullptr, 0);
        max_frame_nanoseconds = maximum(max_frame_nanoseconds, thread_run_nanoseconds() - frame_start_nanoseconds);
        frame_count += 1;
    }
    test_git_print_time("five characters, one per frame, to the filtered list", time_now_nanoseconds() - start_nanoseconds);
    printf("  in %u frames\n", frame_count);
    test_git_print_time("the longest of these frames", max_frame_nanoseconds);
    uint64_t expected_match_count = tag_count >= 2000 ? 1000 : 0;
    for (uint32_t index = 0; index < tag_count && tag_count < 2000; index += 1) {
        expected_match_count += index / 1000 == 1 ? 1 : 0;
    }
    CHECK(picker->matches.count == expected_match_count);

    // The keys that move through the whole list, one per frame.
    for (uint32_t index = 0; index < 5; index += 1) send_key(Key::Backspace, 0);
    app_run_until_idle(&app);
    CHECK(picker->matches.count == tag_count + 2);
    const Key keys[] = {Key::End, Key::Home, Key::PageDown, Key::PageDown, Key::Down, Key::Up, Key::PageUp, Key::End};
    for (uint32_t round = 0; round < 51; round += 1) {
        // The first round draws glyphs for the first time.
        if (round == 1) max_frame_nanoseconds = 0;
        for (uint32_t index = 0; index < 8; index += 1) send_key(keys[index], 0);
    }
    test_git_print_time("the longest frame of 400 with a key that moves the selection", max_frame_nanoseconds);
    CHECK(picker->selected_match_index == tag_count + 1 && picker->scroll_y > 0.0);
    save_frame("project_git_picker_many_refs");
    CHECK(run("key Return\nwait") && !picker->is_open);
    const ProjectGitBaseChoice *choice = &app.projects[project_of(directory)].git.base_choice;
    char last_name[64];
    snprintf(last_name, sizeof(last_name), "release-%06u", tag_count - 1);
    CHECK(choice->kind == ProjectGitBaseKind::MergeBase && choice->ref_kind == GitRefKind::Tag &&
          string_equals({choice->ref_name, choice->ref_name_size}, string_from_c_string(last_name)));
    CHECK(base_commit_is(project_of(directory), directory, "HEAD"));
    app_end();

    // One ref more than the limit: the list is cut, and the popup says so.
    if (tag_count + 1 == GIT_REF_LIMIT) {
        git(directory, "git branch another");
        app_begin(1400, 900, 2.0f, &directory, 1);
        CHECK(run("key Shift+Command+B\nwait") && picker->is_open);
        CHECK(picker->list_result == GitResult::LimitExceeded && picker->ref_count == GIT_REF_LIMIT);
        CHECK(picker->matches.count == GIT_REF_LIMIT + 1);
        save_frame("project_git_picker_refs_cut");
        app_end();
    }
}

// What the measurements ask for: 10000 refs.
static void test_ten_thousand_refs() {
    uint32_t tag_count = (uint32_t)test_git_scale(10000, 1000);
    String directory = repository_with_packed_refs("refs-10000", tag_count);
    app_begin(1400, 900, 2.0f, &directory, 1);
    const ProjectGitBasePicker *picker = &app.git_tables.base_picker;
    uint64_t start_nanoseconds = time_now_nanoseconds();
    CHECK(run("key Shift+Command+B\nwait") && picker->is_open && picker->matches.count == tag_count + 2);
    test_git_print_time("opening the base picker with 10000 refs", time_now_nanoseconds() - start_nanoseconds);
    uint64_t total_nanoseconds = 0;
    const char *characters[] = {"a", "s", "e", "-", "0", "0", "9"};
    for (uint32_t index = 0; index < 7; index += 1) {
        max_frame_nanoseconds = 0;
        send_text(characters[index]);
        total_nanoseconds += max_frame_nanoseconds;
        app_run_until_idle(&app);
    }
    test_git_print_time("a key press in its text field, the frame that takes it", total_nanoseconds / 7);
    CHECK(picker->matches.count == (tag_count == 10000 ? 1000 : 0));
    app_end();
}

// A million hunks in the active tab: the status line counts them in steps.
static void test_million_hunks() {
    String directory = repository_create("million", "");
    uint64_t hunk_count = test_git_scale(1000000, 150000);
    git(directory, "seq 1 %llu > numbers.txt", (unsigned long long)(2 * hunk_count));
    commit_all(directory, "first");
    git(directory,
        "awk 'NR %% 2 == 1 { print $0 \" changed\"; next } { print }' numbers.txt > edited && mv edited numbers.txt");
    app_begin(1800, 400, 2.0f, &directory, 1);
    uint64_t start_nanoseconds = time_now_nanoseconds();
    CHECK(app_open_path(&app, path_in(directory, "numbers.txt")));
    uint32_t tab_index = tab_of(path_in(directory, "numbers.txt"));
    const Tab *tab = &app.tabs[tab_index];
    static PlatformEvent events[8];
    while (!tab->diff.has_hunks) {
        uint32_t event_count = app.jobs.started_count > 0 ? platform_wait_events(events, 8, 0.01) : 0;
        app_run_frame(&app, events, event_count);
    }
    test_git_print_time("opening the file to its hunks", time_now_nanoseconds() - start_nanoseconds);
    // The lines as a plain walk over the hunks counts them; nearly every hunk is one modified line.
    ProjectGitLineCounts expected = {};
    for (uint64_t index = 0; index < tab->diff.hunks.count; index += 1) {
        const DiffHunk *hunk = &tab->diff.hunks.items[index];
        uint64_t modified_count = minimum(hunk->base_line_count, hunk->document_line_count);
        expected.modified_count += modified_count;
        expected.added_count += hunk->document_line_count - modified_count;
        expected.removed_count += hunk->base_line_count - modified_count;
    }
    printf("  %llu hunks: +%llu ~%llu -%llu\n", (unsigned long long)tab->diff.hunks.count,
           (unsigned long long)expected.added_count, (unsigned long long)expected.modified_count,
           (unsigned long long)expected.removed_count);
    CHECK(tab->diff.hunks.count > hunk_count - hunk_count / 100 && tab->diff.hunks.count <= hunk_count);
    CHECK(expected.modified_count + expected.added_count >= hunk_count && expected.added_count == expected.removed_count);
    hunk_count = tab->diff.hunks.count;

    // Frame by frame until the counts are there.
    ProjectGitLineCounts counts = {};
    uint32_t frame_count = 0;
    uint32_t comparing_frame_count = 0;
    max_frame_nanoseconds = 0;
    start_nanoseconds = time_now_nanoseconds();
    while (!project_git_tab_line_counts(&app, tab_index, &counts) && frame_count < 1000) {
        uint64_t frame_start_nanoseconds = thread_run_nanoseconds();
        app_run_frame(&app, nullptr, 0);
        max_frame_nanoseconds = maximum(max_frame_nanoseconds, thread_run_nanoseconds() - frame_start_nanoseconds);
        frame_count += 1;
        comparing_frame_count += status_has_item("comparing") ? 1 : 0;
    }
    uint64_t expected_frame_count = (hunk_count + PROJECT_GIT_COUNTED_HUNK_LIMIT - 1) / PROJECT_GIT_COUNTED_HUNK_LIMIT;
    printf("  the lines of %llu hunks were counted in %u frames\n", (unsigned long long)hunk_count, frame_count);
    test_git_print_time("these frames together", time_now_nanoseconds() - start_nanoseconds);
    test_git_print_time("the longest of them, with the editor area drawn", max_frame_nanoseconds);
    // The frame that took the hunks drew the status line too, and counted first.
    CHECK(frame_count + 1 == expected_frame_count && comparing_frame_count == frame_count - 1);
    CHECK(counts.added_count == expected.added_count && counts.modified_count == expected.modified_count &&
          counts.removed_count == expected.removed_count);

    // What the counting alone costs in a frame: the items without the rest of the frame.
    start_nanoseconds = thread_run_nanoseconds();
    for (uint32_t round = 0; round < 1000; round += 1) {
        app.status_line.item_count = 0;
        project_git_add_status_items(&app);
    }
    test_git_print_time("the status items of 1000 frames once the lines are counted",
                        thread_run_nanoseconds() - start_nanoseconds);
    app.tabs[tab_index].git.counted_hunks_generation -= 1;
    uint64_t longest_nanoseconds = 0;
    for (uint32_t round = 0; round < expected_frame_count; round += 1) {
        app.status_line.item_count = 0;
        start_nanoseconds = thread_run_nanoseconds();
        project_git_add_status_items(&app);
        longest_nanoseconds = maximum(longest_nanoseconds, thread_run_nanoseconds() - start_nanoseconds);
    }
    test_git_print_time("the status items of a frame that counts 65536 hunks", longest_nanoseconds);
    CHECK(project_git_tab_line_counts(&app, tab_index, &counts) && counts.modified_count == expected.modified_count);

    // An edit: the counts shown are the old ones until the new count has finished.
    char modified_part[32];
    snprintf(modified_part, sizeof(modified_part), " ~%llu", (unsigned long long)expected.modified_count);
    CHECK(run("text x") && tab->git.is_counting && status_has_item(modified_part));
    app_run_until_idle(&app);
    CHECK(project_git_tab_line_counts(&app, tab_index, &counts) && counts.modified_count == expected.modified_count);
    CHECK(tab->git.counted_hunks_generation == tab->diff.hunks_generation);
    app_end();
}

int main() {
    project_git_tests_begin();

    test_many_files();
    end_test("many_files");
    test_every_file_touched();
    end_test("every_file_touched");
    test_closed_while_listing();
    end_test("closed_while_listing");
    test_index_rewritten();
    end_test("index_rewritten");
    test_many_refs();
    end_test("many_refs");
    test_ten_thousand_refs();
    end_test("ten_thousand_refs");
    test_million_hunks();
    end_test("million_hunks");

    project_git_tests_end();
    return test_finish("app_project_git_scale");
}
