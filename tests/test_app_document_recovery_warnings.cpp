#include <sys/resource.h>

#include "test_app_document_recovery.h"

// What the user is told when a document gets no recovery file: when, how often, and about which
// document; and what the editor does when the state directory is not what it was.

static String project;

static bool message_names(const char *name) {
    String message = status_line_message(&app);
    bool is_warning = app.status_line.message_kind == MessageKind::Warning;
    return is_warning && string_starts_with(message, string_from_c_string(name)) &&
           string_find(message, string_literal(" has no recovery file ("), 0) != UINT64_MAX &&
           string_ends_with(message, string_literal("): a crash loses its unsaved text"));
}

static bool message_is_about_a_missing_recovery_file() {
    return string_find(status_line_message(&app), string_literal("has no recovery file"), 0) != UINT64_MAX;
}

// The pause after the last key passes as it does in the main loop: the frame of the timer, then
// whatever frames the jobs ask for, and none after them.
static void pause_passes() {
    app.headless_time_nanoseconds += DOCUMENT_RECOVERY_IDLE_NANOSECONDS;
    app_run_frame(&app, nullptr, 0);
    app_run_until_idle(&app);
}

// Puts a file where the recovery directory would be, so that no recovery file can be written.
static void recovery_directory_block() {
    mkdir(test_c_string(test_user_path(&files, "state")), 0700);
    test_directory_remove(recovery_directory());
    CHECK(test_file_write(recovery_directory(), string_literal("in the way")));
}

static void recovery_directory_unblock() {
    CHECK(unlink(test_c_string(recovery_directory())) == 0);
}

// A warning that came with the first key of a word would be gone with the second: the status
// line drops a warning with the next thing the user does. So the user is told when the keys stop.
static void test_warning_comes_when_the_keys_stop() {
    String path = join(project, "word.txt");
    CHECK(test_file_write(path, string_literal("saved\n")));
    app_begin(900, 600, 1.0f, &path, 1);
    app.session.document_recovery.total_size_limit = 3;
    uint32_t warning_frame_count = 0;
    for (uint32_t key_index = 0; key_index < 12; key_index += 1) {
        CHECK(run("text w"));
        app.headless_time_nanoseconds += DOCUMENT_RECOVERY_IDLE_NANOSECONDS / 4;
        recovery_settle();
        warning_frame_count += message_is_about_a_missing_recovery_file() ? 1 : 0;
    }
    CHECK(warning_frame_count == 0);
    pause_passes();
    CHECK(message_is("word.txt has no recovery file (all recovery files together would be too large): a crash loses its "
                     "unsaved text"));
    CHECK(app.status_line.message_kind == MessageKind::Warning);
    // Once: neither the next word nor the pause after it says it again.
    CHECK(run("text w"));
    CHECK(!message_is_about_a_missing_recovery_file());
    recovery_pass(DOCUMENT_RECOVERY_LATEST_NANOSECONDS);
    CHECK(!message_is_about_a_missing_recovery_file() && recovery_file_count() == 0);
    // An idle editor with a document it cannot protect asks for no frame.
    CHECK(!app.is_draw_needed);
    app_end();
}

// A write that fails is said for the document it was for, and each other unsaved document is told
// as well, at its own pause, also while the next write still waits for its time.
static void test_each_document_is_told_that_it_has_no_recovery_file() {
    String first_path = join(project, "first.txt");
    String second_path = join(project, "second.txt");
    String third_path = join(project, "third.txt");
    CHECK(test_file_write(first_path, string_literal("first\n")) &&
          test_file_write(second_path, string_literal("second\n")));
    CHECK(test_file_write(third_path, string_literal("third\n")));
    String paths[3] = {first_path, second_path, third_path};
    app_forget_last_run();
    recovery_directory_block();
    app_begin_again(900, 600, 1.0f, paths, 3);
    CHECK(active_file_is("third.txt"));

    CHECK(run("text 3\nwait"));
    CHECK(!message_is_about_a_missing_recovery_file());
    pause_passes();
    CHECK(message_names("third.txt"));

    // The second document, within the time the next write waits.
    CHECK(run("key Control+Tab\nwait"));
    CHECK(active_file_is("first.txt"));
    CHECK(run("text 1\nwait"));
    CHECK(!message_is_about_a_missing_recovery_file());
    pause_passes();
    CHECK(app.session.document_recovery.retry_nanoseconds > app.headless_time_nanoseconds);
    CHECK(message_names("first.txt"));

    // The third, after that time: its own write fails.
    CHECK(run("key Control+Tab\nwait"));
    CHECK(active_file_is("second.txt"));
    recovery_pass(DOCUMENT_RECOVERY_RETRY_NANOSECONDS);
    CHECK(!message_is_about_a_missing_recovery_file());
    CHECK(run("text 2\nwait"));
    pause_passes();
    CHECK(message_names("second.txt"));

    // Each was told once: the writes that keep failing say nothing more.
    CHECK(run("key Escape\nwait"));
    for (uint32_t pass = 0; pass < 4; pass += 1) {
        recovery_pass(DOCUMENT_RECOVERY_RETRY_NANOSECONDS);
        CHECK(!message_is_about_a_missing_recovery_file());
    }
    CHECK(recovery_file_count() == 0);

    // The reason goes away: every document gets its recovery file without a word, and a failure
    // after that is news again.
    recovery_directory_unblock();
    for (uint32_t pass = 0; pass < 4; pass += 1) recovery_pass(DOCUMENT_RECOVERY_RETRY_NANOSECONDS);
    CHECK(recovery_file_count() == 3 && !message_is_about_a_missing_recovery_file());
    app_kill();
    test_directory_remove(recovery_directory());
}

// The state directory goes away under the editor, comes back without the right to write, and
// is given back: the user is told once, no edit and no save is refused, and the text is in a
// recovery file again as soon as one can be written.
static void test_state_directory_that_goes_and_comes_back() {
    String path = join(project, "state.txt");
    CHECK(test_file_write(path, string_literal("saved\n")));
    app_begin(900, 600, 1.0f, &path, 1);
    CHECK(run("text a\nwait"));
    recovery_pass(DOCUMENT_RECOVERY_IDLE_NANOSECONDS);
    CHECK(recovery_file_holds(string_literal("asaved\n")));

    String state = test_user_path(&files, "state");
    test_directory_remove(state);
    CHECK(!test_path_exists(state));
    CHECK(run("text b\nwait"));
    recovery_pass(DOCUMENT_RECOVERY_IDLE_NANOSECONDS);
    CHECK(!message_is_about_a_missing_recovery_file());
    CHECK(recovery_file_holds(string_literal("absaved\n")));
    struct stat status;
    CHECK(stat(test_c_string(recovery_directory()), &status) == 0 && (status.st_mode & 0777) == 0700);

    CHECK(chmod(test_c_string(recovery_directory()), 0500) == 0);
    CHECK(run("text c\nwait"));
    recovery_pass(DOCUMENT_RECOVERY_IDLE_NANOSECONDS);
    CHECK(message_names("state.txt"));
    // The earlier recovery file is what it was.
    CHECK(recovery_file_holds(string_literal("absaved\n")));
    CHECK(run("text d\nwait"));
    CHECK(string_equals(active_text(), string_literal("abcdsaved\n")));
    recovery_pass(DOCUMENT_RECOVERY_RETRY_NANOSECONDS);
    CHECK(!message_is_about_a_missing_recovery_file());

    CHECK(chmod(test_c_string(recovery_directory()), 0700) == 0);
    recovery_pass(DOCUMENT_RECOVERY_RETRY_NANOSECONDS);
    CHECK(recovery_file_holds(string_literal("abcdsaved\n")) && !message_is_about_a_missing_recovery_file());
    CHECK(run("key Command+S\nwait"));
    CHECK(message_is("saved state.txt") && test_file_equals(path, string_literal("abcdsaved\n")));
    recovery_settle();
    CHECK(recovery_file_count() == 0);
    app_end();
    CHECK(!test_path_exists(recovery_directory()));
}

// No descriptor is left for the write: a warning that names the reason, nothing else changes, and
// the text is in a recovery file again once descriptors are free.
static void test_no_descriptor_for_the_recovery_file() {
    String path = join(project, "descriptors.txt");
    CHECK(test_file_write(path, string_literal("saved\n")));
    app_begin(900, 600, 1.0f, &path, 1);
    CHECK(run("text a\nwait"));
    recovery_pass(DOCUMENT_RECOVERY_IDLE_NANOSECONDS);
    CHECK(recovery_file_holds(string_literal("asaved\n")));

    constexpr uint32_t HELD_LIMIT = 4096;
    struct rlimit before;
    CHECK(getrlimit(RLIMIT_NOFILE, &before) == 0);
    struct rlimit lowered = before;
    lowered.rlim_cur = 256;
    CHECK(setrlimit(RLIMIT_NOFILE, &lowered) == 0);
    int32_t *held = arena_allocate_array<int32_t>(&files.arena, HELD_LIMIT);
    uint32_t held_count = 0;
    while (held_count < HELD_LIMIT) {
        int32_t descriptor = open("/dev/null", O_RDONLY);
        if (descriptor < 0) break;
        held[held_count] = descriptor;
        held_count += 1;
    }
    CHECK(held_count > 0 && held_count < HELD_LIMIT);

    CHECK(run("text b\nwait"));
    recovery_pass(DOCUMENT_RECOVERY_IDLE_NANOSECONDS);
    // The session is not written either, and says so with an error, which a warning does not
    // replace: the warning is not dropped, it comes when the error has gone.
    CHECK(message_is("the session was not written: too many files are open; close a project first"));
    CHECK(app.status_line.message_kind == MessageKind::Error);
    CHECK(run("key Right\nwait"));
    CHECK(message_is("descriptors.txt has no recovery file (too many files are open; close a project first): a crash "
                     "loses its unsaved text"));
    CHECK(app.status_line.message_kind == MessageKind::Warning && !app.question.is_open);
    CHECK(string_equals(active_text(), string_literal("absaved\n")));
    CHECK(run("key Left\nwait"));
    CHECK(!message_is_about_a_missing_recovery_file());

    for (uint32_t index = 0; index < held_count; index += 1) close(held[index]);
    CHECK(setrlimit(RLIMIT_NOFILE, &before) == 0);
    CHECK(recovery_file_holds(string_literal("asaved\n")));
    recovery_pass(DOCUMENT_RECOVERY_RETRY_NANOSECONDS);
    CHECK(recovery_file_holds(string_literal("absaved\n")));
    app_kill();

    // What the kill left is offered, whole.
    app_begin_again(900, 600, 1.0f, &path, 1);
    CHECK(app.question.is_open && question_mentions("descriptors.txt"));
    CHECK(run("answer Restore\nwait"));
    CHECK(string_equals(active_text(), string_literal("absaved\n")));
    CHECK(run("key Command+S\nwait"));
    recovery_settle();
    CHECK(recovery_file_count() == 0);
    app_end();
}

int main() {
    app_tests_begin();
    project = files.directory;
    test_warning_comes_when_the_keys_stop();
    test_each_document_is_told_that_it_has_no_recovery_file();
    test_state_directory_that_goes_and_comes_back();
    test_no_descriptor_for_the_recovery_file();
    test_files_end(&files);
    return test_finish("app_document_recovery_warnings");
}
