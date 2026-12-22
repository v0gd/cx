#include "app/session_internal.h"
#include "test_app_session_fixture.h"

// What happens while a session is being restored and when the application ends: tabs that wait to
// be opened, the user acting meanwhile, the limits of a step, the write of the end and the file
// that a start could not use.

constexpr uint32_t FILE_COUNT = 230;
constexpr uint32_t SHARED_COUNT = 120;
constexpr uint32_t THIRD_COUNT = 20;
static String first_directory;
static String second_directory;
static String third_directory;
static String file_paths[FILE_COUNT];
static String second_path;
static String third_paths[THIRD_COUNT];

static void make_files() {
    first_directory = make_directory("first");
    second_directory = make_directory("second");
    for (uint32_t index = 0; index < FILE_COUNT; index += 1) {
        char name[32];
        snprintf(name, sizeof(name), "file %03u.txt", index);
        file_paths[index] = make_file(first_directory, name, make_lines(name, 40));
    }
    second_path = make_file(second_directory, "second.txt", make_lines("second", 40));
    third_directory = make_directory("third");
    for (uint32_t index = 0; index < THIRD_COUNT; index += 1) {
        char name[32];
        snprintf(name, sizeof(name), "third %02u.txt", index);
        third_paths[index] = make_file(third_directory, name, make_lines(name, 40));
    }
}

// More tabs than a start has jobs for: the first project shows every file, with `active_tab`
// active; the second one shows its own file and `shared_count` of the first, which need no job.
static void want_waiting_session(uint32_t active_tab, uint32_t shared_count) {
    wanted_begin();
    wanted_add_project(first_directory)->is_active = true;
    for (uint32_t index = 0; index < FILE_COUNT; index += 1) {
        SessionTab *tab = wanted_add_tab(file_paths[index]);
        tab->is_active = index == active_tab;
        tab->use_sequence = index == active_tab ? 5 : 0;
        wanted_set_caret(tab, index % 40, index % 7);
    }
    wanted_add_project(second_directory);
    wanted_add_tab(second_path)->is_active = true;
    for (uint32_t index = 0; index < shared_count; index += 1) wanted_add_tab(file_paths[index]);
    wanted_write();
}

// The next start of the same user, up to its first frame: what waits then still waits.
static void begin_again_before_first_frame() {
    app_require_test_user_directory();
    PlatformOptions platform_options = {};
    platform_options.is_headless = true;
    platform_options.headless_width = 1200;
    platform_options.headless_height = 600;
    platform_options.headless_scale_factor = 2.0f;
    CHECK(platform_create(&platform_options));
    AppOptions options = {};
    options.is_headless = true;
    options.headless_width = 1200;
    options.headless_height = 600;
    options.headless_scale_factor = 2.0f;
    app_create(&app, &options);
}

static void run_frame() {
    PlatformEvent events[16];
    uint32_t event_count = platform_wait_events(events, 16, 0.0);
    app_run_frame(&app, events, event_count);
}

static bool wanted_is_restored() {
    bool is_restored = app.project_count == wanted.project_count;
    for (uint32_t position = 0; position < wanted.project_count && is_restored; position += 1) {
        const SessionProject *project = &wanted.projects[position];
        is_restored = project_tab_count(position) == project->tab_count &&
                      string_equals(project_path(&app, app.project_order[position]), project->path) &&
                      (app.active_project_index == app.project_order[position]) == project->is_active;
        for (uint32_t index = 0; index < project->tab_count && is_restored; index += 1) {
            const SessionTab *tab = &wanted.tabs[project->first_tab + index];
            bool is_active = app.projects[app.project_order[position]].active_tab_position == index;
            is_restored = string_equals(tab_path(position, index), tab->path) && is_active == tab->is_active;
        }
    }
    return is_restored;
}

// The application ends while tabs of the session still wait to be opened. Nothing changed: the
// file is left alone, and the next start has every tab. Then the user does something first: the
// session of the end has that, and the tabs that waited.
static void test_end_while_tabs_wait() {
    want_waiting_session(FILE_COUNT - 3, 0);
    FileIdentity identity = test_identity(session_file());
    begin_again_before_first_frame();
    CHECK(app.session.is_restore_running && app.session.restore_next_tab > 100);
    CHECK(app.session.restore_next_tab < FILE_COUNT);
    app_end();
    FileIdentity later_identity = test_identity(session_file());
    CHECK(test_identity_is_exactly(&identity, &later_identity));

    // The tab the user opens comes behind the active tab of the session, which was opened first;
    // the tabs that wait go in front of that one and behind the user's, as the file has them.
    String added_path = make_file(first_directory, "added.txt", make_lines("added", 10));
    begin_again_before_first_frame();
    CHECK(app.session.is_restore_running && app.session.restore_next_tab < FILE_COUNT);
    uint32_t opened_count = FILE_COUNT - 2;
    CHECK(app_open_path(&app, added_path));
    project_select(&app, app.project_order[1]);
    app_end();
    SessionContent content = {};
    CHECK(session_read(&content) && content.project_count == 2 && content.tab_count == FILE_COUNT + 2);
    CHECK(content.projects[1].is_active && !content.projects[0].is_active);
    bool is_in_order = content.projects[0].tab_count == FILE_COUNT + 1;
    for (uint32_t index = 0; index < FILE_COUNT + 1 && is_in_order; index += 1) {
        String path =
            index < opened_count ? file_paths[index] : (index == opened_count ? added_path : file_paths[index - 1]);
        const SessionTab *tab = &content.tabs[index];
        // The tab the user opened stays the active one; every tab has the caret of the session.
        is_in_order = string_equals(tab->path, path) && tab->is_active == (index == opened_count);
        if (index != opened_count) {
            uint32_t file = index < opened_count ? index : index - 1;
            is_in_order = is_in_order && tab->positions.selection_count == 1 &&
                          tab->positions.selections[0].caret_line == file % 40 &&
                          tab->positions.selections[0].caret_line_offset == file % 7;
        }
    }
    CHECK(is_in_order);
    app_begin_again(1200, 600, 2.0f, nullptr, 0);
    CHECK(project_tab_count(0) == FILE_COUNT + 1 && message_is(""));
    CHECK(string_equals(tab_path(0, opened_count), added_path));
    CHECK(app.projects[app.project_order[0]].active_tab_position == opened_count);
    CHECK(app.active_project_index == app.project_order[1]);
    app_end();
}

// While the tabs wait for jobs, no frame is asked for: a job that ends wakes the main loop.
// And a frame opens tabs only for as long as its time limit says, but always one.
static void test_steps_of_restoring() {
    want_waiting_session(3, SHARED_COUNT);
    begin_again_before_first_frame();
    uint32_t next_tab = app.session.restore_next_tab;
    CHECK(app.session.is_restore_running && next_tab < FILE_COUNT);
    app.is_work_outstanding = false;
    session_update(&app);
    CHECK(app.session.restore_next_tab == next_tab && !app.is_work_outstanding);

    // Without a limit of time a frame opens SESSION_RESTORE_TABS_PER_FRAME tabs once jobs are free.
    CHECK(app.session.restore_step_nanoseconds == UINT64_MAX);
    uint32_t largest_step = 0;
    uint64_t restore_start = time_now_nanoseconds();
    while (app.session.is_restore_running && test_seconds_since(restore_start) < TEST_PATIENCE_SECONDS) {
        next_tab = app.session.restore_next_tab;
        run_frame();
        uint32_t step = app.session.is_restore_running ? app.session.restore_next_tab - next_tab : 0;
        largest_step = maximum(largest_step, step);
        if (step == 0) usleep(200);
    }
    CHECK(largest_step == SESSION_RESTORE_TABS_PER_FRAME);
    app_run_until_idle(&app);
    CHECK(wanted_is_restored() && message_is(""));
    app_end();

    // With no time at all it is one tab in each frame.
    want_waiting_session(3, SHARED_COUNT);
    begin_again_before_first_frame();
    app.session.restore_step_nanoseconds = 0;
    largest_step = 0;
    uint32_t step_count = 0;
    uint32_t first_waiting_tab = app.session.restore_next_tab;
    restore_start = time_now_nanoseconds();
    while (app.session.is_restore_running && test_seconds_since(restore_start) < TEST_PATIENCE_SECONDS) {
        next_tab = app.session.restore_next_tab;
        run_frame();
        uint32_t step = app.session.is_restore_running ? app.session.restore_next_tab - next_tab : 1;
        largest_step = maximum(largest_step, step);
        step_count += step;
        if (step == 0) usleep(200);
    }
    CHECK(largest_step == 1 && step_count == wanted.tab_count - first_waiting_tab);
    app_run_until_idle(&app);
    CHECK(wanted_is_restored() && message_is(""));
    app_end();
}

// The user closes the tab that the restoring left active and chooses another one, whose tab takes
// the place of the closed one: no tab of the session takes over, the positions that waited for
// the closed tab are not given to the new one, and the tabs that the file has in front of the
// closed one come behind the others.
static void test_user_chooses_while_tabs_wait() {
    String chosen_path = make_file(first_directory, "chosen.txt", make_lines("chosen", 60));
    want_waiting_session(FILE_COUNT - 3, 0);
    begin_again_before_first_frame();
    uint32_t project_index = app.project_order[0];
    uint32_t opened_count = app.session.restore_next_tab;
    CHECK(app.session.is_restore_running && opened_count < FILE_COUNT - 3);
    CHECK(app.active_project_index == project_index);
    CHECK(app.projects[project_index].active_tab_position == opened_count - 1);
    uint32_t closed_tab_index = app_active_tab(&app);
    CHECK(string_equals(app_document_path(&app, app.tabs[closed_tab_index].document_index), file_paths[FILE_COUNT - 3]));
    uint32_t pending_count = app.session.restore_pending_position_count;
    CHECK(pending_count > 0 && app.session.tab_states.items[closed_tab_index].is_restore_pending);
    tab_destroy(&app, closed_tab_index);
    CHECK(app.session.restore_pending_position_count == pending_count - 1);
    CHECK(app_open_path(&app, chosen_path));
    uint32_t chosen_tab_index = app_active_tab(&app);
    CHECK(string_equals(app_document_path(&app, app.tabs[chosen_tab_index].document_index), chosen_path));
    CHECK(!app.session.tab_states.items[chosen_tab_index].is_restore_pending);
    app_run_until_idle(&app);
    CHECK(!app.session.is_restore_running && app.session.restore_pending_position_count == 0);
    CHECK(project_tab_count(0) == FILE_COUNT && app_active_tab(&app) == chosen_tab_index);
    bool is_in_order = string_equals(tab_path(0, opened_count - 1), chosen_path);
    for (uint32_t position = 0; position < FILE_COUNT && is_in_order; position += 1) {
        if (position == opened_count - 1) continue;
        uint32_t file = position < opened_count - 1 ? position : (position < FILE_COUNT - 2 ? position - 1 : position);
        is_in_order = string_equals(tab_path(0, position), file_paths[file]);
    }
    CHECK(is_in_order);
    const View *view = &app.tabs[chosen_tab_index].view;
    CHECK(view->selections.count == 1 && view->selections.items[0].caret_offset == 0);
    // Every other tab is where the session says.
    Model model;
    model_take(&model);
    bool is_placed = true;
    for (uint32_t index = 0; index < model.tab_count && is_placed; index += 1) {
        const ModelTab *tab = &model.tabs[index];
        if (string_equals(tab->path, chosen_path) || string_equals(tab->path, second_path)) continue;
        uint32_t file = 0;
        while (file < FILE_COUNT && !string_equals(file_paths[file], tab->path)) file += 1;
        is_placed = file < FILE_COUNT && tab->has_positions && tab->positions.selection_count == 1 &&
                    tab->positions.selections[0].caret_line == file % 40 &&
                    tab->positions.selections[0].caret_line_offset == file % 7;
    }
    CHECK(is_placed);
    app_end();
}

// What a write of the session would hold right now is what `wanted` says: every project, every
// tab in its order, the active ones and the carets.
static bool gathered_is_wanted() {
    uint64_t used_size = files.arena.used_size;
    SessionContent content = {};
    bool is_wanted = session_content_gather(&app, &files.arena, &content) && content.project_count == wanted.project_count &&
                     content.tab_count == wanted.tab_count;
    for (uint32_t index = 0; index < wanted.project_count && is_wanted; index += 1) {
        const SessionProject *project = &wanted.projects[index];
        const SessionProject *kept = &content.projects[index];
        is_wanted = string_equals(project->path, kept->path) && project->is_active == kept->is_active &&
                    project->first_tab == kept->first_tab && project->tab_count == kept->tab_count;
    }
    for (uint32_t index = 0; index < wanted.tab_count && is_wanted; index += 1) {
        const SessionTab *tab = &wanted.tabs[index];
        const SessionTab *kept = &content.tabs[index];
        is_wanted = string_equals(tab->path, kept->path) && tab->is_active == kept->is_active &&
                    positions_equal(&tab->positions, &kept->positions);
        if (!is_wanted) {
            fprintf(stderr, "tab %u: %.*s active %d, wanted %.*s active %d\n", index, (int)kept->path.size,
                    (const char *)kept->path.data, kept->is_active, (int)tab->path.size, (const char *)tab->path.data,
                    tab->is_active);
        }
    }
    arena_rewind(&files.arena, used_size);
    return is_wanted;
}

static bool active_tab_is_there(uint32_t project_position, String path) {
    uint32_t project_index = app.project_order[project_position];
    uint32_t tab_index = app_active_tab(&app);
    if (app.active_project_index != project_index || tab_index == INVALID_INDEX) return false;
    const AppDocument *entry = &app.documents[app.tabs[tab_index].document_index];
    return app.tabs[tab_index].project_index == project_index && string_equals({entry->path, entry->path_size}, path) &&
           (entry->is_loaded || entry->load_job_index != INVALID_INDEX);
}

// Runs the frames of a restore to its end; in each of them the session that would be written is
// the one that is being restored.
static void restore_frame_by_frame() {
    uint32_t wrong_frame_count = gathered_is_wanted() ? 0 : 1;
    uint64_t restore_start = time_now_nanoseconds();
    while (app.session.is_restore_running && test_seconds_since(restore_start) < TEST_PATIENCE_SECONDS) {
        uint32_t next_tab = app.session.restore_next_tab;
        run_frame();
        wrong_frame_count += gathered_is_wanted() ? 0 : 1;
        if (app.session.restore_next_tab == next_tab) usleep(200);
    }
    CHECK(wrong_frame_count == 0 && !app.session.is_restore_running);
    app_run_until_idle(&app);
    CHECK(wanted_is_restored() && gathered_is_wanted() && message_is(""));
}

// The tab the user looks at first is opened first: before the first frame the active project has
// its active tab, active and loading, however many tabs of the session still wait, and its other
// tabs come before those of the other projects. Every project gets its tabs in the order of the
// file all the same, and a session written in any frame of the restore is the one restored.
static void test_active_tab_is_opened_first() {
    // The active project has more tabs than a start has jobs for, and its active tab is near the end.
    want_waiting_session(FILE_COUNT - 3, 0);
    begin_again_before_first_frame();
    CHECK(app.session.is_restore_running && app.session.restore_next_tab < FILE_COUNT - 3);
    CHECK(active_tab_is_there(0, file_paths[FILE_COUNT - 3]));
    CHECK(project_tab_count(0) == app.session.restore_next_tab && project_tab_count(1) == 0);
    run_frame();
    CHECK(app.drawn_frame_count == 1 && active_tab_is_there(0, file_paths[FILE_COUNT - 3]));
    restore_frame_by_frame();
    app_end();

    // The active project is the last of three, and the tabs of the first one alone take every job.
    wanted_begin();
    wanted_add_project(first_directory);
    for (uint32_t index = 0; index < FILE_COUNT; index += 1) {
        SessionTab *tab = wanted_add_tab(file_paths[index]);
        tab->is_active = index == 7;
        wanted_set_caret(tab, index % 40, index % 7);
    }
    wanted_add_project(second_directory);
    wanted_add_tab(second_path)->is_active = true;
    wanted_add_project(third_directory)->is_active = true;
    for (uint32_t index = 0; index < THIRD_COUNT; index += 1) {
        SessionTab *tab = wanted_add_tab(third_paths[index]);
        tab->is_active = index == 12;
        tab->use_sequence = index == 12 ? 9 : 0;
        wanted_set_caret(tab, index % 40, index % 5);
    }
    wanted_write();
    begin_again_before_first_frame();
    CHECK(app.session.is_restore_running && active_tab_is_there(2, third_paths[12]));
    CHECK(project_tab_count(2) == THIRD_COUNT && app.projects[app.project_order[2]].active_tab_position == 12);
    CHECK(project_tab_count(0) == app.session.restore_next_tab - THIRD_COUNT && project_tab_count(1) == 0);
    restore_frame_by_frame();
    app_end();
    // And the session that the end wrote, if it wrote one, is the same again.
    SessionContent content = {};
    CHECK(session_read(&content) && content.tab_count == wanted.tab_count);
    CHECK(content.projects[2].is_active && content.tabs[content.projects[2].first_tab + 12].is_active);
}

static String unused_file() {
    return test_user_path(&files, "state/session.unused");
}

// A session file that a start does not use, or not as a whole, is not lost to the next write:
// it gets the name "session.unused" first, in place of an older one.
static void test_unused_file_is_set_aside() {
    String directory = make_directory("aside");
    String path = make_file(directory, "a.txt", make_lines("a", 10));
    String other_path = make_file(directory, "b.txt", make_lines("b", 10));
    String texts[3] = {
        string_literal("version = 2\nwhatever = a later version keeps\ncheck = 0000000000000000\n"),
        string_literal("not a session at all\n"),
        {},
    };
    // The third is a session of this version with a tab block whose check does not hold.
    wanted_begin();
    wanted_add_project(directory)->is_active = true;
    wanted_add_tab(path)->is_active = true;
    wanted_add_tab(other_path);
    wanted_write();
    String whole = test_file_bytes(&files, session_file());
    uint64_t tab_offset = string_find(whole, string_literal("tab = "), 0);
    CHECK(tab_offset != INVALID_OFFSET);
    uint8_t *damaged = arena_allocate(&files.arena, whole.size, 1);
    memcpy(damaged, whole.data, whole.size);
    damaged[tab_offset + 8] ^= 1;
    texts[2] = {damaged, whole.size};
    const char *messages[3] = {
        "the session file is from another version of cx and was not used",
        "the session file is damaged and was not used",
        "restored without: 1 damaged part of the session file",
    };
    app_forget_last_run();
    unlink(test_c_string(unused_file()));
    for (uint32_t round = 0; round < 6; round += 1) {
        String text = texts[round % 3];
        bool is_partly_used = round % 3 == 2;
        write_session_text(text);
        app_begin_again(900, 400, 2.0f, nullptr, 0);
        CHECK(message_is(messages[round % 3]));
        FileIdentity unused_identity = test_identity(unused_file());
        CHECK(round == 0 ? !unused_identity.is_present : test_file_equals(unused_file(), texts[(round - 1) % 3]));
        // The first three rounds write in a job, the others at the end.
        if (round < 3) {
            session_pass_delay();
            FileIdentity later_identity = test_identity(unused_file());
            if (is_partly_used) {
                // What was restored differs from the file, which is a change to write.
                CHECK(test_file_equals(unused_file(), text) && !test_file_equals(session_file(), text));
            } else {
                // Nothing was restored and nothing changed: both files are as they were.
                CHECK(test_file_equals(session_file(), text) && test_identity_is_exactly(&unused_identity, &later_identity));
            }
        }
        CHECK(app_open_path(&app, path) && run("wait\nkey Down\nwait"));
        if (round < 3) session_pass_delay();
        if (round < 3) CHECK(test_file_equals(unused_file(), text));
        Model model;
        model_take(&model);
        app_end();
        CHECK(test_file_equals(unused_file(), text) && session_file_is(&model));
        // A start that uses its session file sets nothing aside.
        unused_identity = test_identity(unused_file());
        app_begin_again(900, 400, 2.0f, nullptr, 0);
        CHECK(message_is("") && run("key Down\nwait"));
        session_pass_delay();
        app_end();
        FileIdentity later_identity = test_identity(unused_file());
        CHECK(test_identity_is_exactly(&unused_identity, &later_identity));
    }
    // A file that is too large is renamed, not copied.
    CHECK(truncate(test_c_string(session_file()), (off_t)SESSION_FILE_SIZE_LIMIT + 1) == 0);
    FileIdentity large_identity = test_identity(session_file());
    app_begin_again(900, 400, 2.0f, nullptr, 0);
    CHECK(message_is("the session file is larger than 4 MB and was not used"));
    CHECK(app_open_path(&app, path) && run("wait"));
    app_end();
    FileIdentity unused_identity = test_identity(unused_file());
    CHECK(unused_identity.size == SESSION_FILE_SIZE_LIMIT + 1 && unused_identity.inode == large_identity.inode);
    SessionContent content = {};
    CHECK(session_read(&content) && content.tab_count == 1);
    unlink(test_c_string(unused_file()));
}

// The end of the application waits for a write job that does not come to its end, but not for
// long, and writes the session itself; the job, when it runs after all, writes nothing.
static void test_end_does_not_wait_long() {
    String directory = make_directory("end");
    String paths[2] = {
        make_file(directory, "a.txt", make_lines("a", 10)),
        make_file(directory, "b.txt", make_lines("b", 10)),
    };
    app_begin(900, 400, 2.0f, paths, 2);
    CHECK(run("key Down\nwait"));
    Model model;
    model_take(&model);
    uint32_t job_index = job_allocate(&app, (uint8_t)SessionJobKind::Write);
    CHECK(job_index != INVALID_INDEX && app.session.write_job_index == INVALID_INDEX);
    app.session.write_job_index = job_index;
    uint64_t start = time_now_nanoseconds();
    session_destroy(&app);
    double seconds = test_seconds_since(start);
    // The wait is a wait by the clock, so only the clock can judge it. A busy machine can only add
    // to the time: the lower bound holds all the more, and the upper one is where only an end
    // that waits far longer than it says, or for the job itself, gets.
    CHECK(seconds >= (double)SESSION_END_WAIT_NANOSECONDS / 1.0e9 && seconds < 60.0);
    CHECK(session_file_is(&model));
    FileIdentity identity = test_identity(session_file());
    // The job holds the session of no project at all.
    job_start(&app, job_index, JOB_LANE_NONE);
    app_end();
    FileIdentity later_identity = test_identity(session_file());
    CHECK(test_identity_is_exactly(&identity, &later_identity));
}

// What a job changes without an event of the user is written as well: the file a document got by
// "save as", and the tab that is closed because its file cannot be loaded.
static void test_changes_without_an_event() {
    String directory = make_directory("no event");
    String path = make_file(directory, "kept.txt", make_lines("kept", 10));
    String saved_path = join(directory, "saved as.txt");
    app_begin(900, 400, 2.0f, &path, 1);
    CHECK(run("key Command+N\ntext untitled text\n"));
    uint8_t step_bytes[4096];
    StringBuilder step = {step_bytes, 0, sizeof(step_bytes), false};
    string_builder_append(&step, string_literal("choose "));
    string_builder_append(&step, saved_path);
    string_builder_append(&step, string_literal("\nkey Command+Shift+S\n"));
    string_builder_append_byte(&step, 0);
    CHECK(run((const char *)step.data));
    // The write that the key asked for runs before the save has ended: it knows no file yet.
    CHECK(app_document_path(&app, app.tabs[app_active_tab(&app)].document_index).size == 0);
    app.session.write_due_nanoseconds = 0;
    session_update(&app);
    CHECK(app.session.write_job_index != INVALID_INDEX && !app.session.is_write_requested);
    CHECK(run("wait"));
    CHECK(string_equals(app_document_path(&app, app.tabs[app_active_tab(&app)].document_index), saved_path));
    session_pass_delay();
    SessionContent content = {};
    CHECK(session_read(&content) && content.tab_count == 2 && string_equals(content.tabs[1].path, saved_path));
    CHECK(content.tabs[1].is_active);
    // The unsaved text of a document is in no session, and neither is a document without a file.
    CHECK(run("key Command+N\ntext text without a file\nkey Control+Shift+Tab\ntext unsaved text of a file\nwait"));
    session_pass_delay();
    String text = test_file_bytes(&files, session_file());
    CHECK(string_find(text, string_literal("without a file"), 0) == INVALID_OFFSET);
    CHECK(string_find(text, string_literal("unsaved text"), 0) == INVALID_OFFSET);
    CHECK(session_read(&content) && content.tab_count == 2 && content.tabs[1].is_active);
    app_end();
    CHECK(test_file_equals(saved_path, string_literal("untitled text")));

    // A session with a file that cannot be loaded: its tab is closed, the message of the restore
    // counts it, and the session that is written next no longer has it.
    String unreadable_path = make_file(directory, "unreadable.txt", make_lines("unreadable", 10));
    wanted_begin();
    wanted_add_project(directory)->is_active = true;
    wanted_add_tab(path);
    wanted_add_tab(unreadable_path)->is_active = true;
    wanted_write();
    CHECK(chmod(test_c_string(unreadable_path), 0) == 0);
    app_begin_again(900, 400, 2.0f, nullptr, 0);
    CHECK(message_is("restored without: 1 file that cannot be loaded (unreadable.txt)") && project_tab_count(0) == 1);
    CHECK(app.session.is_write_requested);
    session_pass_delay();
    CHECK(session_read(&content) && content.tab_count == 1 && string_equals(content.tabs[0].path, path));
    app_end();
    CHECK(chmod(test_c_string(unreadable_path), 0644) == 0);
}

// The font size the user chose is there before the first frame and stands in for the size of the
// settings, also one that changes later, until it is reset. Restoring the soft wrap leaves what
// the start said before it, and settings that are read again take the soft wrap out of the session.
static void test_font_size_and_soft_wrap() {
    String directory = make_directory("font size");
    String path = make_file(directory, "file.txt", make_lines("file", 20));
    String settings_path = test_user_path(&files, "settings/settings");
    CHECK(test_file_write(settings_path, string_literal("font_size = 15\n")));
    app_begin(900, 400, 2.0f, &path, 1);
    CHECK(app_font_size(&app) == 15.0f && app.chosen_font_size == 0.0f);
    CHECK(run("key Command+=\nkey Command+=\nkey Option+Command+Z\nwait") && app_font_size(&app) == 17.0f);
    CHECK(app.settings.should_wrap_lines);
    app_end();
    String text = test_file_bytes(&files, session_file());
    CHECK(string_find(text, string_literal("\nfont_size = 41880000\n"), 0) != INVALID_OFFSET);
    CHECK(string_find(text, string_literal("\nsoft_wrap = true\n"), 0) != INVALID_OFFSET);

    CHECK(test_file_write(settings_path, string_literal("font_size = 15\nno_such_setting = 1\n")));
    begin_again_before_first_frame();
    CHECK(app.chosen_font_size == 17.0f && app_font_size(&app) == 17.0f && app.atlas.font_size == 17.0f);
    CHECK(app.settings.should_wrap_lines && message_starts_with("settings line 2: "));
    CHECK(app.status_line.message_kind == MessageKind::Warning);
    app_run_until_idle(&app);
    CHECK(message_starts_with("settings line 2: ") && app.atlas.font_size == 17.0f);

    // The settings change: their font size does not replace the chosen one, their soft wrap does
    // replace the toggled one, and the session follows without an event of the user.
    CHECK(test_file_write(settings_path, string_literal("font_size = 20\n")));
    session_pass_delay();
    CHECK(!app.session.is_write_requested && app.settings_watch_id != INVALID_INDEX);
    PlatformEvent change = {};
    change.kind = PlatformEventKind::DirectoryChange;
    change.watch_id = app.settings_watch_id;
    app_run_frame(&app, &change, 1);
    app_run_until_idle(&app);
    CHECK(app.settings.font_size == 20.0f && app_font_size(&app) == 17.0f && !app.settings.should_wrap_lines);
    session_pass_delay();
    text = test_file_bytes(&files, session_file());
    CHECK(string_find(text, string_literal("\nfont_size = 41880000\n"), 0) != INVALID_OFFSET);
    CHECK(string_find(text, string_literal("soft_wrap"), 0) == INVALID_OFFSET);
    // Reset: the size of the settings, and no size in the session.
    CHECK(run("key Command+0\nwait") && app_font_size(&app) == 20.0f && app.chosen_font_size == 0.0f);
    app_end();
    text = test_file_bytes(&files, session_file());
    CHECK(string_find(text, string_literal("font_size"), 0) == INVALID_OFFSET);
    begin_again_before_first_frame();
    CHECK(app.chosen_font_size == 0.0f && app_font_size(&app) == 20.0f && !app.settings.should_wrap_lines);
    app_end();
    unlink(test_c_string(settings_path));
}

int main() {
    app_tests_begin();
    make_files();
    test_end_while_tabs_wait();
    test_steps_of_restoring();
    test_user_chooses_while_tabs_wait();
    test_active_tab_is_opened_first();
    test_unused_file_is_set_aside();
    test_end_does_not_wait_long();
    test_changes_without_an_event();
    test_font_size_and_soft_wrap();
    test_files_end(&files);
    return test_finish("app_session_restoring");
}
