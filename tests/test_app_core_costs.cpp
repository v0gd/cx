#include <cstdio>
#include <cstdlib>
#include <mach/mach.h>
#include <time.h>

#include "app/app.h"
#include "app/script.h"
#include "app_test_helpers.h"

// What the application costs, as the whole application: the time until a large file shows its
// text and until it is closed, the longest frame on the way, the memory of an empty window, of
// documents and of a hundred tabs, and the processor time of a window in which nothing happens.
// The numbers that are printed are meant for the optimized build; what is checked holds in every
// build. Arguments: <size of the large file in MB> <seconds for which the empty window and then the
// window with a source file are held, so that the process can be looked at from outside>.

static String tree;

static uint64_t time_now() {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static uint64_t processor_time() {
    return clock_gettime_nsec_np(CLOCK_PROCESS_CPUTIME_ID);
}

static double megabytes(uint64_t size) {
    return (double)size / (1024.0 * 1024.0);
}

static double milliseconds(uint64_t nanoseconds) {
    return (double)nanoseconds / 1.0e6;
}

static uint64_t physical_footprint() {
    task_vm_info_data_t info = {};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) != KERN_SUCCESS) return 0;
    return info.phys_footprint;
}

struct FrameTimes {
    uint64_t first_text_nanoseconds;      // from `start` to the end of the first frame drawn with the document loaded
    uint64_t idle_nanoseconds;            // from `start` until nothing is left to do
    uint64_t longest_frame_nanoseconds;   // the longest app_run_frame call
    uint32_t frame_count;
};

// What app_run_until_idle does, with a clock beside it.
static FrameTimes run_frames(uint64_t start, uint32_t document_index) {
    static PlatformEvent events[256];
    FrameTimes times = {};
    while (!app.should_quit) {
        double timeout_seconds = app_wait_timeout_seconds(&app);
        bool has_jobs = app.jobs.started_count > 0;
        if (timeout_seconds < 0.0 && !has_jobs) break;
        if (timeout_seconds > 0.0 && !has_jobs) {
            app.headless_time_nanoseconds = maximum(app.headless_time_nanoseconds, app.next_due_nanoseconds);
        }
        double wait_seconds = timeout_seconds != 0.0 && has_jobs ? -1.0 : 0.0;
        uint32_t event_count = platform_wait_events(events, minimum<uint32_t>(app_event_capacity(&app), 256), wait_seconds);
        uint64_t drawn_frame_count = app.drawn_frame_count;
        uint64_t frame_start = time_now();
        app_run_frame(&app, events, event_count);
        uint64_t frame_end = time_now();
        times.longest_frame_nanoseconds = maximum(times.longest_frame_nanoseconds, frame_end - frame_start);
        times.frame_count += 1;
        bool is_text_drawn = document_index != INVALID_INDEX && app.documents[document_index].is_used &&
                             app.documents[document_index].is_loaded && app.drawn_frame_count > drawn_frame_count;
        if (times.first_text_nanoseconds == 0 && is_text_drawn) times.first_text_nanoseconds = frame_end - start;
    }
    times.idle_nanoseconds = time_now() - start;
    return times;
}

// Lines of 64 bytes, `size` bytes in all.
static bool write_large_file(String path, uint64_t size) {
    constexpr uint64_t BLOCK_LINE_COUNT = 16384;
    static uint8_t block[BLOCK_LINE_COUNT * 64 + 1];
    FILE *file = fopen(test_c_string(path), "wb");
    if (file == nullptr) return false;
    bool is_written = true;
    uint64_t line = 0;
    for (uint64_t written_size = 0; written_size < size && is_written;) {
        for (uint64_t index = 0; index < BLOCK_LINE_COUNT; index += 1, line += 1) {
            snprintf((char *)block + index * 64, 65, "line %010llu of a large file, each line 64 bytes with an end\n",
                     (unsigned long long)line);
        }
        uint64_t block_size = minimum<uint64_t>(BLOCK_LINE_COUNT * 64, size - written_size);
        is_written = fwrite(block, 1, block_size, file) == block_size;
        written_size += block_size;
    }
    return fclose(file) == 0 && is_written;
}

// The footprint once it has stopped moving. A render pass makes the system's graphics driver take
// some 230 MB for the process on the machine this was written on, whatever is drawn, and the
// system takes them back about a second after the last frame. Waits at most 4 s.
static uint64_t settled_footprint() {
    uint64_t footprint = physical_footprint();
    uint32_t unchanged_count = 0;
    for (uint32_t round = 0; round < 40 && unchanged_count < 12; round += 1) {
        usleep(100000);
        uint64_t next = physical_footprint();
        uint64_t difference = next > footprint ? next - footprint : footprint - next;
        unchanged_count = difference < (1ull << 20) ? unchanged_count + 1 : 0;
        footprint = next;
    }
    return footprint;
}

// The start of the application, step by step.
static void measure_start() {
    uint64_t process_footprint = physical_footprint();
    PlatformOptions platform_options = {};
    platform_options.is_headless = true;
    platform_options.headless_width = 1600;
    platform_options.headless_height = 1100;
    platform_options.headless_scale_factor = 2.0f;
    uint64_t start = time_now();
    CHECK(platform_create(&platform_options));
    uint64_t platform_nanoseconds = time_now() - start;
    uint64_t platform_footprint = physical_footprint();
    AppOptions options = {};
    options.is_headless = true;
    options.headless_width = 1600;
    options.headless_height = 1100;
    options.headless_scale_factor = 2.0f;
    options.paths[0] = tree;
    options.path_count = 1;
    start = time_now();
    app_create(&app, &options);
    uint64_t create_nanoseconds = time_now() - start;
    uint64_t created_footprint = physical_footprint();
    start = time_now();
    app.is_draw_needed = true;
    app_run_frame(&app, nullptr, 0);
    uint64_t frame_nanoseconds = time_now() - start;
    uint64_t frame_footprint = physical_footprint();
    app_run_until_idle(&app);
    uint64_t idle_footprint = physical_footprint();
    uint64_t settled = settled_footprint();
    printf("start of the application, 1600x1100 pixels at scale 2, a project and no tab; physical footprint after each "
           "step:\n");
    printf("    the test process before it %.1f MB; platform_create (%.1f ms) %.1f MB; app_create (%.1f ms) %.1f MB; the "
           "first frame (%.1f ms) %.1f MB; nothing left to do %.1f MB; settled %.1f MB\n",
           megabytes(process_footprint), milliseconds(platform_nanoseconds), megabytes(platform_footprint),
           milliseconds(create_nanoseconds), megabytes(created_footprint), milliseconds(frame_nanoseconds),
           megabytes(frame_footprint), megabytes(idle_footprint), megabytes(settled));
    app_end();
}

static uint32_t hold_seconds;

static void hold(const char *what) {
    if (hold_seconds == 0) return;
    printf("process %d holds %s for %u s\n", (int)getpid(), what, hold_seconds);
    fflush(stdout);
    sleep(hold_seconds);
}

static void measure_large_file(uint64_t size) {
    String path = join(tree, "large.txt");
    CHECK(write_large_file(path, size));
    app_begin(1600, 1100, 2.0f, &tree, 1);
    CHECK(run("wait"));
    uint64_t empty_footprint = settled_footprint();
    printf("a window of 1600x1100 pixels with a project and no tab: %.1f MB physical footprint\n",
           megabytes(empty_footprint));
    hold("the window with a project and no tab");

    uint64_t start = time_now();
    uint64_t thread_start = test_thread_time_nanoseconds();
    CHECK(app_open_path(&app, path));
    uint64_t open_thread_nanoseconds = test_thread_time_nanoseconds() - thread_start;
    uint64_t open_nanoseconds = time_now() - start;
    uint32_t document_index = active_document();
    FrameTimes times = run_frames(start, document_index);
    const AppDocument *entry = &app.documents[document_index];
    CHECK(entry->is_loaded && entry->document.size == size && times.first_text_nanoseconds > 0);
    uint64_t loaded_footprint = settled_footprint();
    printf("a file of %.0f MB: app_open_path returns after %.3f ms; first frame with text after %.1f ms; nothing left to "
           "do after %.1f ms; longest of %u frames %.2f ms\n",
           megabytes(size), milliseconds(open_nanoseconds), milliseconds(times.first_text_nanoseconds),
           milliseconds(times.idle_nanoseconds), times.frame_count, milliseconds(times.longest_frame_nanoseconds));
    printf("    footprint with it %.1f MB (%.1f MB more than empty)\n", megabytes(loaded_footprint),
           megabytes(loaded_footprint) - megabytes(empty_footprint));
    // The call itself, by the processor time of this thread: it starts a job and reads nothing.
    if (!memory_is_guarded()) CHECK(open_thread_nanoseconds < 50000000);

    start = time_now();
    CHECK(run("key Command+Down"));
    uint64_t end_frame_nanoseconds = time_now() - start;
    times = run_frames(start, document_index);
    CHECK(app.documents[document_index].is_loaded);
    printf("    Command+Down to its end: the frame %.2f ms, nothing left to do after %.1f ms, longest frame %.2f ms\n",
           milliseconds(end_frame_nanoseconds), milliseconds(times.idle_nanoseconds),
           milliseconds(maximum(times.longest_frame_nanoseconds, end_frame_nanoseconds)));
    start = time_now();
    CHECK(run("text typed at the end"));
    uint64_t typed_nanoseconds = time_now() - start;
    run_frames(start, document_index);
    printf("    typing at its end: the frame %.2f ms\n", milliseconds(typed_nanoseconds));
    CHECK(run("key Command+Z\nwait") && !app_document_is_unsaved(&app, document_index));

    // Closed while a job is free: the Document is destroyed by a worker thread.
    start = time_now();
    CHECK(tab_close(&app, app_active_tab(&app)));
    uint64_t close_nanoseconds = time_now() - start;
    times = run_frames(start, INVALID_INDEX);
    CHECK(used_document_count() == 0);
    uint64_t closed_footprint = settled_footprint();
    printf("    closing its tab: tab_close %.3f ms on the main loop thread, the job that destroys the document done "
           "after %.1f ms; footprint then %.1f MB (%+.1f MB against empty)\n",
           milliseconds(close_nanoseconds), milliseconds(times.idle_nanoseconds), megabytes(closed_footprint),
           megabytes(closed_footprint) - megabytes(empty_footprint));

    // Closed while no job is free: the Document waits for one.
    CHECK(app_open_path(&app, path) && run("wait\nkey Command+Down\nwait"));
    static uint32_t taken_jobs[JOB_LIMIT];
    uint32_t taken_job_count = 0;
    for (uint32_t job_index = job_allocate(&app, 0); job_index != INVALID_INDEX; job_index = job_allocate(&app, 0)) {
        taken_jobs[taken_job_count] = job_index;
        taken_job_count += 1;
    }
    CHECK(taken_job_count == JOB_LIMIT);
    start = time_now();
    CHECK(tab_close(&app, app_active_tab(&app)));
    close_nanoseconds = time_now() - start;
    CHECK(used_document_count() == 0 && app.waiting_disposal_count == 1);
    for (uint32_t index = 0; index < taken_job_count; index += 1) job_discard(&app, taken_jobs[index]);
    app_request_frame(&app);
    printf("    closing its tab while every job is in use: tab_close %.3f ms on the main loop thread; the document "
           "waits for a job\n",
           milliseconds(close_nanoseconds));
    CHECK(run("wait"));
    app_end();
    unlink(test_c_string(path));
}

static String source_file(uint32_t number, uint32_t line_count) {
    StringBuilder content = string_builder_create(96 * (uint64_t)line_count + 256, &files.arena);
    for (uint32_t line = 0; line < line_count; line += 1) {
        if (line % 8 == 0) {
            string_builder_append(&content, string_literal("// Returns what entry "));
            string_builder_append_uint64(&content, line);
            string_builder_append(&content, string_literal(" holds.\nstatic uint32_t table_value_"));
            string_builder_append_uint64(&content, line);
            string_builder_append(&content, string_literal("(const Table *table) {\n"));
        } else if (line % 8 == 7) {
            string_builder_append(&content, string_literal("    return value;\n}\n\n"));
        } else {
            string_builder_append(&content, string_literal("    value += table->entries[index].count * 3 + \"text\"[0];\n"));
        }
    }
    StringBuilder name = string_builder_create(64, &files.arena);
    string_builder_append(&name, string_literal("source "));
    string_builder_append_uint64(&name, number);
    string_builder_append(&name, string_literal(".cpp"));
    String path = path_join(tree, string_builder_string(&name), &files.arena);
    CHECK(test_file_write(path, string_builder_string(&content)));
    return path;
}

static int32_t compare_uint64(const void *a, const void *b) {
    uint64_t value_a = *(const uint64_t *)a;
    uint64_t value_b = *(const uint64_t *)b;
    return value_a < value_b ? -1 : (value_a > value_b ? 1 : 0);
}

static void measure_tabs() {
    constexpr uint32_t TAB_COUNT = 100;
    static String paths[TAB_COUNT];
    for (uint32_t index = 0; index < TAB_COUNT; index += 1) paths[index] = source_file(index, 600);
    app_begin(1600, 1100, 2.0f, &tree, 1);
    CHECK(run("wait"));
    uint64_t empty_footprint = settled_footprint();
    uint64_t start = time_now();
    uint64_t longest_open_nanoseconds = 0;
    for (uint32_t index = 0; index < TAB_COUNT; index += 1) {
        uint64_t open_start = time_now();
        CHECK(app_open_path(&app, paths[index]));
        longest_open_nanoseconds = maximum(longest_open_nanoseconds, time_now() - open_start);
    }
    FrameTimes times = run_frames(start, active_document());
    CHECK(used_document_count() == TAB_COUNT && app.projects[app.active_project_index].tab_count == TAB_COUNT);
    uint64_t tabs_footprint = settled_footprint();
    printf("%u tabs of source files of 600 lines (%.0f KB each): opened and nothing left to do after %.1f ms, longest "
           "app_open_path %.3f ms, longest frame %.2f ms; footprint %.1f MB (%.2f MB a tab)\n",
           TAB_COUNT, (double)document_bytes(&app.documents[active_document()].document, &files.arena).size / 1024.0,
           milliseconds(times.idle_nanoseconds), milliseconds(longest_open_nanoseconds),
           milliseconds(times.longest_frame_nanoseconds), megabytes(tabs_footprint),
           (megabytes(tabs_footprint) - megabytes(empty_footprint)) / (double)TAB_COUNT);

    static uint64_t samples[2 * TAB_COUNT];
    for (uint32_t round = 0; round < 2 * TAB_COUNT; round += 1) {
        uint64_t frame_start = time_now();
        CHECK(run("key Control+Tab"));
        samples[round] = time_now() - frame_start;
        CHECK(run("wait"));
    }
    qsort(samples, 2 * TAB_COUNT, sizeof(uint64_t), compare_uint64);
    printf("    Control+Tab to the next of them, event to rendered frame: median %.2f ms, longest %.2f ms\n",
           milliseconds(samples[TAB_COUNT]), milliseconds(samples[2 * TAB_COUNT - 1]));

    start = time_now();
    while (app.projects[app.active_project_index].tab_count > 0) CHECK(tab_close(&app, app_active_tab(&app)));
    uint64_t close_nanoseconds = time_now() - start;
    run_frames(start, INVALID_INDEX);
    CHECK(used_document_count() == 0);
    uint64_t closed_footprint = settled_footprint();
    printf("    all closed: %.2f ms for the %u tab_close calls; footprint %.1f MB (%+.1f MB against empty)\n",
           milliseconds(close_nanoseconds), TAB_COUNT, megabytes(closed_footprint),
           megabytes(closed_footprint) - megabytes(empty_footprint));
    app_end();
    for (uint32_t index = 0; index < TAB_COUNT; index += 1) unlink(test_c_string(paths[index]));
}

// A window in which nothing happens draws nothing and uses no processor time, with a file open
// and its caret not blinking (a headless run) and with the caret blinking.
static void measure_idle(String path) {
    app_begin(1600, 1100, 2.0f, &path, 1);
    // The watches of this test are silent: no report of the making of the file arrives below,
    // where it would be drawn and nothing may be drawn.
    CHECK(run("wait") && app_wait_timeout_seconds(&app) < 0.0);
    printf("a window of 1600x1100 pixels with a source file: %.1f MB physical footprint\n", megabytes(settled_footprint()));
    hold("the window with a source file");
    static PlatformEvent events[256];
    for (uint32_t is_blinking = 0; is_blinking < 2; is_blinking += 1) {
        if (is_blinking == 1) {
            app.is_headless = false;
            CHECK(run("key Down"));
        }
        uint64_t drawn_frame_count = app.drawn_frame_count;
        uint64_t processor_start = processor_time();
        uint64_t start = time_now();
        uint64_t end = start + (memory_is_guarded() ? 300000000ull : 1500000000ull);
        uint32_t frame_count = 0;
        while (time_now() < end) {
            double timeout_seconds = app_wait_timeout_seconds(&app);
            double remaining_seconds = (double)(end - time_now()) / 1.0e9;
            double wait_seconds = timeout_seconds < 0.0 ? remaining_seconds : minimum(timeout_seconds, remaining_seconds);
            uint32_t event_count =
                platform_wait_events(events, minimum<uint32_t>(app_event_capacity(&app), 256), wait_seconds);
            if (event_count == 0 && timeout_seconds < 0.0) continue;
            app_run_frame(&app, events, event_count);
            frame_count += 1;
        }
        uint64_t used_nanoseconds = processor_time() - processor_start;
        double seconds = (double)(time_now() - start) / 1.0e9;
        printf("idle for %.1f s, caret %s: %u frames, %llu drawn, %.3f ms of processor time of the whole process "
               "(%.3f %% of one core); footprint at the end %.1f MB\n",
               seconds, is_blinking == 1 ? "blinking" : "not blinking", frame_count,
               (unsigned long long)(app.drawn_frame_count - drawn_frame_count), milliseconds(used_nanoseconds),
               (double)used_nanoseconds / 1.0e7 / seconds, megabytes(physical_footprint()));
        if (is_blinking == 0) CHECK(app.drawn_frame_count == drawn_frame_count);
        if (is_blinking == 1) CHECK(app.drawn_frame_count - drawn_frame_count <= (uint64_t)(seconds * 2.0) + 2);
    }
    app.is_headless = true;
    app_end();
}

int main(int argument_count, char **arguments) {
    app_tests_begin();
    tree = join(files.directory, "costs");
    CHECK(mkdir(test_c_string(tree), 0755) == 0);
    uint64_t megabyte_count = memory_is_guarded() ? 4 : 48;
    if (argument_count > 1) megabyte_count = strtoull(arguments[1], nullptr, 10);
    CHECK(megabyte_count >= 1 && megabyte_count <= 3072);
    if (argument_count > 2) hold_seconds = (uint32_t)minimum<uint64_t>(strtoull(arguments[2], nullptr, 10), 600);
    // A project of its own, made first: nothing changes in it while the idle window is watched.
    String idle_directory = join(files.directory, "idle");
    CHECK(mkdir(test_c_string(idle_directory), 0755) == 0);
    String idle_path = join(idle_directory, "idle.cpp");
    String source_path = source_file(1000, 600);
    CHECK(rename(test_c_string(source_path), test_c_string(idle_path)) == 0);

    measure_start();
    measure_large_file(megabyte_count << 20);
    measure_tabs();
    measure_idle(idle_path);

    test_files_end(&files);
    return test_finish("app_core_costs");
}
