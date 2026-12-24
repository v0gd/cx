#include "test_app_session_fixture.h"

#include <atomic>
#include <pthread.h>
#include <time.h>

// Session files that a start must survive: cut off and changed at every byte, naming paths that
// are no files, positions that the files do not have, and more than the tables of the
// application hold. A start never crashes, never waits, restores nothing the file does not name
// and says what it left out.

// Every project of the application is one of `whole` and every tab of it a tab of that project.
static bool app_is_part_of(const Model *whole) {
    for (uint32_t position = 0; position < app.project_count; position += 1) {
        const ModelProject *whole_project = nullptr;
        for (uint32_t other = 0; other < whole->project_count; other += 1) {
            if (string_equals(whole->projects[other].path, project_path(&app, app.project_order[position]))) {
                whole_project = &whole->projects[other];
            }
        }
        if (whole_project == nullptr) return false;
        for (uint32_t tab = 0; tab < project_tab_count(position); tab += 1) {
            bool is_found = false;
            for (uint32_t other = 0; other < whole_project->tab_count && !is_found; other += 1) {
                is_found = string_equals(tab_path(position, tab), whole->tabs[whole_project->first_tab + other].path);
            }
            if (!is_found) return false;
        }
    }
    return true;
}

// A session file cut off at every byte and with every byte changed: the application starts,
// restores a part of what was saved and nothing else, and says so when something is missing.
static void test_damage_at_every_byte() {
    String first_directory = make_directory("every byte first");
    String second_directory = make_directory("every byte second");
    String paths[] = {
        make_file(first_directory, "a.txt", make_lines("a", 30)),
        make_file(first_directory, "b.txt", make_lines("b", 30)),
        make_file(second_directory, "c.txt", make_lines("c", 30)),
    };
    app_begin(600, 300, 1.0f, paths, 3);
    CHECK(run("key Down\nkey Command+1\nkey Down\nkey Shift+Down\nkey Command+=\nwait"));
    Model model;
    model_take(&model);
    app_end();
    String text = test_file_bytes(&files, session_file());
    CHECK(text.size > 200 && text.size < 2000);
    uint8_t *damaged = arena_allocate(&files.arena, text.size, 1);
    CHECK(damaged != nullptr);
    uint64_t seed = 0xE7E21B17E;
    uint32_t whole_count = 0;
    uint32_t round_count = 0;
    // Every third byte gets one of the three kinds of damage (every byte all three with CX_SOAK,
    // every seventh one under Guard Malloc), so that the run stays short. The format's own test
    // has every kind at every byte; here it is about what a start does with the result.
    bool is_soak = getenv("CX_SOAK") != nullptr;
    uint64_t step = is_soak ? 1 : (memory_is_guarded() ? 7 : 3);
    for (uint64_t offset = 0; offset < text.size; offset += step) {
        for (uint32_t kind = 0; kind < 3; kind += 1) {
            if (!is_soak && kind != (offset / step) % 3) continue;
            uint64_t used_size = files.arena.used_size;
            uint64_t failure_count = test_failure_count;
            memcpy(damaged, text.data, text.size);
            uint64_t size = kind == 0 ? offset : text.size;
            if (kind == 1) damaged[offset] = (uint8_t)(damaged[offset] ^ (1u << (random_next(&seed) % 8)));
            if (kind == 2) damaged[offset] = (uint8_t)"\n =%0\xFF"[random_next(&seed) % 6];
            write_session_text({damaged, size});
            app_begin_again(600, 300, 1.0f, nullptr, 0);
            CHECK(app_is_part_of(&model));
            Model restored;
            model_take(&restored);
            bool is_whole = models_equal(&model, &restored);
            whole_count += is_whole ? 1 : 0;
            round_count += 1;
            if (restored.project_count < model.project_count || restored.tab_count < model.tab_count) {
                String message = status_line_message(&app);
                CHECK(string_starts_with(message, string_literal("restored without: ")) ||
                      string_starts_with(message, string_literal("the session file is damaged")) ||
                      string_starts_with(message, string_literal("the session file is from another version")));
                CHECK(app.status_line.message_kind == MessageKind::Warning);
            }
            CHECK(!app.session.is_restore_running && app.session.restore_pending_position_count == 0);
            // The write of the end takes most of a round's time: one round in eight has it.
            if (round_count % 8 != 0) app.session.is_write_requested = false;
            app_end();
            if (test_failure_count != failure_count) {
                fprintf(stderr, "damage of kind %u at byte %llu failed\n", kind, (unsigned long long)offset);
            }
            arena_rewind(&files.arena, used_size);
        }
    }
    // A changed byte is harmless only in the spaces around a separator, in the case of a digit of
    // a check, and where it turns one of them into the other.
    CHECK(whole_count * 8 < round_count);
}

// A session whose paths name everything but files: nothing of it is opened, nothing is created,
// no start waits, and the tabs whose files exist are there.
static void test_paths_that_are_no_files() {
    String directory = make_directory("no files");
    String other_directory = make_directory("no files other");
    String file = make_file(directory, "file.txt", make_lines("file", 20));
    String fifo = join(directory, "fifo");
    String loop = join(directory, "loop");
    String dangling = join(directory, "dangling");
    String link_to_file = join(directory, "link to file");
    String link_to_directory = join(directory, "link to directory");
    String unreadable = make_file(directory, "unreadable.txt", make_lines("unreadable", 20));
    String empty = make_file(directory, "empty.txt", {});
    CHECK(mkfifo(test_c_string(fifo), 0644) == 0);
    CHECK(symlink("loop", test_c_string(loop)) == 0 && symlink("nothing", test_c_string(dangling)) == 0);
    CHECK(symlink("file.txt", test_c_string(link_to_file)) == 0);
    CHECK(symlink(test_c_string(other_directory), test_c_string(link_to_directory)) == 0);
    CHECK(chmod(test_c_string(unreadable), 0) == 0);
    uint32_t entry_count = test_directory_entry_count(directory);

    wanted_begin();
    wanted_add_project(directory)->is_active = true;
    wanted_add_tab(file);
    wanted_add_tab(fifo);
    wanted_add_tab(loop);
    wanted_add_tab(dangling);
    wanted_add_tab(directory);
    wanted_add_tab(other_directory);
    wanted_add_tab(string_literal("/dev/null"));
    wanted_add_tab(string_literal("/dev/zero"));
    wanted_add_tab(string_literal("/"));
    wanted_add_tab(join(file, "below a file"));
    wanted_add_tab(join(directory, "never existed.txt"));
    wanted_add_tab(link_to_file);
    wanted_add_tab(link_to_directory);
    wanted_add_tab(unreadable);
    wanted_add_tab(empty)->is_active = true;
    // Projects that are a file, a pipe, a device, a link to itself and a link to a directory.
    wanted_add_project(file);
    wanted_add_tab(file);
    wanted_add_project(fifo);
    wanted_add_project(string_literal("/dev/null"));
    wanted_add_project(loop);
    wanted_add_tab(empty);
    wanted_add_project(link_to_directory);
    wanted_write();

    // A start that read a device or a pipe to its end would use the processors for it, which the
    // processor time of the whole process shows whatever else the machine does; one that waited for
    // a pipe would not come back within any time a busy machine explains.
    uint64_t start = time_now_nanoseconds();
    uint64_t processor_start = clock_gettime_nsec_np(CLOCK_PROCESS_CPUTIME_ID);
    app_begin_again(1400, 500, 2.0f, nullptr, 0);
    double processor_seconds = (double)(clock_gettime_nsec_np(CLOCK_PROCESS_CPUTIME_ID) - processor_start) / 1e9;
    printf("a session of paths that are no files: started in %.2f s, %.2f s of processor time of the process\n",
           test_seconds_since(start), processor_seconds);
    CHECK(processor_seconds < 20.0 && test_seconds_since(start) < TEST_PATIENCE_SECONDS);
    // The link to a directory is the project of that directory; the link to a file is its file,
    // which has a tab already.
    CHECK(app.project_count == 2 && string_equals(project_path(&app, app.project_order[0]), directory));
    CHECK(string_equals(project_path(&app, app.project_order[1]), other_directory) && project_tab_count(1) == 0);
    CHECK(app.active_project_index == app.project_order[0]);
    CHECK(project_tab_count(0) == 2 && string_equals(tab_path(0, 0), file) && string_equals(tab_path(0, 1), empty));
    CHECK(app.projects[app.project_order[0]].active_tab_position == 1);
    // The two devices, the pipe and the file that may not be read were opened as tabs and closed
    // again when they could not be loaded: the one message of the restore counts them.
    const String named_paths[] = {
        loop,
        dangling,
        directory,
        other_directory,
        join(file, "below a file"),
        join(directory, "never existed.txt"),
        link_to_directory,
        fifo,
        unreadable,
        string_literal("/dev/null"),
        string_literal("/dev/zero"),
    };
    CHECK(message_is_naming("restored without: 4 projects gone, 8 files gone (<name> and 7 more), 4 files that cannot be "
                            "loaded (<name> and 3 more)",
                            named_paths, sizeof(named_paths) / sizeof(named_paths[0])));
    CHECK(app.status_line.message_kind == MessageKind::Warning);
    CHECK(used_document_count() == 2 && app.jobs.started_count == 0);
    app_end();
    CHECK(test_directory_entry_count(directory) == entry_count && test_directory_entry_count(other_directory) == 0);
    CHECK(test_file_equals(file, make_lines("file", 20)) && test_file_equals(empty, {}));
    CHECK(chmod(test_c_string(unreadable), 0644) == 0);
    CHECK(test_file_equals(unreadable, make_lines("unreadable", 20)));

    // The same without the tabs that fail to load: one message counts what is gone.
    wanted_begin();
    wanted_add_project(directory);
    wanted_add_tab(loop);
    wanted_add_tab(dangling);
    wanted_add_tab(directory);
    wanted_add_tab(join(file, "below a file"));
    wanted_add_tab(file);
    wanted_add_project(file);
    wanted_add_project(loop);
    wanted_write();
    app_begin_again(1400, 500, 2.0f, nullptr, 0);
    CHECK(message_is_naming("restored without: 2 projects gone, 4 files gone (<name> and 3 more)", named_paths, 4));
    CHECK(app.project_count == 1 && project_tab_count(0) == 1);
    app_end();
}

// True when `offset` is a place a caret can be in `bytes`: not inside a code point of UTF-8, not
// between the two bytes of a line terminator, not behind a combining mark's base.
static bool offset_is_boundary(String bytes, uint64_t offset) {
    if (offset > bytes.size) return false;
    if (offset == 0 || offset == bytes.size) return true;
    if ((bytes.data[offset] & 0xC0) == 0x80) return false;
    if (bytes.data[offset - 1] == '\r' && bytes.data[offset] == '\n') return false;
    // U+0301 and U+0308, the combining marks of this test.
    if (bytes.data[offset] == 0xCC && (bytes.data[offset + 1] == 0x81 || bytes.data[offset + 1] == 0x88)) return false;
    return true;
}

// Positions that the file does not have, or no longer has: beyond its last line, beyond the end
// of a line, inside a code point, inside a cluster, between the bytes of a line terminator, in an
// order no view has. Every caret comes to a place where a caret can be, as near as the file allows.
static void test_positions_the_file_does_not_have() {
    String directory = make_directory("positions");
    // Line 0: "a" U+0308 "bc" CR LF. Line 1: an emoji of four bytes, U+00E9, "e" U+0301, CR LF.
    // Line 2: "last", without a line terminator.
    String content = string_literal("a\xCC\x88"
                                    "bc\r\n\xF0\x9F\x98\x80\xC3\xA9"
                                    "e\xCC\x81\r\nlast");
    String clusters = make_file(directory, "clusters.txt", content);
    String empty = make_file(directory, "empty.txt", {});
    String lines = make_file(directory, "lines.txt", make_lines("line", 10));
    const uint64_t huge = UINT64_MAX;
    const SessionSelection places[] = {
        {0, 1, 0, 1},       // behind "a", in front of its combining mark
        {0, 2, 0, 2},       // inside the combining mark
        {0, 6, 0, 6},       // between CR and LF
        {0, 7, 0, 7},       // beyond the line terminator of line 0
        {0, huge, 0, huge},
        {1, 1, 1, 3},       // inside the emoji, from its second to its fourth byte
        {1, 5, 1, 5},       // inside U+00E9
        {1, 7, 1, 8},       // around the start of the second combining mark
        {1, 0, 0, 0},       // caret in front of the anchor
        {2, 2, 2, 2},
        {2, 400, 2, 400},
        {3, 0, 3, 0},       // a line the file does not have
        {huge, huge, huge, huge},
        {huge, 0, 0, 1},
        {0, 2, huge, 3},
    };
    uint32_t place_count = sizeof(places) / sizeof(places[0]);
    for (uint32_t round = 0; round < place_count + 3; round += 1) {
        wanted_begin();
        wanted_add_project(directory)->is_active = true;
        SessionTab *tab = wanted_add_tab(clusters);
        SessionPositions *positions = &tab->positions;
        tab->is_active = true;
        if (round < place_count) {
            positions->selection_count = 1;
            positions->selections[0] = places[round];
            positions->top_line = places[round].caret_line;
            positions->top_line_offset = places[round].caret_line_offset;
            positions->top_row_fraction = round % 2 == 0 ? 0.75f : 0.0f;
            positions->first_cell = round % 3 == 0 ? (float)VIEW_FIRST_CELL_LIMIT : 2.5f;
        } else {
            // All places at once, ascending (round 0), descending and with places that collapse
            // into one: selections that touch or overlap, and an order no view has.
            positions->selection_count = SESSION_SELECTION_LIMIT;
            for (uint32_t index = 0; index < SESSION_SELECTION_LIMIT; index += 1) {
                uint32_t place = round == place_count ? index : (round == place_count + 1 ? place_count - 1 - index : 12);
                positions->selections[index] = places[place % place_count];
            }
            positions->main_selection_index = SESSION_SELECTION_LIMIT - 1;
            positions->top_line = huge;
            positions->top_line_offset = huge;
        }
        SessionTab *empty_tab = wanted_add_tab(empty);
        wanted_set_caret(empty_tab, round, huge - round);
        SessionTab *lines_tab = wanted_add_tab(lines);
        wanted_set_caret(lines_tab, 10 + round, round);
        wanted_write();

        uint64_t failure_count = test_failure_count;
        app_begin_again(900, 400, 2.0f, nullptr, 0);
        CHECK(message_is("") && project_tab_count(0) == 3 && string_equals(tab_path(0, 0), clusters));
        const View *view = &tab_at(0, 0)->view;
        CHECK(view->selections.count >= 1 && view->selections.count <= SESSION_SELECTION_LIMIT);
        CHECK(view->main_selection_index < view->selections.count);
        uint64_t previous_end_offset = 0;
        for (uint64_t index = 0; index < view->selections.count; index += 1) {
            const Selection *selection = &view->selections.items[index];
            CHECK(offset_is_boundary(content, selection->anchor_offset));
            CHECK(offset_is_boundary(content, selection->caret_offset));
            uint64_t start_offset = minimum(selection->anchor_offset, selection->caret_offset);
            CHECK(index == 0 || start_offset > previous_end_offset);
            previous_end_offset = maximum(selection->anchor_offset, selection->caret_offset);
        }
        CHECK(view->scroll.top_offset <= content.size);
        CHECK(view->scroll.top_row_fraction >= 0.0f && view->scroll.top_row_fraction < 1.0f);
        CHECK(view->scroll.first_cell >= 0.0f && view->scroll.first_cell <= (float)VIEW_FIRST_CELL_LIMIT);
        if (round < place_count) {
            // The caret is in the line the file names, or in the last one, never further from the
            // named byte than the cluster it was in.
            const SessionSelection *place = &places[round];
            uint64_t line_starts[] = {0, 7, 18};
            uint64_t line_ends[] = {5, 16, 22};
            uint64_t line = minimum<uint64_t>(place->caret_line, 2);
            uint64_t caret_offset = view->selections.items[0].caret_offset;
            CHECK(view->selections.count == 1 && caret_offset >= line_starts[line] && caret_offset <= line_ends[line]);
            uint64_t named_offset =
                line_starts[line] + minimum(place->caret_line_offset, line_ends[line] - line_starts[line]);
            uint64_t distance = caret_offset > named_offset ? caret_offset - named_offset : named_offset - caret_offset;
            CHECK(distance <= 3);
        }
        // An empty file has one place, and ten lines have an eleventh that is empty.
        const View *empty_view = &tab_at(0, 1)->view;
        CHECK(empty_view->selections.count == 1 && empty_view->selections.items[0].caret_offset == 0);
        CHECK(empty_view->selections.items[0].anchor_offset == 0 && empty_view->scroll.top_offset == 0);
        Model restored;
        model_take(&restored);
        const SessionSelection *lines_caret = &restored.tabs[2].positions.selections[0];
        CHECK(lines_caret->caret_line == 10 && lines_caret->caret_line_offset == 0);
        // The views can be used: a key in each tab, and a frame.
        CHECK(run("key Right\nkey Shift+Left\nkey Control+Tab\nkey Right\nkey Control+Tab\nkey Up\nwait"));
        app_end();
        if (test_failure_count != failure_count) fprintf(stderr, "positions of round %u failed\n", round);
    }
}

// A session with more than the tables of the application hold: a project with more tabs than a
// project has, and more files than documents can be open. What fits is restored, in order, and
// the message counts the rest.
static void test_more_than_the_tables_hold() {
    constexpr uint32_t FILE_COUNT = APP_DOCUMENT_LIMIT + 20;
    String directory = make_directory("tables");
    String other_directory = make_directory("tables other");
    static String paths[FILE_COUNT];
    for (uint32_t index = 0; index < FILE_COUNT; index += 1) {
        char name[32];
        snprintf(name, sizeof(name), "file %03u.txt", index);
        paths[index] = make_file(index % 2 == 0 ? directory : other_directory, name, make_lines(name, 5));
    }
    // The same 100 files three times over are 100 tabs.
    wanted_begin();
    wanted_add_project(directory)->is_active = true;
    for (uint32_t index = 0; index < 300; index += 1) wanted_add_tab(paths[index % 100]);
    wanted_write();
    app_begin_again(1400, 500, 2.0f, nullptr, 0);
    CHECK(app.project_count == 1 && project_tab_count(0) == 100 && message_is(""));
    for (uint32_t index = 0; index < 100; index += 1) CHECK(string_equals(tab_path(0, index), paths[index]));
    app_end();

    wanted_begin();
    wanted_add_project(directory)->is_active = true;
    for (uint32_t index = 0; index < FILE_COUNT; index += 1) wanted_add_tab(paths[index]);
    wanted_add_project(other_directory);
    for (uint32_t index = 0; index < 10; index += 1) wanted_add_tab(paths[index]);
    wanted_write();
    app_begin_again(1400, 500, 2.0f, nullptr, 0);
    CHECK(app.project_count == 2 && project_tab_count(0) == PROJECT_TAB_LIMIT && project_tab_count(1) == 10);
    for (uint32_t index = 0; index < PROJECT_TAB_LIMIT; index += 1) CHECK(string_equals(tab_path(0, index), paths[index]));
    CHECK(message_is("restored without: 20 tabs without room"));
    CHECK(app.status_line.message_kind == MessageKind::Warning);
    CHECK(!app.session.is_restore_running && used_document_count() == APP_DOCUMENT_LIMIT);
    // What did not fit is not in the session any more once it is written: said, not silent.
    Model model;
    model_take(&model);
    app_end();
    CHECK(session_file_is(&model) && model.tab_count == PROJECT_TAB_LIMIT + 10);

    // Sixteen projects that are restored and a path of the command line in a seventeenth
    // directory: the session comes first and whole, and the core says what did not fit.
    wanted_begin();
    static String directories[SESSION_PROJECT_LIMIT];
    for (uint32_t index = 0; index < SESSION_PROJECT_LIMIT; index += 1) {
        char name[32];
        snprintf(name, sizeof(name), "tables project %u", index);
        directories[index] = make_directory(name);
        wanted_add_project(directories[index])->is_active = index == 3;
    }
    wanted_write();
    String command_line_paths[] = {paths[0]};
    app_begin_again(1400, 500, 2.0f, command_line_paths, 1);
    CHECK(app.project_count == SESSION_PROJECT_LIMIT && message_starts_with("cannot open tables: too many projects"));
    for (uint32_t index = 0; index < SESSION_PROJECT_LIMIT; index += 1) {
        CHECK(string_equals(project_path(&app, app.project_order[index]), directories[index]));
    }
    CHECK(app.active_project_index == app.project_order[3]);
    app_end();
}

// A file says that a tab was used later than any number can count: the tab that is shown next is
// still the one used last.
static void test_use_sequence_at_its_limit() {
    String directory = make_directory("used");
    String first = make_file(directory, "first.txt", make_lines("first", 5));
    String second = make_file(directory, "second.txt", make_lines("second", 5));
    wanted_begin();
    wanted_add_project(directory)->is_active = true;
    SessionTab *tab = wanted_add_tab(first);
    tab->is_active = true;
    tab->use_sequence = UINT64_MAX;
    wanted_add_tab(second)->use_sequence = UINT64_MAX - 1;
    wanted_write();
    String text = test_file_bytes(&files, session_file());
    SessionContent content = {};
    CHECK(session_read(&content) && content.tabs[0].use_sequence == UINT64_MAX);
    CHECK(string_find(text, string_literal("used = 18446744073709551615\n"), 0) != INVALID_OFFSET);
    app_begin_again(900, 400, 2.0f, nullptr, 0);
    CHECK(run("key Control+Tab\nkey Down\nwait") && active_file_is("second.txt"));
    app_end();
    CHECK(session_read(&content) && content.tab_count == 2 && content.tabs[1].is_active);
    CHECK(content.tabs[1].use_sequence > content.tabs[0].use_sequence);
}

// A whole session file that says what no session has: a project twice, a tab twice, a tab of a
// file outside its project, two active projects, two active tabs, and then no active one at all.
// Every project and every file is there once, and one project and one tab of each are active.
static void test_projects_and_tabs_named_twice() {
    String first_directory = make_directory("twice first");
    String second_directory = make_directory("twice second");
    String a = make_file(first_directory, "a.txt", make_lines("a", 40));
    String b = make_file(first_directory, "b.txt", make_lines("b", 40));
    String c = make_file(second_directory, "c.txt", make_lines("c", 40));
    for (uint32_t round = 0; round < 2; round += 1) {
        bool has_active = round == 0;
        wanted_begin();
        wanted_add_project(first_directory)->is_active = has_active;
        wanted_set_caret(wanted_add_tab(a), 3, 1);
        wanted_add_tab(b)->is_active = has_active;
        wanted_set_caret(wanted_add_tab(a), 7, 2);
        wanted_add_tab(c)->is_active = has_active;
        wanted_add_project(second_directory)->is_active = has_active;
        wanted_set_caret(wanted_add_tab(c), 5, 0);
        wanted_add_project(first_directory);
        SessionTab *second_b = wanted_add_tab(b);
        second_b->is_active = has_active;
        wanted_set_caret(second_b, 9, 0);
        wanted_set_caret(wanted_add_tab(a), 11, 0);
        wanted_write();
        app_begin_again(1400, 500, 2.0f, nullptr, 0);
        app_run_until_idle(&app);
        CHECK(message_is("") && app.project_count == 2 && project_tab_count(0) == 3 && project_tab_count(1) == 1);
        CHECK(string_equals(project_path(&app, app.project_order[0]), first_directory));
        CHECK(string_equals(project_path(&app, app.project_order[1]), second_directory));
        CHECK(string_equals(tab_path(0, 0), a) && string_equals(tab_path(0, 1), b) && string_equals(tab_path(0, 2), c));
        CHECK(string_equals(tab_path(1, 0), c) && used_document_count() == 3);
        // What is said first about a tab holds: line 3 of a.txt, not line 7 or 11.
        CHECK(tab_at(0, 0)->view.selections.items[0].caret_offset == 3 * 9 + 1);
        CHECK(tab_at(0, 1)->view.selections.items[0].caret_offset == 0);
        CHECK(tab_at(1, 0)->view.selections.items[0].caret_offset == 5 * 9);
        // Of several active ones the last is; without any, the first.
        CHECK(app.active_project_index == app.project_order[has_active ? 1 : 0]);
        CHECK(app.projects[app.project_order[0]].active_tab_position == (has_active ? 2u : 0u));
        Model model;
        model_take(&model);
        session_pass_delay();
        app_end();
        CHECK(session_file_is(&model));
    }
}

// A session file that calls two tabs of a project the preview tab, and the same tab so twice: a
// project has one preview tab, the one of them that is opened first, which is the active tab or
// else the first that the file names.
static void test_preview_tab_named_twice() {
    String directory = make_directory("previews");
    String a = make_file(directory, "a.txt", make_lines("a", 5));
    String b = make_file(directory, "b.txt", make_lines("b", 5));
    String c = make_file(directory, "c.txt", make_lines("c", 5));
    for (uint32_t round = 0; round < 2; round += 1) {
        bool is_last_active = round == 0;
        wanted_begin();
        wanted_add_project(directory)->is_active = true;
        wanted_add_tab(a)->is_active = !is_last_active;
        wanted_add_tab(b)->is_preview = true;
        wanted_add_tab(b)->is_preview = true;
        SessionTab *last = wanted_add_tab(c);
        last->is_preview = true;
        last->is_active = is_last_active;
        wanted_add_tab(b)->is_preview = true;
        wanted_write();
        String text = test_file_bytes(&files, session_file());
        CHECK(string_find(text, string_literal("preview = true\n"), 0) != INVALID_OFFSET);
        uint32_t preview_position = is_last_active ? 2 : 1;
        // The second start has what the first one left: one preview tab.
        for (uint32_t start = 0; start < 2; start += 1) {
            app_begin_again(900, 400, 2.0f, nullptr, 0);
            app_run_until_idle(&app);
            CHECK(message_is("") && app.project_count == 1 && project_tab_count(0) == 3 && used_document_count() == 3);
            CHECK(string_equals(tab_path(0, 0), a) && string_equals(tab_path(0, 1), b) && string_equals(tab_path(0, 2), c));
            for (uint32_t position = 0; position < 3; position += 1) {
                CHECK(tab_at(0, position)->is_preview == (position == preview_position));
            }
            CHECK(active_file_is(is_last_active ? "c.txt" : "a.txt"));
            Model model;
            model_take(&model);
            session_pass_delay();
            app_end();
            CHECK(session_file_is(&model));
        }
    }
}

// Stands for a device that never ends, without a link to one: the application writes where its
// session file is, and nothing it could do there may reach a device of the system. A pipe of
// the test, which a thread of the test keeps full for as long as anybody reads it.
struct EndlessPipe {
    String path;
    int32_t descriptor;
    pthread_t thread;
    std::atomic<bool> should_stop;
    std::atomic<bool> is_full;
    std::atomic<uint64_t> written_size;
    uint64_t full_size;   // what the pipe held when it was full for the first time
};

static void *endless_pipe_run(void *argument) {
    EndlessPipe *pipe = (EndlessPipe *)argument;
    static const uint8_t zeros[4096] = {};
    while (!pipe->should_stop.load()) {
        ssize_t size = write(pipe->descriptor, zeros, sizeof(zeros));
        if (size > 0) pipe->written_size.fetch_add((uint64_t)size);
        if (size <= 0) {
            pipe->is_full.store(true);
            usleep(1000);
        }
    }
    return nullptr;
}

static void endless_pipe_begin(EndlessPipe *pipe, String path) {
    pipe->path = path;
    pipe->should_stop.store(false);
    pipe->is_full.store(false);
    pipe->written_size.store(0);
    CHECK(mkfifo(test_c_string(path), 0600) == 0);
    // Open for both directions, the pipe never reports its end to a reader and never waits for one.
    pipe->descriptor = open(test_c_string(path), O_RDWR | O_NONBLOCK | O_NOFOLLOW);
    CHECK(pipe->descriptor >= 0);
    CHECK(pthread_create(&pipe->thread, nullptr, endless_pipe_run, pipe) == 0);
    uint64_t start = time_now_nanoseconds();
    while (!pipe->is_full.load() && test_seconds_since(start) < TEST_PATIENCE_SECONDS) usleep(1000);
    CHECK(pipe->is_full.load());
    pipe->full_size = pipe->written_size.load();
}

static void endless_pipe_end(EndlessPipe *pipe) {
    pipe->should_stop.store(true);
    pthread_join(pipe->thread, nullptr);
    close(pipe->descriptor);
    unlink(test_c_string(pipe->path));
}

// The session file is a pipe, a link to itself, a link to a pipe that never ends, a file that
// may not be read, a link to nothing: the start does not wait and restores nothing, says so
// where there was something to read, and the editor works. The first write of the session sets
// aside what was not used, as it is, and the next start has a session.
static void test_session_file_that_is_no_file() {
    String directory = make_directory("no session");
    String paths[] = {make_file(directory, "file.txt", make_lines("file", 20))};
    const char *session_path = test_c_string(session_file());
    const char *unused_path = test_c_string(test_user_path(&files, "state/session.unused"));
    String linked = test_user_path(&files, "state/linked");
    for (uint32_t round = 0; round < 5; round += 1) {
        app_forget_last_run();
        unlink(test_c_string(linked));
        mkdir(test_c_string(test_user_path(&files, "state")), 0700);
        if (round == 0) CHECK(mkfifo(session_path, 0600) == 0);
        if (round == 1) CHECK(symlink("session", session_path) == 0);
        EndlessPipe endless_pipe = {};
        if (round == 2) {
            endless_pipe_begin(&endless_pipe, test_path(&files, "endless pipe"));
            CHECK(symlink(test_c_string(endless_pipe.path), session_path) == 0);
        }
        if (round == 3)
            CHECK(test_file_write(session_file(), string_literal("unreadable\n")) && chmod(session_path, 0) == 0);
        if (round == 4) CHECK(symlink("linked", session_path) == 0);
        app_begin_again(900, 400, 2.0f, paths, 1);
        CHECK(app.project_count == 1 && app.projects[0].tab_count == 1 && active_file_is("file.txt"));
        if (round == 0 || round == 2) CHECK(message_is("the session file was not read: it is not a regular file"));
        if (round == 1) CHECK(message_is("the session file was not read: the system reported an error"));
        if (round == 3) CHECK(message_is("the session file was not read: permission denied"));
        if (round == 4) CHECK(message_is(""));
        struct stat status = {};
        CHECK(run("key Down\nkey Down\nwait"));
        session_pass_delay();
        CHECK(message_is(""));
        Model model;
        model_take(&model);
        app_end();
        if (round < 4) {
            CHECK(lstat(unused_path, &status) == 0);
            if (round == 0) CHECK(S_ISFIFO(status.st_mode));
            if (round == 1 || round == 2) CHECK(S_ISLNK(status.st_mode));
            if (round == 3) CHECK(S_ISREG(status.st_mode) && (status.st_mode & 0777) == 0 && status.st_size == 11);
            CHECK(lstat(session_path, &status) == 0 && S_ISREG(status.st_mode) && (status.st_mode & 0600) == 0600);
        } else {
            // A link to nothing is no session file yet: the write goes where the link leads.
            CHECK(lstat(unused_path, &status) != 0 && lstat(session_path, &status) == 0 && S_ISLNK(status.st_mode));
            CHECK(lstat(test_c_string(linked), &status) == 0 && S_ISREG(status.st_mode));
        }
        CHECK(session_file_is(&model));
        app_begin_again(900, 400, 2.0f, nullptr, 0);
        app_run_until_idle(&app);
        Model restored;
        model_take(&restored);
        CHECK(message_is("") && active_file_is("file.txt") && models_equal(&model, &restored));
        CHECK(restored.tab_count == 1 && restored.tabs[0].positions.selections[0].caret_line == 2);
        app_end();
        if (round == 2) {
            // Nothing was read from the pipe: it was full before the start and took no byte since.
            endless_pipe_end(&endless_pipe);
            CHECK(endless_pipe.full_size > 0 && endless_pipe.written_size.load() == endless_pipe.full_size);
        }
    }
    unlink(test_c_string(linked));
    app_forget_last_run();
}

int main() {
    app_tests_begin();
    test_damage_at_every_byte();
    test_paths_that_are_no_files();
    test_session_file_that_is_no_file();
    test_projects_and_tabs_named_twice();
    test_preview_tab_named_twice();
    test_positions_the_file_does_not_have();
    test_more_than_the_tables_hold();
    test_use_sequence_at_its_limit();
    test_files_end(&files);
    return test_finish("app_session_files");
}
