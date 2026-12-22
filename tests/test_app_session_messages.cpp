#include "test_app_project_git_fixture.h"
#include "test_app_session_fixture.h"

// What the status line says after a restore whose projects have something to say: one message of
// the restore, and nothing about a project that is not shown without its name.

static String shown_directory;
static String shown_path;

static void want_shown_project(bool is_active) {
    wanted_begin();
    wanted_add_project(shown_directory)->is_active = is_active;
    wanted_add_tab(shown_path)->is_active = true;
}

// A directory that looks like a repository whose HEAD cannot be read; made without the git program.
static String make_unreadable_repository(const char *name) {
    String directory = make_directory(name);
    String git_directory = join(directory, ".git");
    CHECK(mkdir(test_c_string(git_directory), 0755) == 0);
    make_file(git_directory, "HEAD", {});
    CHECK(mkdir(test_c_string(join(git_directory, "objects")), 0755) == 0);
    CHECK(mkdir(test_c_string(join(git_directory, "refs")), 0755) == 0);
    return directory;
}

static bool message_names(String name) {
    return string_find(status_line_message(&app), name, 0) != INVALID_OFFSET;
}

// Starts the application and runs the restore frame by frame. In every frame the message is the
// one of the restore, or starts with one of the `named_count` names, or is none.
static void restore_and_watch_messages(const String *paths, uint32_t path_count, const String *names, uint32_t named_count) {
    app_require_test_user_directory();
    PlatformOptions platform_options = {};
    platform_options.is_headless = true;
    platform_options.headless_width = 1400;
    platform_options.headless_height = 500;
    platform_options.headless_scale_factor = 1.0f;
    CHECK(platform_create(&platform_options));
    AppOptions options = {};
    options.is_headless = true;
    options.headless_width = 1400;
    options.headless_height = 500;
    options.headless_scale_factor = 1.0f;
    for (uint32_t index = 0; index < path_count; index += 1) options.paths[index] = paths[index];
    options.path_count = path_count;
    app_create(&app, &options);
    uint32_t unnamed_count = 0;
    uint32_t restore_message_count = 0;
    uint32_t sequence = 0;
    uint64_t start = time_now_nanoseconds();
    while (test_seconds_since(start) < TEST_PATIENCE_SECONDS) {
        if (app.status_line.message_sequence != sequence && status_line_message(&app).size > 0) {
            bool is_of_restore = string_starts_with(status_line_message(&app), string_literal("restored without: "));
            bool is_named = false;
            for (uint32_t index = 0; index < named_count; index += 1) {
                is_named = is_named || string_starts_with(status_line_message(&app), names[index]);
            }
            restore_message_count += is_of_restore ? 1 : 0;
            if (!is_of_restore && !is_named) {
                unnamed_count += 1;
                message_is("a message that names its project");
            }
        }
        sequence = app.status_line.message_sequence;
        // The message of the restore waits behind an error that is shown.
        bool is_error_shown = status_line_message(&app).size > 0 && app.status_line.message_kind == MessageKind::Error;
        bool is_message_coming = app.session.is_restore_message_due && !is_error_shown;
        if (app.jobs.started_count == 0 && !app.session.is_restore_running && !is_message_coming) break;
        PlatformEvent events[16];
        uint32_t event_count = platform_wait_events(events, 16, 0.0);
        app_run_frame(&app, events, event_count);
        if (app.jobs.started_count > 0) usleep(200);
    }
    app_run_until_idle(&app);
    CHECK(unnamed_count == 0 && restore_message_count <= 1);
    bool is_error_shown = status_line_message(&app).size > 0 && app.status_line.message_kind == MessageKind::Error;
    CHECK(!app.session.is_restore_running && (!app.session.is_restore_message_due || is_error_shown));
}

// Each project that is not shown has something to say: a tab whose file is gone, a directory that
// is gone, a repository that cannot be read, a file that cannot be loaded, bytes that are not
// UTF-8. When the restore is over, the status line shows the one message of the restore.
static void test_restore_says_one_message() {
    String gone_file_directory = make_directory("gone file");
    String kept_path = make_file(gone_file_directory, "kept.txt", make_lines("kept", 10));
    String gone_path = make_file(gone_file_directory, "gone.txt", make_lines("gone", 10));
    String gone_directory = make_directory("gone directory");
    String inside_path = make_file(gone_directory, "inside.txt", make_lines("inside", 10));
    String unreadable_directory = make_unreadable_repository("unreadable");
    String tracked_path = make_file(unreadable_directory, "tracked.txt", make_lines("tracked", 10));
    String locked_directory = make_directory("locked");
    String locked_path = make_file(locked_directory, "locked.txt", make_lines("locked", 10));
    String bytes_directory = make_directory("bytes");
    String bytes_path = make_file(bytes_directory, "bytes.txt", string_literal("bad \xc3( bytes\n"));

    want_shown_project(true);
    wanted_add_project(gone_file_directory);
    wanted_add_tab(kept_path)->is_active = true;
    wanted_add_tab(gone_path);
    wanted_add_project(gone_directory);
    wanted_add_tab(inside_path)->is_active = true;
    wanted_add_project(unreadable_directory);
    wanted_add_tab(tracked_path)->is_active = true;
    wanted_add_project(locked_directory);
    wanted_add_tab(locked_path)->is_active = true;
    wanted_add_project(bytes_directory);
    wanted_add_tab(bytes_path)->is_active = true;
    wanted_write();
    CHECK(unlink(test_c_string(gone_path)) == 0 && unlink(test_c_string(inside_path)) == 0);
    CHECK(rmdir(test_c_string(gone_directory)) == 0 && chmod(test_c_string(locked_path), 0) == 0);

    String names[2] = {string_literal("unreadable: "), string_literal("bytes: ")};
    restore_and_watch_messages(nullptr, 0, names, 2);
    CHECK(message_is("restored without: 1 project gone, 1 file gone (gone.txt), 1 file that cannot be loaded (locked.txt), "
                     "the diff of 1 project"));
    CHECK(app.status_line.message_kind == MessageKind::Warning);
    CHECK(app.project_count == 5 && string_equals(project_path(&app, app.active_project_index), shown_directory));
    CHECK(project_tab_count(1) == 1 && project_tab_count(2) == 1 && project_tab_count(3) == 0 && project_tab_count(4) == 1);
    save_frame("session_messages_restored");
    // It is a warning: the next thing the user does takes it away, and nothing says it again.
    CHECK(run("key Right\nwait") && message_is(""));
    app_end();

    // A file that the user asked for is not the restore's: what its load says stays, and as an
    // error it keeps its place. The message of the restore waits behind it for the next thing
    // the user does.
    want_shown_project(true);
    wanted_add_project(gone_file_directory);
    wanted_add_tab(gone_path);
    wanted_write();
    String cannot_load = string_literal("cannot load ");
    restore_and_watch_messages(&locked_path, 1, &cannot_load, 1);
    CHECK(message_starts_with("cannot load ") && message_names(locked_path));
    CHECK(app.status_line.message_kind == MessageKind::Error && app.session.restore_unloadable_file_count == 0);
    CHECK(app.session.is_restore_message_due);
    CHECK(run("key Right\nwait") && message_is("restored without: 1 file gone (gone.txt)"));
    CHECK(app.status_line.message_kind == MessageKind::Warning && !app.session.is_restore_message_due);
    CHECK(run("key Right\nwait") && message_is(""));
    app_end();
    CHECK(chmod(test_c_string(locked_path), 0644) == 0);

    // Nothing to say: no message.
    want_shown_project(true);
    wanted_add_project(gone_file_directory);
    wanted_add_tab(kept_path);
    wanted_write();
    restore_and_watch_messages(nullptr, 0, nullptr, 0);
    CHECK(message_is(""));
    app_end();
}

// What a job says about a document or a tab of a project that is not shown starts with the name of
// that project; about one of the project that is shown it does not.
static void test_message_names_project_that_is_not_shown() {
    String bytes_directory = make_directory("escapes");
    String bytes_path = make_file(bytes_directory, "bytes.txt", string_literal("bad \xc3( bytes\n"));
    String kinds = repository_create("kinds", "");
    write_file(kinds, "tracked.txt", "tracked\n");
    git(kinds, "ln -s tracked.txt link.txt");
    commit_all(kinds, "a link");
    git(kinds, "rm link.txt && cp tracked.txt link.txt");
    String link_path = path_in(kinds, "link.txt");

    for (uint32_t round = 0; round < 2; round += 1) {
        bool is_shown = round == 1;
        want_shown_project(!is_shown);
        wanted_add_project(bytes_directory)->is_active = is_shown;
        wanted_add_tab(bytes_path)->is_active = true;
        wanted_write();
        String name = is_shown ? string_literal("bytes.txt is ") : string_literal("escapes: bytes.txt is ");
        restore_and_watch_messages(nullptr, 0, &name, 1);
        CHECK(message_is(
            is_shown ? "bytes.txt is not valid UTF-8: such bytes are shown as escapes and saved as they are"
                     : "escapes: bytes.txt is not valid UTF-8: such bytes are shown as escapes and saved as they are"));
        app_end();

        want_shown_project(!is_shown);
        wanted_add_project(kinds)->is_active = is_shown;
        wanted_add_tab(link_path)->is_active = true;
        wanted_write();
        name = is_shown ? string_literal("link.txt: ") : string_literal("kinds: link.txt: ");
        restore_and_watch_messages(nullptr, 0, &name, 1);
        CHECK(message_is(is_shown ? "link.txt: no diff, it is a symbolic link at the base"
                                  : "kinds: link.txt: no diff, it is a symbolic link at the base"));
        app_end();
        end_test(is_shown ? "a project that is shown" : "a project that is not shown");
    }
}

int main() {
    project_git_tests_begin();
    shown_directory = make_directory("shown");
    shown_path = make_file(shown_directory, "shown.txt", make_lines("shown", 10));
    test_restore_says_one_message();
    end_test("test_restore_says_one_message");
    test_message_names_project_that_is_not_shown();
    project_git_tests_end();
    return test_finish("app_session_messages");
}
