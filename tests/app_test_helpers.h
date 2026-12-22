#pragma once

#include <cstdio>
#include <cstdlib>

#include "app/app.h"
#include "app/script.h"
#include "file_test_helpers.h"
#include "platform/platform_test.h"
#include "test.h"
#include "text/line_hash.h"

// What the tests of the application share.
//
// The application runs in-process and headless. Scripts drive it through the events it would get
// from a window; the oracles are the files on disk and the state of the App.

static App app;
static TestFiles files;
static String frame_directory;
// These tests were written when platform_watch_directory returned with the system's answer, and
// many count what happens after the application has started: a watch that is answered late would
// add the change of its whole directory to that. So the application of a test waits for every
// answer, as long as it takes, which on a busy system is long. A test that sets this to false gets
// the wait of the product; a test that does not look at what the system reports should silence its
// watches instead (platform_test_silence_watches), which waits for nothing.
static bool should_wait_for_watch_answers = true;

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
    arena_rewind(&files.arena, used_size);
}

// Starts the application as the next start of the same user: with the session and the unfinished
// rewrites the last run left.
static inline void app_begin_again(uint32_t width, uint32_t height, float scale_factor, const String *paths,
                                   uint32_t path_count) {
    app_require_test_user_directory();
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
    platform_destroy();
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

// Call first in main: the line hash secret, the directories of the test, and where frames go
// (CX_FRAME_DIRECTORY, or the directory of the test, which is removed at its end).
static inline void app_tests_begin() {
    // For a test that creates its application itself; app_begin_again sets it at every start.
    platform_test_set_watch_start_wait(UINT64_MAX);
    line_hash_set_secret(0x5EC2E7);
    test_files_begin(&files, 64ull << 20);
    const char *directory = getenv("CX_FRAME_DIRECTORY");
    frame_directory = directory != nullptr && directory[0] != 0 ? string_from_c_string(directory) : files.directory;
}
