#include <mach-o/dyld.h>
#include <sys/clonefile.h>
#include <time.h>

#include "app/session_internal.h"
#include "test_app_session_fixture.h"

// The limits of the session and input that is out of the ordinary: the largest session, paths at
// the limits of the file system, session files that are huge or damaged, a state directory that
// cannot be written, two editors at once, a quit during a write, files of a gigabyte.

static String numbered_name(const char *prefix, uint32_t number) {
    StringBuilder name = string_builder_create(64, &files.arena);
    string_builder_append(&name, string_from_c_string(prefix));
    string_builder_append_uint64(&name, number);
    return string_builder_string(&name);
}

// Starts the application again and draws its first frame. `first_frame_milliseconds` is what the
// clock tells, which is printed; `processor_milliseconds` (may be null) is the processor time of
// this thread, which is what a CHECK judges: on a busy machine a start that waited for a processor
// or for the disk is not a slow start.
static void begin_again_timed(uint32_t width, uint32_t height, double *first_frame_milliseconds,
                              double *processor_milliseconds) {
    app_require_test_user_directory();
    PlatformOptions platform_options = {};
    platform_options.is_headless = true;
    platform_options.headless_width = width;
    platform_options.headless_height = height;
    platform_options.headless_scale_factor = 2.0f;
    CHECK(platform_create(&platform_options));
    AppOptions options = {};
    options.is_headless = true;
    options.headless_width = width;
    options.headless_height = height;
    options.headless_scale_factor = 2.0f;
    uint64_t start = time_now_nanoseconds();
    uint64_t processor_start = test_thread_time_nanoseconds();
    app_create(&app, &options);
    PlatformEvent events[16];
    uint32_t event_count = platform_wait_events(events, 16, 0.0);
    app_run_frame(&app, events, event_count);
    *first_frame_milliseconds = test_seconds_since(start) * 1000.0;
    if (processor_milliseconds != nullptr) {
        *processor_milliseconds = (double)(test_thread_time_nanoseconds() - processor_start) / 1e6;
    }
    CHECK(app.drawn_frame_count == 1);
}

// SESSION_PROJECT_LIMIT projects and SESSION_TAB_LIMIT tabs, which show APP_DOCUMENT_LIMIT files:
// written, restored and the same. Restoring needs more jobs than are free at once, so the tabs
// arrive over several frames.
static void test_maximum_session() {
    constexpr uint32_t TABS_PER_PROJECT = SESSION_TAB_LIMIT / SESSION_PROJECT_LIMIT;
    static String directories[SESSION_PROJECT_LIMIT];
    static String paths[APP_DOCUMENT_LIMIT];
    for (uint32_t index = 0; index < SESSION_PROJECT_LIMIT; index += 1) {
        directories[index] = make_directory((const char *)numbered_name("maximum project ", index).data);
    }
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 1) {
        const char *name = (const char *)numbered_name("file ", index).data;
        paths[index] = make_file(directories[index % SESSION_PROJECT_LIMIT], name, make_lines(name, 20 + index));
    }
    app_begin(1600, 900, 2.0f, directories, SESSION_PROJECT_LIMIT);
    for (uint32_t project = 0; project < SESSION_PROJECT_LIMIT; project += 1) {
        for (uint32_t index = 0; index < TABS_PER_PROJECT; index += 1) {
            uint32_t file = (project * 16 + index * 5) % APP_DOCUMENT_LIMIT;
            uint32_t tab_index = tab_open(&app, app.project_order[project], paths[file]);
            CHECK(tab_index != INVALID_INDEX);
            if (index % 32 == 31) CHECK(run("wait"));
            if (tab_index != INVALID_INDEX && index % 7 == 3) CHECK(run("wait\nkey Down\nkey Down\nkey Shift+Right"));
        }
    }
    CHECK(run("key Command+5\nkey Control+Tab\nwait"));
    Model model;
    model_take(&model);
    CHECK(model.project_count == SESSION_PROJECT_LIMIT && model.tab_count == SESSION_TAB_LIMIT);

    uint64_t used_size = files.arena.used_size;
    SessionContent content = {};
    String text = {};
    uint32_t left_out_tab_count = 0;
    uint64_t gather_start = time_now_nanoseconds();
    CHECK(session_content_gather(&app, &files.arena, &content));
    double gather_milliseconds = test_seconds_since(gather_start) * 1000.0;
    uint64_t format_start = time_now_nanoseconds();
    CHECK(session_content_format(&content, SESSION_FILE_SIZE_LIMIT, &files.arena, &text, &left_out_tab_count));
    double format_milliseconds = test_seconds_since(format_start) * 1000.0;
    CHECK(left_out_tab_count == 0 && content.tab_count == SESSION_TAB_LIMIT);
    uint64_t write_start = time_now_nanoseconds();
    CHECK(file_write_all(test_path(&files, "session measured"), text) == FileResult::Ok);
    double write_milliseconds = test_seconds_since(write_start) * 1000.0;
    uint64_t text_size = text.size;
    // With what is kept the main loop thread copies the text the file holds: the largest there is.
    uint8_t *largest_text = arena_allocate(&files.arena, SESSION_FILE_SIZE_LIMIT, 1);
    CHECK(largest_text != nullptr);
    memset(largest_text, 'x', SESSION_FILE_SIZE_LIMIT);
    uint64_t copy_start = time_now_nanoseconds();
    CHECK(string_copy({largest_text, SESSION_FILE_SIZE_LIMIT}, &files.arena).data != nullptr);
    double copy_milliseconds = test_seconds_since(copy_start) * 1000.0;
    arena_rewind(&files.arena, used_size);
    app_end();
    CHECK(session_file_is(&model));

    double first_frame_milliseconds = 0.0;
    begin_again_timed(1600, 900, &first_frame_milliseconds, nullptr);
    CHECK(app.session.is_restore_running && app.project_count == SESSION_PROJECT_LIMIT);
    app_run_until_idle(&app);
    CHECK(!app.session.is_restore_running && app.session.restore_pending_position_count == 0);
    CHECK(status_line_message(&app).size == 0);
    Model restored;
    model_take(&restored);
    CHECK(models_equal(&model, &restored));
    if (!models_equal(&model, &restored)) models_print_difference(&model, &restored);
    FileIdentity identity = test_identity(session_file());
    session_pass_delay();
    app_end();
    FileIdentity later_identity = test_identity(session_file());
    CHECK(test_identity_is_exactly(&identity, &later_identity));
    // The same start without a session, to tell what restoring adds.
    app_forget_last_run();
    double empty_first_frame_milliseconds = 0.0;
    begin_again_timed(1600, 900, &empty_first_frame_milliseconds, nullptr);
    app_run_until_idle(&app);
    app_end();
    if (test_is_measuring()) {
        printf("session of %u projects and %u tabs, %llu bytes: copied on the main loop thread in %.3f ms, and a text "
               "of %llu bytes that the file holds in %.3f ms; in the job: text made in %.3f ms, written in %.1f ms; "
               "restored until the first frame in %.1f ms (%.1f ms without a session)\n",
               SESSION_PROJECT_LIMIT, SESSION_TAB_LIMIT, (unsigned long long)text_size, gather_milliseconds,
               (unsigned long long)SESSION_FILE_SIZE_LIMIT, copy_milliseconds, format_milliseconds, write_milliseconds,
               first_frame_milliseconds, empty_first_frame_milliseconds);
    }
}

// A directory whose path has exactly `size` bytes, made of nested directories below `directory`.
static String make_deep_directory(String directory, uint64_t size) {
    StringBuilder path = string_builder_create(size + 1, &files.arena);
    string_builder_append(&path, directory);
    while (path.size < size) {
        uint64_t name_size = minimum<uint64_t>(size - path.size - 1, 200);
        // A rest of one byte would be a separator without a name.
        if (size - path.size - 1 - name_size == 1) name_size -= 1;
        string_builder_append_byte(&path, '/');
        for (uint64_t index = 0; index < name_size; index += 1)
            string_builder_append_byte(&path, (uint8_t)('a' + index % 26));
        path.data[path.size] = 0;
        CHECK(mkdir((const char *)path.data, 0755) == 0);
    }
    path.data[path.size] = 0;
    return string_builder_string(&path);
}

// Paths as long as the system takes them and file names with every byte a name can have come
// back as they were.
static void test_long_and_odd_paths() {
    String directory = make_directory("odd paths");
    // The longest path open() takes has PATH_MAX - 1 bytes.
    String deep_directory = make_deep_directory(directory, PATH_MAX - 1 - 9);
    String longest = make_file(deep_directory, "long.txt", make_lines("long", 30));
    CHECK(longest.size == PATH_MAX - 1);
    // Every byte from 1 to 127 but the separator, in names of 21 bytes.
    static String paths[32];
    uint32_t path_count = 0;
    uint8_t name[64];
    uint32_t name_size = 0;
    for (uint32_t byte = 1; byte < 128; byte += 1) {
        if (byte != '/') name[name_size++] = (uint8_t)byte;
        if (name_size < 21 && byte != 127) continue;
        name[name_size] = 0;
        paths[path_count++] = make_file(directory, (const char *)name, make_lines("odd", 30));
        name_size = 0;
    }
    // Spaces at both ends, a percent sign with digits behind it, the keys of the session file,
    // and code points of two, three and four bytes, composed and decomposed.
    paths[path_count++] = make_file(directory, " spaces at both ends ", make_lines("spaces", 30));
    paths[path_count++] = make_file(directory, "%41%zz%", make_lines("percent", 30));
    paths[path_count++] = make_file(directory, "check = 0000000000000000", make_lines("check", 30));
    paths[path_count++] = make_file(directory, "tab = x\rproject = y", make_lines("keys", 30));
    paths[path_count++] =
        make_file(directory, "\xC3\xA4 a\xCC\x88 \xE2\x82\xAC \xF0\x9F\x98\x80.txt", make_lines("utf8", 30));
    paths[path_count++] = longest;
    // The directory spells its names as it stores them.
    for (uint32_t index = 0; index < path_count; index += 1) {
        CHECK(file_path_resolve(paths[index], &files.arena, &paths[index]) == FileResult::Ok);
    }
    app_begin(1200, 700, 2.0f, paths, path_count);
    CHECK(message_is("") && app.project_count == 1);
    CHECK(run("key Down\nkey Down\nkey Right\nkey Control+Tab\nkey Down\nwait"));
    Model model;
    model_take(&model);
    CHECK(model.tab_count == path_count);
    for (uint32_t index = 0; index < path_count; index += 1) CHECK(string_equals(model.tabs[index].path, paths[index]));
    save_frame("session_odd_paths");
    app_end();
    CHECK(session_file_is(&model));

    app_begin_again(1200, 700, 2.0f, nullptr, 0);
    CHECK(status_line_message(&app).size == 0);
    Model restored;
    model_take(&restored);
    CHECK(models_equal(&model, &restored));
    if (!models_equal(&model, &restored)) models_print_difference(&model, &restored);
    app_end();
}

static void write_sparse_file(String path, uint64_t size) {
    int32_t descriptor = open(test_c_string(path), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    CHECK(descriptor >= 0);
    CHECK(pwrite(descriptor, "version = 1\n", 12, 0) == 12 && ftruncate(descriptor, (off_t)size) == 0);
    close(descriptor);
}

// A session file larger than its limit, of a gigabyte or of one byte too many, is not read: a
// message says so, the editor works, and the next write replaces the file.
static void test_huge_session_file() {
    String directory = make_directory("huge session");
    String path = make_file(directory, "file.txt", make_lines("file", 30));
    uint64_t sizes[] = {1ull << 30, SESSION_FILE_SIZE_LIMIT + 1};
    for (uint32_t round = 0; round < 2; round += 1) {
        app_forget_last_run();
        mkdir(test_c_string(test_user_path(&files, "state")), 0700);
        write_sparse_file(session_file(), sizes[round]);
        double first_frame_milliseconds = 0.0;
        double processor_milliseconds = 0.0;
        begin_again_timed(900, 500, &first_frame_milliseconds, &processor_milliseconds);
        app_run_until_idle(&app);
        CHECK(message_is("the session file is larger than 4 MB and was not used"));
        CHECK(app.status_line.message_kind == MessageKind::Warning && app.project_count == 0);
        if (test_is_measuring()) CHECK(processor_milliseconds < 500.0);
        save_frame("session_file_too_large");
        // Nothing changed, so the file is left alone; then something does.
        session_pass_delay();
        CHECK(test_identity(session_file()).size == sizes[round]);
        CHECK(app_open_path(&app, path) && run("wait\nkey Down\nwait"));
        session_pass_delay();
        Model model;
        model_take(&model);
        CHECK(session_file_is(&model) && test_identity(session_file()).size < 4096);
        app_end();
    }
    // A file of exactly the limit is read; this one holds nothing but its version: a block of
    // zero bytes that does not end, and no last block.
    app_forget_last_run();
    write_sparse_file(session_file(), SESSION_FILE_SIZE_LIMIT);
    app_begin_again(900, 500, 2.0f, nullptr, 0);
    CHECK(message_is("restored without: 2 damaged parts of the session file") && app.project_count == 0);
    app_end();
}

static bool model_has_project(const Model *model, String path) {
    for (uint32_t index = 0; index < model->project_count; index += 1) {
        if (string_equals(model->projects[index].path, path)) return true;
    }
    return false;
}

// Every project and tab of `part` is one of `whole`, in its project.
static bool model_is_part_of(const Model *part, const Model *whole) {
    for (uint32_t index = 0; index < part->project_count; index += 1) {
        const ModelProject *project = &part->projects[index];
        const ModelProject *whole_project = nullptr;
        for (uint32_t other = 0; other < whole->project_count; other += 1) {
            if (string_equals(whole->projects[other].path, project->path)) whole_project = &whole->projects[other];
        }
        if (whole_project == nullptr) return false;
        for (uint32_t tab = 0; tab < project->tab_count; tab += 1) {
            bool is_found = false;
            for (uint32_t other = 0; other < whole_project->tab_count && !is_found; other += 1) {
                is_found = string_equals(part->tabs[project->first_tab + tab].path,
                                         whole->tabs[whole_project->first_tab + other].path);
            }
            if (!is_found) return false;
        }
    }
    return true;
}

// Session files that are cut off, damaged in one byte, filled with random bytes or from another
// version: the application starts, says what it left out, and restores nothing that was not saved.
static void test_damaged_session_files() {
    String first_directory = make_directory("damaged first");
    String second_directory = make_directory("damaged second");
    String paths[] = {
        make_file(first_directory, "a.txt", make_lines("a", 30)),
        make_file(first_directory, "b.txt", make_lines("b", 30)),
        make_file(second_directory, "c.txt", make_lines("c", 30)),
    };
    app_begin(900, 500, 2.0f, paths, 3);
    CHECK(run("key Down\nkey Command+1\nkey Down\nkey Down\nwait"));
    Model model;
    model_take(&model);
    app_end();
    String text = test_file_bytes(&files, session_file());
    CHECK(text.size > 200);
    uint8_t *damaged = arena_allocate(&files.arena, text.size, 1);
    uint64_t seed = 0xDA3A6ED;
    uint32_t whole_count = 0;
    for (uint32_t round = 0; round < 60; round += 1) {
        uint64_t used_size = files.arena.used_size;
        memcpy(damaged, text.data, text.size);
        uint64_t size = text.size;
        if (round < 25) {
            size = text.size * round / 25;
        } else if (round < 50) {
            uint64_t offset = random_next(&seed) % text.size;
            damaged[offset] = (uint8_t)(damaged[offset] ^ (1u << (random_next(&seed) % 8)));
        } else {
            for (uint64_t index = 0; index < size; index += 1) damaged[index] = (uint8_t)(random_next(&seed) >> 24);
            if (round % 2 == 0) memcpy(damaged, "version = 1\n", 12);
        }
        CHECK(test_file_write(session_file(), {damaged, size}));
        app_begin_again(900, 500, 2.0f, nullptr, 0);
        Model restored;
        model_take(&restored);
        CHECK(model_is_part_of(&restored, &model));
        bool is_whole = models_equal(&model, &restored);
        whole_count += is_whole ? 1 : 0;
        // A file that lost something says so; one bit can also change a number and nothing else.
        if (restored.project_count < model.project_count || restored.tab_count < model.tab_count) {
            String message = status_line_message(&app);
            CHECK(string_starts_with(message, string_literal("restored without: ")) ||
                  string_starts_with(message, string_literal("the session file is damaged")));
        }
        if (round >= 50) CHECK(restored.project_count == 0 && status_line_message(&app).size > 0);
        // A project that is restored brings every tab whose block is whole.
        if (round == 24) CHECK(model_has_project(&restored, first_directory) && restored.tab_count >= 2);
        app_end();
        arena_rewind(&files.arena, used_size);
    }
    CHECK(whole_count < 30);

    CHECK(test_file_write(session_file(), string_literal("version = 2\nwhatever = a newer version writes\n")));
    app_begin_again(900, 500, 2.0f, nullptr, 0);
    CHECK(message_is("the session file is from another version of cx and was not used") && app.project_count == 0);
    // It stays as it is while nothing changes here.
    session_pass_delay();
    app_end();
    CHECK(test_file_equals(session_file(), string_literal("version = 2\nwhatever = a newer version writes\n")));
    CHECK(test_file_write(session_file(), string_literal("not a session\n")));
    app_begin_again(900, 500, 2.0f, nullptr, 0);
    CHECK(message_is("the session file is damaged and was not used") && app.project_count == 0);
    save_frame("session_file_damaged");
    app_end();
    // A session file that is a directory cannot be read. It is set aside as any other; where
    // that cannot be done, because what was set aside before is a file, the session is not written.
    const char *unused_path = test_c_string(test_user_path(&files, "state/session.unused"));
    for (uint32_t round = 0; round < 2; round += 1) {
        unlink(test_c_string(session_file()));
        unlink(unused_path);
        CHECK(mkdir(test_c_string(session_file()), 0700) == 0);
        if (round == 1) CHECK(test_file_write(string_from_c_string(unused_path), string_literal("set aside before\n")));
        app_begin_again(900, 500, 2.0f, paths, 1);
        CHECK(message_starts_with("the session file was not read: ") && app.project_count == 1);
        CHECK(run("key Down\nwait"));
        session_pass_delay();
        if (round == 0) CHECK(message_is(""));
        if (round == 1) CHECK(message_starts_with("the session was not written: "));
        Model written;
        model_take(&written);
        app_end();
        struct stat status = {};
        if (round == 0) {
            CHECK(session_file_is(&written) && lstat(unused_path, &status) == 0 && S_ISDIR(status.st_mode));
            CHECK(rmdir(unused_path) == 0);
        } else {
            CHECK(test_file_equals(string_from_c_string(unused_path), string_literal("set aside before\n")));
            CHECK(rmdir(test_c_string(session_file())) == 0);
        }
    }
}

// A state directory that cannot be written: one message, the editor goes on working, and the
// session is written again as soon as the directory lets it.
static void test_unwritable_state_directory() {
    String directory = make_directory("unwritable");
    String paths[] = {make_file(directory, "file.txt", make_lines("file", 30))};
    String state_directory = test_user_path(&files, "state");
    app_begin(1400, 500, 2.0f, paths, 1);
    session_pass_delay();
    FileIdentity identity = test_identity(session_file());
    CHECK(identity.is_present && chmod(test_c_string(state_directory), 0500) == 0);
    CHECK(run("key Down\nwait"));
    session_pass_delay();
    CHECK(message_is("the session was not written: permission denied"));
    CHECK(app.status_line.message_kind == MessageKind::Error);
    save_frame("session_not_written");
    // The same failure again is not said again; the editor works.
    CHECK(run("key Down\ntext typed \nwait") && message_is(""));
    session_pass_delay();
    CHECK(message_is("") && !app.session.is_write_requested && app.session.write_job_index == INVALID_INDEX);
    CHECK(string_starts_with(document_bytes(&app.documents[active_document()].document, &files.arena),
                             string_literal("file line 0\nfile line 1\ntyped file line 2\n")));
    FileIdentity later_identity = test_identity(session_file());
    CHECK(test_identity_is_exactly(&identity, &later_identity));
    // The session file, and the recovery directory, which was there before and holds the typed text.
    CHECK(test_directory_entry_count(state_directory) == 2);

    CHECK(chmod(test_c_string(state_directory), 0700) == 0);
    CHECK(run("key Command+Z\nkey Down\nwait"));
    session_pass_delay();
    Model model;
    model_take(&model);
    CHECK(session_file_is(&model) && message_is(""));
    // And a second failure is a message again; the end of the application has nobody to tell.
    CHECK(chmod(test_c_string(state_directory), 0500) == 0 && run("key Down\nwait"));
    session_pass_delay();
    CHECK(message_is("the session was not written: permission denied") && run("key Down\nwait"));
    app_end();
    CHECK(session_file_is(&model));
    CHECK(chmod(test_c_string(state_directory), 0700) == 0);
}

// The application ends while a job writes the session, at whatever point of the write: the file
// holds the session as it was at the end.
static void test_quit_while_writing() {
    String directory = make_directory("quit");
    String paths[] = {make_file(directory, "one.txt", make_lines("one", 300)),
                      make_file(directory, "two.txt", make_lines("two", 300))};
    for (uint32_t round = 0; round < 24; round += 1) {
        uint64_t used_size = files.arena.used_size;
        app_begin(900, 500, 2.0f, paths, 2);
        for (uint32_t index = 0; index <= round; index += 1) CHECK(run("key Down"));
        app.headless_time_nanoseconds += SESSION_WRITE_DELAY_NANOSECONDS;
        app_run_frame(&app, nullptr, 0);
        CHECK(app.session.write_job_index != INVALID_INDEX);
        // The job is queued, making its text, writing or finished by now; then the state moves on.
        if (round % 4 == 1) usleep(200);
        if (round % 4 == 2) usleep(2000);
        if (round % 4 == 3) usleep(30000);
        if (round % 2 == 0) CHECK(run("key Control+Tab\nkey Down\nkey Down"));
        Model model;
        model_take(&model);
        app_end();
        CHECK(session_file_is(&model));
        SessionContent content = {};
        uint32_t active_tab = round % 2 == 0 ? 0 : 1;
        CHECK(session_read(&content) && content.tabs[active_tab].is_active);
        CHECK(positions_equal(&content.tabs[active_tab].positions, &model.tabs[active_tab].positions));
        CHECK(test_directory_entry_count(test_user_path(&files, "state")) == 1);
        arena_rewind(&files.arena, used_size);
    }
}

// More selections than the session keeps for a view: the main one comes back.
static void test_selection_limit() {
    String directory = make_directory("selections");
    String paths[] = {make_file(directory, "carets.txt", make_lines("carets", 200))};
    app_begin(900, 500, 2.0f, paths, 1);
    CHECK(run("key Down\nkey Right\nkey Right"));
    for (uint32_t index = 0; index < SESSION_SELECTION_LIMIT - 1; index += 1) CHECK(run("key Option+Command+Down"));
    CHECK(run("wait") && app.tabs[app_active_tab(&app)].view.selections.count == SESSION_SELECTION_LIMIT);
    Model model;
    model_take(&model);
    app_end();
    app_begin_again(900, 500, 2.0f, nullptr, 0);
    Model restored;
    model_take(&restored);
    CHECK(models_equal(&model, &restored) && restored.tabs[0].positions.selection_count == SESSION_SELECTION_LIMIT);
    CHECK(run("key Option+Command+Down\nkey Option+Command+Down\nwait"));
    const View *view = &app.tabs[app_active_tab(&app)].view;
    CHECK(view->selections.count == SESSION_SELECTION_LIMIT + 2 &&
          view->main_selection_index == SESSION_SELECTION_LIMIT + 1);
    app_end();
    app_begin_again(900, 500, 2.0f, nullptr, 0);
    model_take(&restored);
    CHECK(restored.tabs[0].positions.selection_count == 1);
    CHECK(restored.tabs[0].positions.selections[0].caret_line == SESSION_SELECTION_LIMIT + 2);
    CHECK(restored.tabs[0].positions.selections[0].caret_line_offset == 2);
    app_end();
}

// The cx executable that was built beside this test.
static String cx_executable_path() {
    char path[PATH_MAX];
    uint32_t capacity = sizeof(path);
    CHECK(_NSGetExecutablePath(path, &capacity) == 0);
    String directory = path_directory(string_from_c_string(path));
    return path_join(directory, string_literal("cx.app/Contents/MacOS/cx"), &files.arena);
}

static void append_editor_command(StringBuilder *command, String executable, String script_path, String path) {
    string_builder_append(command, string_literal("CX_USER_DIRECTORY="));
    test_command_append_quoted(command, files.user_directory);
    string_builder_append_byte(command, ' ');
    test_command_append_quoted(command, executable);
    string_builder_append(command, string_literal(" --headless --size 800x480 --script "));
    test_command_append_quoted(command, script_path);
    string_builder_append_byte(command, ' ');
    test_command_append_quoted(command, path);
    string_builder_append(command, string_literal(" & "));
}

// Two editors that are started at once with the same user directories and end at the same time:
// the session file is the whole session of one of them, never a mixture, and nothing else is
// left in the state directory.
static void test_two_editors() {
    app_forget_last_run();
    String executable = cx_executable_path();
    CHECK(test_path_exists(executable));
    String first_directory = make_directory("editor first");
    String second_directory = make_directory("editor second");
    String first = make_file(first_directory, "first.txt", make_lines("first", 100));
    String second = make_file(second_directory, "second.txt", make_lines("second", 100));
    String script_path = test_path(&files, "editor.script");
    CHECK(test_file_write(script_path, string_literal("key Down\nkey Down\nwait\nkey PageDown\nwait\n")));
    for (uint32_t round = 0; round < 4; round += 1) {
        uint64_t used_size = files.arena.used_size;
        StringBuilder command = string_builder_create(16384, &files.arena);
        append_editor_command(&command, executable, script_path, first);
        append_editor_command(&command, executable, script_path, second);
        string_builder_append(&command, string_literal("wait"));
        String output = {};
        CHECK(!command.is_truncated && test_command_run(string_builder_string(&command), &files.arena, 0, &output) == 0);
        SessionContent content = {};
        CHECK(session_read(&content));
        // The first round starts without a session; the later ones restore what the round before left.
        CHECK(content.project_count >= 1 && content.project_count <= 2 && content.tab_count == content.project_count);
        bool has_active_project = false;
        for (uint32_t index = 0; index < content.project_count; index += 1) {
            const SessionProject *project = &content.projects[index];
            bool is_first = string_equals(project->path, first_directory);
            CHECK(is_first || string_equals(project->path, second_directory));
            CHECK(project->tab_count == 1 &&
                  string_equals(content.tabs[project->first_tab].path, is_first ? first : second));
            CHECK(content.tabs[project->first_tab].is_active);
            has_active_project = has_active_project || project->is_active;
        }
        CHECK(has_active_project);
        CHECK(content.project_count == 1 || !string_equals(content.projects[0].path, content.projects[1].path));
        CHECK(test_directory_entry_count(test_user_path(&files, "state")) == 1);
        arena_rewind(&files.arena, used_size);
    }
    // What the two left is a session like any other.
    app_begin_again(900, 500, 2.0f, nullptr, 0);
    CHECK(message_is("") && app.project_count >= 1 && app_active_tab(&app) != INVALID_INDEX);
    app_end();
}

// A session whose every file is a gigabyte: the first frame does not wait for them, and each tab
// gets its positions when its document has loaded.
static void test_gigabyte_files() {
    constexpr uint32_t FILE_COUNT = 4;
    String directory = make_directory("gigabytes");
    bool has_room = test_volume_free_size(directory) > (8ull << 30);
    uint64_t file_size = test_is_measuring() && has_room ? 1ull << 30 : 80ull << 20;
    String block = make_lines("a line of a file of a gigabyte, like every other line of it", 16384);
    static String paths[FILE_COUNT];
    paths[0] = join(directory, "gigabyte 0.txt");
    int32_t descriptor = open(test_c_string(paths[0]), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    CHECK(descriptor >= 0);
    for (uint64_t offset = 0; offset < file_size; offset += block.size) {
        CHECK(write(descriptor, block.data, block.size) == (ssize_t)block.size);
    }
    close(descriptor);
    for (uint32_t index = 1; index < FILE_COUNT; index += 1) {
        paths[index] = join(directory, (const char *)numbered_name("gigabyte ", index).data);
        CHECK(clonefile(test_c_string(paths[0]), test_c_string(paths[index]), 0) == 0);
    }
    model_repeated_block = block;
    app_begin(1200, 700, 2.0f, paths, FILE_COUNT);
    CHECK(message_is(""));
    for (uint32_t index = 0; index < FILE_COUNT; index += 1) {
        CHECK(run("key Control+Tab\nkey Command+Down\nkey Up\nkey Up\nkey Shift+Up\nkey Shift+Right\nwait"));
    }
    CHECK(run("key Control+Tab\nkey PageUp\nkey PageUp\nkey Option+Command+Up\nwait"));
    Model model;
    model_take(&model);
    CHECK(model.tab_count == FILE_COUNT && model.tabs[1].positions.selections[0].caret_line > file_size / 80);
    app_end();

    double first_frame_milliseconds = 0.0;
    double processor_milliseconds = 0.0;
    begin_again_timed(1200, 700, &first_frame_milliseconds, &processor_milliseconds);
    uint32_t loading_count = 0;
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 1) {
        loading_count += app.documents[index].is_used && !app.documents[index].is_loaded ? 1 : 0;
    }
    CHECK(app.project_count == 1 && app.projects[app.active_project_index].tab_count == FILE_COUNT);
    uint64_t load_start = time_now_nanoseconds();
    app_run_until_idle(&app);
    double load_seconds = test_seconds_since(load_start);
    Model restored;
    model_take(&restored);
    CHECK(models_equal(&model, &restored) && message_is(""));
    if (!models_equal(&model, &restored)) models_print_difference(&model, &restored);
    save_frame("session_gigabyte_files");
    app_end();
    if (test_is_measuring()) {
        CHECK(loading_count > 0 && processor_milliseconds < 500.0);
        printf("session of %u files of %.0f MB each: first frame after %.1f ms with %u of them still loading, all "
               "loaded and at their positions %.2f s later\n",
               FILE_COUNT, test_megabytes(file_size), first_frame_milliseconds, loading_count, load_seconds);
    }
    for (uint32_t index = 0; index < FILE_COUNT; index += 1) unlink(test_c_string(paths[index]));
    model_repeated_block = {};
}

int main() {
    app_tests_begin();
    test_maximum_session();
    test_long_and_odd_paths();
    test_huge_session_file();
    test_damaged_session_files();
    test_unwritable_state_directory();
    test_quit_while_writing();
    test_selection_limit();
    test_two_editors();
    test_gigabyte_files();
    test_files_end(&files);
    return test_finish("app_session_limits");
}
