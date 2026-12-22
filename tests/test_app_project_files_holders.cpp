#include "platform/platform_test.h"
#include "test_app_project_files_model.h"
#include "test_app_project_files_tree.h"

// Who holds an index and for how long: an index that was handed out never changes and is
// destroyed once, when its last holder let go. And what the main loop thread pays for an index of
// a million entries: nothing that grows with it.

static Arena model_arena;
static Arena tree_arena;

static bool project_equals_tree(uint32_t project_index, String root) {
    uint64_t used_size = model_arena.used_size;
    String list_path = path_join(files.user_directory, string_literal("asked-paths"), &model_arena);
    FileModel model = file_model_create(root, nullptr, 0, list_path, &model_arena);
    bool is_equal = file_model_equals_index(&model, project_files_index(&app, project_index));
    arena_rewind(&model_arena, used_size);
    return is_equal;
}

static PlatformEvent change_event(uint32_t project_index, String directory, bool is_subtree_changed) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::DirectoryChange;
    event.watch_id = app.projects[project_index].watch_id;
    event.text = directory;
    event.is_subtree_changed = is_subtree_changed;
    return event;
}

static void stop_watch(uint32_t project_index) {
    platform_unwatch_directory(app.projects[project_index].watch_id);
    PlatformEvent events[64];
    uint32_t event_count = platform_wait_events(events, 64, 0.0);
    app_run_frame(&app, events, event_count);
    app_run_until_idle(&app);
}

// The holders other than the side panel, which holds the index of the rows it shows.
static uint32_t pool_holder_count() {
    const ProjectFileIndexPool *pool = &app.project_file_indexes;
    uint32_t count = 0;
    for (uint32_t index = 0; index < PROJECT_FILE_INDEX_LIMIT; index += 1)
        count += pool->holder_counts[index] - side_panel_index_hold_count(&app, &pool->items[index]);
    return count;
}

// The indexes that someone other than the side panel holds.
static uint32_t pool_used_count() {
    const ProjectFileIndexPool *pool = &app.project_file_indexes;
    uint32_t count = 0;
    for (uint32_t index = 0; index < PROJECT_FILE_INDEX_LIMIT; index += 1)
        count += pool->holder_counts[index] > side_panel_index_hold_count(&app, &pool->items[index]) ? 1 : 0;
    return count;
}

// Everything a reader of an index can see of it.
static uint64_t index_fingerprint(const ProjectFileIndex *index) {
    uint64_t fingerprint = hash_bytes((const uint8_t *)index->entries, index->entry_count * sizeof(ProjectFileEntry));
    fingerprint ^= hash_uint64(hash_bytes(index->names, index->names_size) + index->generation);
    fingerprint ^= hash_uint64((uint64_t)(uintptr_t)index->entries + index->entry_count + index->directory_count);
    return fingerprint;
}

static String numbered_root(const char *name, uint64_t number, Arena *arena) {
    StringBuilder text = string_builder_create(64, arena);
    string_builder_append(&text, string_from_c_string(name));
    string_builder_append_uint64(&text, number);
    return path_join(files.directory, string_builder_string(&text), arena);
}

// A thousand builds in a row while a reader holds the first index: the reader's index stays as
// it was, and no more indexes exist than the reader's, the one in use and the one being built.
static void test_reader_holds_first_index() {
    Arena *arena = &tree_arena;
    uint64_t seed = 0x40FD;
    String root = numbered_root("held", 0, arena);
    file_tree_create(root, &seed, 200, false, arena);
    app_begin(800, 480, 2.0f, &root, 1);
    uint32_t project_index = app.active_project_index;
    const ProjectFiles *project_files = &app.projects[project_index].files;
    stop_watch(project_index);
    const ProjectFileIndex *held = project_files_lend_index(&app, project_index);
    CHECK(held != nullptr && held == project_files_index(&app, project_index) && pool_holder_count() == 2);
    uint64_t held_fingerprint = index_fingerprint(held);
    uint32_t most_used_count = 0;
    uint64_t build_count = project_files->build_count;
    for (uint32_t round = 0; round < 1000; round += 1) {
        uint64_t used_size = arena->used_size;
        StringBuilder name = string_builder_create(32, arena);
        string_builder_append(&name, string_literal("round"));
        string_builder_append_uint64(&name, round % 50);
        String path = path_join(root, string_builder_string(&name), arena);
        if (round % 100 < 50) {
            CHECK(test_file_write(path, {}));
        } else {
            CHECK(unlink(string_to_c_string(path, arena)) == 0);
        }
        PlatformEvent event = change_event(project_index, {}, round % 7 == 0);
        app_run_frame(&app, &event, 1);
        while (project_files_is_building(&app, project_index)) {
            app_run_frame(&app, nullptr, 0);
            most_used_count = maximum(most_used_count, pool_used_count());
        }
        arena_rewind(arena, used_size);
    }
    app_run_until_idle(&app);
    CHECK(project_files->build_count == build_count + 1000);
    CHECK(most_used_count == 3 && pool_used_count() == 2 && pool_holder_count() == 2);
    CHECK(index_fingerprint(held) == held_fingerprint && held != project_files_index(&app, project_index));
    CHECK(project_equals_tree(project_index, root));

    // The project is closed while the reader still reads, and while a build of it runs.
    PlatformEvent event = change_event(project_index, {}, true);
    app_run_frame(&app, &event, 1);
    for (uint32_t frame = 0; frame < 1000 && project_files->build_job_index == INVALID_INDEX; frame += 1)
        app_run_frame(&app, nullptr, 0);
    CHECK(project_files->build_job_index != INVALID_INDEX);
    const ProjectFileIndex *second = project_files_lend_index(&app, project_index);
    uint64_t second_fingerprint = index_fingerprint(second);
    CHECK(project_close(&app, project_index));
    app_run_until_idle(&app);
    CHECK(pool_used_count() == 2 && pool_holder_count() == 2);
    CHECK(index_fingerprint(held) == held_fingerprint && index_fingerprint(second) == second_fingerprint);
    uint32_t held_pool_index = (uint32_t)(held - app.project_file_indexes.items);
    project_files_return_index(&app, held);
    CHECK(pool_used_count() == 1 && app.project_file_indexes.items[held_pool_index].arena.memory == nullptr &&
          app.project_file_indexes.items[held_pool_index].entries == nullptr);
    CHECK(index_fingerprint(second) == second_fingerprint);
    project_files_return_index(&app, second);
    CHECK(pool_used_count() == 0);
    app_end();
    arena_rewind(arena, 0);
}

// The result of a build arrives when its project is closed and another project has its place in
// the table: the new project never shows the files of the old one.
static void test_result_for_a_closed_project() {
    Arena *arena = &tree_arena;
    uint64_t seed = 0xC105E;
    String first_root = numbered_root("first", 0, arena);
    String second_root = numbered_root("second", 0, arena);
    file_tree_create(first_root, &seed, 1500, true, arena);
    test_git_run(arena, files.directory, "mkdir -p second0/only/here && touch second0/only/here/file");
    app_begin(800, 480, 2.0f, &first_root, 1);
    uint32_t replaced_count = 0;
    for (uint32_t round = 0; round < 20; round += 1) {
        uint32_t project_index = app.active_project_index;
        CHECK(project_index != INVALID_INDEX);
        ProjectFiles *project_files = &app.projects[project_index].files;
        PlatformEvent event = change_event(project_index, {}, true);
        // Every build must find something new, or it leaves the index in use.
        CHECK(test_file_write(path_join(first_root, round % 2 == 0 ? string_literal("even") : string_literal("odd"), arena),
                              round % 4 < 2 ? string_literal("x") : String{}));
        unlink(string_to_c_string(
            path_join(first_root, round % 2 == 0 ? string_literal("odd") : string_literal("even"), arena), arena));
        app_run_frame(&app, &event, 1);
        for (uint32_t frame = 0; frame < 1000 && project_files->build_job_index == INVALID_INDEX; frame += 1)
            app_run_frame(&app, nullptr, 0);
        bool was_building = project_files->build_job_index != INVALID_INDEX;
        CHECK(project_close(&app, project_index));
        CHECK(app_open_path(&app, second_root) && app.active_project_index == project_index);
        replaced_count += was_building ? 1 : 0;
        uint32_t wrong_count = 0;
        for (uint32_t frame = 0; frame < 100000; frame += 1) {
            const ProjectFileIndex *index = project_files_index(&app, project_index);
            wrong_count += index->entry_count != 0 && index->entry_count != 4 ? 1 : 0;
            if (!project_files_is_building(&app, project_index) && app.jobs.started_count == 0) break;
            app_run_frame(&app, nullptr, 0);
        }
        CHECK(wrong_count == 0);
        app_run_until_idle(&app);
        CHECK(project_equals_tree(project_index, second_root) && pool_holder_count() == 1);
        CHECK(project_close(&app, project_index) && pool_holder_count() == 0);
        CHECK(app_open_path(&app, first_root));
        app_run_until_idle(&app);
    }
    CHECK(replaced_count >= 10);
    // The application ends while builds run.
    for (uint32_t index = 0; index < 4; index += 1) {
        String root = numbered_root("ending", index, arena);
        file_tree_create(root, &seed, 300, index % 2 == 0, arena);
        CHECK(app_open_path(&app, root));
    }
    app_run_frame(&app, nullptr, 0);
    app_end();
    CHECK(pool_holder_count() == 0);
    for (uint32_t index = 0; index < PROJECT_FILE_INDEX_LIMIT; index += 1)
        CHECK(app.project_file_indexes.items[index].arena.memory == nullptr);
    arena_rewind(arena, 0);
}

constexpr uint32_t SYNTHETIC_TOP_COUNT = 100;
constexpr uint32_t SYNTHETIC_MIDDLE_COUNT = 100;
constexpr uint32_t SYNTHETIC_FILE_COUNT = 99;
constexpr uint32_t SYNTHETIC_ENTRY_COUNT =
    1 + SYNTHETIC_TOP_COUNT * (1 + SYNTHETIC_MIDDLE_COUNT * (1 + SYNTHETIC_FILE_COUNT));

static void synthetic_append(ProjectFileEntry *entries, uint64_t *file_ids, uint8_t *names, uint32_t *entry_count,
                             uint64_t *names_size, uint32_t parent_index, uint8_t letter, uint32_t number,
                             bool is_directory) {
    ProjectFileEntry *entry = &entries[*entry_count];
    entry->name_offset = (uint32_t)*names_size;
    entry->name_size = 4;
    entry->parent_index = parent_index;
    entry->end_index = *entry_count + 1;
    entry->depth = (uint8_t)(entries[parent_index].depth + 1);
    entry->kind = is_directory ? ProjectFileKind::Directory : ProjectFileKind::File;
    entry->is_listed = is_directory;
    names[*names_size] = letter;
    names[*names_size + 1] = (uint8_t)('0' + number / 100);
    names[*names_size + 2] = (uint8_t)('0' + number / 10 % 10);
    names[*names_size + 3] = (uint8_t)('0' + number % 10);
    file_ids[*entry_count] = 1000 + *entry_count;
    *names_size += 4;
    *entry_count += 1;
}

// An index of a million entries that no directory tree stands behind: 100 directories of 100
// directories of 99 files.
static void synthetic_index_create(ProjectFileIndex *index) {
    *index = {};
    uint64_t names_capacity = 4ull * SYNTHETIC_ENTRY_COUNT;
    index->arena = arena_create(SYNTHETIC_ENTRY_COUNT * (sizeof(ProjectFileEntry) + sizeof(uint64_t)) + names_capacity + 64);
    ProjectFileEntry *entries = arena_allocate_array<ProjectFileEntry>(&index->arena, SYNTHETIC_ENTRY_COUNT);
    uint64_t *file_ids = arena_allocate_array<uint64_t>(&index->arena, SYNTHETIC_ENTRY_COUNT);
    uint8_t *names = arena_allocate(&index->arena, names_capacity, 1);
    ASSERT(entries != nullptr && file_ids != nullptr && names != nullptr);
    uint32_t entry_count = 1;
    uint64_t names_size = 0;
    entries[0].parent_index = INVALID_INDEX;
    entries[0].kind = ProjectFileKind::Directory;
    entries[0].is_listed = true;
    for (uint32_t top = 0; top < SYNTHETIC_TOP_COUNT; top += 1) {
        uint32_t top_index = entry_count;
        synthetic_append(entries, file_ids, names, &entry_count, &names_size, 0, 't', top, true);
        for (uint32_t middle = 0; middle < SYNTHETIC_MIDDLE_COUNT; middle += 1) {
            uint32_t middle_index = entry_count;
            synthetic_append(entries, file_ids, names, &entry_count, &names_size, top_index, 'm', middle, true);
            for (uint32_t file = 0; file < SYNTHETIC_FILE_COUNT; file += 1)
                synthetic_append(entries, file_ids, names, &entry_count, &names_size, middle_index, 'f', file, false);
            entries[middle_index].end_index = entry_count;
        }
        entries[top_index].end_index = entry_count;
    }
    entries[0].end_index = entry_count;
    ASSERT(entry_count == SYNTHETIC_ENTRY_COUNT);
    index->generation = 1ull << 40;
    index->entries = entries;
    index->entry_count = entry_count;
    index->file_ids = file_ids;
    index->names = names;
    index->names_size = names_size;
    index->directory_count = 1 + SYNTHETIC_TOP_COUNT * (1 + SYNTHETIC_MIDDLE_COUNT);
    index->is_complete = true;
}

// What the clock says, for printing, and the processor time of this thread, for a CHECK.
struct EachTimes {
    double nanoseconds;
    double thread_nanoseconds;
};

static EachTimes times_each(TestTimes start, uint64_t count) {
    TestTimes times = test_times_since(start);
    return {(double)times.clock_nanoseconds / (double)count, (double)times.thread_nanoseconds / (double)count};
}

// The read functions on a million entries, against what project_files.h states for each.
static void test_read_functions(const ProjectFileIndex *index) {
    uint64_t seed = 0x2EAD;
    constexpr uint32_t SAMPLE_COUNT = 200000;
    uint64_t sum = 0;
    TestTimes start_times = test_times_now();
    for (uint32_t sample = 0; sample < SAMPLE_COUNT; sample += 1)
        sum += project_file_index_name(index, (uint32_t)(random_next(&seed) % index->entry_count)).size;
    EachTimes name_times = times_each(start_times, SAMPLE_COUNT);
    double name_nanoseconds = name_times.nanoseconds;
    CHECK(sum == 4ull * SAMPLE_COUNT || sum < 4ull * SAMPLE_COUNT);

    // The whole tree, directory by directory, through first child and next sibling.
    uint32_t visited_count = 1;
    start_times = test_times_now();
    for (uint32_t directory = 0; directory < index->entry_count; directory += 1) {
        if (index->entries[directory].kind != ProjectFileKind::Directory) continue;
        for (uint32_t child = project_file_index_first_child(index, directory); child != INVALID_INDEX;
             child = project_file_index_next_sibling(index, child)) {
            visited_count += 1;
        }
    }
    EachTimes step_times = times_each(start_times, visited_count);
    double step_nanoseconds = step_times.nanoseconds;
    CHECK(visited_count == index->entry_count);

    // The rows of a tree in which every directory is collapsed but one: as many steps as rows.
    uint32_t row_count = 0;
    uint32_t open_top = 1 + 50 * (1 + SYNTHETIC_MIDDLE_COUNT * (1 + SYNTHETIC_FILE_COUNT));
    start_times = test_times_now();
    for (uint32_t row = 1; row < index->entry_count;) {
        row_count += 1;
        row = row == open_top ? row + 1 : index->entries[row].end_index;
    }
    double row_nanoseconds = times_each(start_times, row_count).nanoseconds;
    CHECK(row_count == SYNTHETIC_TOP_COUNT + SYNTHETIC_MIDDLE_COUNT);

    uint8_t path[PROJECT_FILE_PATH_SIZE_LIMIT];
    uint64_t path_size = 0;
    uint32_t found_count = 0;
    double path_nanoseconds = 0;
    double find_nanoseconds = 0;
    uint64_t path_thread_nanoseconds = 0;
    uint64_t find_thread_nanoseconds = 0;
    uint64_t slowest_find_nanoseconds = 0;
    for (uint32_t sample = 0; sample < SAMPLE_COUNT; sample += 1) {
        uint32_t entry_index = (uint32_t)(random_next(&seed) % index->entry_count);
        uint64_t thread_start = test_thread_time_nanoseconds();
        uint64_t start = time_now_nanoseconds();
        bool has_path = project_file_index_path(index, entry_index, path, sizeof(path), &path_size);
        uint64_t path_end = time_now_nanoseconds();
        uint64_t thread_middle = test_thread_time_nanoseconds();
        uint64_t middle = time_now_nanoseconds();
        uint32_t found = project_file_index_find(index, {path, path_size});
        uint64_t end = time_now_nanoseconds();
        uint64_t thread_end = test_thread_time_nanoseconds();
        path_nanoseconds += (double)(path_end - start);
        find_nanoseconds += (double)(end - middle);
        path_thread_nanoseconds += thread_middle - thread_start;
        find_thread_nanoseconds += thread_end - thread_middle;
        slowest_find_nanoseconds = maximum(slowest_find_nanoseconds, end - middle);
        found_count += has_path && found == entry_index ? 1 : 0;
    }
    CHECK(found_count == SAMPLE_COUNT);
    CHECK(project_file_index_find(index, string_literal("t050/m050/f099")) == INVALID_INDEX);
    CHECK(project_file_index_find(index, string_literal("t050/m050/f098/")) == INVALID_INDEX);
    CHECK(project_file_index_find(index, string_literal("t050//m050")) == INVALID_INDEX);
    CHECK(project_file_index_find(index, string_literal("/t050")) == INVALID_INDEX);
    CHECK(project_file_index_find(index, string_literal("T050")) == INVALID_INDEX);
    CHECK(project_file_index_find(index, {}) == PROJECT_FILE_ROOT_INDEX);
    printf("read functions on %u entries: name %.1f ns, first child and next sibling %.1f ns, a row of a collapsed tree "
           "%.1f ns, path %.1f ns, find %.1f ns (slowest %.1f us)\n",
           index->entry_count, name_nanoseconds, step_nanoseconds, row_nanoseconds, path_nanoseconds / SAMPLE_COUNT,
           find_nanoseconds / SAMPLE_COUNT, (double)slowest_find_nanoseconds / 1e3);
    // Far above what was measured, far below a walk of the index. The processor time of the two
    // that are timed call by call includes reading the time itself, which is well below the limits.
    CHECK(name_times.thread_nanoseconds < 2000 && step_times.thread_nanoseconds < 2000 &&
          path_thread_nanoseconds / SAMPLE_COUNT < 20000 && find_thread_nanoseconds / SAMPLE_COUNT < 50000);
}

// The CPU time of the main loop thread in the updates and job handlers of a frame.
static uint64_t frame_update_nanoseconds(const PlatformEvent *events, uint32_t event_count) {
    app_run_frame(&app, events, event_count);
    return app.frame_times.events_nanoseconds + app.frame_times.update_nanoseconds;
}

// A project whose index in use has a million entries: what a frame costs when nothing changed,
// when ten thousand changes arrive in it, when a build is started and when its index is
// installed and the old one given up.
static void test_main_loop_with_a_million_entries() {
    Arena *arena = &tree_arena;
    String root = numbered_root("million", 0, arena);
    test_git_run(arena, files.directory, "mkdir -p million0/t000/m000 && touch million0/t000/m000/f000");
    app_begin(800, 480, 2.0f, &root, 1);
    uint32_t project_index = app.active_project_index;
    ProjectFiles *project_files = &app.projects[project_index].files;
    ProjectFileIndexPool *pool = &app.project_file_indexes;
    stop_watch(project_index);

    // The index in use is replaced by hand with the one of a million entries.
    uint32_t pool_index = 0;
    while (pool->holder_counts[pool_index] != 0) pool_index += 1;
    synthetic_index_create(&pool->items[pool_index]);
    pool->holder_counts[pool_index] = 1;
    const ProjectFileIndex *built = project_files_index(&app, project_index);
    project_files->pool_index = pool_index;
    project_files_return_index(&app, built);
    const ProjectFileIndex *million = project_files_index(&app, project_index);
    CHECK(million->entry_count == SYNTHETIC_ENTRY_COUNT && pool_holder_count() == 1);
    test_read_functions(million);

    uint64_t idle_nanoseconds = 0;
    for (uint32_t frame = 0; frame < 200; frame += 1) idle_nanoseconds += frame_update_nanoseconds(nullptr, 0);
    idle_nanoseconds /= 200;
    TestTimes start_times = test_times_now();
    for (uint32_t call = 0; call < 100000; call += 1) project_files_update(&app);
    EachTimes update_times = times_each(start_times, 100000);
    double update_nanoseconds = update_times.nanoseconds;

    // Ten thousand events in one frame: the same directory, then as many different ones as a
    // frame can bring, which is more than the changed directories a project keeps.
    PlatformEvent event = change_event(project_index, string_literal("t001/m001"), false);
    start_times = test_times_now();
    for (uint32_t call = 0; call < 10000; call += 1) project_files_handle_directory_change(&app, &event);
    TestTimes same_times = test_times_since(start_times);
    uint64_t same_nanoseconds = same_times.clock_nanoseconds;
    CHECK(project_files->changed_count == 1 && !project_files->is_everything_changed);
    uint8_t text[32];
    start_times = test_times_now();
    for (uint32_t call = 0; call < 10000; call += 1) {
        StringBuilder path = {text, 0, sizeof(text), false};
        string_builder_append(&path, string_literal("t002/x"));
        string_builder_append_uint64(&path, call);
        event.text = string_builder_string(&path);
        project_files_handle_directory_change(&app, &event);
        // Up to the limit every one is kept; the next one makes it everything.
        if (call == PROJECT_FILE_CHANGED_DIRECTORY_LIMIT - 2)
            CHECK(project_files->changed_count == PROJECT_FILE_CHANGED_DIRECTORY_LIMIT &&
                  !project_files->is_everything_changed);
        if (call == PROJECT_FILE_CHANGED_DIRECTORY_LIMIT - 1) CHECK(project_files->is_everything_changed);
    }
    TestTimes different_times = test_times_since(start_times);
    uint64_t different_nanoseconds = different_times.clock_nanoseconds;
    CHECK(project_files->is_everything_changed);

    // What unmapping an index of this size costs the thread that does it.
    ProjectFileIndex spare = {};
    synthetic_index_create(&spare);
    uint64_t destroy_start = test_thread_time_nanoseconds();
    project_file_index_destroy(&spare);
    uint64_t destroy_nanoseconds = test_thread_time_nanoseconds() - destroy_start;

    // The build finds one directory of the million; its index is installed and the million given up.
    uint64_t build_count = project_files->build_count;
    uint64_t slowest_frame_nanoseconds = 0;
    uint64_t wait_start = time_now_nanoseconds();
    while (project_files->build_count == build_count && test_seconds_since(wait_start) < TEST_PATIENCE_SECONDS) {
        slowest_frame_nanoseconds = maximum(slowest_frame_nanoseconds, frame_update_nanoseconds(nullptr, 0));
    }
    CHECK(project_files->build_count == build_count + 1 && project_files_index(&app, project_index)->entry_count == 4);
    app_run_until_idle(&app);
    CHECK(pool_used_count() == 1 && pool->items[pool_index].arena.memory == nullptr);

    // The other way round: a build that takes over all of a million entries but one directory.
    synthetic_index_create(&pool->items[pool_index]);
    pool->holder_counts[pool_index] = 1;
    built = project_files_index(&app, project_index);
    project_files->pool_index = pool_index;
    project_files_return_index(&app, built);
    event = change_event(project_index, string_literal("t000/m000"), false);
    build_count = project_files->build_count;
    uint64_t slowest_install_nanoseconds = frame_update_nanoseconds(&event, 1);
    wait_start = time_now_nanoseconds();
    while (project_files->build_count == build_count && test_seconds_since(wait_start) < TEST_PATIENCE_SECONDS) {
        slowest_install_nanoseconds = maximum(slowest_install_nanoseconds, frame_update_nanoseconds(nullptr, 0));
    }
    const ProjectFileIndex *installed = project_files_index(&app, project_index);
    CHECK(installed != &pool->items[pool_index] && installed->read_directory_count == 1);
    // The one directory that exists has one file where the million had 99.
    CHECK(installed->entry_count == SYNTHETIC_ENTRY_COUNT - (SYNTHETIC_FILE_COUNT - 1));
    CHECK(project_file_index_find(installed, string_literal("t000/m000/f000")) != INVALID_INDEX);
    CHECK(project_file_index_find(installed, string_literal("t000/m000/f001")) == INVALID_INDEX);
    CHECK(project_file_index_find(installed, string_literal("t099/m099/f098")) ==
          SYNTHETIC_ENTRY_COUNT - SYNTHETIC_FILE_COUNT);
    printf("main loop thread with an index of %u entries: update of the part %.0f ns, a frame with nothing to do %.1f us, "
           "10000 change events %.2f ms (one directory) and %.2f ms (10000 directories), the slowest frame until a small "
           "index replaced it %.1f us, until one of a million was installed %.1f us; unmapping one costs %.1f us\n",
           SYNTHETIC_ENTRY_COUNT, update_nanoseconds, (double)idle_nanoseconds / 1e3, (double)same_nanoseconds / 1e6,
           (double)different_nanoseconds / 1e6, (double)slowest_frame_nanoseconds / 1e3,
           (double)slowest_install_nanoseconds / 1e3, (double)destroy_nanoseconds / 1e3);
    // A walk of a million entries takes milliseconds; none of these frames comes near.
    CHECK(update_times.thread_nanoseconds < 5000 && same_times.thread_nanoseconds < 50000000 &&
          different_times.thread_nanoseconds < 50000000);
    CHECK(slowest_frame_nanoseconds < idle_nanoseconds + 1000000 &&
          slowest_install_nanoseconds < idle_nanoseconds + 1000000);
    app_run_until_idle(&app);
    CHECK(pool_used_count() == 1);
    app_end();
    CHECK(pool_holder_count() == 0);
    arena_rewind(arena, 0);
}

int main() {
    app_tests_begin();
    test_git_environment_set(files.user_directory);
    model_arena = arena_create(256ull << 20);
    tree_arena = arena_create(64ull << 20);
    test_reader_holds_first_index();
    test_result_for_a_closed_project();
    test_main_loop_with_a_million_entries();
    arena_destroy(&tree_arena);
    arena_destroy(&model_arena);
    test_files_end(&files);
    return test_finish("app_project_files_holders");
}
