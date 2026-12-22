#include "test_app_session_fixture.h"

// What the status line says while a session is restored and when that is over, for every
// combination of projects that are not shown and have something to say. The oracle is the list of
// what was done to those projects: the one message of the restore counts exactly that, and every
// other message names the project it is about, because the project that is shown has nothing to
// say.

enum struct Trouble : uint8_t {
    GoneFile,               // a tab whose file is gone
    GoneDirectory,          // the directory of the project is gone
    UnreadableRepository,   // a repository whose HEAD cannot be read
    LockedFile,             // a tab whose file the process may not read
    InvalidBytes,           // a tab whose file is not UTF-8
    DirectoryInPlace,       // a tab whose file is a directory now
    UnreadableDirectory,    // the process may not list the directory of the project
    Count,
};

constexpr uint32_t TROUBLE_COUNT = (uint32_t)Trouble::Count;
static const char *TROUBLE_NAMES[TROUBLE_COUNT] = {"with gone file",      "gone directory", "unreadable repository",
                                                   "locked file",         "invalid bytes",  "directory in place",
                                                   "unreadable directory"};

static bool has(uint32_t troubles, Trouble trouble) {
    return (troubles >> (uint32_t)trouble & 1) != 0;
}

static String make_directory_in(String directory, const char *name) {
    String path = join(directory, name);
    CHECK(mkdir(test_c_string(path), 0755) == 0);
    return path;
}

struct Combination {
    String root;
    String shown_directory;
    String trouble_directories[TROUBLE_COUNT];
    String locked_path;
};

// Makes the projects of the combination and the session that shows all of them, then does to
// each project what its trouble is.
static void combination_begin(Combination *combination, uint32_t troubles) {
    char name[32];
    snprintf(name, sizeof(name), "combination %03u", troubles);
    *combination = {};
    combination->root = make_directory(name);
    wanted_begin();
    combination->shown_directory = make_directory_in(combination->root, "shown");
    wanted_add_project(combination->shown_directory)->is_active = true;
    wanted_add_tab(make_file(combination->shown_directory, "shown.txt", make_lines("shown", 10)))->is_active = true;
    String quiet_directory = make_directory_in(combination->root, "quiet");
    wanted_add_project(quiet_directory);
    wanted_add_tab(make_file(quiet_directory, "quiet.txt", make_lines("quiet", 10)))->is_active = true;
    String gone_paths[TROUBLE_COUNT] = {};
    for (uint32_t index = 0; index < TROUBLE_COUNT; index += 1) {
        if ((troubles >> index & 1) == 0) continue;
        Trouble trouble = (Trouble)index;
        String directory = make_directory_in(combination->root, TROUBLE_NAMES[index]);
        combination->trouble_directories[index] = directory;
        wanted_add_project(directory);
        if (trouble == Trouble::UnreadableDirectory) continue;
        if (trouble != Trouble::GoneDirectory) {
            wanted_add_tab(make_file(directory, "kept.txt", make_lines("kept", 10)))->is_active =
                trouble != Trouble::InvalidBytes;
        }
        if (trouble == Trouble::UnreadableRepository) {
            // It looks like a repository and has no HEAD that can be read; made without the git program.
            String git_directory = make_directory_in(directory, ".git");
            make_file(git_directory, "HEAD", {});
            make_directory_in(git_directory, "objects");
            make_directory_in(git_directory, "refs");
        } else if (trouble == Trouble::InvalidBytes) {
            wanted_add_tab(make_file(directory, "bytes.txt", string_literal("bad \xc3( bytes\n")))->is_active = true;
        } else {
            gone_paths[index] = make_file(directory, "troubled.txt", make_lines("troubled", 10));
            wanted_add_tab(gone_paths[index]);
        }
    }
    wanted_write();
    for (uint32_t index = 0; index < TROUBLE_COUNT; index += 1) {
        if ((troubles >> index & 1) == 0) continue;
        Trouble trouble = (Trouble)index;
        String directory = combination->trouble_directories[index];
        if (trouble == Trouble::GoneFile) CHECK(unlink(test_c_string(gone_paths[index])) == 0);
        if (trouble == Trouble::GoneDirectory) {
            CHECK(unlink(test_c_string(gone_paths[index])) == 0 && rmdir(test_c_string(directory)) == 0);
        }
        if (trouble == Trouble::LockedFile) {
            combination->locked_path = gone_paths[index];
            CHECK(chmod(test_c_string(gone_paths[index]), 0) == 0);
        }
        if (trouble == Trouble::DirectoryInPlace) {
            CHECK(unlink(test_c_string(gone_paths[index])) == 0 && mkdir(test_c_string(gone_paths[index]), 0755) == 0);
        }
        if (trouble == Trouble::UnreadableDirectory) CHECK(chmod(test_c_string(directory), 0) == 0);
    }
}

// Gives the process back what it needs to remove the directories of the test.
static void combination_end(const Combination *combination, uint32_t troubles) {
    if (has(troubles, Trouble::LockedFile)) chmod(test_c_string(combination->locked_path), 0644);
    if (has(troubles, Trouble::UnreadableDirectory)) {
        chmod(test_c_string(combination->trouble_directories[(uint32_t)Trouble::UnreadableDirectory]), 0755);
    }
}

static void append_count(StringBuilder *text, uint32_t count, const char *one, const char *several) {
    if (count == 0) return;
    if (text->size > 0) string_builder_append(text, string_literal(", "));
    string_builder_append_uint64(text, count);
    string_builder_append(text, string_from_c_string(count == 1 ? one : several));
}

// The one message of the restore as session.h describes it, or nothing.
static String expected_restore_message(uint32_t troubles) {
    StringBuilder parts = string_builder_create(512, &files.arena);
    append_count(&parts, has(troubles, Trouble::GoneDirectory) ? 1 : 0, " project gone", " projects gone");
    uint32_t gone_file_count =
        (has(troubles, Trouble::GoneFile) ? 1u : 0u) + (has(troubles, Trouble::DirectoryInPlace) ? 1u : 0u);
    append_count(&parts, gone_file_count, " file gone", " files gone");
    // Every troubled file has the same name in a directory of its own.
    if (gone_file_count == 1) string_builder_append(&parts, string_literal(" (troubled.txt)"));
    if (gone_file_count == 2) string_builder_append(&parts, string_literal(" (troubled.txt and 1 more)"));
    append_count(&parts, has(troubles, Trouble::LockedFile) ? 1 : 0, " file that cannot be loaded",
                 " files that cannot be loaded");
    if (has(troubles, Trouble::LockedFile)) string_builder_append(&parts, string_literal(" (troubled.txt)"));
    // A directory that cannot be listed may hold a repository that nobody can look at.
    uint32_t diff_count =
        (has(troubles, Trouble::UnreadableRepository) ? 1u : 0u) + (has(troubles, Trouble::UnreadableDirectory) ? 1u : 0u);
    if (diff_count > 0) {
        if (parts.size > 0) string_builder_append(&parts, string_literal(", "));
        string_builder_append(&parts, diff_count == 1 ? string_literal("the diff of 1 project")
                                                      : string_literal("the diffs of 2 projects"));
    }
    if (parts.size == 0) return {};
    StringBuilder message = string_builder_create(600, &files.arena);
    string_builder_append(&message, string_literal("restored without: "));
    string_builder_append(&message, string_builder_string(&parts));
    return string_builder_string(&message);
}

// Whether the message says which project it is about: it starts with the name of one of the
// troubled projects, or it holds the path of one.
static bool message_names_troubled_project(const Combination *combination, uint32_t troubles, String message) {
    for (uint32_t index = 0; index < TROUBLE_COUNT; index += 1) {
        if ((troubles >> index & 1) == 0) continue;
        StringBuilder prefix = string_builder_create(64, &files.arena);
        string_builder_append(&prefix, string_from_c_string(TROUBLE_NAMES[index]));
        string_builder_append(&prefix, string_literal(": "));
        if (string_starts_with(message, string_builder_string(&prefix))) return true;
        if (string_find(message, combination->trouble_directories[index], 0) != INVALID_OFFSET) return true;
    }
    return false;
}

struct Watched {
    uint32_t restore_message_count;
    uint32_t unnamed_count;
};

// Starts the application and runs the restore frame by frame, looking at every message.
static Watched restore_and_watch(const Combination *combination, uint32_t troubles) {
    app_require_test_user_directory();
    PlatformOptions platform_options = {};
    platform_options.is_headless = true;
    platform_options.headless_width = 1600;
    platform_options.headless_height = 400;
    platform_options.headless_scale_factor = 1.0f;
    CHECK(platform_create(&platform_options));
    AppOptions options = {};
    options.is_headless = true;
    options.headless_width = 1600;
    options.headless_height = 400;
    options.headless_scale_factor = 1.0f;
    app_create(&app, &options);
    Watched watched = {};
    uint32_t seen_sequence = 0;
    uint64_t start = time_now_nanoseconds();
    bool is_over = false;
    while (!is_over && test_seconds_since(start) < TEST_PATIENCE_SECONDS) {
        String message = status_line_message(&app);
        if (app.status_line.message_sequence != seen_sequence && message.size > 0) {
            if (string_starts_with(message, string_literal("restored without: "))) {
                watched.restore_message_count += 1;
            } else if (!message_names_troubled_project(combination, troubles, message)) {
                watched.unnamed_count += 1;
                fprintf(stderr, "combination %u: a message that names no project: %.*s\n", troubles, (int)message.size,
                        (const char *)message.data);
            }
        }
        seen_sequence = app.status_line.message_sequence;
        is_over = app.jobs.started_count == 0 && !app.session.is_restore_running && app_wait_timeout_seconds(&app) != 0.0;
        if (is_over) break;
        PlatformEvent events[16];
        uint32_t event_count = platform_wait_events(events, 16, 0.0);
        app_run_frame(&app, events, event_count);
        if (app.jobs.started_count > 0) usleep(100);
    }
    CHECK(is_over);
    return watched;
}

static void test_combination(uint32_t troubles) {
    uint64_t used_size = files.arena.used_size;
    uint64_t failure_count = test_failure_count;
    Combination combination;
    combination_begin(&combination, troubles);
    Watched watched = restore_and_watch(&combination, troubles);
    String expected = expected_restore_message(troubles);
    String message = status_line_message(&app);
    CHECK(watched.unnamed_count == 0);
    bool has_error = has(troubles, Trouble::UnreadableDirectory);
    if (has_error) {
        // An error keeps its place, and the message of the restore waits behind it for the next
        // thing the user does.
        String directory = combination.trouble_directories[(uint32_t)Trouble::UnreadableDirectory];
        CHECK(string_starts_with(message, string_literal("cannot list the files of ")) &&
              string_find(message, directory, 0) != INVALID_OFFSET && app.status_line.message_kind == MessageKind::Error);
        CHECK(watched.restore_message_count == 0 && app.session.is_restore_message_due == (expected.size > 0));
        CHECK(run("key Right\nwait"));
        message = status_line_message(&app);
    } else {
        CHECK(watched.restore_message_count == (expected.size > 0 ? 1u : 0u));
    }
    CHECK(!app.session.is_restore_message_due);
    if (expected.size > 0) {
        CHECK(string_equals(message, expected) && app.status_line.message_kind == MessageKind::Warning);
    } else if (has(troubles, Trouble::InvalidBytes) && !has_error) {
        CHECK(string_equals(message, string_literal("invalid bytes: bytes.txt is not valid UTF-8: such bytes are shown as "
                                                    "escapes and saved as they are")));
    } else {
        CHECK(message.size == 0);
    }
    // The projects are there, and the one that is shown is the one the session shows.
    uint32_t project_count = 2;
    for (uint32_t index = 0; index < TROUBLE_COUNT; index += 1) {
        project_count += (troubles >> index & 1) != 0 && (Trouble)index != Trouble::GoneDirectory ? 1 : 0;
    }
    CHECK(app.project_count == project_count);
    CHECK(string_equals(project_path(&app, app.active_project_index), combination.shown_directory));
    // What the restore said is a warning: the next thing the user does takes it away, and
    // nothing says it again.
    if (expected.size > 0) {
        CHECK(run("key Right\nwait"));
        CHECK(status_line_message(&app).size == 0);
        CHECK(run("key Right\nwait"));
        CHECK(status_line_message(&app).size == 0);
    }
    if (test_failure_count != failure_count) {
        message = status_line_message(&app);
        fprintf(stderr, "combination %u: expected \"%.*s\"; the status line says \"%.*s\"\n", troubles, (int)expected.size,
                (const char *)expected.data, (int)message.size, (const char *)message.data);
    }
    app_end();
    combination_end(&combination, troubles);
    arena_rewind(&files.arena, used_size);
}

int main() {
    app_tests_begin();
    // Under Guard Malloc every third combination, and those of one trouble alone.
    for (uint32_t troubles = 0; troubles < 1u << TROUBLE_COUNT; troubles += 1) {
        bool is_single = (troubles & (troubles - 1)) == 0;
        if (memory_is_guarded() && !is_single && troubles % 3 != 0) continue;
        test_combination(troubles);
    }
    test_files_end(&files);
    return test_finish("app_session_restore_messages");
}
