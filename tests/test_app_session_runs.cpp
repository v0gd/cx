#include "test_app_session_fixture.h"

// The session through runs of the application: written when something changed and at the end,
// restored by the next start.

static void test_write_when_changed() {
    String directory = make_directory("write");
    String first = make_file(directory, "first.txt", make_lines("first", 40));
    String second = make_file(directory, "second.txt", make_lines("second", 40));
    String paths[] = {first, second};
    app_begin(800, 480, 2.0f, paths, 2);
    CHECK(!test_path_exists(session_file()));
    CHECK(app_wait_timeout_seconds(&app) < 0.0);

    // Not before the delay has passed, and then by a job.
    app.headless_time_nanoseconds += SESSION_WRITE_DELAY_NANOSECONDS / 2;
    app_run_frame(&app, nullptr, 0);
    app_run_until_idle(&app);
    CHECK(!test_path_exists(session_file()));
    session_pass_delay();
    Model model;
    model_take(&model);
    CHECK(model.project_count == 1 && model.tab_count == 2 && model.tabs[1].is_active);
    CHECK(session_file_is(&model));
    SessionContent content = {};
    CHECK(session_read(&content) && positions_equal(&content.tabs[1].positions, &model.tabs[1].positions));
    CHECK(content.tabs[1].use_sequence > content.tabs[0].use_sequence);

    // An idle editor writes nothing, however much time passes.
    FileIdentity identity = test_identity(session_file());
    for (uint32_t round = 0; round < 3; round += 1) session_pass_delay();
    CHECK(!app.session.is_write_requested);
    FileIdentity later_identity = test_identity(session_file());
    CHECK(test_identity_is_exactly(&identity, &later_identity));

    // A key that changes nothing the session keeps asks for a write that finds nothing to write.
    CHECK(run("key Up\nwait"));
    CHECK(app.session.is_write_requested);
    session_pass_delay();
    later_identity = test_identity(session_file());
    CHECK(test_identity_is_exactly(&identity, &later_identity) && !app.session.is_write_requested);

    // The caret moved: written a delay after the last key, not after the first.
    CHECK(run("key Down\nkey Down\nkey Right\nwait"));
    app.headless_time_nanoseconds += SESSION_WRITE_DELAY_NANOSECONDS - 3 * APP_HEADLESS_FRAME_NANOSECONDS;
    CHECK(run("key Shift+Down\nwait"));
    later_identity = test_identity(session_file());
    CHECK(test_identity_is_exactly(&identity, &later_identity));
    session_pass_delay();
    later_identity = test_identity(session_file());
    CHECK(!test_identity_is_exactly(&identity, &later_identity));
    model_take(&model);
    CHECK(session_file_is(&model) && session_read(&content));
    CHECK(positions_equal(&content.tabs[1].positions, &model.tabs[1].positions));
    CHECK(content.tabs[1].positions.selections[0].anchor_line == 2 &&
          content.tabs[1].positions.selections[0].caret_line == 3);

    // What changes until the end is written at the end, without a delay.
    CHECK(run("key Control+Shift+Tab\nkey PageDown\nkey Command+B\nkey Command+=\nwait"));
    model_take(&model);
    CHECK(model.tabs[0].is_active && !model.is_side_panel_visible && model.chosen_font_size > 0.0f);
    app_end();
    CHECK(session_file_is(&model) && session_read(&content));
    CHECK(positions_equal(&content.tabs[0].positions, &model.tabs[0].positions));
    CHECK(content.tabs[0].positions.top_line > 0 && content.tabs[0].use_sequence > content.tabs[1].use_sequence);
}

static uint64_t random_state = 0x5E55;

static uint64_t random_below(uint64_t limit) {
    return random_next(&random_state) % limit;
}

static void append_step(StringBuilder *script, const char *step, uint64_t repeat_count) {
    for (uint64_t index = 0; index < repeat_count; index += 1) {
        string_builder_append(script, string_from_c_string(step));
        string_builder_append_byte(script, '\n');
    }
}

// Keys and scrolling as a user moves through projects, tabs and text; nothing that edits.
static void run_random_steps(uint32_t step_count) {
    uint64_t used_size = files.arena.used_size;
    StringBuilder script = string_builder_create(1 << 20, &files.arena);
    append_step(&script, "move 600 300", 1);
    for (uint32_t step = 0; step < step_count; step += 1) {
        switch (random_below(18)) {
        case 0: append_step(&script, "key Down", 1 + random_below(40)); break;
        case 1: append_step(&script, "key Right", 1 + random_below(12)); break;
        case 2: append_step(&script, "key Shift+Down", 1 + random_below(3)); break;
        case 3: append_step(&script, "key Option+Command+Down", 1 + random_below(5)); break;
        case 4: append_step(&script, "key Escape", 1); break;
        case 5: append_step(&script, "key Command+L", 1); break;
        case 6: append_step(&script, "key Command+D", 1); break;
        case 7: append_step(&script, "key PageDown", 1 + random_below(3)); break;
        case 8: append_step(&script, random_below(2) == 0 ? "key Command+Down" : "key Command+Up", 1); break;
        case 9: append_step(&script, "scroll 0 -37", 1 + random_below(20)); break;
        case 10: append_step(&script, "scroll -55 0", 1 + random_below(4)); break;
        case 11: append_step(&script, "key Control+Tab", 1 + random_below(3)); break;
        case 12: append_step(&script, "key Command+1", 1); break;
        case 13: append_step(&script, "key Command+2", 1); break;
        case 14: append_step(&script, "key Command+3", 1); break;
        case 15: append_step(&script, "key Command+B", 1); break;
        case 16: append_step(&script, random_below(2) == 0 ? "key Command+=" : "key Command+-", 1); break;
        default: append_step(&script, random_below(4) == 0 ? "key Option+Command+Z" : "key Shift+Left", 1); break;
        }
        if (random_below(4) == 0) append_step(&script, "wait", 1);
    }
    append_step(&script, "wait", 1);
    CHECK(!script.is_truncated);
    string_builder_append_byte(&script, 0);
    CHECK(run((const char *)script.data));
    arena_rewind(&files.arena, used_size);
}

// Projects with files of several shapes: empty, one line without a newline, long lines, many lines.
static uint32_t make_random_projects(uint32_t round, String *paths) {
    uint32_t path_count = 0;
    uint32_t project_count = 1 + (uint32_t)random_below(3);
    for (uint32_t project = 0; project < project_count; project += 1) {
        char name[64];
        snprintf(name, sizeof(name), "round%u_project%u", round, project);
        String directory = make_directory(name);
        uint32_t file_count = (uint32_t)random_below(5);
        if (file_count == 0) {
            paths[path_count] = directory;
            path_count += 1;
        }
        for (uint32_t file = 0; file < file_count; file += 1) {
            snprintf(name, sizeof(name), "file %u.txt", file);
            String content = {};
            uint64_t shape = random_below(5);
            if (shape == 1) content = string_literal("one line without a newline");
            if (shape == 2) content = make_lines("a rather long line of text that reaches far to the right, on and on", 30);
            if (shape >= 3) content = make_lines(name, 20 + (uint32_t)random_below(400));
            paths[path_count] = make_file(directory, name, content);
            path_count += 1;
        }
    }
    return path_count;
}

// A random state of the application, written at the end and restored by the next start, is the
// same state; and restoring it writes nothing.
static void test_restore_round_trips() {
    for (uint32_t round = 0; round < 10; round += 1) {
        uint64_t used_size = files.arena.used_size;
        uint64_t failure_count = test_failure_count;
        String paths[16];
        uint32_t path_count = make_random_projects(round, paths);
        app_begin(1000, 600, round % 2 == 0 ? 2.0f : 1.0f, paths, path_count);
        run_random_steps(20 + (uint32_t)random_below(60));
        Model model;
        model_take(&model);
        app_end();
        CHECK(session_file_is(&model));
        String text = test_file_bytes(&files, session_file());
        FileIdentity identity = test_identity(session_file());

        app_begin_again(1000, 600, round % 2 == 0 ? 2.0f : 1.0f, nullptr, 0);
        Model restored;
        model_take(&restored);
        CHECK(models_equal(&model, &restored));
        if (!models_equal(&model, &restored)) models_print_difference(&model, &restored);
        CHECK(!app.session.is_restore_running && app.session.restore_pending_position_count == 0);
        CHECK(status_line_message(&app).size == 0);
        session_pass_delay();
        app_end();
        FileIdentity later_identity = test_identity(session_file());
        CHECK(test_identity_is_exactly(&identity, &later_identity));
        CHECK(string_equals(text, test_file_bytes(&files, session_file())));
        if (test_failure_count != failure_count) fprintf(stderr, "round %u failed\n", round);
        arena_rewind(&files.arena, used_size);
    }
}

static String copy_frame_pixels() {
    String pixels = frame_pixels(&files.arena);
    return string_copy(pixels, &files.arena);
}

// The window of the next start is the window before the quit, pixel by pixel, in both themes.
static void test_restored_frames() {
    String first_directory = make_directory("frames_first");
    String second_directory = make_directory("frames_second");
    String paths[] = {
        make_file(first_directory, "alpha.cpp", make_lines("int alpha = 1; // alpha", 300)),
        make_file(first_directory, "beta.txt", make_lines("beta", 120)),
        make_file(second_directory, "gamma.py", make_lines("gamma = 'a string'  # gamma", 80)),
        make_file(second_directory, "delta.txt", string_literal("delta\n")),
    };
    for (uint32_t round = 0; round < 2; round += 1) {
        uint64_t used_size = files.arena.used_size;
        CHECK(test_file_write(test_user_path(&files, "settings/settings"),
                              round == 0 ? string_literal("theme = dark\n") : string_literal("theme = light\n")));
        float scale_factor = round == 0 ? 2.0f : 1.0f;
        app_begin(1200 / (round + 1), 700 / (round + 1), scale_factor, paths, 4);
        CHECK(run(
            "key Command+1\nkey Control+Tab\nmove 600 300\nscroll 0 -533\nkey PageDown\nkey Shift+Down\nkey Shift+Right\n"
            "key Command+2\nkey Control+Tab\nkey Down\nkey Down\nkey Option+Command+Down\nkey Option+Command+Down\n"
            "key Command+=\nkey Command+=\nwait"));
        if (round == 1) CHECK(run("key Command+B\nkey Option+Command+Z\nwait"));
        status_line_set_message(&app, MessageKind::Information, {});
        save_frame(round == 0 ? "session_before_quit_dark" : "session_before_quit_light");
        String pixels_before = copy_frame_pixels();
        Model model;
        model_take(&model);
        app_end();

        app_begin_again(1200 / (round + 1), 700 / (round + 1), scale_factor, nullptr, 0);
        Model restored;
        model_take(&restored);
        CHECK(models_equal(&model, &restored));
        save_frame(round == 0 ? "session_after_start_dark" : "session_after_start_light");
        String pixels_after = copy_frame_pixels();
        CHECK(pixels_before.size > 0 && string_equals(pixels_before, pixels_after));
        app_end();
        arena_rewind(&files.arena, used_size);
    }
    unlink(test_c_string(test_user_path(&files, "settings/settings")));
}

static bool selection_is(const SessionSelection *selection, uint64_t anchor_line, uint64_t anchor_line_offset,
                         uint64_t caret_line, uint64_t caret_line_offset) {
    return selection->anchor_line == anchor_line && selection->anchor_line_offset == anchor_line_offset &&
           selection->caret_line == caret_line && selection->caret_line_offset == caret_line_offset;
}

// Files that shrank, changed, disappeared or became directories since the session was written:
// what still exists is restored, with positions as far as the files reach, and a message counts the rest.
static void test_restore_changed_files() {
    String first_directory = make_directory("changed_first");
    String second_directory = make_directory("changed_second");
    String third_directory = make_directory("changed_third");
    String shrinking = make_file(first_directory, "shrinking.txt", make_lines("shrinking", 100));
    String shorter = make_file(first_directory, "shorter.txt", make_lines("shorter lines", 100));
    String removed = make_file(first_directory, "removed.txt", make_lines("removed", 10));
    String replaced = make_file(first_directory, "replaced.txt", make_lines("replaced", 10));
    String kept = make_file(second_directory, "kept.txt", make_lines("kept", 50));
    String lost = make_file(third_directory, "lost.txt", make_lines("lost", 50));
    String paths[] = {shrinking, shorter, removed, replaced, kept, lost};
    app_begin(1400, 600, 2.0f, paths, 6);
    // shrinking.txt: caret in line 80; shorter.txt: a selection from line 50 to the end of line 52.
    CHECK(run("key Command+1\nkey Control+Tab\nwait"));
    CHECK(active_file_is("shrinking.txt"));
    for (uint32_t index = 0; index < 80; index += 1) CHECK(run("key Down"));
    CHECK(run("key Right\nkey Right\nkey Right\nkey Control+Tab\nwait"));
    CHECK(active_file_is("shorter.txt"));
    for (uint32_t index = 0; index < 50; index += 1) CHECK(run("key Down"));
    CHECK(run("key Shift+Down\nkey Shift+Down\nkey Control+Shift+E\nkey Command+2\nkey Down\nkey Command+3\nwait"));
    Model model;
    model_take(&model);
    CHECK(model.project_count == 3 && model.tab_count == 6);
    CHECK(selection_is(&model.tabs[0].positions.selections[0], 80, 3, 80, 3));
    CHECK(selection_is(&model.tabs[1].positions.selections[0], 50, 0, 52, 21));
    app_end();

    CHECK(test_file_write(shrinking, make_lines("s", 10)));
    CHECK(test_file_write(shorter, make_lines("x", 100)));
    CHECK(unlink(test_c_string(removed)) == 0);
    CHECK(unlink(test_c_string(replaced)) == 0 && mkdir(test_c_string(replaced), 0755) == 0);
    CHECK(unlink(test_c_string(lost)) == 0 && rmdir(test_c_string(third_directory)) == 0);

    app_begin_again(1400, 600, 2.0f, nullptr, 0);
    const String gone_paths[] = {removed, replaced};
    CHECK(message_is_naming("restored without: 1 project gone, 2 files gone (<name> and 1 more)", gone_paths, 2));
    Model restored;
    model_take(&restored);
    CHECK(restored.project_count == 2 && restored.tab_count == 3);
    CHECK(string_equals(restored.tabs[0].path, shrinking) && string_equals(restored.tabs[1].path, shorter));
    CHECK(string_equals(restored.tabs[2].path, kept) && restored.tabs[1].is_active && restored.tabs[2].is_active);
    // The project that was active is gone: the one that was restored last is.
    CHECK(restored.projects[1].is_active);
    // Ten lines and the empty one behind the last newline; "x line 50" has 9 bytes.
    CHECK(selection_is(&restored.tabs[0].positions.selections[0], 10, 0, 10, 0));
    CHECK(selection_is(&restored.tabs[1].positions.selections[0], 50, 0, 52, 9));
    CHECK(positions_equal(&restored.tabs[2].positions, &model.tabs[4].positions));
    save_frame("session_restored_partly");
    // The session is another one now, so it is written again.
    session_pass_delay();
    CHECK(session_file_is(&restored));
    app_end();

    // A file that cannot be loaded closes its tab, which the message of the restore counts; the
    // others stay.
    CHECK(chmod(test_c_string(shorter), 0) == 0);
    app_begin_again(1000, 600, 2.0f, nullptr, 0);
    CHECK(message_is("restored without: 1 file that cannot be loaded (shorter.txt)") ||
          message_is_naming("restored without: 1 file that cannot be loaded (<name>)", &shorter, 1));
    model_take(&restored);
    CHECK(restored.project_count == 2 && restored.tab_count == 2 && string_equals(restored.tabs[0].path, shrinking));
    CHECK(app.session.restore_pending_position_count == 0);
    app_end();
    CHECK(chmod(test_c_string(shorter), 0644) == 0);
}

// Paths of the command line are opened on top of the restored session; the last one is active.
// Without restore_session nothing is restored, and the session is written all the same.
static void test_restore_with_paths() {
    String first_directory = make_directory("paths_first");
    String second_directory = make_directory("paths_second");
    String one = make_file(first_directory, "one.txt", make_lines("one", 30));
    String two = make_file(first_directory, "two.txt", make_lines("two", 30));
    String three = make_file(second_directory, "three.txt", make_lines("three", 30));
    String paths[] = {one};
    app_begin(900, 500, 2.0f, paths, 1);
    CHECK(run("key Down\nkey Down\nwait"));
    app_end();

    String more_paths[] = {three, two};
    app_begin_again(900, 500, 2.0f, more_paths, 2);
    Model model;
    model_take(&model);
    CHECK(model.project_count == 2 && model.tab_count == 3);
    CHECK(string_equals(model.tabs[0].path, one) && string_equals(model.tabs[1].path, two));
    CHECK(string_equals(model.tabs[2].path, three) && model.projects[0].is_active && model.tabs[1].is_active);
    CHECK(selection_is(&model.tabs[0].positions.selections[0], 2, 0, 2, 0));
    app_end();
    CHECK(session_file_is(&model));

    CHECK(test_file_write(test_user_path(&files, "settings/settings"), string_literal("restore_session = false\n")));
    app_begin_again(900, 500, 2.0f, nullptr, 0);
    CHECK(app.project_count == 0 && app_active_tab(&app) == INVALID_INDEX && status_line_message(&app).size == 0);
    CHECK(app_open_path(&app, three));
    app_run_until_idle(&app);
    model_take(&model);
    app_end();
    CHECK(model.project_count == 1 && session_file_is(&model));
    unlink(test_c_string(test_user_path(&files, "settings/settings")));
}

int main() {
    app_tests_begin();
    test_write_when_changed();
    test_restore_round_trips();
    test_restored_frames();
    test_restore_changed_files();
    test_restore_with_paths();
    test_files_end(&files);
    return test_finish("app_session_runs");
}
