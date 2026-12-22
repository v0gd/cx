#pragma once

#include <cstdio>
#include <cstdlib>
#include <fts.h>

#include "app/app.h"
#include "app/script.h"
#include "file_test_helpers.h"
#include "platform/platform_test.h"
#include "platform_test_helpers.h"
#include "test.h"
#include "text/line_hash.h"

// What the tests of the application share.
//
// The application runs in-process and headless. Scripts drive it through the events it would get
// from a window; the oracles are the files on disk and the state of the App.

static App app;
static TestFiles files;
static String frame_directory;
// The watches of the application are silent in a test (platform_test_silence_watches): the system
// is never asked, which costs a start nothing however busy the system is. A test makes its change
// on disk and reports it itself with app_report_change, exactly as the system would have. Only a
// test of what the system reports calls app_tests_watch_with_system; CMakeLists.txt lists those
// executables under SYSTEM_WATCH_TESTS, and ctest runs one of them at a time.
//
// With the system, many tests count what happens after the application has started, and a watch
// that is answered late would add the change of its whole directory to that. So the application of
// a test waits for every answer, as long as it takes. A test that sets this to false gets the wait
// of the product.
static bool should_wait_for_watch_answers = true;

// Whether the watches of an application that app_begin and app_begin_again start ask the system.
// They are silent unless a test of what the system reports says otherwise (app_tests_watch_with_system):
// a test of the application tells its watches what changed (app_report_change).
static bool app_watches_with_system;

// Ends the test unless CX_USER_DIRECTORY is the user directory test_files_begin made: without it
// the application, and app_forget_last_run, would read and remove files of the user's own directories.
static inline void app_require_test_user_directory() {
    const char *value = getenv("CX_USER_DIRECTORY");
    bool is_of_test = value != nullptr && value[0] != 0 && files.user_directory.size > 0 &&
                      string_equals(string_from_c_string(value), files.user_directory);
    if (is_of_test) return;
    fprintf(stderr, "CX_USER_DIRECTORY is not the user directory of this test: the application is not started\n");
    exit(1);
}

// Removes what a run leaves in the user's state directory for the next start: the session file,
// the session file that a start set aside, and the recovery files of unfinished rewrites.
static inline void app_forget_last_run() {
    app_require_test_user_directory();
    uint64_t used_size = files.arena.used_size;
    unlink(test_c_string(test_user_path(&files, "state/session")));
    unlink(test_c_string(test_user_path(&files, "state/session.unused")));
    FileRecovery *recoveries = nullptr;
    uint32_t recovery_count = 0;
    if (file_recovery_list(256, &files.arena, &recoveries, &recovery_count) == FileResult::Ok) {
        for (uint32_t index = 0; index < recovery_count; index += 1) file_recovery_discard(recoveries[index].recovery_path);
    }
    // And no recovery file of an unsaved document, no record of a save.
    String recovery_directory = test_user_path(&files, "state/recovery");
    struct stat recovery_status;
    if (lstat(test_c_string(recovery_directory), &recovery_status) == 0) test_directory_remove(recovery_directory);
    arena_rewind(&files.arena, used_size);
}

// Starts the application as the next start of the same user: with the session and the unfinished
// rewrites the last run left.
static inline void app_begin_again(uint32_t width, uint32_t height, float scale_factor, const String *paths,
                                   uint32_t path_count) {
    app_require_test_user_directory();
    platform_test_silence_watches(!app_watches_with_system);
    platform_test_set_watch_start_wait(should_wait_for_watch_answers ? UINT64_MAX : PLATFORM_WATCH_START_WAIT_NANOSECONDS);
    PlatformOptions platform_options = {};
    platform_options.is_headless = true;
    platform_options.headless_width = width;
    platform_options.headless_height = height;
    platform_options.headless_scale_factor = scale_factor;
    CHECK(platform_create(&platform_options));
    AppOptions options = {};
    options.is_headless = true;
    options.headless_width = width;
    options.headless_height = height;
    options.headless_scale_factor = scale_factor;
    for (uint32_t index = 0; index < path_count; index += 1) options.paths[index] = paths[index];
    options.path_count = path_count;
    app_create(&app, &options);
    app_run_until_idle(&app);
}

// Starts the application as its first start: no session is restored and no rewrite is unfinished.
static inline void app_begin(uint32_t width, uint32_t height, float scale_factor, const String *paths, uint32_t path_count) {
    app_forget_last_run();
    app_begin_again(width, height, scale_factor, paths, path_count);
}

static inline void app_end() {
    app_destroy(&app);
    test_platform_destroy();
}

// Runs a script and reports the step that failed.
static inline bool run(const char *script) {
    uint8_t message_bytes[512];
    StringBuilder message = {message_bytes, 0, sizeof(message_bytes), false};
    bool is_run = script_run(&app, string_from_c_string(script), &message);
    if (!is_run) fprintf(stderr, "script failed: %.*s\n", (int)message.size, (const char *)message.data);
    return is_run;
}

static inline bool run_fails_with(const char *script, const char *expected_message) {
    uint8_t message_bytes[512];
    StringBuilder message = {message_bytes, 0, sizeof(message_bytes), false};
    if (script_run(&app, string_from_c_string(script), &message)) return false;
    bool is_expected = string_equals(string_builder_string(&message), string_from_c_string(expected_message));
    if (!is_expected) fprintf(stderr, "unexpected message: %.*s\n", (int)message.size, (const char *)message.data);
    return is_expected;
}

// Draws a frame and saves it as <frame_directory>/<name>.png.
static inline void save_frame(const char *name) {
    StringBuilder step = string_builder_create(2048, &files.arena);
    string_builder_append(&step, string_literal("frame "));
    string_builder_append(&step, frame_directory);
    string_builder_append(&step, string_literal("/"));
    string_builder_append(&step, string_from_c_string(name));
    string_builder_append(&step, string_literal(".png"));
    string_builder_append_byte(&step, 0);
    CHECK(run((const char *)step.data));
}

static inline String frame_pixels(Arena *arena) {
    uint8_t *pixels = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    CHECK(platform_read_frame(arena, &pixels, &width, &height));
    return {pixels, (uint64_t)width * height * 4};
}

static inline bool message_is(const char *expected) {
    bool is_expected = string_equals(status_line_message(&app), string_from_c_string(expected));
    if (!is_expected) {
        String message = status_line_message(&app);
        fprintf(stderr, "the status line says: %.*s\n", (int)message.size, (const char *)message.data);
    }
    return is_expected;
}

static inline bool message_starts_with(const char *expected) {
    bool is_expected = string_starts_with(status_line_message(&app), string_from_c_string(expected));
    if (!is_expected) {
        String message = status_line_message(&app);
        fprintf(stderr, "the status line says: %.*s\n", (int)message.size, (const char *)message.data);
    }
    return is_expected;
}

static inline String document_bytes(const Document *document, Arena *arena) {
    uint8_t *bytes = arena_allocate(arena, document->size + 1, 1);
    CHECK(bytes != nullptr);
    document_read(document, 0, bytes, document->size);
    return {bytes, document->size};
}

// The document table without tabs: entries load through jobs and are freed when nobody uses them.
static inline String join(String directory, const char *name) {
    return path_join(directory, string_from_c_string(name), &files.arena);
}

// The middle of the control `id` as the last frame drew it.
static inline bool item_center(uint64_t id, float *x, float *y) {
    for (uint64_t index = 0; index < app.ui.items.count; index += 1) {
        const UiItem *item = &app.ui.items.items[index];
        if (item->id != id) continue;
        *x = item->rectangle.x + item->rectangle.width / 2.0f;
        *y = item->rectangle.y + item->rectangle.height / 2.0f;
        return true;
    }
    return false;
}

static inline void send(PlatformEventKind kind, float x, float y, PointerButton button) {
    PlatformEvent event = {};
    event.kind = kind;
    event.x = x;
    event.y = y;
    event.button = button;
    event.press_count = 1;
    CHECK(app_event_capacity(&app) > 0);
    app_run_frame(&app, &event, 1);
}

// Moves the pointer to a control, presses and releases it there.
static inline void press_item(uint64_t id, PointerButton button) {
    float x = 0.0f;
    float y = 0.0f;
    app.is_draw_needed = true;
    app_run_until_idle(&app);
    CHECK(item_center(id, &x, &y));
    send(PlatformEventKind::PointerMove, x, y, button);
    send(PlatformEventKind::PointerPress, x, y, button);
    send(PlatformEventKind::PointerRelease, x, y, button);
    app_run_until_idle(&app);
}

static inline uint32_t active_document() {
    uint32_t tab_index = app_active_tab(&app);
    return tab_index != INVALID_INDEX ? app.tabs[tab_index].document_index : INVALID_INDEX;
}

static inline bool active_file_is(const char *name) {
    uint32_t document_index = active_document();
    return document_index != INVALID_INDEX &&
           string_equals(app_document_name(&app, document_index), string_from_c_string(name));
}

static inline uint32_t used_document_count() {
    uint32_t count = 0;
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 1) count += app.documents[index].is_used ? 1 : 0;
    return count;
}

static inline bool status_has_item(const char *text) {
    for (uint32_t index = 0; index < app.status_line.item_count; index += 1) {
        const StatusItem *item = &app.status_line.items[index];
        if (string_equals({item->text, item->text_size}, string_from_c_string(text))) return true;
    }
    return false;
}

// Runs one frame with the events the platform holds, the reported changes among them, waiting up
// to `seconds` for the first one.
static inline void app_run_platform_frame(double seconds) {
    static PlatformEvent platform_events[64];
    uint32_t event_count = platform_wait_events(platform_events, minimum<uint32_t>(64, app_event_capacity(&app)), seconds);
    app_run_frame(&app, platform_events, event_count);
}

// For a test with the system (app_tests_watch_with_system): waits until the watch `watch_id` of
// the application, which watches `root`, reports, and until it has reported everything that
// changed below `root` so far, however long a busy system takes; the application gets every
// event. The system reports the changes below a watched directory in their order, so the watch has
// reported everything once it reports a change that is made now: a new directory
// "watch settled/<number>" in `root` gets an entry. Only the report of that very directory counts:
// a change of everything below `root` can stand for something older, such as the making of `root`
// itself, which the system reports to a watch that began just after it. Should the report not come,
// the same is done with the next number after 1 s, 2 s, 4 s and so on, and that one is waited for.
// False when the watch did not report for TEST_PATIENCE_SECONDS.
static inline bool app_system_watch_settle(uint32_t watch_id, String root) {
    static uint32_t settle_count;
    static PlatformEvent settle_events[64];
    if (watch_id == INVALID_INDEX) return false;
    uint64_t used_size = files.arena.used_size;
    String settled_directory = path_join(root, string_literal("watch settled"), &files.arena);
    mkdir(test_c_string(settled_directory), 0755);
    char name[64] = "";
    bool is_reported = false;
    uint64_t start = time_now_nanoseconds();
    double next_change_seconds = 0.0;
    double change_interval_seconds = 1.0;
    while (!is_reported && test_seconds_since(start) < TEST_PATIENCE_SECONDS) {
        if (test_seconds_since(start) >= next_change_seconds) {
            snprintf(name, sizeof(name), "watch settled/%u", settle_count);
            settle_count += 1;
            String directory = path_join(root, string_from_c_string(name), &files.arena);
            bool is_made = mkdir(test_c_string(directory), 0755) == 0 &&
                           mkdir(test_c_string(path_join(directory, string_literal("entry"), &files.arena)), 0755) == 0;
            CHECK(is_made);
            next_change_seconds = test_seconds_since(start) + change_interval_seconds;
            change_interval_seconds *= 2.0;
        }
        uint32_t event_count = platform_wait_events(settle_events, minimum<uint32_t>(64, app_event_capacity(&app)), 0.05);
        for (uint32_t index = 0; index < event_count; index += 1) {
            const PlatformEvent *event = &settle_events[index];
            if (event->kind != PlatformEventKind::DirectoryChange || event->watch_id != watch_id) continue;
            is_reported = is_reported || string_equals(event->text, string_from_c_string(name));
        }
        app_run_frame(&app, settle_events, event_count);
    }
    app_run_until_idle(&app);
    arena_rewind(&files.arena, used_size);
    return is_reported;
}

// app_system_watch_settle for the watch of a project.
static inline void app_watch_settle(uint32_t project_index) {
    CHECK(app_system_watch_settle(app.projects[project_index].watch_id, project_path(&app, project_index)));
}

// Tells the watch `watch_id`, whose watched directory is `root`, that the entries of `directory`
// changed, the way the system does: a watch is told of a directory at or below its own, by the
// path relative to its own.
static inline void app_report_change_to_watch(uint32_t watch_id, String root, String directory, bool is_subtree_changed) {
    if (watch_id == INVALID_INDEX || !path_is_inside(root, directory)) return;
    platform_test_add_watch_change(watch_id, path_relative_to(root, directory), is_subtree_changed);
}

// Reports that the entries of `directory` changed to every watch of the application that the
// system would tell: the watch of the settings directory, the watch of every project, and the
// watches of every project on its git directories, each when `directory` lies at or below what it
// watches. `directory` is an absolute path without links, as test_directory_create returns it and
// as the system spells what it reports; it need not exist any more. With `is_subtree_changed`
// everything below it counts as changed too, as when the system lost details. The application
// takes the report with the next frame (app_run_until_idle, a step of a script).
static inline void app_report_directory_change(String directory, bool is_subtree_changed) {
    uint64_t used_size = files.arena.used_size;
    while (directory.size > 1 && directory.data[directory.size - 1] == '/') directory.size -= 1;
    String settings_directory = {};
    String settings_root = {};
    if (app.settings_watch_id != INVALID_INDEX &&
        user_directory_path(UserDirectory::Settings, &files.arena, &settings_directory) == FileResult::Ok &&
        file_path_resolve(settings_directory, &files.arena, &settings_root) == FileResult::Ok) {
        app_report_change_to_watch(app.settings_watch_id, settings_root, directory, is_subtree_changed);
    }
    for (uint32_t project_index = 0; project_index < APP_PROJECT_LIMIT; project_index += 1) {
        const Project *project = &app.projects[project_index];
        if (!project->is_used) continue;
        app_report_change_to_watch(project->watch_id, project_path(&app, project_index), directory, is_subtree_changed);
        if (!project->git.has_watches || project->git.repository_index == INVALID_INDEX) continue;
        const GitRepository *repository =
            &app.git_tables.repositories[project->git.repository_index].values[(uint32_t)ProjectGitCalls::Short];
        String git_roots[PROJECT_GIT_WATCH_LIMIT] = {repository->common_directory_path, repository->git_directory_path};
        for (uint32_t index = 0; index < PROJECT_GIT_WATCH_LIMIT; index += 1) {
            app_report_change_to_watch(project->git.watch_ids[index], git_roots[index], directory, is_subtree_changed);
        }
    }
    arena_rewind(&files.arena, used_size);
}

// Reports that the entry `path` was created, removed, renamed or written: the system names the
// directory that holds it.
static inline void app_report_change(String path) {
    while (path.size > 1 && path.data[path.size - 1] == '/') path.size -= 1;
    app_report_directory_change(path_directory(path), false);
}

// The directories at and below a directory at one moment, each with a signature of its entries:
// what app_report_tree_changes compares with the tree as it is later.
struct AppTreeDirectory {
    String path;
    uint64_t id;          // the file number of the directory, which it keeps when it is renamed
    uint64_t signature;   // of the names, file numbers, modes, sizes and change times of its entries
    uint32_t entry_count;
};

struct AppTreeState {
    String root;
    AppTreeDirectory *directories;
    uint32_t count;
};

constexpr uint32_t APP_TREE_DEPTH_LIMIT = 1024;

// The state of the tree at `root`, an absolute path without links, in `arena`. Symbolic links are
// entries and are not followed.
static inline AppTreeState app_tree_state_take(String root, Arena *arena) {
    AppTreeState state = {};
    state.root = string_copy(root, arena);
    char *paths[2] = {(char *)string_to_c_string(root, arena), nullptr};
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        FTS *tree = fts_open(paths, FTS_PHYSICAL, nullptr);
        if (tree == nullptr) return state;
        uint32_t directory_count = 0;
        static uint32_t level_indices[APP_TREE_DEPTH_LIMIT];
        for (FTSENT *entry = fts_read(tree); entry != nullptr; entry = fts_read(tree)) {
            if (entry->fts_info == FTS_DP) continue;
            ASSERT(entry->fts_level >= 0 && entry->fts_level < (int32_t)APP_TREE_DEPTH_LIMIT);
            bool is_directory = entry->fts_info == FTS_D;
            // A directory that cannot be read comes once more, in place of its end.
            if (entry->fts_info == FTS_DNR && pass == 1 && directory_count > 0 &&
                state.directories[level_indices[entry->fts_level]].id == entry->fts_statp->st_ino) {
                continue;
            }
            if (pass == 1 && entry->fts_level > 0) {
                const struct stat *status = entry->fts_statp;
                uint64_t hash = 0xcbf29ce484222325ull;
                for (uint32_t index = 0; index < entry->fts_namelen; index += 1) {
                    hash = (hash ^ (uint8_t)entry->fts_name[index]) * 0x100000001b3ull;
                }
                // The entries of a directory below are its own: their changes do not count here.
                uint64_t values[5] = {status->st_ino, status->st_mode, is_directory ? 0 : (uint64_t)status->st_size,
                                      is_directory ? 0 : (uint64_t)status->st_ctimespec.tv_sec,
                                      is_directory ? 0 : (uint64_t)status->st_ctimespec.tv_nsec};
                for (uint64_t value : values) hash = (hash ^ value) * 0x100000001b3ull;
                AppTreeDirectory *parent = &state.directories[level_indices[entry->fts_level - 1]];
                parent->signature += hash;
                parent->entry_count += 1;
            }
            if (!is_directory) continue;
            if (pass == 1) {
                AppTreeDirectory *directory = &state.directories[directory_count];
                *directory = {};
                directory->path = string_copy({(const uint8_t *)entry->fts_path, entry->fts_pathlen}, arena);
                directory->id = entry->fts_statp->st_ino;
                ASSERT(directory->path.data != nullptr);
                level_indices[entry->fts_level] = directory_count;
            }
            directory_count += 1;
        }
        fts_close(tree);
        if (pass == 0) {
            state.directories = arena_allocate_array<AppTreeDirectory>(arena, directory_count + 1);
            ASSERT(state.directories != nullptr);
        } else {
            state.count = directory_count;
        }
    }
    return state;
}

static inline const AppTreeDirectory *app_tree_state_find(const AppTreeState *state, const uint32_t *table,
                                                          uint32_t table_size, uint64_t id) {
    for (uint32_t slot = (uint32_t)(id * 0x9e3779b97f4a7c15ull >> 32) & (table_size - 1);; slot = (slot + 1) & (table_size - 1)) {
        if (table[slot] == INVALID_INDEX) return nullptr;
        if (state->directories[table[slot]].id == id) return &state->directories[table[slot]];
    }
}

static inline uint32_t *app_tree_state_table(const AppTreeState *state, Arena *arena, uint32_t *table_size) {
    uint32_t size = 16;
    while (size < 2 * state->count + 1) size *= 2;
    uint32_t *table = arena_allocate_array<uint32_t>(arena, size);
    ASSERT(table != nullptr);
    for (uint32_t slot = 0; slot < size; slot += 1) table[slot] = INVALID_INDEX;
    for (uint32_t index = 0; index < state->count; index += 1) {
        uint32_t slot = (uint32_t)(state->directories[index].id * 0x9e3779b97f4a7c15ull >> 32) & (size - 1);
        while (table[slot] != INVALID_INDEX) slot = (slot + 1) & (size - 1);
        table[slot] = index;
    }
    *table_size = size;
    return table;
}

// Reports what changed in the tree since `before` was taken, as the system does for a watch
// without the wait: every directory in which an entry was created, removed, renamed or written,
// or changed its attributes, by app_report_directory_change. That is each directory that is still
// there with other entries than before, each new one that has entries, and each one that is gone
// and had entries, by the path it had; a directory that was only renamed is the same directory,
// and its entries did not change. A test that makes changes with a command (the git program, mv,
// rm) uses this, so that it reports neither more nor less than happened. Uses `arena` and gives
// nothing back.
static inline void app_report_tree_changes(const AppTreeState *before, Arena *arena) {
    AppTreeState after = app_tree_state_take(before->root, arena);
    uint32_t before_table_size = 0;
    uint32_t after_table_size = 0;
    const uint32_t *before_table = app_tree_state_table(before, arena, &before_table_size);
    const uint32_t *after_table = app_tree_state_table(&after, arena, &after_table_size);
    for (uint32_t index = 0; index < after.count; index += 1) {
        const AppTreeDirectory *now = &after.directories[index];
        const AppTreeDirectory *then = app_tree_state_find(before, before_table, before_table_size, now->id);
        bool is_changed = then == nullptr ? now->entry_count > 0
                                          : now->signature != then->signature || now->entry_count != then->entry_count;
        if (is_changed) app_report_directory_change(now->path, false);
    }
    for (uint32_t index = 0; index < before->count; index += 1) {
        const AppTreeDirectory *then = &before->directories[index];
        if (then->entry_count == 0 || app_tree_state_find(&after, after_table, after_table_size, then->id) != nullptr) continue;
        app_report_directory_change(then->path, false);
    }
}

// Call first in main: the line hash secret, the directories of the test, and where frames go
// (CX_FRAME_DIRECTORY, or the directory of the test, which is removed at its end).
static inline void app_tests_begin() {
    platform_test_silence_watches(true);
    // For a test that creates its application itself; app_begin_again sets it at every start.
    platform_test_set_watch_start_wait(UINT64_MAX);
    line_hash_set_secret(0x5EC2E7);
    test_files_begin(&files, 64ull << 20);
    const char *directory = getenv("CX_FRAME_DIRECTORY");
    frame_directory = directory != nullptr && directory[0] != 0 ? string_from_c_string(directory) : files.directory;
}

// Call after app_tests_begin in a test of what the system reports: from now on the watches of the
// application ask the system.
static inline void app_tests_watch_with_system() {
    app_watches_with_system = true;
    platform_test_silence_watches(false);
}
