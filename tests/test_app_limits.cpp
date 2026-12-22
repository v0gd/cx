#include <cstdio>
#include <cstdlib>
#include <fcntl.h>

#include "app/app.h"
#include "app/script.h"
#include "app_test_helpers.h"

// The limits of the application's tables, jobs that fail, a file too large to open, and a document
// that runs out of pieces. Each ends in a message, and the tables stay consistent.

static String tree;

static bool message_ends_with(const char *text) {
    return string_ends_with(status_line_message(&app), string_from_c_string(text));
}

static String numbered_path(String directory, uint32_t number) {
    StringBuilder name = string_builder_create(32, &files.arena);
    string_builder_append(&name, string_literal("file "));
    string_builder_append_uint64(&name, number);
    string_builder_append(&name, string_literal(".txt"));
    return path_join(directory, string_builder_string(&name), &files.arena);
}

// Every tab belongs to a project that lists it and to a document that counts it, and the other
// way around.
static void check_tables(bool is_idle) {
    static uint32_t tab_counts[APP_DOCUMENT_LIMIT];
    memset(tab_counts, 0, sizeof(tab_counts));
    uint32_t used_tab_count = 0;
    for (uint32_t tab_index = 0; tab_index < APP_TAB_LIMIT; tab_index += 1) {
        const Tab *tab = &app.tabs[tab_index];
        if (!tab->is_used) continue;
        used_tab_count += 1;
        CHECK(tab->project_index < APP_PROJECT_LIMIT && app.projects[tab->project_index].is_used);
        CHECK(tab->document_index < APP_DOCUMENT_LIMIT && app.documents[tab->document_index].is_used);
        tab_counts[tab->document_index] += 1;
    }
    uint32_t used_project_count = 0;
    uint32_t listed_tab_count = 0;
    for (uint32_t project_index = 0; project_index < APP_PROJECT_LIMIT; project_index += 1) {
        const Project *project = &app.projects[project_index];
        if (!project->is_used) continue;
        used_project_count += 1;
        listed_tab_count += project->tab_count;
        CHECK(project->tab_count <= PROJECT_TAB_LIMIT);
        CHECK(project->tab_count == 0 || project->active_tab_position < project->tab_count);
        for (uint32_t position = 0; position < project->tab_count; position += 1) {
            const Tab *tab = &app.tabs[project->tab_indices[position]];
            CHECK(tab->is_used && tab->project_index == project_index);
        }
    }
    CHECK(used_project_count == app.project_count && listed_tab_count == used_tab_count);
    CHECK((app.project_count == 0) == (app.active_project_index == INVALID_INDEX));
    for (uint32_t position = 0; position < app.project_count; position += 1) {
        CHECK(app.projects[app.project_order[position]].is_used);
        for (uint32_t other = 0; other < position; other += 1)
            CHECK(app.project_order[other] != app.project_order[position]);
    }
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 1) {
        const AppDocument *entry = &app.documents[index];
        CHECK(entry->is_used || tab_counts[index] == 0);
        if (!entry->is_used) continue;
        CHECK(entry->tab_count == tab_counts[index] && (entry->tab_count > 0 || entry->is_closing));
        if (is_idle)
            CHECK(entry->job_count == 0 && entry->load_job_index == INVALID_INDEX && entry->save_job_index == INVALID_INDEX);
    }
    if (is_idle) CHECK(app.jobs.started_count == 0);
}

static uint32_t used_tab_count() {
    uint32_t count = 0;
    for (uint32_t index = 0; index < APP_TAB_LIMIT; index += 1) count += app.tabs[index].is_used ? 1 : 0;
    return count;
}

static void test_table_limits() {
    String directories[APP_PROJECT_LIMIT + 1];
    for (uint32_t index = 0; index <= APP_PROJECT_LIMIT; index += 1) {
        StringBuilder name = string_builder_create(32, &files.arena);
        string_builder_append(&name, string_literal("project "));
        string_builder_append_uint64(&name, index);
        directories[index] = path_join(tree, string_builder_string(&name), &files.arena);
        CHECK(mkdir(test_c_string(directories[index]), 0755) == 0);
    }
    constexpr uint32_t FILE_COUNT = APP_DOCUMENT_LIMIT + 4;
    static String paths[FILE_COUNT];
    for (uint32_t index = 0; index < FILE_COUNT; index += 1) {
        paths[index] = numbered_path(directories[0], index);
        CHECK(test_file_write(paths[index], string_literal("text\n")));
    }
    String outside = numbered_path(directories[1], 0);
    CHECK(test_file_write(outside, string_literal("outside\n")));
    app_begin(1000, 500, 1.0f, directories, 2);
    uint32_t first_project = app.project_order[0];
    uint32_t second_project = app.project_order[1];

    // A project takes PROJECT_TAB_LIMIT tabs.
    for (uint32_t index = 0; index < PROJECT_TAB_LIMIT; index += 1) {
        CHECK(tab_open(&app, first_project, paths[index]) != INVALID_INDEX);
        if (index % 32 == 31) CHECK(run("wait"));
    }
    CHECK(run("wait") && message_is("") && app.projects[first_project].tab_count == PROJECT_TAB_LIMIT);
    CHECK(used_document_count() == APP_DOCUMENT_LIMIT);
    check_tables(true);
    CHECK(tab_open(&app, first_project, paths[PROJECT_TAB_LIMIT]) == INVALID_INDEX);
    CHECK(message_starts_with("cannot open ") && message_ends_with("file 256.txt: too many tabs are open; close one first"));
    CHECK(app.status_line.message_kind == MessageKind::Error);
    save_frame("status_line_error_1x");
    CHECK(app_open_path(&app, paths[3]) && app_active_tab(&app) == app.projects[first_project].tab_indices[3]);
    check_tables(true);

    // The table of documents is full as well: another project cannot open a file that is not open
    // yet, nor make a new document, but it can show a document that is.
    CHECK(!app_open_path(&app, outside) && message_ends_with("file 0.txt: too many documents are open; close one first"));
    CHECK(app.active_project_index == first_project && app.projects[second_project].tab_count == 0);
    project_select(&app, second_project);
    CHECK(run("key Command+N\nwait") &&
          message_is("cannot create a document: too many documents are open; close one first"));
    CHECK(tab_open(&app, second_project, paths[7]) != INVALID_INDEX && app.projects[second_project].tab_count == 1);
    check_tables(true);
    // One document less, and there is room for one.
    CHECK(tab_close(&app, app.projects[first_project].tab_indices[200]) && run("wait"));
    CHECK(used_document_count() == APP_DOCUMENT_LIMIT - 1 && run("key Command+N\nwait") && active_file_is("untitled"));
    CHECK(run("key Command+N\nwait") &&
          message_is("cannot create a document: too many documents are open; close one first"));
    CHECK(run("key Command+W\nwait") && app_open_path(&app, outside) && run("wait") && active_file_is("file 0.txt"));
    check_tables(true);

    // Projects up to APP_PROJECT_LIMIT.
    for (uint32_t index = 2; index < APP_PROJECT_LIMIT; index += 1) CHECK(app_open_path(&app, directories[index]));
    CHECK(app.project_count == APP_PROJECT_LIMIT && message_is(""));
    CHECK(!app_open_path(&app, directories[APP_PROJECT_LIMIT]) && app.project_count == APP_PROJECT_LIMIT);
    CHECK(message_ends_with("project 16: too many projects are open; close one first"));
    // A file outside every project needs a project of its own, which there is no room for.
    String lonely = join(tree, "lonely.txt");
    CHECK(test_file_write(lonely, string_literal("lonely\n")));
    CHECK(!app_open_path(&app, lonely) && message_ends_with("too many projects are open; close one first"));
    check_tables(true);

    // All tabs of the application: the documents that are open, shown by one project after the other.
    uint32_t refused_project = INVALID_INDEX;
    for (uint32_t position = 1; position < app.project_count && refused_project == INVALID_INDEX; position += 1) {
        uint32_t project_index = app.project_order[position];
        for (uint32_t index = 0; index < PROJECT_TAB_LIMIT - 8 && refused_project == INVALID_INDEX; index += 1) {
            if (index == 200) continue;
            if (tab_open(&app, project_index, paths[index]) == INVALID_INDEX) refused_project = project_index;
        }
    }
    CHECK(refused_project != INVALID_INDEX && used_tab_count() == APP_TAB_LIMIT);
    CHECK(message_ends_with("too many tabs are open; close one first"));
    CHECK(app.projects[refused_project].tab_count < PROJECT_TAB_LIMIT);
    project_select(&app, refused_project);
    CHECK(run("key Command+N\nwait") && message_is("cannot create a document: too many tabs are open; close one first"));
    check_tables(true);
    save_frame("limits_all_tabs_1x");
    CHECK(run("key Control+Tab\nkey Command+W\nwait") && used_tab_count() == APP_TAB_LIMIT - 1);

    // Closing projects gives everything back.
    while (app.project_count > 1) {
        CHECK(project_close(&app, app.project_order[app.project_count - 1]));
        check_tables(false);
    }
    CHECK(run("wait") && used_tab_count() == app.projects[app.project_order[0]].tab_count);
    check_tables(true);
    CHECK(app_open_path(&app, lonely) && run("wait") && active_file_is("lonely.txt") && app.project_count == 2);
    app_end();
}

static void send_focus() {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::WindowFocus;
    event.is_focused = true;
    app_run_frame(&app, &event, 1);
}

// Jobs that fail, and jobs that cannot start because all JOB_LIMIT jobs are taken.
static void test_failing_jobs() {
    String good = join(tree, "good.txt");
    String locked = join(tree, "unreadable.txt");
    String large = join(tree, "large.bin");
    String directory = join(tree, "a directory");
    CHECK(test_file_write(good, string_literal("good\n")) && test_file_write(locked, string_literal("secret\n")));
    CHECK(chmod(test_c_string(locked), 0) == 0 && mkdir(test_c_string(directory), 0755) == 0);
    app_begin(1000, 500, 1.0f, &good, 1);
    uint32_t project_index = app.active_project_index;

    // A load that fails closes the tab it was for.
    CHECK(app_open_path(&app, locked) && active_file_is("unreadable.txt") && app.projects[project_index].tab_count == 2);
    check_tables(false);
    CHECK(run("wait") && message_starts_with("cannot load ") && message_ends_with("unreadable.txt: permission denied"));
    CHECK(app.status_line.message_kind == MessageKind::Error && active_file_is("good.txt") && used_document_count() == 1);
    check_tables(true);
    CHECK(tab_open(&app, project_index, directory) != INVALID_INDEX && run("wait"));
    CHECK(message_ends_with("a directory: it is a directory") && used_document_count() == 1);
    // The same file in two projects: both tabs go.
    String second = test_path(&files, "second");
    CHECK(mkdir(test_c_string(second), 0755) == 0 && app_open_path(&app, second));
    uint32_t second_project = app.active_project_index;
    CHECK(second_project != project_index && tab_open(&app, project_index, locked) != INVALID_INDEX);
    CHECK(tab_open(&app, second_project, locked) != INVALID_INDEX);
    CHECK(used_tab_count() == 3 && run("wait") && used_tab_count() == 1 && used_document_count() == 1);
    check_tables(true);

    // A file larger than a document may be: a sparse file costs nothing to make.
    int descriptor = open(test_c_string(large), O_CREAT | O_WRONLY, 0644);
    bool is_sparse_file_made = descriptor >= 0 && ftruncate(descriptor, (off_t)DOCUMENT_FILE_SIZE_LIMIT + 1) == 0;
    if (descriptor >= 0) close(descriptor);
    if (is_sparse_file_made) {
        // The name and not the path, which would push the reason out of a narrow status line.
        CHECK(app_open_path(&app, large) && run("wait") && message_is("cannot load large.bin: it is too large"));
        CHECK(used_document_count() == 1);
        check_tables(true);
    } else {
        printf("  no sparse file of %llu bytes on this volume: the document that is too large is not tested\n",
               (unsigned long long)DOCUMENT_FILE_SIZE_LIMIT + 1);
    }
    unlink(test_c_string(large));

    // Every job is taken: nothing that needs one starts, each says so, and nothing is left half done.
    project_select(&app, project_index);
    CHECK(run("text edited \nwait"));
    static uint32_t taken_jobs[JOB_LIMIT];
    uint32_t taken_job_count = 0;
    for (uint32_t job_index = job_allocate(&app, 0); job_index != INVALID_INDEX; job_index = job_allocate(&app, 0)) {
        taken_jobs[taken_job_count] = job_index;
        taken_job_count += 1;
    }
    CHECK(taken_job_count == JOB_LIMIT);
    String other = join(tree, "other.txt");
    CHECK(test_file_write(other, string_literal("other\n")));
    CHECK(!app_open_path(&app, other) && message_is("cannot open other.txt: too many jobs are running; try again"));
    CHECK(used_document_count() == 1 && used_tab_count() == 1);
    CHECK(run("key Command+S") && message_is("cannot save good.txt: too many jobs are running; try again"));
    CHECK(app_document_is_unsaved(&app, active_document()) && test_file_equals(good, string_literal("good\n")));
    CHECK(!app_document_reload(&app, active_document()) &&
          message_is("cannot reload good.txt: too many jobs are running; try again"));
    // Closing with "save" cannot save either, so the tab stays.
    CHECK(run("key Command+W\nwait\nanswer Save\nwait") && used_tab_count() == 1 && app.closing.kind == ClosingKind::None);
    // The check of the files waits for a job without a word.
    CHECK(test_file_write(good, string_literal("changed\n")));
    status_line_dismiss_problem(&app);
    status_line_set_message(&app, MessageKind::Information, string_literal("quiet"));
    send_focus();
    CHECK(run("wait") && message_is("quiet") && app.check_job_index == INVALID_INDEX);
    check_tables(true);
    for (uint32_t index = 0; index < taken_job_count; index += 1) job_discard(&app, taken_jobs[index]);
    // With jobs again the check happens, and everything else works.
    send_focus();
    CHECK(run("wait") && message_starts_with("good.txt changed on disk and has unsaved changes here"));
    CHECK(run("key Command+S\nwait\nanswer Overwrite\nwait") && test_file_equals(good, string_literal("edited good\n")));
    CHECK(app_open_path(&app, other) && run("wait") && active_file_is("other.txt"));
    check_tables(true);
    app_end();
    CHECK(chmod(test_c_string(locked), 0644) == 0);
}

// A document that has been cut into DOCUMENT_PIECE_LIMIT pieces refuses the next edit, says that a
// save helps, and after the save it is a new document with room again.
static void test_piece_limit() {
    constexpr uint32_t LINE_COUNT = VIEW_SELECTION_LIMIT;
    constexpr uint32_t LINE_SIZE = 120;
    StringBuilder text = string_builder_create((uint64_t)LINE_COUNT * LINE_SIZE, &files.arena);
    for (uint32_t line = 0; line < LINE_COUNT; line += 1) {
        for (uint32_t index = 0; index + 1 < LINE_SIZE; index += 1)
            string_builder_append_byte(&text, (uint8_t)('a' + (line + index) % 26));
        string_builder_append_byte(&text, '\n');
    }
    String path = join(tree, "pieces.txt");
    CHECK(test_file_write(path, string_builder_string(&text)));
    app_begin(1000, 500, 1.0f, &path, 1);
    uint32_t document_index = active_document();
    AppDocument *entry = &app.documents[document_index];
    Tab *tab = &app.tabs[app_active_tab(&app)];
    // A caret at the start of every line: each typed byte behind a step to the right cuts the
    // line's piece once more.
    array_clear(&tab->view.selections);
    Selection *selections = array_append(&tab->view.selections, LINE_COUNT);
    CHECK(selections != nullptr);
    for (uint32_t line = 0; line < LINE_COUNT && selections != nullptr; line += 1) {
        selections[line] = {};
        selections[line].anchor_offset = (uint64_t)line * LINE_SIZE;
        selections[line].caret_offset = (uint64_t)line * LINE_SIZE;
    }
    tab->view.main_selection_index = 0;
    uint32_t round_count = 0;
    while (message_is("") && round_count < 200) {
        CHECK(run("key Right\ntext x"));
        round_count += 1;
    }
    printf("  %u rounds of %u edits, %llu pieces\n", round_count, LINE_COUNT,
           (unsigned long long)entry->document.piece_count);
    CHECK(message_is(
        "pieces.txt has no room for more edits: save it to go on (it is reloaded then, and its undo history ends)"));
    CHECK(app.status_line.message_kind == MessageKind::Warning && entry->should_reload_after_save);
    CHECK(entry->document.piece_count + 2 * LINE_COUNT > DOCUMENT_PIECE_LIMIT &&
          entry->document.piece_count <= DOCUMENT_PIECE_LIMIT);
    save_frame("piece_limit_1x");
    uint64_t size_at_limit = entry->document.size;
    uint64_t state_at_limit = entry->document.state_id;
    CHECK(run("text y\nkey Return\nwait") && entry->document.size == size_at_limit &&
          entry->document.state_id == state_at_limit);
    String expected = document_bytes(&entry->document, &files.arena);
    uint32_t generation = entry->generation;

    CHECK(run("key Command+S\nwait"));
    CHECK(message_is("saved and reloaded pieces.txt: there is room for edits again, and its undo history ended here"));
    CHECK(app.status_line.message_kind == MessageKind::Warning && entry->generation == generation + 1);
    CHECK(!entry->should_reload_after_save && entry->document.piece_count <= 1 &&
          !app_document_is_unsaved(&app, document_index));
    CHECK(test_file_equals(path, expected) && string_equals(document_bytes(&entry->document, &files.arena), expected));
    // The main caret kept its line; the other carets are gone with the reload. Editing goes on.
    CHECK(tab->view.selections.count == 1 && tab->view.selections.items[0].caret_offset == 2ull * round_count - 1);
    CHECK(run("text z\nwait") && entry->document.size == size_at_limit + 1 && message_is(""));
    CHECK(run("key Command+Z\nkey Command+Z\nwait") && entry->document.size == size_at_limit);
    check_tables(true);
    app_end();
}

// A command line that names as many files as it may, all of one directory: the project of the
// directory takes a job and each load takes one, which is one more than there are. The last paths
// wait until jobs have ended, and none is refused.
static void test_many_paths_of_the_command_line() {
    constexpr uint32_t FILE_COUNT = APP_ARGUMENT_PATH_LIMIT;
    uint64_t used_size = files.arena.used_size;
    String directory = test_path(&files, "many");
    CHECK(mkdir(test_c_string(directory), 0755) == 0);
    static String paths[FILE_COUNT];
    for (uint32_t index = 0; index < FILE_COUNT; index += 1) {
        paths[index] = numbered_path(directory, index);
        CHECK(test_file_write(paths[index], string_literal("text\n")));
    }
    // A first start up to its first frame, which is not run.
    app_forget_last_run();
    app_require_test_user_directory();
    PlatformOptions platform_options = {};
    platform_options.is_headless = true;
    platform_options.headless_width = 900;
    platform_options.headless_height = 400;
    platform_options.headless_scale_factor = 1.0f;
    CHECK(platform_create(&platform_options));
    static AppOptions options;
    options = {};
    options.is_headless = true;
    options.headless_width = 900;
    options.headless_height = 400;
    options.headless_scale_factor = 1.0f;
    for (uint32_t index = 0; index < FILE_COUNT; index += 1) options.paths[index] = paths[index];
    options.path_count = FILE_COUNT;
    app_create(&app, &options);
    // The paths that found the reserve of jobs free are open; the path that took a job of the
    // reserve was the last one.
    uint32_t free_job_count = JOB_LIMIT - app.jobs.started_count;
    printf("%u paths of the command line: %u opened before the first frame, with %u of %u jobs free\n", FILE_COUNT,
           app.opened_argument_path_count, free_job_count, JOB_LIMIT);
    CHECK(app.opened_argument_path_count > FILE_COUNT / 2 && app.opened_argument_path_count < FILE_COUNT);
    CHECK(free_job_count < APP_ARGUMENT_JOB_RESERVE_COUNT && free_job_count + 8 >= APP_ARGUMENT_JOB_RESERVE_COUNT);
    CHECK(message_is(""));
    app_run_until_idle(&app);
    CHECK(app.opened_argument_path_count == FILE_COUNT && message_is(""));
    CHECK(used_document_count() == FILE_COUNT && used_tab_count() == FILE_COUNT && app.project_count == 1);
    uint32_t loaded_count = 0;
    for (uint32_t document_index = 0; document_index < APP_DOCUMENT_LIMIT; document_index += 1) {
        const AppDocument *entry = &app.documents[document_index];
        if (entry->is_used && entry->is_loaded && entry->document.size == 5) loaded_count += 1;
    }
    CHECK(loaded_count == FILE_COUNT && app.jobs.started_count == 0);
    // The path named last is the one that is shown.
    CHECK(string_equals(app_document_path(&app, active_document()), paths[FILE_COUNT - 1]));
    check_tables(true);
    app_end();
    arena_rewind(&files.arena, used_size);
}

int main() {
    app_tests_begin();
    tree = test_path(&files, "tree");
    CHECK(mkdir(test_c_string(tree), 0755) == 0);

    test_table_limits();
    test_failing_jobs();
    test_piece_limit();
    test_many_paths_of_the_command_line();

    test_files_end(&files);
    return test_finish("app_limits");
}
