#include <cstdio>
#include <cstdlib>

#include "app/app.h"
#include "app/script.h"
#include "app_test_helpers.h"

// Jobs of the core and what they borrow: what happens to a job whose tab, document or application
// goes away while it runs or before its result is taken.

static String tree;

static String write_file(const char *name, String content) {
    String path = join(tree, name);
    CHECK(test_file_write(path, content));
    return path;
}

static void begin_empty() {
    app_begin(900, 500, 1.0f, nullptr, 0);
}

static uint32_t used_job_count() {
    uint32_t count = 0;
    pthread_mutex_lock(&app.jobs.queue.mutex);
    for (uint32_t index = 0; index < JOB_LIMIT; index += 1) count += app.jobs.queue.states[index] != JobState::Free ? 1 : 0;
    pthread_mutex_unlock(&app.jobs.queue.mutex);
    return count;
}

// The application ends while the load of a tab's document runs: the tab is still there when the
// job is taken.
static void test_destroy_while_loading() {
    String path = write_file("loading.txt", string_literal("one\ntwo\n"));
    for (uint32_t round = 0; round < 20; round += 1) {
        begin_empty();
        CHECK(app_open_path(&app, path));
        CHECK(app.documents[active_document()].load_job_index != INVALID_INDEX);
        // Some rounds let the job finish untaken, some take it away while it is queued or running.
        if (round % 2 == 1) usleep(200 * round);
        app_end();
    }
}

// Runs frames until `document_index` has a reloaded document waiting, for as long as a busy
// machine can take.
static bool run_until_reloaded(uint32_t document_index) {
    uint64_t start = time_now_nanoseconds();
    while (!app.documents[document_index].has_reloaded_document && test_seconds_since(start) < TEST_PATIENCE_SECONDS) {
        app_run_frame(&app, nullptr, 0);
        usleep(100);
    }
    return app.documents[document_index].has_reloaded_document;
}

// The application ends while a save runs: the save is written, whole.
static void test_destroy_while_saving() {
    for (uint32_t round = 0; round < 10; round += 1) {
        String path = write_file("saving.txt", string_literal("old\n"));
        String paths[] = {path};
        app_begin(900, 500, 1.0f, paths, 1);
        CHECK(run("text new \nkey Command+S"));
        CHECK(app.documents[active_document()].save_job_index != INVALID_INDEX);
        app_end();
        CHECK(test_file_equals(path, string_literal("new old\n")));
    }
}

// The application ends while a reload reads the file, and while a reloaded document waits for the
// jobs that read the old one.
static void test_destroy_while_reloading() {
    for (uint32_t round = 0; round < 10; round += 1) {
        String path = write_file("reloading.txt", string_literal("old\n"));
        String paths[] = {path};
        app_begin(900, 500, 1.0f, paths, 1);
        uint32_t document_index = active_document();
        AppDocument *entry = &app.documents[document_index];
        CHECK(test_file_write(path, string_literal("newer and longer\n")));
        bool is_held = round % 2 == 1;
        if (is_held) CHECK(app_document_begin_job(&app, document_index));
        app_documents_check_files(&app);
        // A reload of so small a file may be read and taken within the frame that started it.
        uint64_t start = time_now_nanoseconds();
        while (entry->load_job_index == INVALID_INDEX && !entry->has_reloaded_document && entry->generation == 0 &&
               test_seconds_since(start) < TEST_PATIENCE_SECONDS) {
            app_run_frame(&app, nullptr, 0);
            usleep(100);
        }
        if (is_held) {
            CHECK(run_until_reloaded(document_index));
            // The job that read the old document was taken; no frame replaces the document any more.
            app_document_end_job(&app, document_index);
            CHECK(entry->has_reloaded_document);
        } else {
            CHECK(entry->load_job_index != INVALID_INDEX || entry->has_reloaded_document || entry->generation == 1);
        }
        app_end();
        CHECK(test_file_equals(path, string_literal("newer and longer\n")));
    }
}

static String numbered_path(const char *prefix, uint32_t number) {
    StringBuilder name = string_builder_create(64, &files.arena);
    string_builder_append(&name, string_from_c_string(prefix));
    string_builder_append_uint64(&name, number);
    string_builder_append(&name, string_literal(".txt"));
    return path_join(tree, string_builder_string(&name), &files.arena);
}

// The application ends while the files of its documents are looked at, while documents that were
// closed are destroyed, and with more jobs started than there are worker threads.
static void test_destroy_with_other_jobs() {
    String path = write_file("looked at.txt", string_literal("looked at\n"));
    StringBuilder megabytes = string_builder_create(4 << 20, &files.arena);
    while (megabytes.size + 64 <= megabytes.capacity)
        string_builder_append(&megabytes, string_literal("a line of a file that takes a moment to give back\n"));
    String large = write_file("large.txt", string_builder_string(&megabytes));
    static String many[200];
    for (uint32_t index = 0; index < 200; index += 1) {
        many[index] = numbered_path("one of many ", index);
        CHECK(test_file_write(many[index], string_literal("one of many\n")));
    }
    for (uint32_t round = 0; round < 12; round += 1) {
        String paths[] = {path, large};
        app_begin(900, 500, 1.0f, paths, 2);
        CHECK(used_job_count() == 0);
        uint32_t project_index = app.active_project_index;
        if (round % 3 == 0) {
            PlatformEvent focus = {};
            focus.kind = PlatformEventKind::WindowFocus;
            focus.is_focused = true;
            app_run_frame(&app, &focus, 1);
            CHECK(app.check_job_index != INVALID_INDEX);
        } else if (round % 3 == 1) {
            // No frame runs between the closing and the end, so the job that destroys the document
            // is queued or running, or finished and not taken.
            CHECK(active_file_is("large.txt") && tab_close(&app, app_active_tab(&app)));
            CHECK(app.projects[project_index].tab_count == 1 && used_job_count() > 0);
        } else {
            for (uint32_t index = 0; index < 200; index += 1)
                CHECK(tab_open(&app, project_index, many[index]) != INVALID_INDEX);
            CHECK(used_job_count() >= 200);
            if (round % 2 == 0) app_run_frame(&app, nullptr, 0);
        }
        if (round >= 6) usleep(150 * round);
        app_end();
    }
}

// A tab is closed while its document loads and the file, or another one, is opened at once: every
// document ends up with the bytes of its own file, and every job is given back.
static void test_results_of_closed_documents() {
    static String paths[8];
    static String contents[8];
    for (uint32_t index = 0; index < 8; index += 1) {
        paths[index] = numbered_path("reopened ", index);
        StringBuilder content = string_builder_create(40000, &files.arena);
        for (uint32_t line = 0; line < 400 * (index + 1); line += 1) {
            string_builder_append(&content, string_literal("file "));
            string_builder_append_uint64(&content, index);
            string_builder_append_byte(&content, '\n');
        }
        contents[index] = string_builder_string(&content);
        CHECK(test_file_write(paths[index], contents[index]));
    }
    begin_empty();
    CHECK(app_open_path(&app, tree));
    uint32_t project_index = app.active_project_index;
    uint64_t seed = 77;
    for (uint32_t round = 0; round < 400; round += 1) {
        uint32_t file = (uint32_t)(random_next(&seed) >> 20) % 8;
        uint32_t tab_index = tab_open(&app, project_index, paths[file]);
        CHECK(tab_index != INVALID_INDEX);
        uint32_t choice = (uint32_t)(random_next(&seed) >> 20) % 4;
        if (choice == 0) app_run_frame(&app, nullptr, 0);
        if (choice != 3 && tab_index != INVALID_INDEX) CHECK(tab_close(&app, tab_index));
        if (choice == 1) usleep((useconds_t)(random_next(&seed) >> 20) % 300);
        if (round % 16 != 15) continue;
        app_run_until_idle(&app);
        const Project *project = &app.projects[project_index];
        CHECK(used_job_count() == 0 && used_document_count() == project->tab_count);
        for (uint32_t position = 0; position < project->tab_count; position += 1) {
            uint32_t document_index = app.tabs[project->tab_indices[position]].document_index;
            const AppDocument *entry = &app.documents[document_index];
            uint64_t used_size = files.arena.used_size;
            bool is_found = false;
            for (uint32_t index = 0; index < 8; index += 1) {
                if (!string_equals(app_document_path(&app, document_index), paths[index])) continue;
                is_found = true;
                CHECK(entry->is_loaded && string_equals(document_bytes(&entry->document, &files.arena), contents[index]));
            }
            CHECK(is_found && entry->tab_count == 1);
            arena_rewind(&files.arena, used_size);
        }
    }
    app_end();
}

// Documents are closed while every job is in use: they wait for a job, the main loop thread
// destroys none itself until more wait than there is room for, and the application can end while
// they wait.
static void test_documents_wait_to_be_destroyed() {
    constexpr uint32_t FILE_COUNT = APP_WAITING_DISPOSAL_LIMIT + 4;
    static String paths[FILE_COUNT];
    for (uint32_t index = 0; index < FILE_COUNT; index += 1) {
        paths[index] = numbered_path("waiting ", index);
        CHECK(test_file_write(paths[index], string_literal("waits for a job\n")));
    }
    static uint32_t taken_jobs[JOB_LIMIT];
    for (uint32_t round = 0; round < 2; round += 1) {
        app_begin(900, 500, 1.0f, &tree, 1);
        uint32_t project_index = app.active_project_index;
        for (uint32_t index = 0; index < FILE_COUNT; index += 1)
            CHECK(tab_open(&app, project_index, paths[index]) != INVALID_INDEX);
        CHECK(run("wait") && used_document_count() == FILE_COUNT && used_job_count() == 0);
        uint32_t taken_job_count = 0;
        for (uint32_t job_index = job_allocate(&app, 0); job_index != INVALID_INDEX; job_index = job_allocate(&app, 0)) {
            taken_jobs[taken_job_count] = job_index;
            taken_job_count += 1;
        }
        CHECK(taken_job_count == JOB_LIMIT);
        uint32_t closed_count = round == 0 ? FILE_COUNT : 3;
        for (uint32_t index = 0; index < closed_count; index += 1) {
            CHECK(tab_close(&app, app.projects[project_index].tab_indices[0]));
            CHECK(app.waiting_disposal_count == minimum(index + 1, APP_WAITING_DISPOSAL_LIMIT));
            CHECK(used_document_count() == FILE_COUNT - index - 1);
        }
        // Frames without a free job leave them waiting.
        app_request_frame(&app);
        app_run_frame(&app, nullptr, 0);
        CHECK(app.waiting_disposal_count == minimum(closed_count, APP_WAITING_DISPOSAL_LIMIT));
        for (uint32_t index = 0; index < taken_job_count; index += 1) job_discard(&app, taken_jobs[index]);
        if (round == 0) {
            // The first frame with free jobs starts one for each.
            app_request_frame(&app);
            app_run_frame(&app, nullptr, 0);
            CHECK(app.waiting_disposal_count == 0 && run("wait") && used_job_count() == 0);
            CHECK(app_open_path(&app, paths[0]) && run("wait") && active_file_is("waiting 0.txt"));
        }
        app_end();
    }
}

int main() {
    app_tests_begin();
    tree = files.directory;

    test_destroy_while_loading();
    test_destroy_while_saving();
    test_destroy_while_reloading();
    test_destroy_with_other_jobs();
    test_results_of_closed_documents();
    test_documents_wait_to_be_destroyed();

    test_files_end(&files);
    return test_finish("app_core_jobs");
}
