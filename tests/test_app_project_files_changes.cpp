#include "platform/platform_test.h"
#include "test_app_project_files_model.h"
#include "test_app_project_files_tree.h"

// Changes that must not be lost: a project in the running application is told what changed, as
// the platform tells it, and its index must equal the model once the application is idle again.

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

static void send_changes(uint32_t project_index, const FileTreeChanges *changes) {
    PlatformEvent events[FILE_TREE_CHANGE_LIMIT];
    for (uint32_t index = 0; index < changes->count; index += 1)
        events[index] = change_event(project_index, changes->directories[index], false);
    app_run_frame(&app, events, changes->count);
}

// From here on only the test tells the project what changed.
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

static String numbered_root(const char *name, uint64_t number, Arena *arena) {
    StringBuilder text = string_builder_create(64, arena);
    string_builder_append(&text, string_from_c_string(name));
    string_builder_append_uint64(&text, number);
    return path_join(files.directory, string_builder_string(&text), arena);
}

// Random changes, told in one frame, in several frames, and while the build for the first of
// them runs.
static void test_changes_are_followed(uint64_t first_seed, uint32_t seed_count, uint32_t step_count) {
    Arena *arena = &tree_arena;
    for (uint32_t seed_index = 0; seed_index < seed_count; seed_index += 1) {
        uint64_t seed = first_seed + seed_index * 104729;
        String root = numbered_root("followed", first_seed * 100 + seed_index, arena);
        bool has_repository = seed_index % 3 != 2;
        file_tree_create(root, &seed, 80 + (uint32_t)(random_next(&seed) % 80), has_repository, arena);
        app_begin(800, 480, 2.0f, &root, 1);
        uint32_t project_index = app.active_project_index;
        CHECK(project_index != INVALID_INDEX);
        const ProjectFiles *project_files = &app.projects[project_index].files;
        stop_watch(project_index);
        bool is_equal = project_equals_tree(project_index, root);
        CHECK(is_equal);
        for (uint32_t step = 0; step < step_count && is_equal; step += 1) {
            uint64_t used_size = arena->used_size;
            FileTreeChanges changes = {};
            uint64_t operation_count = 1 + random_next(&seed) % 4;
            for (uint64_t operation = 0; operation < operation_count; operation += 1)
                file_tree_change(root, &seed, has_repository, &changes, arena);
            uint64_t way = random_next(&seed) % 3;
            if (way == 0) {
                send_changes(project_index, &changes);
            } else if (way == 1) {
                for (uint32_t index = 0; index < changes.count; index += 1) {
                    PlatformEvent event = change_event(project_index, changes.directories[index], false);
                    app_run_frame(&app, &event, 1);
                }
            } else {
                // A build is started for the first changes; more happen and are told while it
                // runs or when it has just finished, for directories it has listed already and
                // for ones it has not reached.
                send_changes(project_index, &changes);
                uint32_t frame_count = 0;
                while (project_files->build_job_index == INVALID_INDEX && changes.count > 0 && frame_count < 1000) {
                    app_run_frame(&app, nullptr, 0);
                    frame_count += 1;
                }
                FileTreeChanges later = {};
                for (uint64_t operation = 0; operation < operation_count; operation += 1)
                    file_tree_change(root, &seed, has_repository, &later, arena);
                send_changes(project_index, &later);
            }
            CHECK(changes.count == 0 || way == 2 || project_files_is_building(&app, project_index));
            app_run_until_idle(&app);
            CHECK(!project_files_is_building(&app, project_index) && pool_holder_count() == 1);
            is_equal = project_equals_tree(project_index, root);
            CHECK(is_equal);
            if (!is_equal) fprintf(stderr, "seed index %u, step %u, way %llu\n", seed_index, step, (unsigned long long)way);
            arena_rewind(arena, used_size);
        }
        app_end();
        CHECK(pool_holder_count() == 0);
        arena_rewind(arena, 0);
    }
}

static void send_window_focus(bool is_focused) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::WindowFocus;
    event.is_focused = is_focused;
    app_run_frame(&app, &event, 1);
}

// A build that is cancelled although its project stays open took the changes it was told with
// it: everything is listed again, at once.
static void test_cancelled_build_is_repeated() {
    Arena *arena = &tree_arena;
    uint64_t seed = 0xCA9CE1;
    String root = numbered_root("cancelled", 0, arena);
    file_tree_create(root, &seed, 600, false, arena);
    app_begin(800, 480, 2.0f, &root, 1);
    uint32_t project_index = app.active_project_index;
    const ProjectFiles *project_files = &app.projects[project_index].files;
    stop_watch(project_index);
    uint32_t cancelled_count = 0;
    uint64_t rounds_start = time_now_nanoseconds();
    // On a busy machine every build of the first 40 rounds can be faster than its request to
    // cancel. Then rounds are added until one request comes in time.
    for (uint32_t round = 0;
         round < 40 || (cancelled_count == 0 && test_seconds_since(rounds_start) < TEST_PATIENCE_SECONDS); round += 1) {
        StringBuilder name = string_builder_create(32, arena);
        string_builder_append(&name, string_literal("late"));
        string_builder_append_uint64(&name, round);
        CHECK(test_file_write(path_join(root, string_builder_string(&name), arena), {}));
        PlatformEvent event = change_event(project_index, {}, true);
        uint64_t build_count = project_files->build_count;
        app_run_frame(&app, &event, 1);
        for (uint32_t frame = 0; frame < 1000 && project_files->build_job_index == INVALID_INDEX; frame += 1)
            app_run_frame(&app, nullptr, 0);
        CHECK(project_files->build_job_index != INVALID_INDEX);
        job_request_cancel(&app, project_files->build_job_index);
        app_run_frame(&app, nullptr, 0);
        // Either the build was faster than the request, or it is repeated.
        cancelled_count += project_files->build_count == build_count ? 1 : 0;
        app_run_until_idle(&app);
        CHECK(!project_files_is_building(&app, project_index));
        CHECK(project_file_index_find(project_files_index(&app, project_index), string_builder_string(&name)) !=
              INVALID_INDEX);
    }
    CHECK(cancelled_count > 0);
    CHECK(project_equals_tree(project_index, root) && pool_holder_count() == 1);
    app_end();
    arena_rewind(arena, 0);
}

// Nothing reports a change of the rules that lie outside the project directory. They are looked
// at again when the window gets the focus; a build that finds nothing new leaves the index in use.
static void test_window_focus_starts_a_build() {
    Arena *arena = &tree_arena;
    String outer = numbered_root("focus", 0, arena);
    String root = path_join(outer, string_literal("in/side"), arena);
    test_git_run(arena, files.directory,
                 "mkdir -p focus0/in/side/sub && cd focus0 && git init -q . && "
                 "touch in/side/a.txt in/side/b.c in/side/sub/c.txt");
    app_begin(800, 480, 2.0f, &root, 1);
    uint32_t project_index = app.active_project_index;
    const ProjectFiles *project_files = &app.projects[project_index].files;
    stop_watch(project_index);
    send_window_focus(true);
    app_run_until_idle(&app);
    CHECK(project_equals_tree(project_index, root));
    const ProjectFileIndex *index = project_files_index(&app, project_index);
    uint64_t generation = index->generation;
    CHECK(!index->entries[project_file_index_find(index, string_literal("a.txt"))].is_ignored);

    CHECK(test_file_write(path_join(outer, string_literal(".gitignore"), arena), string_literal("*.txt\n")));
    send_window_focus(false);
    app_run_until_idle(&app);
    CHECK(project_files_index(&app, project_index)->generation == generation);
    uint64_t build_count = project_files->build_count;
    send_window_focus(true);
    CHECK(project_files_is_building(&app, project_index));
    app_run_until_idle(&app);
    index = project_files_index(&app, project_index);
    CHECK(index->generation != generation && project_files->build_count == build_count + 1);
    CHECK(index->entries[project_file_index_find(index, string_literal("a.txt"))].is_ignored);
    CHECK(project_equals_tree(project_index, root));

    // Getting the focus with nothing changed: one build, the same index.
    generation = index->generation;
    send_window_focus(false);
    send_window_focus(true);
    app_run_until_idle(&app);
    CHECK(project_files_index(&app, project_index)->generation == generation &&
          project_files->build_count == build_count + 2);
    // Ten idle seconds with the focus: no build.
    for (uint32_t frame = 0; frame < 1300; frame += 1) app_run_frame(&app, nullptr, 0);
    CHECK(project_files->build_count == build_count + 2 && !project_files_is_building(&app, project_index));
    app_end();
    arena_rewind(arena, 0);
}

// A project whose directory the platform does not watch: the status line says so, and the
// project is listed again when the window gets the focus and from time to time while it has it.
static void test_project_without_watch() {
    Arena *arena = &tree_arena;
    String root = numbered_root("unwatched", 0, arena);
    test_git_run(arena, files.directory, "mkdir -p unwatched0/a && touch unwatched0/a/file unwatched0/file");
    app_begin(800, 480, 2.0f, nullptr, 0);
    uint32_t watch_ids[PLATFORM_WATCH_LIMIT];
    uint32_t watch_count = 0;
    for (uint32_t index = 0; index < PLATFORM_WATCH_LIMIT; index += 1) {
        uint32_t watch_id = platform_watch_directory(files.user_directory);
        if (watch_id == INVALID_INDEX) break;
        watch_ids[watch_count] = watch_id;
        watch_count += 1;
    }
    CHECK(watch_count > 0 && watch_count < PLATFORM_WATCH_LIMIT);
    CHECK(app_open_path(&app, root));
    uint32_t project_index = app.active_project_index;
    CHECK(project_index != INVALID_INDEX && app.projects[project_index].watch_id == INVALID_INDEX);
    CHECK(message_starts_with("changes in ") &&
          string_ends_with(status_line_message(&app),
                           string_literal(" are not reported: its files are listed again every few seconds")));
    CHECK(app.status_line.message_kind == MessageKind::Warning);
    ProjectFiles *project_files = &app.projects[project_index].files;
    app_run_until_idle(&app);
    CHECK(project_equals_tree(project_index, root));
    uint64_t generation = project_files_index(&app, project_index)->generation;

    CHECK(test_file_write(path_join(root, string_literal("a/unreported"), arena), {}));
    app_run_until_idle(&app);
    CHECK(project_file_index_find(project_files_index(&app, project_index), string_literal("a/unreported")) ==
          INVALID_INDEX);
    send_window_focus(false);
    send_window_focus(true);
    app_run_until_idle(&app);
    CHECK(project_file_index_find(project_files_index(&app, project_index), string_literal("a/unreported")) !=
          INVALID_INDEX);
    CHECK(project_equals_tree(project_index, root));
    // Listed again with nothing changed: the index stays.
    generation = project_files_index(&app, project_index)->generation;
    uint64_t build_count = project_files->build_count;
    send_window_focus(false);
    send_window_focus(true);
    app_run_until_idle(&app);
    CHECK(project_files_index(&app, project_index)->generation == generation &&
          project_files->build_count == build_count + 1);

    // While the window has the focus the project is listed again from time to time. A headless
    // run arms no timer that renews itself, so for this stretch the application takes the time
    // of the system.
    project_files->refresh_nanoseconds = 20000000;
    app.is_headless = false;
    send_window_focus(false);
    send_window_focus(true);
    CHECK(test_file_write(path_join(root, string_literal("a/found by the timer"), arena), {}));
    uint64_t start = time_now_nanoseconds();
    bool is_found = false;
    while (!is_found && test_seconds_since(start) < TEST_PATIENCE_SECONDS) {
        usleep(2000);
        app_run_frame(&app, nullptr, 0);
        is_found = project_file_index_find(project_files_index(&app, project_index),
                                           string_literal("a/found by the timer")) != INVALID_INDEX &&
                   !project_files_is_building(&app, project_index);
    }
    CHECK(is_found);
    double timeout_seconds = app_wait_timeout_seconds(&app);
    CHECK(timeout_seconds >= 0.0 && timeout_seconds <= 0.021);
    // Without the focus the timer rests.
    send_window_focus(false);
    build_count = project_files->build_count;
    for (uint32_t frame = 0; frame < 30; frame += 1) {
        usleep(2000);
        app_run_frame(&app, nullptr, 0);
    }
    // The one build that was due may still run on a busy machine. It is waited for, and then the
    // same stretch passes again: a timer that did not rest would start a build in it, whether
    // the machine is busy or not.
    start = time_now_nanoseconds();
    while (project_files->build_job_index != INVALID_INDEX && test_seconds_since(start) < TEST_PATIENCE_SECONDS) {
        usleep(2000);
        app_run_frame(&app, nullptr, 0);
    }
    CHECK(project_files->build_count <= build_count + 1 &&
          app.projects[project_index].files.build_job_index == INVALID_INDEX);
    uint64_t rested_build_count = project_files->build_count;
    for (uint32_t frame = 0; frame < 30; frame += 1) {
        usleep(2000);
        app_run_frame(&app, nullptr, 0);
    }
    CHECK(project_files->build_count == rested_build_count &&
          app.projects[project_index].files.build_job_index == INVALID_INDEX);
    app.is_headless = true;
    app_run_until_idle(&app);
    CHECK(project_equals_tree(project_index, root) && pool_holder_count() == 1);
    for (uint32_t index = 0; index < watch_count; index += 1) platform_unwatch_directory(watch_ids[index]);
    app_end();
    arena_rewind(arena, 0);
}

// The first index of a project comes after the build time limit with what was listed by then,
// and every further build goes on from it. Once a complete index is in use, it stays in use until
// the next complete one is there, however long that takes.
static void test_incomplete_index_is_continued() {
    Arena *arena = &tree_arena;
    uint64_t seed = 0x17C0;
    String root = numbered_root("continued", 0, arena);
    file_tree_create(root, &seed, 300, false, arena);
    app_begin(800, 480, 2.0f, nullptr, 0);
    CHECK(app_open_path(&app, root));
    uint32_t project_index = app.active_project_index;
    ProjectFiles *project_files = &app.projects[project_index].files;
    // Out of time at once: every build reads one directory.
    project_files->limits.build_nanoseconds_limit = 0;
    stop_watch(project_index);
    const ProjectFileIndex *index = project_files_index(&app, project_index);
    CHECK(index->is_complete && index->directory_count > 20 && project_equals_tree(project_index, root));
    CHECK(project_files->build_count >= index->directory_count - 1 && project_files->build_count <= index->directory_count);

    uint64_t build_count = project_files->build_count;
    CHECK(test_file_write(path_join(root, string_literal("one more"), arena), {}));
    PlatformEvent event = change_event(project_index, {}, true);
    app_run_frame(&app, &event, 1);
    uint32_t incomplete_count = 0;
    uint64_t building_start = time_now_nanoseconds();
    while (project_files_is_building(&app, project_index) && test_seconds_since(building_start) < TEST_PATIENCE_SECONDS) {
        app_run_frame(&app, nullptr, 0);
        incomplete_count += project_files_index(&app, project_index)->is_complete ? 0 : 1;
    }
    CHECK(incomplete_count == 0 && project_files->build_count == build_count + 1);
    CHECK(project_equals_tree(project_index, root) && pool_holder_count() == 1);
    app_end();
    arena_rewind(arena, 0);
}

// A name of `size` bytes that begins with "i", a letter and `number`.
static String long_name(uint8_t letter, uint32_t number, uint64_t size, Arena *arena) {
    StringBuilder name = string_builder_create(size, arena);
    string_builder_append(&name, string_literal("i"));
    string_builder_append(&name, {&letter, 1});
    string_builder_append_uint64(&name, 10 + number);
    while (name.size < size) string_builder_append(&name, {&letter, 1});
    return string_builder_string(&name);
}

static bool project_equals_tree_with_requested(uint32_t project_index, String root, const String *requested,
                                               uint32_t requested_count) {
    uint64_t used_size = model_arena.used_size;
    String list_path = path_join(files.user_directory, string_literal("asked-paths"), &model_arena);
    FileModel model = file_model_create(root, requested, requested_count, list_path, &model_arena);
    bool is_equal = file_model_equals_index(&model, project_files_index(&app, project_index));
    arena_rewind(&model_arena, used_size);
    return is_equal;
}

// The bytes of the paths of requested directories and of changed directories, each filled to
// the last byte and then asked for one more.
static void test_text_limits_reached_exactly() {
    Arena *arena = &tree_arena;
    String root = numbered_root("texts", 0, arena);
    test_git_run(arena, files.directory, "mkdir texts0 && cd texts0 && git init -q . && printf 'i*/\\n' > .gitignore");
    // Ten ignored directories with a directory in a directory in them, every name 255 bytes long,
    // and five ignored directories beside them: 35 paths of 16384 bytes together.
    String requested[40];
    uint32_t requested_count = 0;
    uint64_t requested_size = 0;
    for (uint32_t chain = 0; chain < 10; chain += 1) {
        String path = {};
        for (uint32_t level = 0; level < 3; level += 1) {
            String name = long_name((uint8_t)('a' + level), chain, 255, arena);
            path = level == 0 ? name : path_join(path, name, arena);
            CHECK(mkdir(string_to_c_string(path_join(root, path, arena), arena), 0755) == 0);
            requested[requested_count] = path;
            requested_count += 1;
            requested_size += path.size;
        }
        CHECK(test_file_write(path_join(path_join(root, path, arena), string_literal("inside"), arena), {}));
    }
    for (uint32_t beside = 0; beside < 5; beside += 1) {
        String name = long_name('s', beside, beside < 4 ? 255 : 34, arena);
        CHECK(mkdir(string_to_c_string(path_join(root, name, arena), arena), 0755) == 0);
        requested[requested_count] = name;
        requested_count += 1;
        requested_size += name.size;
    }
    CHECK(requested_size == PROJECT_FILE_REQUESTED_TEXT_SIZE_LIMIT && requested_count == 35);
    app_begin(800, 480, 2.0f, &root, 1);
    uint32_t project_index = app.active_project_index;
    ProjectFiles *project_files = &app.projects[project_index].files;
    stop_watch(project_index);
    CHECK(project_files_index(&app, project_index)->entry_count == 1 + 15 + 1);
    for (uint32_t index = 0; index < requested_count; index += 1)
        CHECK(project_files_add_requested_directory(&app, project_index, requested[index]));
    CHECK(project_files->requested_text_size == PROJECT_FILE_REQUESTED_TEXT_SIZE_LIMIT);
    app_run_until_idle(&app);
    CHECK(project_files_index(&app, project_index)->entry_count == 1 + 15 + 1 + 30);
    CHECK(project_equals_tree_with_requested(project_index, root, requested, requested_count));
    CHECK(!project_files_add_requested_directory(&app, project_index, string_literal("o")));
    CHECK(message_is("cannot list o: too many ignored directories are listed; collapse one first"));
    CHECK(project_files->requested_count == requested_count);
    project_files_remove_requested_directory(&app, project_index, requested[34]);
    CHECK(project_files->requested_text_size == PROJECT_FILE_REQUESTED_TEXT_SIZE_LIMIT - 34);
    app_run_until_idle(&app);
    CHECK(!project_files_add_requested_directory(&app, project_index, long_name('t', 0, 35, arena)));
    CHECK(project_files_add_requested_directory(&app, project_index, requested[34]));
    CHECK(project_files->requested_text_size == PROJECT_FILE_REQUESTED_TEXT_SIZE_LIMIT);
    app_run_until_idle(&app);
    for (uint32_t index = 0; index < requested_count; index += 1)
        CHECK(project_files_is_directory_requested(&app, project_index, requested[index]));
    CHECK(project_equals_tree_with_requested(project_index, root, requested, requested_count));

    // Changed directories: the last byte is used, and one byte more is everything.
    constexpr uint32_t CHANGED_COUNT = PROJECT_FILE_CHANGED_TEXT_SIZE_LIMIT / 512;
    uint64_t build_count = project_files->build_count;
    for (uint32_t index = 0; index < CHANGED_COUNT; index += 1) {
        PlatformEvent event = change_event(project_index, long_name('c', index, 512, arena), index % 2 == 0);
        project_files_handle_directory_change(&app, &event);
    }
    CHECK(project_files->changed_count == CHANGED_COUNT && !project_files->is_everything_changed &&
          project_files->changed_text_size == PROJECT_FILE_CHANGED_TEXT_SIZE_LIMIT);
    PlatformEvent again = change_event(project_index, long_name('c', 3, 512, arena), true);
    project_files_handle_directory_change(&app, &again);
    CHECK(project_files->changed_count == CHANGED_COUNT && !project_files->is_everything_changed);
    PlatformEvent empty = change_event(project_index, {}, false);
    project_files_handle_directory_change(&app, &empty);
    CHECK(project_files->changed_count == CHANGED_COUNT + 1 && !project_files->is_everything_changed);
    CHECK(test_file_write(path_join(root, string_literal("beside"), arena), {}));
    PlatformEvent one_more = change_event(project_index, string_literal("o"), false);
    project_files_handle_directory_change(&app, &one_more);
    CHECK(project_files->is_everything_changed);
    app_run_frame(&app, nullptr, 0);
    app_run_until_idle(&app);
    CHECK(project_files->build_count == build_count + 1);
    CHECK(project_file_index_find(project_files_index(&app, project_index), string_literal("beside")) != INVALID_INDEX);
    CHECK(project_equals_tree_with_requested(project_index, root, requested, requested_count));
    app_end();
    CHECK(pool_holder_count() == 0);
    arena_rewind(arena, 0);
}

// An index that leaves entries out says so in the status line once, and again only after an
// index in between that had everything.
static void test_truncation_is_reported_once() {
    Arena *arena = &tree_arena;
    String root = numbered_root("cut", 0, arena);
    test_git_run(arena, files.directory, "mkdir -p cut0/a cut0/b && cd cut0 && touch a/1 a/2 a/3 b/4 b/5 b/6 c d");
    app_begin(800, 480, 2.0f, &root, 1);
    uint32_t project_index = app.active_project_index;
    ProjectFiles *project_files = &app.projects[project_index].files;
    stop_watch(project_index);
    CHECK(project_equals_tree(project_index, root) && !project_files_index(&app, project_index)->is_truncated);
    status_line_dismiss_problem(&app);
    status_line_set_message(&app, MessageKind::Information, string_literal("something else"));

    project_files->limits.entry_limit = 8;
    project_files_rebuild(&app, project_index);
    app_run_until_idle(&app);
    const ProjectFileIndex *index = project_files_index(&app, project_index);
    CHECK(index->is_truncated && index->entry_count == 8 && index->is_complete);
    CHECK(message_starts_with("not all files of ") &&
          string_ends_with(status_line_message(&app), string_literal(" are listed: there are too many")));
    CHECK(app.status_line.message_kind == MessageKind::Warning);
    status_line_dismiss_problem(&app);
    status_line_set_message(&app, MessageKind::Information, string_literal("something else"));
    CHECK(unlink(string_to_c_string(path_join(root, string_literal("a/1"), arena), arena)) == 0);
    PlatformEvent event = change_event(project_index, string_literal("a"), false);
    uint64_t build_count = project_files->build_count;
    app_run_frame(&app, &event, 1);
    app_run_until_idle(&app);
    index = project_files_index(&app, project_index);
    CHECK(project_files->build_count == build_count + 1 && index->is_truncated);
    CHECK(project_file_index_find(index, string_literal("a/1")) == INVALID_INDEX);
    CHECK(message_is("something else"));

    project_files->limits.entry_limit = PROJECT_FILE_ENTRY_LIMIT;
    project_files_rebuild(&app, project_index);
    app_run_until_idle(&app);
    CHECK(project_equals_tree(project_index, root) && message_is("something else"));
    project_files->limits.entry_limit = 8;
    project_files_rebuild(&app, project_index);
    app_run_until_idle(&app);
    CHECK(project_files_index(&app, project_index)->is_truncated && message_starts_with("not all files of "));
    app_end();
    arena_rewind(arena, 0);
}

int main() {
    app_tests_begin();
    test_git_environment_set(files.user_directory);
    model_arena = arena_create(512ull << 20);
    tree_arena = arena_create(64ull << 20);
    test_changes_are_followed(0xF0110, 6, 16);
    test_cancelled_build_is_repeated();
    test_window_focus_starts_a_build();
    test_project_without_watch();
    test_incomplete_index_is_continued();
    test_text_limits_reached_exactly();
    test_truncation_is_reported_once();
    arena_destroy(&tree_arena);
    arena_destroy(&model_arena);
    test_files_end(&files);
    return test_finish("app_project_files_changes");
}
