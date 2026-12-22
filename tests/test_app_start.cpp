#include "test_app_measure.h"

// The start and the end of the application: how long until the first frame is drawn and until
// everything the start asked for is there, what the frames on the way cost the main loop thread,
// what a restored session loads, what a write of the session costs, and how long the end takes,
// also while jobs run and while a large document is being saved. Elapsed times are the clock and
// are only printed; what is judged is processor time of the main loop thread and state.
// CX_MEASURE_FULL=1 uses projects of 100,000 files; with CX_FRAME_DIRECTORY the first frame of
// every start is saved there.

constexpr uint32_t WINDOW_WIDTH = 2400;
constexpr uint32_t WINDOW_HEIGHT = 1600;
constexpr uint32_t PROJECT_TAB_COUNT = APP_DOCUMENT_LIMIT / APP_PROJECT_LIMIT;
// A frame of a start may not take the main loop thread longer, whatever is opened.
constexpr uint64_t START_FRAME_NANOSECONDS_LIMIT = 8000000;

static String many_directories[APP_PROJECT_LIMIT];
static uint32_t many_count;
static uint32_t many_file_count;

static void save_first_frame(const char *name) {
    if (getenv("CX_FRAME_DIRECTORY") == nullptr) return;
    char file_name[64];
    snprintf(file_name, sizeof(file_name), "start-%s.png", name);
    uint64_t used_size = git_arena.used_size;
    CHECK(platform_save_frame(path_in(frame_directory, file_name)));
    arena_rewind(&git_arena, used_size);
}

static uint32_t loaded_document_count() {
    uint32_t count = 0;
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 1) {
        count += app.documents[index].is_used && app.documents[index].is_loaded ? 1 : 0;
    }
    return count;
}

// Starts the application, draws the first frame and goes on until nothing is left to do.
static void start_measured(const char *what, const char *frame_name, const String *paths, uint32_t path_count,
                           bool is_first_start) {
    uint64_t start = time_now_nanoseconds();
    uint64_t processor_start = thread_processor_nanoseconds();
    measure_app_begin_starting(WINDOW_WIDTH, WINDOW_HEIGHT, paths, path_count, is_first_start);
    double created_seconds = test_seconds_since(start);
    uint64_t created_processor = thread_processor_nanoseconds() - processor_start;
    measure_begin();
    measure_frame(nullptr, 0);
    double first_frame_seconds = test_seconds_since(start);
    bool is_first_frame_drawn = app.drawn_frame_count >= 1;
    uint32_t first_loaded_count = loaded_document_count();
    save_first_frame(frame_name);
    uint64_t rest_start = time_now_nanoseconds();
    measure_until_idle();
    double idle_seconds = first_frame_seconds + test_seconds_since(rest_start);
    printf("%s\n", what);
    printf("  created after %.1f ms (%.1f ms of the main loop thread), first frame after %.1f ms (%s, %u documents loaded), "
           "everything there after %.1f ms (%u documents loaded)\n",
           created_seconds * 1e3, (double)created_processor / 1e6, first_frame_seconds * 1e3,
           is_first_frame_drawn ? "drawn" : "not drawn", first_loaded_count, idle_seconds * 1e3, loaded_document_count());
    printf("  %-58s %8s %8s %9s %9s %9s  %s\n", "", "frames", "drawn", "median", "99%", "worst", "the worst frame");
    MeasuredSummary summary = measure_report("  the frames of the start");
    CHECK(is_first_frame_drawn);
    // The creation reads the settings, the theme and the session and loads the font; every frame
    // after it is bounded.
    if (test_is_measuring()) CHECK(summary.worst_nanoseconds < START_FRAME_NANOSECONDS_LIMIT);
}

static void end_measured(const char *what) {
    uint64_t start = time_now_nanoseconds();
    uint64_t processor_start = thread_processor_nanoseconds();
    app_end();
    printf("  %s: the application ended in %.1f ms (%.1f ms of the main loop thread)\n", what,
           test_seconds_since(start) * 1e3, (double)(thread_processor_nanoseconds() - processor_start) / 1e6);
}

static void test_empty_editor() {
    start_measured("the empty editor", "empty", nullptr, 0, true);
    end_measured("idle");
    // Once more: the first start of a process pays for the font and the shaders.
    start_measured("the empty editor again", "empty-again", nullptr, 0, true);
    end_measured("idle");
}

static void test_large_project() {
    char what[128];
    snprintf(what, sizeof(what), "a project of %u files, a repository", many_file_count);
    start_measured(what, "project", many_directories, 1, true);
    uint32_t project_index = project_of(many_directories[0]);
    CHECK(project_index != INVALID_INDEX && project_files_index(&app, project_index)->is_complete);
    CHECK(app.projects[project_index].git.has_listed);
    end_measured("idle");
    measure_app_begin_starting(WINDOW_WIDTH, WINDOW_HEIGHT, many_directories, 1, true);
    app_run_frame(&app, nullptr, 0);
    end_measured("while its files are being listed");
}

// The session of sixteen projects with as many tabs as the document table holds: written by one
// run, restored by the next.
static void test_session() {
    app_begin(WINDOW_WIDTH, WINDOW_HEIGHT, 2.0f, many_directories, many_count);
    char name[64];
    for (uint32_t project = 0; project < many_count; project += 1) {
        for (uint32_t file = 0; file < PROJECT_TAB_COUNT; file += 1) {
            // Every other one a file that differs from the base.
            snprintf(name, sizeof(name), "d%04u/f%06u.cpp", file / 2, file / 2 * 100 + file % 2);
            uint64_t used_size = git_arena.used_size;
            CHECK(app_open_path(&app, path_in(many_directories[project], name)));
            arena_rewind(&git_arena, used_size);
        }
        app_run_until_idle(&app);
    }
    uint32_t tab_count = many_count * PROJECT_TAB_COUNT;
    CHECK(used_document_count() == tab_count && loaded_document_count() == tab_count);

    // A write of the session: a key, and a second without another.
    PlatformEvent event = key_event(Key::Down, 0, false);
    app_run_frame(&app, &event, 1);
    CHECK(app.session.is_write_requested && app.session.write_job_index == INVALID_INDEX);
    app.headless_time_nanoseconds += 2 * SESSION_WRITE_DELAY_NANOSECONDS;
    uint64_t write_start = time_now_nanoseconds();
    uint64_t processor_start = thread_processor_nanoseconds();
    app_run_frame(&app, nullptr, 0);
    uint64_t gather_nanoseconds = thread_processor_nanoseconds() - processor_start;
    CHECK(app.session.write_job_index != INVALID_INDEX);
    while (app.session.write_job_index != INVALID_INDEX && test_seconds_since(write_start) < TEST_PATIENCE_SECONDS) {
        usleep(100);
        app_run_frame(&app, nullptr, 0);
    }
    printf("a write of the session of %u projects and %u tabs: %llu bytes; the frame that starts it takes the main loop "
           "thread %.3f ms, the job is done after %.2f ms\n",
           many_count, tab_count, (unsigned long long)app.session.written_text.size, (double)gather_nanoseconds / 1e6,
           test_seconds_since(write_start) * 1e3);
    if (test_is_measuring()) CHECK(gather_nanoseconds < 2000000);
    end_measured("idle, the session written");

    char what[160];
    snprintf(what, sizeof(what), "the session of %u projects of %u files with %u tabs each", many_count, many_file_count,
             PROJECT_TAB_COUNT);
    start_measured(what, "session", nullptr, 0, false);
    CHECK(app.project_count == many_count && used_document_count() == tab_count);
    // Every tab of the session has its document, shown or not.
    CHECK(loaded_document_count() == tab_count);
    end_measured("idle");
    measure_app_begin_starting(WINDOW_WIDTH, WINDOW_HEIGHT, nullptr, 0, false);
    app_run_frame(&app, nullptr, 0);
    app_run_frame(&app, nullptr, 0);
    uint32_t started_count = app.jobs.started_count;
    end_measured("two frames after its start, while everything is loaded and listed");
    printf("    (%u jobs were started and not taken then)\n", started_count);
    // The session is as it was: the next start restores all of it again.
    app_begin_again(WINDOW_WIDTH, WINDOW_HEIGHT, 2.0f, nullptr, 0);
    CHECK(app.project_count == many_count && used_document_count() == tab_count);
    app_end();
}

// The end waits for a save: a document of a quarter of a gigabyte is saved and the application
// ends at once.
static void test_end_while_saving() {
    uint64_t size = measure_scale(256ull << 20, 24ull << 20, 2ull << 20);
    String directory = test_path(&files, "saving");
    CHECK(mkdir(test_c_string(directory), 0755) == 0);
    String path = path_in(directory, "saved.txt");
    FILE *file = fopen(test_c_string(path), "w");
    ASSERT(file != nullptr);
    static char block[1 << 16];
    for (uint64_t offset = 0; offset < sizeof(block); offset += 64) {
        memcpy(block + offset, "a line of a large file, sixty-four bytes with its line end 0123\n", 64);
    }
    for (uint64_t written_size = 0; written_size < size; written_size += sizeof(block)) {
        CHECK(fwrite(block, 1, sizeof(block), file) == sizeof(block));
    }
    fclose(file);
    app_begin(WINDOW_WIDTH, WINDOW_HEIGHT, 2.0f, &path, 1);
    CHECK(app.documents[active_document()].is_loaded);
    PlatformEvent event = text_event("typed ");
    app_run_frame(&app, &event, 1);
    event = key_event(Key::S, MODIFIER_COMMAND, false);
    app_run_frame(&app, &event, 1);
    CHECK(app.documents[active_document()].save_job_index != INVALID_INDEX);
    char what[96];
    snprintf(what, sizeof(what), "while a document of %llu MB is being saved", (unsigned long long)(size >> 20));
    end_measured(what);
    FileIdentity identity = {};
    CHECK(file_identity_read(path, &identity) == FileResult::Ok && identity.size == size + 6);
    unlink(test_c_string(path));
}

int main() {
    project_git_tests_begin();
    measure_print_load();
    many_count = (uint32_t)measure_scale(APP_PROJECT_LIMIT, 4, 2);
    // test_session opens a file and its neighbour in each of PROJECT_TAB_COUNT / 2 directories of
    // a hundred files.
    many_file_count = (uint32_t)measure_scale(100000, 2000, PROJECT_TAB_COUNT / 2 * 100);
    measure_many_projects(many_count, many_file_count, many_directories);

    test_empty_editor();
    test_large_project();
    test_session();
    test_end_while_saving();

    measure_print_load();
    project_git_tests_end();
    return test_finish("app_start");
}
