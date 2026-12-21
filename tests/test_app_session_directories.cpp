#include <mach-o/dyld.h>

#include "test_app_session_fixture.h"

// The user's own directories: a run of the application in a test stays inside the directories of
// the test, and a test whose CX_USER_DIRECTORY is not set ends before the application starts.
//
// The runs happen in child processes of this executable with HOME set to an empty directory of
// the test, so that whatever would reach the user's own directories is found there afterwards.

static String executable_path() {
    char path[PATH_MAX];
    uint32_t capacity = sizeof(path);
    CHECK(_NSGetExecutablePath(path, &capacity) == 0);
    return string_copy(string_from_c_string(path), &files.arena);
}

// Runs this executable with `mode` as its argument, HOME as `home` and its test directories below
// `temporary_directory`; returns its exit status.
static int32_t run_child(const char *mode, String home, String temporary_directory) {
    StringBuilder command = string_builder_create(4 * PATH_MAX, &files.arena);
    string_builder_append(&command, string_literal("HOME="));
    test_command_append_quoted(&command, home);
    string_builder_append(&command, string_literal(" TMPDIR="));
    test_command_append_quoted(&command, temporary_directory);
    string_builder_append_byte(&command, ' ');
    test_command_append_quoted(&command, executable_path());
    string_builder_append_byte(&command, ' ');
    string_builder_append(&command, string_from_c_string(mode));
    string_builder_append(&command, string_literal(" 2>/dev/null"));
    CHECK(!command.is_truncated);
    return test_command_run(string_builder_string(&command), &files.arena, 0, nullptr);
}

// A whole life of a session: written by a job and at the end, restored, with a recovery list and
// the housekeeping of two starts.
static int32_t child_run_session() {
    app_tests_begin();
    String directory = make_directory("project");
    String paths[] = {make_file(directory, "one.txt", make_lines("one", 50)),
                      make_file(directory, "two.txt", make_lines("two", 50))};
    app_begin(800, 480, 2.0f, paths, 2);
    CHECK(run("key Down\nkey Command+=\nkey Command+B\nwait"));
    session_pass_delay();
    CHECK(test_path_exists(session_file()));
    CHECK(run("key Control+Tab\nkey Down\nwait"));
    app_end();
    app_begin_again(800, 480, 2.0f, nullptr, 0);
    CHECK(app.project_count == 1 && app.projects[app.active_project_index].tab_count == 2);
    app_end();
    test_files_end(&files);
    return test_finish("app_session_directories child");
}

// The application must not start: 0 when it did.
static int32_t child_start_without_user_directory(bool is_empty, bool is_again) {
    app_tests_begin();
    if (is_empty) {
        setenv("CX_USER_DIRECTORY", "", 1);
    } else {
        unsetenv("CX_USER_DIRECTORY");
    }
    if (is_again) {
        app_begin_again(800, 480, 2.0f, nullptr, 0);
    } else {
        app_begin(800, 480, 2.0f, nullptr, 0);
    }
    app_end();
    return 0;
}

static void test_home_is_not_touched() {
    String home = make_directory("home");
    String temporary_directory = make_directory("temporary");
    CHECK(run_child("run-session", home, temporary_directory) == 0);
    CHECK(test_directory_entry_count(home) == 0);
}

static void test_user_directory_is_required() {
    String home = make_directory("home of nobody");
    String temporary_directory = make_directory("temporary of nobody");
    // What a start that got through would find and remove: a session and an unfinished rewrite's
    // recovery files in the place of the user's own state directory.
    String state_directory = join(home, "Library/Application Support/cx");
    String recovery_directory = join(state_directory, "recovery");
    CHECK(mkdir(test_c_string(join(home, "Library")), 0755) == 0);
    CHECK(mkdir(test_c_string(join(home, "Library/Application Support")), 0755) == 0);
    CHECK(mkdir(test_c_string(state_directory), 0755) == 0 && mkdir(test_c_string(recovery_directory), 0755) == 0);
    String session = make_file(state_directory, "session", string_literal("version = 1\n"));
    String content = make_file(recovery_directory, "0123456789abcdef.content", string_literal("what was being saved\n"));
    String record = make_file(recovery_directory, "0123456789abcdef.path", join(home, "a file that is gone"));
    const char *modes[] = {"start-unset", "start-empty", "start-again-unset", "start-again-empty"};
    for (uint32_t index = 0; index < 4; index += 1) {
        CHECK(run_child(modes[index], home, temporary_directory) == 1);
        CHECK(test_file_equals(session, string_literal("version = 1\n")));
        CHECK(test_path_exists(content) && test_path_exists(record));
        CHECK(test_directory_entry_count(home) == 1 && test_directory_entry_count(state_directory) == 2);
        CHECK(test_directory_entry_count(recovery_directory) == 2);
    }
}

int main(int argument_count, char **arguments) {
    if (argument_count > 1) {
        String mode = string_from_c_string(arguments[1]);
        if (string_equals(mode, string_literal("run-session"))) return child_run_session();
        bool is_again = string_starts_with(mode, string_literal("start-again-"));
        return child_start_without_user_directory(string_ends_with(mode, string_literal("-empty")), is_again);
    }
    app_tests_begin();
    test_home_is_not_touched();
    test_user_directory_is_required();
    test_files_end(&files);
    return test_finish("app_session_directories");
}
