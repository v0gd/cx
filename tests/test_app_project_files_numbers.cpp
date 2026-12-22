#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "app/project_files.h"
#include "app_test_helpers.h"
#include "test_git_fixture.h"

// Measurements of the files of a project on a tree of 100 thousand files in 10 thousand
// directories. The numbers are printed; the checks only keep them from growing by an order of
// magnitude unnoticed, with room for a debug build under Guard Malloc on a busy machine.

constexpr uint32_t TOP_COUNT = 10;
constexpr uint32_t MIDDLE_COUNT = 10;
constexpr uint32_t LEAF_COUNT = 100;
constexpr uint32_t FILE_COUNT = 10;
constexpr uint32_t ENTRY_COUNT = 1 + TOP_COUNT * (1 + MIDDLE_COUNT * (1 + LEAF_COUNT * (1 + FILE_COUNT)));

static Arena scratch_arena;

static void tree_create(String root) {
    CHECK(mkdir((const char *)root.data, 0755) == 0);
    CHECK(chdir((const char *)root.data) == 0);
    char path[128];
    for (uint32_t top = 0; top < TOP_COUNT; top += 1) {
        snprintf(path, sizeof(path), "module%02u", top);
        CHECK(mkdir(path, 0755) == 0);
        for (uint32_t middle = 0; middle < MIDDLE_COUNT; middle += 1) {
            snprintf(path, sizeof(path), "module%02u/package%02u", top, middle);
            CHECK(mkdir(path, 0755) == 0);
            for (uint32_t leaf = 0; leaf < LEAF_COUNT; leaf += 1) {
                snprintf(path, sizeof(path), "module%02u/package%02u/component%03u", top, middle, leaf);
                CHECK(mkdir(path, 0755) == 0);
                for (uint32_t file = 0; file < FILE_COUNT; file += 1) {
                    snprintf(path, sizeof(path), "module%02u/package%02u/component%03u/source_file_%02u.%s", top, middle,
                             leaf, file, file % 5 == 4 ? "o" : "cpp");
                    int32_t descriptor = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
                    CHECK(descriptor >= 0);
                    if (descriptor >= 0) close(descriptor);
                }
            }
        }
    }
    CHECK(chdir(test_c_string(files.directory)) == 0);
}

// What a build took by the clock, for printing, and of processor time of this thread, for a CHECK.
struct BuildTimes {
    double milliseconds;
    double thread_milliseconds;
};

static ProjectFileBuildResult build(ProjectFileIndex *index, String root, const ProjectFileIndex *previous,
                                    const ProjectFileChange *changes, uint32_t change_count, BuildTimes *build_times) {
    ProjectFileIndexRequest request = {};
    request.project_path = root;
    request.previous = previous;
    request.changes = changes;
    request.change_count = change_count;
    request.limits = project_file_limits_default();
    request.limits.build_nanoseconds_limit = UINT64_MAX;
    request.generation = 1;
    TestTimes start = test_times_now();
    ProjectFileBuildResult result = project_file_index_create(index, &request, &scratch_arena, nullptr);
    TestTimes times = test_times_since(start);
    *build_times = {(double)times.clock_nanoseconds / 1e6, (double)times.thread_nanoseconds / 1e6};
    return result;
}

static BuildTimes build_best_of(ProjectFileIndex *index, String root, const ProjectFileIndex *previous,
                                const ProjectFileChange *changes, uint32_t change_count, ProjectFileBuildResult expected) {
    BuildTimes best = {1e30, 1e30};
    for (uint32_t run = 0; run < 5; run += 1) {
        BuildTimes times = {};
        project_file_index_destroy(index);
        CHECK(build(index, root, previous, changes, change_count, &times) == expected);
        best.milliseconds = minimum(best.milliseconds, times.milliseconds);
        best.thread_milliseconds = minimum(best.thread_milliseconds, times.thread_milliseconds);
    }
    return best;
}

static void test_builds(String root) {
    ProjectFileIndex plain = {};
    double plain_milliseconds = build_best_of(&plain, root, nullptr, nullptr, 0, ProjectFileBuildResult::Built).milliseconds;
    CHECK(plain.entry_count == ENTRY_COUNT && !plain.has_ignore_rules && plain.is_complete);
    printf("full build, %u entries in %u directories, no repository: %.1f ms\n", plain.entry_count, plain.directory_count,
           plain_milliseconds);
    project_file_index_destroy(&plain);

    test_git_run(&files.arena, root, "git init -q . && printf '*.o\\n/module09/package09/\\n' > .gitignore");
    ProjectFileIndex index = {};
    BuildTimes full_times = build_best_of(&index, root, nullptr, nullptr, 0, ProjectFileBuildResult::Built);
    double full_milliseconds = full_times.milliseconds;
    uint32_t ignored_package_entries = 1 + LEAF_COUNT * (1 + FILE_COUNT);
    CHECK(index.entry_count == ENTRY_COUNT + 1 - ignored_package_entries + 1 && index.has_ignore_rules);
    printf("full build, %u entries in %u directories, with ignore rules: %.1f ms\n", index.entry_count,
           index.directory_count, full_milliseconds);
    uint64_t index_size = index.arena.used_size;
    printf(
        "memory: %llu bytes for %u entries, %.1f bytes per entry (16 for the entry, 8 for its file id, the rest its name)\n",
        (unsigned long long)index_size, index.entry_count, (double)index_size / index.entry_count);
    CHECK(full_times.thread_milliseconds < 30000.0 && index_size < 64ull * index.entry_count);

    ProjectFileChange change = {string_literal("module04/package05/component050"), false};
    CHECK(test_file_write(path_join(root, string_literal("module04/package05/component050/new.cpp"), &files.arena), {}));
    ProjectFileIndex next = {};
    BuildTimes changed_times = build_best_of(&next, root, &index, &change, 1, ProjectFileBuildResult::Built);
    double changed_milliseconds = changed_times.milliseconds;
    CHECK(next.entry_count == index.entry_count + 1 && next.read_directory_count == 1);
    printf("build after one directory changed: %.2f ms\n", changed_milliseconds);
    ProjectFileChange ignored_change = {string_literal("module09/package09/component001"), false};
    ProjectFileIndex none = {};
    BuildTimes unchanged_times = build_best_of(&none, root, &next, &ignored_change, 1, ProjectFileBuildResult::Unchanged);
    double unchanged_milliseconds = unchanged_times.milliseconds;
    printf("build after a directory changed that is not shown: %.2f ms\n", unchanged_milliseconds);
    CHECK(changed_times.thread_milliseconds < 3000.0 && unchanged_times.thread_milliseconds < 3000.0);
    uint64_t destroy_start = time_now_nanoseconds();
    project_file_index_destroy(&index);
    printf("destroying an index of that size: %.1f us\n", (double)(time_now_nanoseconds() - destroy_start) / 1e3);

    // The read functions, over every entry.
    uint64_t checksum = 0;
    uint64_t start = time_now_nanoseconds();
    for (uint32_t entry_index = 0; entry_index < next.entry_count; entry_index += 1) {
        checksum += project_file_index_name(&next, entry_index).size;
    }
    double name_nanoseconds = (double)(time_now_nanoseconds() - start) / next.entry_count;
    start = time_now_nanoseconds();
    for (uint32_t entry_index = 0; entry_index < next.entry_count; entry_index += 1) {
        checksum += project_file_index_first_child(&next, entry_index) + project_file_index_next_sibling(&next, entry_index);
    }
    double step_nanoseconds = (double)(time_now_nanoseconds() - start) / next.entry_count / 2;
    static uint8_t paths[PROJECT_FILE_PATH_SIZE_LIMIT];
    uint64_t path_size = 0;
    start = time_now_nanoseconds();
    for (uint32_t entry_index = 0; entry_index < next.entry_count; entry_index += 1) {
        CHECK(project_file_index_path(&next, entry_index, paths, sizeof(paths), &path_size));
        checksum += path_size;
    }
    double path_nanoseconds = (double)(time_now_nanoseconds() - start) / next.entry_count;
    uint64_t find_nanoseconds = 0;
    uint64_t find_nanoseconds_maximum = 0;
    for (uint32_t entry_index = 0; entry_index < next.entry_count; entry_index += 1) {
        project_file_index_path(&next, entry_index, paths, sizeof(paths), &path_size);
        start = time_now_nanoseconds();
        uint32_t found = project_file_index_find(&next, {paths, path_size});
        uint64_t elapsed = time_now_nanoseconds() - start;
        CHECK(found == entry_index);
        find_nanoseconds += elapsed;
        find_nanoseconds_maximum = maximum(find_nanoseconds_maximum, elapsed);
    }
    uint64_t visible_count = 0;
    start = time_now_nanoseconds();
    for (uint32_t entry_index = 1; entry_index < next.entry_count;) {
        // The rows of a tree in which the directories at depth 2 are collapsed.
        const ProjectFileEntry *entry = &next.entries[entry_index];
        visible_count += 1;
        entry_index = entry->depth == 2 ? entry->end_index : entry_index + 1;
    }
    double row_nanoseconds = (double)(time_now_nanoseconds() - start) / (double)visible_count;
    printf("read functions, average per call: name %.1f ns, first child and next sibling %.1f ns, path %.1f ns, "
           "find %.1f ns (slowest %.1f us), a visible row of a collapsed tree %.1f ns (checksum %llu)\n",
           name_nanoseconds, step_nanoseconds, path_nanoseconds, (double)find_nanoseconds / next.entry_count,
           (double)find_nanoseconds_maximum / 1e3, row_nanoseconds, (unsigned long long)checksum);
    CHECK(visible_count == TOP_COUNT * (1 + MIDDLE_COUNT) + 1);
    project_file_index_destroy(&next);
}

static void test_frames(String root) {
    app_begin(1280, 800, 2.0f, &root, 1);
    uint32_t project_index = app.active_project_index;
    CHECK(project_files_index(&app, project_index)->is_complete);
    // The update of an idle project, and of one whose changed directories wait.
    uint64_t start = time_now_nanoseconds();
    uint64_t thread_start = test_thread_time_nanoseconds();
    for (uint32_t run = 0; run < 1000; run += 1) project_files_update(&app);
    double idle_thread_nanoseconds = (double)(test_thread_time_nanoseconds() - thread_start) / 1000.0;
    double idle_nanoseconds = (double)(time_now_nanoseconds() - start) / 1000.0;
    PlatformEvent event = {};
    event.kind = PlatformEventKind::DirectoryChange;
    event.watch_id = app.projects[project_index].watch_id;
    uint8_t text[64];
    start = time_now_nanoseconds();
    for (uint32_t index = 0; index < 200; index += 1) {
        StringBuilder path = {text, 0, sizeof(text), false};
        string_builder_append(&path, string_literal("module01/package01/component"));
        string_builder_append_uint64(&path, 100 + index);
        event.text = string_builder_string(&path);
        project_files_handle_directory_change(&app, &event);
    }
    double event_nanoseconds = (double)(time_now_nanoseconds() - start) / 200.0;
    app.headless_time_nanoseconds += PROJECT_FILE_QUIET_NANOSECONDS;
    start = time_now_nanoseconds();
    thread_start = test_thread_time_nanoseconds();
    project_files_update(&app);
    double start_thread_nanoseconds = (double)(test_thread_time_nanoseconds() - thread_start);
    double start_nanoseconds = (double)(time_now_nanoseconds() - start);
    CHECK(app.projects[project_index].files.build_job_index != INVALID_INDEX);
    app_run_until_idle(&app);
    printf("main loop thread: update of an idle project %.0f ns, one change event %.0f ns, the update that starts a build "
           "with 200 changed directories %.1f us\n",
           idle_nanoseconds, event_nanoseconds, start_nanoseconds / 1e3);
    CHECK(idle_thread_nanoseconds < 100000.0 && start_thread_nanoseconds < 20000000.0);
    // An index of this size is not unmapped by the main loop thread: a job holds it until it is gone.
    // That job can be finished and taken in the frame that started it, so more than one index is given up.
    uint32_t holder_count = 0;
    bool is_release_job_seen = false;
    // On a busy machine it can take more than a few tries until the job is seen while it runs.
    uint64_t attempts_start = time_now_nanoseconds();
    for (uint32_t attempt = 0;
         !is_release_job_seen && (attempt < 6 || test_seconds_since(attempts_start) < TEST_PATIENCE_SECONDS); attempt += 1) {
        app_run_until_idle(&app);
        const ProjectFileIndex *index = project_files_index(&app, project_index);
        uint64_t generation = index->generation;
        CHECK(test_file_write(path_join(root,
                                        attempt % 2 == 0 ? string_literal("one more file") : string_literal("and another"),
                                        &files.arena),
                              attempt < 2 ? String{} : string_literal("x")));
        if (attempt >= 2)
            CHECK(unlink((const char *)path_join(
                             root, attempt % 2 == 0 ? string_literal("and another") : string_literal("one more file"),
                             &files.arena)
                             .data) == 0);
        project_files_rebuild(&app, project_index);
        while (project_files_index(&app, project_index)->generation == generation) app_run_frame(&app, nullptr, 0);
        holder_count = 0;
        for (uint32_t pool_index = 0; pool_index < PROJECT_FILE_INDEX_LIMIT; pool_index += 1) {
            holder_count += app.project_file_indexes.holder_counts[pool_index];
        }
        // The index in use and the old one.
        is_release_job_seen = holder_count >= 2 && app.jobs.started_count >= 1;
    }
    CHECK(is_release_job_seen);
    app_run_until_idle(&app);
    holder_count = 0;
    for (uint32_t pool_index = 0; pool_index < PROJECT_FILE_INDEX_LIMIT; pool_index += 1) {
        // Without the side panel, which holds the index of the rows it shows.
        holder_count += app.project_file_indexes.holder_counts[pool_index] -
                        side_panel_index_hold_count(&app, &app.project_file_indexes.items[pool_index]);
    }
    CHECK(holder_count == 1 && app.jobs.started_count == 0);
    app_end();
}

int main() {
    app_tests_begin();
    test_git_environment_set(files.user_directory);
    scratch_arena = arena_create(16ull << 20);
    String root = test_path(&files, "tree");
    tree_create(root);
    test_builds(root);
    test_frames(root);
    arena_destroy(&scratch_arena);
    test_files_end(&files);
    return test_finish("app_project_files_numbers");
}
