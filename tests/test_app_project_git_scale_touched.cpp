#include "test_app_project_git_scale.h"

// A repository of 100000 files of which every one was touched: the limits of a run, and a project
// that is closed while its list runs. Each test prints what it took; the full size is that of the
// plain run of the optimized build with CX_MEASURE_FULL=1 (big_file_scale).

static String big_repository;
static uint32_t big_file_count;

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

int main() {
    project_git_tests_begin();

    big_file_count = (uint32_t)big_file_scale(100000, 2000);
    big_repository = repository_create("touched-files", "");
    commit_files(big_repository, big_file_count);
    test_every_file_touched();
    end_test("every_file_touched");
    test_closed_while_listing();
    end_test("closed_while_listing");

    project_git_tests_end();
    return test_finish("app_project_git_scale_touched");
}
