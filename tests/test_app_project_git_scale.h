#pragma once

#include "test_app_project_git_fixture.h"

#include <time.h>

// What the tests of project_git at scale share: tests/test_app_project_git_scale.cpp and
// tests/test_app_project_git_scale_touched.cpp, two executables so that neither comes near the
// time a test may take when the machine is busy.

// The time the calling thread has run: what a frame costs, whatever else the machine is doing.
// Every "frame" time below is measured with it; the other times are elapsed times.
static inline uint64_t thread_run_nanoseconds() {
    return test_thread_time_nanoseconds();
}

static uint64_t max_frame_nanoseconds;

// Runs frames as jobs finish until the project has finished `run_count` more runs of its list,
// and keeps the longest frame.
static inline bool run_until_listed(uint32_t project_index, uint64_t run_count) {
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
static inline void write_files(String directory, uint32_t file_count, const char *suffix) {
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
static inline bool wait_for_run_end(uint32_t project_index) {
    const ProjectGit *project_git = &app.projects[project_index].git;
    while (project_git->list_job_index != INVALID_INDEX) {
        if (!run_until_listed(project_index, 1)) return false;
    }
    return true;
}

// Commits `file_count` files as write_files writes them and checks them out. The commit is made
// by `git fast-import`, which writes one pack: adding the files one by one costs a loose object each.
static inline void commit_files(String directory, uint32_t file_count) {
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

// The number of files of the repository of 100000 files: as large as that only with
// CX_MEASURE_FULL=1 in the plain run of the optimized build, because its files are written five
// times, which takes minutes on a busy machine.
static inline uint64_t big_file_scale(uint64_t full_count, uint64_t reduced_count) {
    const char *value = getenv("CX_MEASURE_FULL");
    return value != nullptr && value[0] == '1' ? test_git_scale(full_count, reduced_count) : reduced_count;
}
