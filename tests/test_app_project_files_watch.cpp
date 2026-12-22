#include "platform/platform_test.h"
#include "test_app_project_files_model.h"

// The watch of the platform left on: what the system reports for real changes must be enough for
// the index to equal the model again, and a project of which the system reports nothing starts no
// build. A busy system reports a change many seconds late and after younger ones (the report of a
// step was seen 35 s after the report of a directory that was made a second later), so no check
// here takes a report for proof that the older ones have arrived.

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

// Takes what the platform reports for `nanoseconds` and lets the application work on it.
static void run_for(uint64_t nanoseconds) {
    uint64_t start = time_now_nanoseconds();
    while (time_now_nanoseconds() - start < nanoseconds) {
        PlatformEvent events[64];
        uint32_t event_count = platform_wait_events(events, minimum<uint32_t>(64, app_event_capacity(&app)), 0.02);
        app_run_frame(&app, events, event_count);
        app_run_until_idle(&app);
    }
}

// One frame with what the platform reports within `seconds`, with the time of the application
// advanced to what is due as app_run_until_idle does. Returns how many reports of watches the
// frame took.
static uint32_t run_frame_counting_reports(double seconds) {
    static PlatformEvent events[64];
    if (app_wait_timeout_seconds(&app) > 0.0 && app.jobs.started_count == 0) {
        app.headless_time_nanoseconds = maximum(app.headless_time_nanoseconds, app.next_due_nanoseconds);
    }
    uint32_t event_count = platform_wait_events(events, minimum<uint32_t>(64, app_event_capacity(&app)), seconds);
    uint32_t report_count = 0;
    for (uint32_t index = 0; index < event_count; index += 1) {
        if (events[index].kind == PlatformEventKind::DirectoryChange) report_count += 1;
    }
    app_run_frame(&app, events, event_count);
    return report_count;
}

// Runs until the index of the project says that its directory cannot be read, however long a
// busy machine takes to report that the directory went away.
static void run_until_unreadable(uint32_t project_index) {
    uint64_t start = time_now_nanoseconds();
    while (test_seconds_since(start) < TEST_PATIENCE_SECONDS) {
        const ProjectFileIndex *index = project_files_index(&app, project_index);
        if (index->entry_count == 1 && index->entries[0].is_unreadable && !project_files_is_building(&app, project_index))
            break;
        run_for(50000000);
    }
}

// Runs until the index equals the tree. A build that was running when the tree was changed has
// listed it as it was before; the build that the report of the change starts follows it, and the
// system takes up to two minutes for that report while it is busy.
static bool run_until_equal(uint32_t project_index, String root) {
    uint64_t start = time_now_nanoseconds();
    while (!project_equals_tree(project_index, root) && time_now_nanoseconds() - start < 120000000000ull) run_for(50000000);
    return project_equals_tree(project_index, root);
}

static void test_changes_reported_by_the_system() {
    Arena *arena = &tree_arena;
    String root = path_join(files.directory, string_literal("watched"), arena);
    test_git_run(arena, files.directory,
                 "mkdir -p watched/a/deep/er watched/b/other watched/c && cd watched && git init -q . && "
                 "touch a/deep/er/one a/deep/two b/other/three c/four.log && printf 'x\\n' > .gitignore");
    app_begin(800, 480, 2.0f, &root, 1);
    uint32_t project_index = app.active_project_index;
    const ProjectFiles *project_files = &app.projects[project_index].files;
    CHECK(app.projects[project_index].watch_id != INVALID_INDEX);
    // The watch reports before the first step.
    app_watch_settle(project_index);
    CHECK(run_until_equal(project_index, root));

    const char *const steps[] = {
        // A directory renamed with its content, and two that change places.
        "mv a/deep a/moved",
        "mv a/moved b/moved && mv b/other a/other",
        "mv a swap && mv b a && mv swap b",
        // A file becomes a directory and back.
        "rm c/four.log && mkdir c/four.log && touch c/four.log/inside",
        "rm -r c/four.log && touch c/four.log",
        // Rules created, edited and removed at two levels, and in info/exclude.
        "printf '*.log\\n' > c/.gitignore",
        "printf 'three\\n' >> .gitignore",
        "rm c/.gitignore",
        "printf 'two\\n' > .git/info/exclude",
        "rm .gitignore",
        // A directory that is removed with all it holds, and comes back with other content.
        "rm -r b && mkdir -p b/deep/er && touch b/deep/er/new",
    };
    for (uint32_t step = 0; step < sizeof(steps) / sizeof(steps[0]); step += 1) {
        uint64_t build_count = project_files->build_count;
        test_git_run(arena, root, "%s", steps[step]);
        // A build lists only the directories whose change was reported, and the settling reports
        // "watch settled" alone: the index equals the tree only if the system reported the step.
        app_watch_settle(project_index);
        bool is_equal = run_until_equal(project_index, root);
        CHECK(project_files->build_count > build_count);
        CHECK(is_equal);
        if (!is_equal) fprintf(stderr, "after: %s\n", steps[step]);
    }

    // Ten seconds in which the system reports nothing: no build. A report of the steps that comes
    // late starts the seconds anew.
    uint64_t build_count = 0;
    uint64_t generation = 0;
    bool is_quiet = false;
    uint64_t quiet_start = time_now_nanoseconds();
    while (!is_quiet && test_seconds_since(quiet_start) < TEST_PATIENCE_SECONDS) {
        app_run_until_idle(&app);
        build_count = project_files->build_count;
        generation = project_files_index(&app, project_index)->generation;
        is_quiet = true;
        uint64_t start = time_now_nanoseconds();
        while (is_quiet && test_seconds_since(start) < 10.0) is_quiet = run_frame_counting_reports(0.02) == 0;
    }
    CHECK(is_quiet);
    CHECK(project_files->build_count == build_count && !project_files_is_building(&app, project_index));
    CHECK(project_files_index(&app, project_index)->generation == generation);

    // The project directory is removed: the index says that it cannot be read. It is created
    // again: the index has what is in it now.
    String away = path_join(files.directory, string_literal("watched-away"), arena);
    CHECK(rename(string_to_c_string(root, arena), string_to_c_string(away, arena)) == 0);
    run_until_unreadable(project_index);
    CHECK(project_files->build_count > build_count);
    const ProjectFileIndex *index = project_files_index(&app, project_index);
    CHECK(index->entry_count == 1 && index->entries[0].is_unreadable && !index->entries[0].is_listed);
    CHECK(message_starts_with("cannot list the files of "));
    build_count = project_files->build_count;
    test_git_run(arena, files.directory, "mkdir -p watched/again && touch watched/again/file");
    app_watch_settle(project_index);
    CHECK(run_until_equal(project_index, root));
    index = project_files_index(&app, project_index);
    CHECK(project_file_index_find(index, string_literal("again/file")) != INVALID_INDEX);
    // And it is still followed.
    build_count = project_files->build_count;
    test_git_run(arena, root, "touch again/more");
    app_watch_settle(project_index);
    CHECK(run_until_equal(project_index, root));
    CHECK(project_file_index_find(project_files_index(&app, project_index), string_literal("again/more")) != INVALID_INDEX);
    app_end();
    arena_rewind(arena, 0);
}

int main() {
    app_tests_begin();
    app_tests_watch_with_system();
    test_git_environment_set(files.user_directory);
    model_arena = arena_create(256ull << 20);
    tree_arena = arena_create(16ull << 20);
    test_changes_reported_by_the_system();
    arena_destroy(&tree_arena);
    arena_destroy(&model_arena);
    test_files_end(&files);
    return test_finish("app_project_files_watch");
}
