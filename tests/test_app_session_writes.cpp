#include <mach-o/dyld.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>

#include "test_app_session_fixture.h"

// Writing the session: the file is a whole session whenever the process dies, nothing is written
// while nothing changes, a state directory that cannot take the file is a message and no more,
// and the end of the application writes what is there while a document is being saved.

extern char **environ;

// The child of test_killed_while_writing: the application of the next start of the user whose
// directory is argv[2], on the files argv[4] and on, changing what the session keeps and writing
// it, over and over, until it is killed. argv[3] is the seed of its changes.
static int32_t child_change_until_killed(int32_t argument_count, char **arguments) {
    line_hash_set_secret(0x5EC2E7);
    files = {};
    files.arena = arena_create(64ull << 20);
    files.user_directory = string_from_c_string(arguments[2]);
    files.directory = files.user_directory;
    setenv("CX_USER_DIRECTORY", arguments[2], 1);
    uint64_t seed = strtoull(arguments[3], nullptr, 10);
    String paths[8];
    uint32_t path_count = 0;
    for (int32_t index = 4; index < argument_count && path_count < 8; index += 1) {
        paths[path_count] = string_from_c_string(arguments[index]);
        path_count += 1;
    }
    app_begin_again(900, 400, 1.0f, paths, path_count);
    const char *steps[] = {
        "key Down\nkey Down\nkey Right",
        "key Control+Tab",
        "key Command+1",
        "key Command+2",
        "key Command+=",
        "key Command+-",
        "key Command+B",
        "key Shift+Down\nkey PageDown",
        "key Command+W",
        "key Option+Command+Z",
    };
    for (;;) {
        uint64_t step = random_next(&seed) % 10;
        // A closed tab comes back with the next round, so that tabs do not run out.
        if (step == 8 && app.projects[app.active_project_index].tab_count < 2) {
            for (uint32_t index = 0; index < path_count; index += 1) app_open_path(&app, paths[index]);
        }
        run(steps[step]);
        session_pass_delay();
    }
    return 0;
}

static String executable_path() {
    char path[PATH_MAX];
    uint32_t capacity = sizeof(path);
    CHECK(_NSGetExecutablePath(path, &capacity) == 0);
    return string_copy(string_from_c_string(path), &files.arena);
}

// The process dies at any moment of a life that writes the session all the time: what the next
// start finds is a whole session of the files of that life, or no file when none was written yet.
static void test_killed_while_writing() {
    app_forget_last_run();
    String first_directory = make_directory("killed first");
    String second_directory = make_directory("killed second");
    String paths[4] = {
        make_file(first_directory, "a.txt", make_lines("a", 200)),
        make_file(first_directory, "b.txt", make_lines("b", 200)),
        make_file(second_directory, "c.txt", make_lines("c", 200)),
        make_file(second_directory, "d.txt", make_lines("d", 200)),
    };
    const char *soak = getenv("CX_SOAK");
    uint32_t round_count = soak != nullptr ? 300 : (memory_is_guarded() ? 6 : 16);
    String executable = executable_path();
    uint64_t seed = 0x5E551017;
    uint32_t written_count = 0;
    uint32_t changed_count = 0;
    FileIdentity last_identity = {};
    for (uint32_t round = 0; round < round_count; round += 1) {
        uint64_t used_size = files.arena.used_size;
        char seed_text[32];
        snprintf(seed_text, sizeof(seed_text), "%u", 1000 + round);
        char *arguments[] = {
            (char *)test_c_string(executable),
            (char *)"change-until-killed",
            (char *)test_c_string(files.user_directory),
            seed_text,
            (char *)test_c_string(paths[0]),
            (char *)test_c_string(paths[1]),
            (char *)test_c_string(paths[2]),
            (char *)test_c_string(paths[3]),
            nullptr,
        };
        // The child runs without Guard Malloc, as fast as the application is.
        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_addopen(&actions, 1, "/dev/null", O_WRONLY, 0);
        posix_spawn_file_actions_addopen(&actions, 2, "/dev/null", O_WRONLY, 0);
        char *environment[256];
        uint32_t variable_count = 0;
        for (char **variable = environ; *variable != nullptr && variable_count < 255; variable += 1) {
            if (strncmp(*variable, "DYLD_INSERT_LIBRARIES=", 22) == 0 || strncmp(*variable, "CX_GUARD_MEMORY=", 16) == 0)
                continue;
            environment[variable_count] = *variable;
            variable_count += 1;
        }
        environment[variable_count] = nullptr;
        pid_t child = 0;
        int32_t spawn_result = posix_spawn(&child, arguments[0], &actions, nullptr, arguments, environment);
        posix_spawn_file_actions_destroy(&actions);
        CHECK(spawn_result == 0);
        if (spawn_result != 0) break;
        // Once the child has written for the first time, a write of it runs most of the time.
        uint64_t wait_start = time_now_nanoseconds();
        while (test_seconds_since(wait_start) < TEST_PATIENCE_SECONDS) {
            FileIdentity written = test_identity(session_file());
            if (written.is_present && !test_identity_is_exactly(&written, &last_identity)) break;
            usleep(2000);
        }
        usleep((useconds_t)(random_next(&seed) % 200000));
        CHECK(kill(child, SIGKILL) == 0);
        int32_t status = 0;
        CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status));

        FileIdentity identity = test_identity(session_file());
        if (identity.is_present) {
            written_count += 1;
            changed_count += test_identity_is_exactly(&identity, &last_identity) ? 0 : 1;
            last_identity = identity;
            SessionContent content = {};
            CHECK(session_read(&content));
            CHECK(content.project_count >= 1 && content.project_count <= 2 && content.tab_count <= 4);
            uint32_t active_project_count = 0;
            for (uint32_t index = 0; index < content.project_count; index += 1) {
                const SessionProject *project = &content.projects[index];
                bool is_first = string_equals(project->path, first_directory);
                CHECK(is_first || string_equals(project->path, second_directory));
                active_project_count += project->is_active ? 1 : 0;
                uint32_t active_tab_count = 0;
                for (uint32_t tab_index = 0; tab_index < project->tab_count; tab_index += 1) {
                    const SessionTab *tab = &content.tabs[project->first_tab + tab_index];
                    CHECK(string_equals(tab->path, paths[is_first ? 0 : 2]) ||
                          string_equals(tab->path, paths[is_first ? 1 : 3]));
                    CHECK(tab->positions.selection_count <= 1 && tab->positions.top_line <= 200);
                    active_tab_count += tab->is_active ? 1 : 0;
                }
                CHECK(active_tab_count == (project->tab_count > 0 ? 1u : 0u));
            }
            CHECK(active_project_count == 1);
        }
        arena_rewind(&files.arena, used_size);
    }
    // Every kill landed in a life that wrote.
    CHECK(written_count == round_count && changed_count == round_count);
    // What a killed write leaves is its temporary file, which nothing reads; the next start works.
    uint32_t entry_count = test_directory_entry_count(test_user_path(&files, "state"));
    if (test_is_measuring()) {
        printf("%u lives killed while they wrote the session: %u left a whole session file that the round before "
               "had not, %u temporary files stayed in the state directory\n",
               round_count, changed_count, entry_count - 1);
    }
    app_begin_again(900, 400, 1.0f, nullptr, 0);
    CHECK(message_is("") && app.project_count >= 1);
    app_end();
    test_directory_empty(test_user_path(&files, "state"));
}

// Ten seconds of an editor that is looked at and not used: the pointer moves, the window loses
// and gets the focus and is resized, time passes. No write is asked for and none happens.
static void test_idle_editor_writes_nothing() {
    String directory = make_directory("idle");
    String paths[] = {make_file(directory, "idle.txt", make_lines("idle", 300))};
    app_begin(900, 500, 2.0f, paths, 1);
    CHECK(run("key Down\nwait"));
    session_pass_delay();
    FileIdentity identity = test_identity(session_file());
    CHECK(identity.is_present && !app.session.is_write_requested);
    uint32_t started_job_count = 0;
    uint64_t seed = 0x1D1E;
    uint64_t start_nanoseconds = app.headless_time_nanoseconds;
    for (uint32_t step = 0; step < 400; step += 1) {
        PlatformEvent event = {};
        uint64_t kind = random_next(&seed) % 8;
        if (kind < 5) {
            event.kind = PlatformEventKind::PointerMove;
            event.x = (float)(random_next(&seed) % 1800);
            event.y = (float)(random_next(&seed) % 1000);
        } else if (kind == 5) {
            event.kind = PlatformEventKind::PointerLeave;
        } else if (kind == 6) {
            event.kind = PlatformEventKind::WindowFocus;
            event.is_focused = step % 2 == 0;
        } else {
            event.kind = PlatformEventKind::WindowResize;
            event.width = 1800 - 100 * (step % 3);
            event.height = 1000;
            event.scale_factor = 2.0f;
        }
        if (step % 40 == 0) app.headless_time_nanoseconds += SESSION_WRITE_DELAY_NANOSECONDS;
        app_run_frame(&app, &event, 1);
        started_job_count += app.session.write_job_index != INVALID_INDEX ? 1 : 0;
        CHECK(!app.session.is_write_requested);
    }
    CHECK(started_job_count == 0 && app.headless_time_nanoseconds - start_nanoseconds >= 10ull * 1000000000);
    app_run_until_idle(&app);
    FileIdentity later_identity = test_identity(session_file());
    CHECK(test_identity_is_exactly(&identity, &later_identity));
    // Nor at the end.
    app_end();
    later_identity = test_identity(session_file());
    CHECK(test_identity_is_exactly(&identity, &later_identity));
}

// The session file names the user's files: it is for the user alone, whatever the umask is and
// whatever bits an older file had.
static void test_session_file_is_for_the_user_alone() {
    String directory = make_directory("alone");
    String paths[] = {make_file(directory, "alone.txt", make_lines("alone", 30))};
    mode_t old_mask = umask(0);
    app_begin(900, 500, 2.0f, paths, 1);
    CHECK(run("key Down\nwait"));
    session_pass_delay();
    struct stat status;
    CHECK(stat(test_c_string(session_file()), &status) == 0 && (status.st_mode & 07777) == 0600);
    CHECK(chmod(test_c_string(session_file()), 0664) == 0);
    CHECK(run("key Down\nwait"));
    session_pass_delay();
    CHECK(stat(test_c_string(session_file()), &status) == 0 && (status.st_mode & 07777) == 0600);
    // The write at the end as well.
    CHECK(chmod(test_c_string(session_file()), 0664) == 0);
    CHECK(run("key Down\nwait"));
    app_end();
    CHECK(stat(test_c_string(session_file()), &status) == 0 && (status.st_mode & 07777) == 0600);
    umask(old_mask);
}

// The state directory is a file, and then a link to nowhere: the session is not written, which
// is said once; the editor works, and the file that is in the way is left as it is. The link names
// a path below a file of this test, where nobody can make a directory, whoever runs the test.
static void test_state_directory_in_the_way() {
    app_forget_last_run();
    String directory = make_directory("in the way");
    String paths[] = {make_file(directory, "file.txt", make_lines("file", 30))};
    String state_directory = test_user_path(&files, "state");
    String aside_directory = test_user_path(&files, "state aside");
    CHECK(rename(test_c_string(state_directory), test_c_string(aside_directory)) == 0 || errno == ENOENT);
    String blocking_file = test_path(&files, "a file in the way");
    CHECK(test_file_write(blocking_file, string_literal("not a directory either\n")));
    String nowhere = path_join(blocking_file, string_literal("nowhere/at/all"), &files.arena);
    for (uint32_t round = 0; round < 2; round += 1) {
        if (round == 0) CHECK(test_file_write(state_directory, string_literal("not a directory\n")));
        if (round == 1) CHECK(symlink(test_c_string(nowhere), test_c_string(state_directory)) == 0);
        app_begin_again(900, 400, 2.0f, paths, 1);
        CHECK(app.project_count == 1 && run("key Down\nkey Down\nwait"));
        session_pass_delay();
        CHECK(message_starts_with("the session was not written: "));
        CHECK(app.status_line.message_kind == MessageKind::Error);
        CHECK(run("key Down\ntext typed \nwait") && message_is(""));
        session_pass_delay();
        // The session says nothing twice. The typed text has no recovery file either, which is
        // another warning, said once as well (app/document_recovery.h).
        CHECK(message_starts_with("file.txt has no recovery file ("));
        CHECK(string_starts_with(document_bytes(&app.documents[active_document()].document, &files.arena),
                                 string_literal("file line 0\nfile line 1\nfile line 2\ntyped file")));
        CHECK(run("text more \nwait") && message_is(""));
        session_pass_delay();
        CHECK(message_is(""));
        CHECK(run("key Command+Z\nwait"));
        CHECK(run("key Command+Z\nwait"));
        app_end();
        if (round == 0) CHECK(test_file_equals(state_directory, string_literal("not a directory\n")));
        char target[PATH_MAX];
        if (round == 1) {
            CHECK(readlink(test_c_string(state_directory), target, sizeof(target)) == (ssize_t)nowhere.size);
            CHECK(test_file_equals(blocking_file, string_literal("not a directory either\n")));
        }
        CHECK(unlink(test_c_string(state_directory)) == 0);
    }
    CHECK(unlink(test_c_string(blocking_file)) == 0);
    rename(test_c_string(aside_directory), test_c_string(state_directory));
}

// The volume of the state directory is full: the session that is there stays whole and alone,
// the write that fails is said, the end of the application has nobody to tell, and with room the
// next change is written. Needs a small volume, so it runs only with CX_TEST_DISK_IMAGES.
static void test_state_directory_on_a_full_volume() {
    if (!test_disk_images_are_requested()) return;
    app_forget_last_run();
    TestVolume volume;
    bool is_attached = test_volume_attach(&files, "HFS+", 100, &volume);
    CHECK(is_attached);
    if (!is_attached) return;
    String state_directory = test_user_path(&files, "state");
    String aside_directory = test_user_path(&files, "state aside");
    CHECK(rename(test_c_string(state_directory), test_c_string(aside_directory)) == 0 || errno == ENOENT);
    String volume_state_directory = path_join(volume.path, string_literal("state"), &files.arena);
    CHECK(mkdir(test_c_string(volume_state_directory), 0700) == 0);
    CHECK(symlink(test_c_string(volume_state_directory), test_c_string(state_directory)) == 0);
    String directory = make_directory("full");
    String paths[] = {make_file(directory, "file.txt", make_lines("file", 50))};

    app_begin_again(900, 400, 2.0f, paths, 1);
    CHECK(run("key Down\nwait"));
    session_pass_delay();
    Model model;
    model_take(&model);
    CHECK(message_is("") && session_file_is(&model));
    FileIdentity identity = test_identity(session_file());

    String filler_path = path_join(volume.path, string_literal("filler"), &files.arena);
    int32_t descriptor = open(test_c_string(filler_path), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK(descriptor >= 0);
    static uint8_t zeros[1 << 16];
    for (uint64_t size = sizeof(zeros); size > 0; size /= 2) {
        while (write(descriptor, zeros, size) == (int64_t)size) {}
    }
    CHECK(fcntl(descriptor, F_FULLFSYNC) == 0 && close(descriptor) == 0);
    CHECK(test_volume_free_size(volume.path) == 0);

    CHECK(run("key Down\nkey Down\nwait"));
    session_pass_delay();
    CHECK(message_is("the session was not written: no space left on the volume"));
    CHECK(app.status_line.message_kind == MessageKind::Error);
    CHECK(run("key Down\nwait") && message_is(""));
    session_pass_delay();
    CHECK(message_is(""));
    app_end();
    FileIdentity later_identity = test_identity(session_file());
    CHECK(test_identity_is_exactly(&identity, &later_identity) && session_file_is(&model));
    CHECK(test_directory_entry_count(volume_state_directory) == 1);

    // The next start has the session of before, and room to write.
    CHECK(unlink(test_c_string(filler_path)) == 0);
    app_begin_again(900, 400, 2.0f, nullptr, 0);
    app_run_until_idle(&app);
    Model restored;
    model_take(&restored);
    CHECK(message_is("") && models_equal(&model, &restored));
    CHECK(run("key Down\nwait"));
    session_pass_delay();
    model_take(&restored);
    CHECK(session_file_is(&restored) && !models_equal(&model, &restored));
    app_end();

    CHECK(unlink(test_c_string(state_directory)) == 0);
    rename(test_c_string(aside_directory), test_c_string(state_directory));
    CHECK(test_volume_detach(&files, &volume));
}

// The application ends while a document is being saved and while a question is open: the session
// of the end has the tabs as they are, and the save comes to its end.
static void test_end_while_saving_and_asking() {
    String directory = make_directory("saving");
    String paths[] = {make_file(directory, "saved.txt", make_lines("saved", 2000)),
                      make_file(directory, "asked.txt", make_lines("asked", 20))};
    for (uint32_t round = 0; round < 8; round += 1) {
        app_begin(900, 400, 2.0f, paths, 2);
        CHECK(run("key Control+Tab\nwait") && active_file_is("saved.txt"));
        CHECK(run("text more \nkey Command+S"));
        CHECK(app.documents[active_document()].save_job_index != INVALID_INDEX);
        if (round % 4 == 1) usleep(300);
        if (round % 4 == 2) usleep(3000);
        if (round % 4 == 3) usleep(30000);
        // In half of the rounds a question about the other tab is open as well.
        if (round >= 4) CHECK(run("key Control+Tab\ntext unsaved \nkey Command+W") && app.question.is_open);
        Model model;
        model_take(&model);
        app_end();
        CHECK(session_file_is(&model) && model.tab_count == 2);
        CHECK(test_file_equals(paths[0], test_file_bytes(&files, paths[0])));
        String saved = test_file_bytes(&files, paths[0]);
        CHECK(string_starts_with(saved, string_literal("more saved line 0\nsaved line 1\n")));
        CHECK(test_file_equals(paths[1], make_lines("asked", 20)));
        CHECK(test_file_write(paths[0], make_lines("saved", 2000)));
        CHECK(test_directory_entry_count(directory) == 2);
    }
}

int main(int argument_count, char **arguments) {
    if (argument_count >= 5 && strcmp(arguments[1], "change-until-killed") == 0) {
        return child_change_until_killed(argument_count, arguments);
    }
    app_tests_begin();
    test_killed_while_writing();
    test_idle_editor_writes_nothing();
    test_session_file_is_for_the_user_alone();
    test_state_directory_in_the_way();
    test_state_directory_on_a_full_volume();
    test_end_while_saving_and_asking();
    test_files_end(&files);
    return test_finish("app_session_writes");
}
