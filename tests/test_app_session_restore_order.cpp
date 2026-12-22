#include "app/session_internal.h"
#include "test_app_session_fixture.h"

// The order of a restore against a model. Sessions of 1 to 16 projects with tabs shared out at
// random, a random active tab in each project and a random active project (fixed seeds). The
// oracle is the session that was written down: whatever frame of its restore a session is written
// in, and whatever start comes after that, every project has every tab at its place.

constexpr uint32_t DIRECTORY_COUNT = SESSION_PROJECT_LIMIT;
constexpr uint32_t POOL_FILE_COUNT = APP_DOCUMENT_LIMIT;
constexpr uint32_t FILE_LINE_COUNT = 12;
static String directories[DIRECTORY_COUNT];
static String pool_paths[POOL_FILE_COUNT];
// Files that no session of this test names: what the user opens meanwhile.
constexpr uint32_t EXTRA_FILE_COUNT = 8;
static String extra_paths[EXTRA_FILE_COUNT];
static uint64_t random_state;
// Under Guard Malloc a process gets through about a hundred starts with 256 documents before the
// system finds no room for another arena, so the guarded run takes every fourth seed and frame.
static uint32_t stride;

static uint32_t random_below(uint32_t limit) {
    random_state ^= random_state << 13;
    random_state ^= random_state >> 7;
    random_state ^= random_state << 17;
    return (uint32_t)((random_state >> 11) % limit);
}

static void make_pool() {
    for (uint32_t index = 0; index < DIRECTORY_COUNT; index += 1) {
        char name[32];
        snprintf(name, sizeof(name), "project %02u", index);
        directories[index] = make_directory(name);
    }
    for (uint32_t index = 0; index < POOL_FILE_COUNT; index += 1) {
        char name[32];
        snprintf(name, sizeof(name), "f%03u.txt", index);
        pool_paths[index] = make_file(directories[index % DIRECTORY_COUNT], name, make_lines(name, FILE_LINE_COUNT));
    }
    for (uint32_t index = 0; index < EXTRA_FILE_COUNT; index += 1) {
        char name[32];
        snprintf(name, sizeof(name), "extra %u.txt", index);
        extra_paths[index] = make_file(directories[index], name, make_lines(name, FILE_LINE_COUNT));
    }
}

static uint32_t pool_file_of(String path) {
    for (uint32_t index = 0; index < POOL_FILE_COUNT; index += 1) {
        if (string_equals(pool_paths[index], path)) return index;
    }
    return INVALID_INDEX;
}

// A session of `project_count` projects and `tab_count` tabs, or as many as fit. A project never
// shows a file twice; with `is_sharing` two projects may show the same file, which then is one
// document, and without it every tab has a document of its own, which takes a job to load.
static void want_session(uint64_t seed, uint32_t project_count, uint32_t tab_count, bool is_sharing) {
    random_state = seed * 0x9E3779B97F4A7C15ull + 1;
    tab_count =
        minimum(tab_count, is_sharing ? minimum(project_count * POOL_FILE_COUNT, SESSION_TAB_LIMIT) : POOL_FILE_COUNT);
    wanted_begin();
    uint32_t directory_order[DIRECTORY_COUNT];
    for (uint32_t index = 0; index < DIRECTORY_COUNT; index += 1) directory_order[index] = index;
    for (uint32_t index = DIRECTORY_COUNT - 1; index > 0; index -= 1) {
        uint32_t other = random_below(index + 1);
        uint32_t taken = directory_order[index];
        directory_order[index] = directory_order[other];
        directory_order[other] = taken;
    }
    uint32_t tab_counts[DIRECTORY_COUNT] = {};
    for (uint32_t index = 0; index < tab_count; index += 1) {
        uint32_t project = random_below(project_count);
        while (tab_counts[project] == POOL_FILE_COUNT) project = (project + 1) % project_count;
        tab_counts[project] += 1;
    }
    uint32_t active_project = random_below(project_count);
    uint32_t file_order[POOL_FILE_COUNT];
    uint32_t dealt_count = 0;
    for (uint32_t index = 0; index < POOL_FILE_COUNT; index += 1) file_order[index] = index;
    for (uint32_t project = 0; project < project_count; project += 1) {
        wanted_add_project(directories[directory_order[project]])->is_active = project == active_project;
        if (is_sharing) dealt_count = 0;
        uint32_t active_tab = tab_counts[project] > 0 ? random_below(tab_counts[project]) : 0;
        for (uint32_t index = 0; index < tab_counts[project]; index += 1) {
            uint32_t other = dealt_count + random_below(POOL_FILE_COUNT - dealt_count);
            uint32_t file = file_order[other];
            file_order[other] = file_order[dealt_count];
            file_order[dealt_count] = file;
            dealt_count += 1;
            SessionTab *tab = wanted_add_tab(pool_paths[file]);
            tab->is_active = index == active_tab;
            wanted_set_caret(tab, file % FILE_LINE_COUNT, file % 5);
        }
    }
    wanted_write();
}

// The next start of the same user up to its first frame, which is not run.
static void start_application(const String *paths, uint32_t path_count) {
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
}

static void run_one_frame() {
    PlatformEvent events[16];
    uint32_t next_tab = app.session.restore_next_tab;
    uint32_t event_count = platform_wait_events(events, 16, 0.0);
    app_run_frame(&app, events, event_count);
    // A frame that could open nothing waits for a job to end: the worker gets its turn.
    if (app.session.is_restore_running && app.session.restore_next_tab == next_tab) usleep(200);
}

// Whether `content` holds the projects and tabs of `expected`: paths, order, what is active, and
// with `with_positions` the positions of every tab.
static bool contents_equal(const SessionContent *expected, const SessionContent *content, bool with_positions) {
    if (content->project_count != expected->project_count || content->tab_count != expected->tab_count) {
        fprintf(stderr, "%u projects and %u tabs, expected %u and %u\n", content->project_count, content->tab_count,
                expected->project_count, expected->tab_count);
        return false;
    }
    for (uint32_t index = 0; index < expected->project_count; index += 1) {
        const SessionProject *project = &expected->projects[index];
        const SessionProject *kept = &content->projects[index];
        if (string_equals(project->path, kept->path) && project->is_active == kept->is_active &&
            project->first_tab == kept->first_tab && project->tab_count == kept->tab_count) {
            continue;
        }
        fprintf(stderr, "project %u: %u tabs from %u active %d, expected %u from %u active %d\n", index, kept->tab_count,
                kept->first_tab, kept->is_active, project->tab_count, project->first_tab, project->is_active);
        return false;
    }
    for (uint32_t index = 0; index < expected->tab_count; index += 1) {
        const SessionTab *tab = &expected->tabs[index];
        const SessionTab *kept = &content->tabs[index];
        bool is_same = string_equals(tab->path, kept->path) && tab->is_active == kept->is_active &&
                       (!with_positions || positions_equal(&tab->positions, &kept->positions));
        if (is_same) continue;
        fprintf(stderr, "tab %u: file %u active %d, expected file %u active %d\n", index, pool_file_of(kept->path),
                kept->is_active, pool_file_of(tab->path), tab->is_active);
        return false;
    }
    return true;
}

static bool content_is_wanted(const SessionContent *content, bool with_positions) {
    return contents_equal(&wanted, content, with_positions);
}

// What a write of the session would hold right now.
static bool gathered_is_wanted() {
    uint64_t used_size = files.arena.used_size;
    SessionContent content = {};
    bool is_wanted = session_content_gather(&app, &files.arena, &content) && content_is_wanted(&content, true);
    arena_rewind(&files.arena, used_size);
    return is_wanted;
}

static bool session_file_is_wanted() {
    uint64_t used_size = files.arena.used_size;
    SessionContent content = {};
    bool is_wanted = session_read(&content) && content_is_wanted(&content, true);
    arena_rewind(&files.arena, used_size);
    return is_wanted;
}

// Whether the application has the projects and tabs of `content`, in its order and, with
// `with_active_tabs`, with the same tab active in every project.
static bool application_has(const SessionContent *content, bool with_active_tabs) {
    if (app.project_count != content->project_count) {
        fprintf(stderr, "%u projects, expected %u\n", app.project_count, content->project_count);
        return false;
    }
    for (uint32_t position = 0; position < content->project_count; position += 1) {
        const SessionProject *kept = &content->projects[position];
        uint32_t project_index = app.project_order[position];
        const Project *project = &app.projects[project_index];
        bool is_same = string_equals(project_path(&app, project_index), kept->path) &&
                       (app.active_project_index == project_index) == kept->is_active &&
                       project->tab_count == kept->tab_count;
        if (!is_same) {
            fprintf(stderr, "project %u: %u tabs active %d, expected %u active %d\n", position, project->tab_count,
                    app.active_project_index == project_index, kept->tab_count, kept->is_active);
            return false;
        }
        for (uint32_t index = 0; index < kept->tab_count; index += 1) {
            const SessionTab *tab = &content->tabs[kept->first_tab + index];
            bool is_active = project->active_tab_position == index;
            bool is_same_tab = string_equals(tab_path(position, index), tab->path);
            if (is_same_tab && (!with_active_tabs || is_active == tab->is_active)) continue;
            fprintf(stderr, "project %u tab %u: file %u active %d, expected file %u active %d\n", position, index,
                    pool_file_of(tab_path(position, index)), is_active, pool_file_of(tab->path), tab->is_active);
            return false;
        }
    }
    return true;
}

static bool application_is(const SessionContent *content) {
    return application_has(content, true);
}

// The active tab of the active project of `wanted` is a tab of the application, active, and its
// document is loaded or being loaded.
static bool active_tab_is_first() {
    const SessionProject *active = nullptr;
    for (uint32_t index = 0; index < wanted.project_count; index += 1) {
        if (wanted.projects[index].is_active) active = &wanted.projects[index];
    }
    if (active == nullptr || active->tab_count == 0) return true;
    String path = {};
    for (uint32_t index = 0; index < active->tab_count; index += 1) {
        if (wanted.tabs[active->first_tab + index].is_active) path = wanted.tabs[active->first_tab + index].path;
    }
    uint32_t tab_index = app_active_tab(&app);
    if (tab_index == INVALID_INDEX || app.active_project_index == INVALID_INDEX) return false;
    if (!string_equals(project_path(&app, app.active_project_index), active->path)) return false;
    const AppDocument *entry = &app.documents[app.tabs[tab_index].document_index];
    return string_equals({entry->path, entry->path_size}, path) &&
           (entry->is_loaded || entry->load_job_index != INVALID_INDEX);
}

// Runs the restore to its end and counts its frames; in every one of them the session that a
// write would hold is the wanted one.
static uint32_t restore_and_compare(const char *message) {
    uint32_t frame_count = 0;
    uint32_t wrong_frame_count = gathered_is_wanted() ? 0 : 1;
    uint64_t start = time_now_nanoseconds();
    while (app.session.is_restore_running && test_seconds_since(start) < TEST_PATIENCE_SECONDS) {
        run_one_frame();
        frame_count += 1;
        wrong_frame_count += gathered_is_wanted() ? 0 : 1;
    }
    CHECK(wrong_frame_count == 0 && !app.session.is_restore_running);
    app_run_until_idle(&app);
    CHECK(gathered_is_wanted() && application_is(&wanted) && message_is(message));
    return frame_count;
}

// Starts with the session `wanted`, runs `frame_count` frames of the restore and ends as a quit
// in that frame does: the session that is left is the wanted one.
static void end_in_frame(uint32_t frame_count) {
    start_application(nullptr, 0);
    for (uint32_t frame = 0; frame < frame_count; frame += 1) run_one_frame();
    app_end();
    CHECK(session_file_is_wanted());
}

static void test_random_sessions() {
    // Many tabs, so that tabs wait: a session written in every frame, and a start from each.
    for (uint32_t seed = 1; seed <= 2; seed += stride) {
        want_session(seed, seed == 1 ? 16 : 3, 256, false);
        start_application(nullptr, 0);
        CHECK(app.session.is_restore_running && active_tab_is_first());
        run_one_frame();
        CHECK(app.drawn_frame_count == 1 && active_tab_is_first());
        uint32_t frame_count = 1 + restore_and_compare("");
        app_end();
        CHECK(session_file_is_wanted() && frame_count > 3);
        for (uint32_t frame = 0; frame < frame_count; frame += stride) {
            end_in_frame(frame);
            // The start after it restores what the one before would have restored.
            if (frame % 8 != 0) continue;
            app_begin_again(1400, 500, 1.0f, nullptr, 0);
            CHECK(application_is(&wanted) && message_is(""));
            app_end();
            CHECK(session_file_is_wanted());
        }
    }
    // Any shape: one frame of each is chosen for the end.
    for (uint32_t seed = 10; seed < 50; seed += stride) {
        random_state = seed;
        uint32_t project_count = 1 + random_below(DIRECTORY_COUNT);
        uint32_t kind = random_below(4);
        uint32_t tab_count = kind == 0 ? random_below(40) : (kind == 1 ? 257 + random_below(400) : random_below(257));
        uint32_t end_frame = random_below(8);
        want_session(seed, project_count, tab_count, kind != 2);
        start_application(nullptr, 0);
        CHECK(active_tab_is_first());
        run_one_frame();
        CHECK(active_tab_is_first());
        restore_and_compare("");
        app_end();
        CHECK(session_file_is_wanted());
        end_in_frame(end_frame);
        app_begin_again(1400, 500, 1.0f, nullptr, 0);
        CHECK(application_is(&wanted) && message_is(""));
        app_end();
        CHECK(session_file_is_wanted());
    }
}

static bool is_tab_dropped[SESSION_TAB_LIMIT];
static bool is_project_dropped[SESSION_PROJECT_LIMIT];

// Takes the marked tabs and projects out of `wanted`, as a restore that does not find them leaves
// the session: a project that lost its active tab has its first tab active, and without an active
// project the last one is.
static void wanted_drop() {
    uint32_t project_count = 0;
    uint32_t tab_count = 0;
    bool has_active_project = false;
    for (uint32_t index = 0; index < wanted.project_count; index += 1) {
        SessionProject project = wanted_projects[index];
        uint32_t first_tab = tab_count;
        bool has_active_tab = false;
        for (uint32_t tab = 0; tab < project.tab_count; tab += 1) {
            uint32_t position = project.first_tab + tab;
            if (is_project_dropped[index] || is_tab_dropped[position]) continue;
            wanted_tabs[tab_count] = wanted_tabs[position];
            has_active_tab = has_active_tab || wanted_tabs[tab_count].is_active;
            tab_count += 1;
        }
        if (is_project_dropped[index]) continue;
        project.first_tab = first_tab;
        project.tab_count = tab_count - first_tab;
        if (!has_active_tab && project.tab_count > 0) wanted_tabs[first_tab].is_active = true;
        has_active_project = has_active_project || project.is_active;
        wanted_projects[project_count] = project;
        project_count += 1;
    }
    wanted.project_count = project_count;
    wanted.tab_count = tab_count;
    if (!has_active_project && project_count > 0) wanted_projects[project_count - 1].is_active = true;
    memset(is_tab_dropped, 0, sizeof(is_tab_dropped));
    memset(is_project_dropped, 0, sizeof(is_project_dropped));
}

static uint32_t wanted_active_project() {
    uint32_t active = INVALID_INDEX;
    for (uint32_t index = 0; index < wanted.project_count; index += 1) {
        if (wanted.projects[index].is_active) active = index;
    }
    return active;
}

// Makes the tab `tab` of the project `project` its only active one and that project the active
// one, and writes the session again.
static uint32_t wanted_set_active(uint32_t project, uint32_t tab) {
    for (uint32_t index = 0; index < wanted.project_count; index += 1) wanted_projects[index].is_active = index == project;
    const SessionProject *kept = &wanted.projects[project];
    for (uint32_t index = 0; index < kept->tab_count; index += 1)
        wanted_tabs[kept->first_tab + index].is_active = index == tab;
    wanted_write();
    return kept->first_tab + tab;
}

// The active tab of the active project names a file that is gone, or a directory: the project has
// its other tabs in their order with the first one active, as before, and the restore says so.
static void test_active_tab_is_gone() {
    for (uint32_t kind = 0; kind < 2; kind += 1) {
        want_session(200 + kind, 1 + kind, 256, false);
        uint32_t project = kind;
        uint32_t tab = wanted_set_active(project, kind == 0 ? 240 : wanted.projects[project].tab_count - 1);
        String path = wanted.tabs[tab].path;
        CHECK(unlink(test_c_string(path)) == 0);
        if (kind == 1) CHECK(mkdir(test_c_string(path), 0755) == 0);
        is_tab_dropped[tab] = true;
        wanted_drop();
        start_application(nullptr, 0);
        CHECK(app.session.is_restore_running && active_tab_is_first());
        run_one_frame();
        CHECK(active_tab_is_first());
        StringBuilder message = string_builder_create(512, &files.arena);
        string_builder_append(&message, string_literal("restored without: 1 file gone ("));
        string_builder_append(&message, path_file_name(path));
        string_builder_append(&message, string_literal(")"));
        string_builder_append_byte(&message, 0);
        restore_and_compare((const char *)message.data);
        app_end();
        CHECK(session_file_is_wanted());
        if (kind == 1) CHECK(rmdir(test_c_string(path)) == 0);
        CHECK(test_file_write(path, make_lines("again", FILE_LINE_COUNT)));
    }
}

// The file of the active tab of the active project cannot be loaded: it is too large, or may not
// be read. Its tab is closed when the job has found that out, while tabs that the file has in
// front of it still wait: the project has its other tabs in the order of the file all the same.
static void test_active_tab_cannot_be_loaded() {
    for (uint32_t kind = 0; kind < 2; kind += 1) {
        want_session(210 + kind, 1, 256, false);
        uint32_t tab = wanted_set_active(0, 250);
        String path = wanted.tabs[tab].path;
        uint64_t used_size = files.arena.used_size;
        if (kind == 0) CHECK(truncate(test_c_string(path), (off_t)DOCUMENT_FILE_SIZE_LIMIT + 1) == 0);
        if (kind == 1) CHECK(chmod(test_c_string(path), 0) == 0);
        start_application(nullptr, 0);
        CHECK(app.session.is_restore_running && app.session.restore_next_tab < 250);
        is_tab_dropped[tab] = true;
        wanted_drop();
        uint64_t start = time_now_nanoseconds();
        // From the frame that closed the tab on, a write of the session holds what the end has.
        SessionContent predicted = {};
        bool has_prediction = false;
        uint32_t wrong_frame_count = 0;
        while (app.session.is_restore_running && test_seconds_since(start) < TEST_PATIENCE_SECONDS) {
            run_one_frame();
            if (project_tab_count(0) > 0 && pool_file_of(tab_path(0, 0)) == INVALID_INDEX) continue;
            bool is_closed = app_document_find(&app, path) == INVALID_INDEX;
            if (is_closed && !has_prediction) {
                has_prediction = session_content_gather(&app, &files.arena, &predicted);
            } else if (is_closed) {
                uint64_t frame_used_size = files.arena.used_size;
                SessionContent content = {};
                bool is_same =
                    session_content_gather(&app, &files.arena, &content) && contents_equal(&predicted, &content, false);
                wrong_frame_count += is_same ? 0 : 1;
                arena_rewind(&files.arena, frame_used_size);
            }
        }
        app_run_until_idle(&app);
        CHECK(!app.session.is_restore_running && wrong_frame_count == 0);
        CHECK(application_has(&wanted, false) &&
              message_is_naming("restored without: 1 file that cannot be loaded (<name>)", &path, 1));
        if (has_prediction) CHECK(application_is(&predicted));
        app_end();
        SessionContent content = {};
        CHECK(session_read(&content) && content.tab_count == wanted.tab_count);
        bool is_in_order = content.tab_count == wanted.tab_count;
        for (uint32_t index = 0; index < wanted.tab_count && is_in_order; index += 1) {
            is_in_order = string_equals(content.tabs[index].path, wanted.tabs[index].path);
        }
        CHECK(is_in_order);
        arena_rewind(&files.arena, used_size);
        if (kind == 0) CHECK(truncate(test_c_string(path), 0) == 0);
        if (kind == 1) CHECK(chmod(test_c_string(path), 0644) == 0);
        CHECK(test_file_write(path, make_lines("again", FILE_LINE_COUNT)));
    }
}

// The directory of the active project is gone, or the file calls no project active: the project
// that is shown then is the last one of the file, and it is the one whose active tab is opened
// first.
static void test_no_active_project() {
    for (uint32_t kind = 0; kind < 2; kind += 1) {
        String lone_directory = make_directory(kind == 0 ? "lone project" : "another lone project");
        String lone_path = make_file(lone_directory, "lone.txt", make_lines("lone", FILE_LINE_COUNT));
        wanted_begin();
        wanted_add_project(lone_directory)->is_active = kind == 0;
        wanted_add_tab(lone_path)->is_active = true;
        uint32_t tab_counts[2] = {120, 125};
        uint32_t file = 0;
        for (uint32_t project = 0; project < 2; project += 1) {
            wanted_add_project(directories[project]);
            for (uint32_t index = 0; index < tab_counts[project]; index += 1) {
                SessionTab *tab = wanted_add_tab(pool_paths[file]);
                tab->is_active = index == tab_counts[project] - 10;
                wanted_set_caret(tab, file % FILE_LINE_COUNT, file % 5);
                file += 1;
            }
        }
        wanted_write();
        String gone_directory = join(files.directory, "gone project");
        if (kind == 0) CHECK(rename(test_c_string(lone_directory), test_c_string(gone_directory)) == 0);
        is_project_dropped[0] = kind == 0;
        wanted_drop();
        CHECK(wanted_active_project() == wanted.project_count - 1);
        start_application(nullptr, 0);
        CHECK(app.session.is_restore_running);
        CHECK(active_tab_is_first());
        run_one_frame();
        CHECK(active_tab_is_first());
        restore_and_compare(kind == 0 ? "restored without: 1 project gone" : "");
        app_end();
        CHECK(session_file_is_wanted());
        if (kind == 0) CHECK(rename(test_c_string(gone_directory), test_c_string(lone_directory)) == 0);
    }
}

// A quit request in any frame of a restore quits at once, as nothing is unsaved, and leaves the
// session as it was.
static void test_quit_request_while_tabs_wait() {
    want_session(230, 5, 256, false);
    bool was_restore_running = true;
    for (uint32_t frame_count = 0; was_restore_running && frame_count < 200; frame_count += stride) {
        start_application(nullptr, 0);
        for (uint32_t frame = 0; frame < frame_count; frame += 1) run_one_frame();
        was_restore_running = app.session.is_restore_running;
        PlatformEvent quit = {};
        quit.kind = PlatformEventKind::QuitRequest;
        app_run_frame(&app, &quit, 1);
        CHECK(app.should_quit);
        app_end();
        CHECK(session_file_is_wanted());
    }
    CHECK(!was_restore_running);
}

// A file with a place on the command line, on top of a session whose tabs still wait: its tab is
// the active one of the active project and has that place, whether the session has it as a tab
// that waits, as one that is open, or not at all; and the project has every tab of the session
// once.
static void test_command_line_on_top() {
    constexpr uint32_t TAB_COUNT = 244;
    String directory = make_directory("one project");
    String paths[TAB_COUNT + 1];
    for (uint32_t index = 0; index < TAB_COUNT + 1; index += 1) {
        char name[32];
        snprintf(name, sizeof(name), "one %03u.txt", index);
        paths[index] = make_file(directory, name, make_lines(name, FILE_LINE_COUNT));
    }
    for (uint32_t kind = 0; kind < 3; kind += 1) {
        wanted_begin();
        wanted_add_project(directory)->is_active = true;
        for (uint32_t index = 0; index < TAB_COUNT; index += 1) {
            SessionTab *tab = wanted_add_tab(paths[index]);
            tab->is_active = index == 5;
            wanted_set_caret(tab, 1, 1);
        }
        wanted_write();
        // The last tab of the file is opened last and waits; the active tab is open.
        String file_path = paths[kind == 0 ? TAB_COUNT - 1 : (kind == 1 ? 5 : TAB_COUNT)];
        uint8_t argument_bytes[4096];
        StringBuilder argument = {argument_bytes, 0, sizeof(argument_bytes), false};
        string_builder_append(&argument, file_path);
        string_builder_append(&argument, string_literal(":7:3"));
        String path = string_builder_string(&argument);
        start_application(&path, 1);
        CHECK(app.session.is_restore_running && app.project_count == 1);
        uint64_t start = time_now_nanoseconds();
        while (app.session.is_restore_running && test_seconds_since(start) < TEST_PATIENCE_SECONDS) run_one_frame();
        app_run_until_idle(&app);
        uint32_t tab_index = app_active_tab(&app);
        CHECK(tab_index != INVALID_INDEX && message_is("") && app.project_count == 1);
        if (tab_index == INVALID_INDEX) {
            app_end();
            continue;
        }
        const Tab *tab = &app.tabs[tab_index];
        CHECK(string_equals(app_document_path(&app, tab->document_index), file_path));
        const Document *document = &app.documents[tab->document_index].document;
        uint64_t caret_offset = tab->view.selections.items[tab->view.main_selection_index].caret_offset;
        CHECK(tab->view.selections.count == 1 && caret_offset == document_line_range(document, 6).start_offset + 2);
        uint32_t found_count = 0;
        for (uint32_t index = 0; index < TAB_COUNT; index += 1) {
            for (uint32_t position = 0; position < project_tab_count(0); position += 1) {
                found_count += string_equals(tab_path(0, position), paths[index]) ? 1 : 0;
            }
        }
        CHECK(found_count == TAB_COUNT && project_tab_count(0) == TAB_COUNT + (kind == 2 ? 1 : 0));
        app_end();
    }
}

// What the user does at one moment of a restore: closes or chooses a tab, opens a file, chooses or
// closes a project.
static void act_as_user() {
    uint32_t kind = random_below(6);
    uint32_t project_index = app.project_order[random_below(app.project_count)];
    const Project *project = &app.projects[project_index];
    uint32_t tab_index = project->tab_count > 0 ? project->tab_indices[random_below(project->tab_count)] : INVALID_INDEX;
    if (kind == 0 && app_active_tab(&app) != INVALID_INDEX) {
        tab_destroy(&app, app_active_tab(&app));
    } else if (kind == 1 && tab_index != INVALID_INDEX) {
        tab_destroy(&app, tab_index);
    } else if (kind == 2 && tab_index != INVALID_INDEX) {
        tab_select(&app, tab_index);
    } else if (kind == 3) {
        CHECK(app_open_path(&app, extra_paths[random_below(EXTRA_FILE_COUNT)]));
    } else if (kind == 4) {
        project_select(&app, project_index);
    } else if (kind == 5 && app.project_count > 1) {
        project_destroy(&app, project_index);
    }
}

// The user acts while tabs of the session wait. What a write of the session holds from then on is
// what the application has when the restore is over: no tab that waited is lost, comes twice or
// changes its place.
static void test_user_acts_while_tabs_wait() {
    for (uint32_t seed = 300; seed < 340; seed += stride) {
        random_state = seed;
        uint32_t project_count = 1 + random_below(3);
        want_session(seed, project_count, POOL_FILE_COUNT - EXTRA_FILE_COUNT, false);
        // A third of the sessions have their active tab near the end of the largest project.
        if (seed % 3 == 0) {
            uint32_t largest = 0;
            for (uint32_t index = 1; index < project_count; index += 1) {
                if (wanted.projects[index].tab_count > wanted.projects[largest].tab_count) largest = index;
            }
            wanted_set_active(largest, wanted.projects[largest].tab_count - 1 - random_below(3));
        }
        random_state = seed * 77 + 5;
        uint64_t used_size = files.arena.used_size;
        start_application(nullptr, 0);
        uint32_t action_count = 1 + random_below(3);
        for (uint32_t action = 0; action < action_count; action += 1) {
            uint32_t frame_count = random_below(3);
            for (uint32_t frame = 0; frame < frame_count; frame += 1) run_one_frame();
            act_as_user();
        }
        SessionContent predicted = {};
        CHECK(session_content_gather(&app, &files.arena, &predicted));
        uint32_t wrong_frame_count = 0;
        uint64_t start = time_now_nanoseconds();
        while (app.session.is_restore_running && test_seconds_since(start) < TEST_PATIENCE_SECONDS) {
            run_one_frame();
            uint64_t frame_used_size = files.arena.used_size;
            SessionContent content = {};
            bool is_same =
                session_content_gather(&app, &files.arena, &content) && contents_equal(&predicted, &content, false);
            wrong_frame_count += is_same ? 0 : 1;
            arena_rewind(&files.arena, frame_used_size);
        }
        app_run_until_idle(&app);
        CHECK(!app.session.is_restore_running && wrong_frame_count == 0);
        bool is_predicted = application_is(&predicted);
        CHECK(is_predicted);
        if (!is_predicted || wrong_frame_count > 0) fprintf(stderr, "seed %u\n", seed);
        app_end();
        SessionContent content = {};
        CHECK(session_read(&content) && contents_equal(&predicted, &content, false));
        arena_rewind(&files.arena, used_size);
    }
}

int main() {
    app_tests_begin();
    stride = memory_is_guarded() ? 4 : 1;
    make_pool();
    test_random_sessions();
    test_active_tab_is_gone();
    test_active_tab_cannot_be_loaded();
    test_no_active_project();
    test_quit_request_while_tabs_wait();
    test_command_line_on_top();
    test_user_acts_while_tabs_wait();
    test_files_end(&files);
    return test_finish("app_session_restore_order");
}
