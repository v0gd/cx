#include "app_test_helpers.h"

// Loads that are under way when the application ends (app/job.h): ten large files at once. What
// is judged is the work each load still reported behind its request, and what the next start
// finds. How long the end took is the clock and is only printed, for one load and for ten.
// CX_MEASURE_FULL=1 takes files of 1 GB.

constexpr uint32_t FILE_LIMIT = 10;
// What a load may still report behind the request: a megabyte that it reads, or the step of the
// scan for newlines (app/job.h).
constexpr uint64_t CANCELLED_WORK_SIZE_LIMIT = 4ull << 20;

static String paths[FILE_LIMIT];
static uint64_t file_size;

static void make_files() {
    const char *full = getenv("CX_MEASURE_FULL");
    bool is_full = full != nullptr && full[0] == '1' && test_is_measuring();
    // Larger than FILE_MEMORY_LOAD_SIZE_LIMIT, so that every file gets a private copy.
    file_size = is_full ? 1ull << 30 : 96ull << 20;
    for (uint32_t index = 0; index < FILE_LIMIT; index += 1) {
        char name[32];
        snprintf(name, sizeof(name), "large %02u.txt", index);
        paths[index] = test_path(&files, name);
        int32_t descriptor = open(test_c_string(paths[index]), O_CREAT | O_WRONLY | O_TRUNC, 0644);
        CHECK(descriptor >= 0 && ftruncate(descriptor, (off_t)file_size) == 0);
        if (descriptor >= 0) close(descriptor);
    }
}

// A first start with the files on its command line, up to its first frame, which is not run:
// their loads are started and none is taken.
static void start_application(uint32_t file_count) {
    app_forget_last_run();
    PlatformOptions platform_options = {};
    platform_options.is_headless = true;
    platform_options.headless_width = 1000;
    platform_options.headless_height = 400;
    platform_options.headless_scale_factor = 1.0f;
    CHECK(platform_create(&platform_options));
    AppOptions options = {};
    options.is_headless = true;
    options.headless_width = 1000;
    options.headless_height = 400;
    options.headless_scale_factor = 1.0f;
    for (uint32_t index = 0; index < file_count; index += 1) options.paths[index] = paths[index];
    options.path_count = file_count;
    app_create(&app, &options);
}

static JobState job_state(uint32_t job_index) {
    pthread_mutex_lock(&app.jobs.queue.mutex);
    JobState state = app.jobs.queue.states[job_index];
    pthread_mutex_unlock(&app.jobs.queue.mutex);
    return state;
}

static bool job_is_unfinished_load(uint32_t job_index) {
    JobState state = job_state(job_index);
    return (state == JobState::Queued || state == JobState::Running) &&
           app.jobs.items[job_index].kind == (uint8_t)JobKind::DocumentLoad;
}

// Waits until one load has read a quarter of its file. False when every load ended first.
static bool wait_for_loads_under_way() {
    uint64_t start = time_now_nanoseconds();
    while (test_seconds_since(start) < TEST_PATIENCE_SECONDS) {
        uint32_t unfinished_count = 0;
        for (uint32_t job_index = 0; job_index < JOB_LIMIT; job_index += 1) {
            if (!job_is_unfinished_load(job_index)) continue;
            unfinished_count += 1;
            if (app.jobs.items[job_index].control.done_size.load() >= file_size / 4) return true;
        }
        if (unfinished_count == 0) return false;
    }
    return false;
}

// What jobs_destroy does with the loads, one step at a time, so that what each of them reported
// can be read before the table is cleared: every load is asked to stop, and all of them are
// waited for. Returns how many loads were asked while they ran or waited for a worker.
static uint32_t loads_asked_together(uint32_t file_count, double *wait_seconds) {
    start_application(file_count);
    uint32_t job_indices[FILE_LIMIT];
    uint64_t asked_done_sizes[FILE_LIMIT];
    bool was_queued[FILE_LIMIT];
    uint32_t asked_count = 0;
    if (!wait_for_loads_under_way()) {
        app_end();
        return 0;
    }
    uint64_t start = time_now_nanoseconds();
    for (uint32_t job_index = 0; job_index < JOB_LIMIT && asked_count < FILE_LIMIT; job_index += 1) {
        if (!job_is_unfinished_load(job_index)) continue;
        job_request_cancel(&app, job_index);
        // Both read behind the request: the load had reported at most this when it could first see
        // it, and a load that still waits for a worker now begins with the request made.
        asked_done_sizes[asked_count] = app.jobs.items[job_index].control.done_size.load();
        was_queued[asked_count] = job_state(job_index) == JobState::Queued;
        job_indices[asked_count] = job_index;
        asked_count += 1;
    }
    while (job_queue_unfinished_count(&app.jobs.queue) > 0 && test_seconds_since(start) < TEST_PATIENCE_SECONDS) usleep(50);
    *wait_seconds = test_seconds_since(start);
    CHECK(job_queue_unfinished_count(&app.jobs.queue) == 0);
    uint32_t cancelled_count = 0;
    for (uint32_t index = 0; index < asked_count; index += 1) {
        const Job *job = &app.jobs.items[job_indices[index]];
        uint64_t end_done_size = job->control.done_size.load();
        const DocumentLoadResult *result = &job->document_load_result;
        // A load that had done all its work when it was asked has loaded its file.
        if (result->result == FileResult::Ok) continue;
        cancelled_count += 1;
        CHECK(result->result == FileResult::Cancelled && result->content.memory == nullptr);
        CHECK(end_done_size <= asked_done_sizes[index] + CANCELLED_WORK_SIZE_LIMIT);
        if (was_queued[index]) CHECK(end_done_size == 0);
        if (end_done_size > asked_done_sizes[index] + CANCELLED_WORK_SIZE_LIMIT) {
            fprintf(stderr, "a load had reported %llu bytes when it was asked and %llu at its end\n",
                    (unsigned long long)asked_done_sizes[index], (unsigned long long)end_done_size);
        }
    }
    CHECK(cancelled_count > 0);
    app_end();
    CHECK(test_directory_entry_count(test_user_path(&files, "cache")) == 0);
    return asked_count;
}

static void test_loads_asked_together() {
    uint32_t file_counts[2] = {1, FILE_LIMIT};
    for (uint32_t index = 0; index < 2; index += 1) {
        uint32_t asked_count = 0;
        double wait_seconds = 0.0;
        for (uint32_t attempt = 0; attempt < 8 && asked_count == 0; attempt += 1) {
            asked_count = loads_asked_together(file_counts[index], &wait_seconds);
        }
        CHECK(asked_count > 0);
        printf("%u loads of %llu MB asked to stop together: all had ended %.2f ms later\n", asked_count,
               (unsigned long long)(file_size >> 20), wait_seconds * 1e3);
    }
}

// The quit itself: a quit request with ten loads under way quits in that frame, and the next
// start has every tab.
static void test_quit_with_loads_under_way() {
    bool was_under_way = false;
    for (uint32_t attempt = 0; attempt < 8 && !was_under_way; attempt += 1) {
        start_application(FILE_LIMIT);
        was_under_way = wait_for_loads_under_way();
        PlatformEvent event = {};
        event.kind = PlatformEventKind::QuitRequest;
        app_run_frame(&app, &event, 1);
        CHECK(app.should_quit);
        uint64_t start = time_now_nanoseconds();
        app_end();
        if (was_under_way) {
            printf("a quit with %u loads of %llu MB under way: the application ended in %.2f ms\n", FILE_LIMIT,
                   (unsigned long long)(file_size >> 20), test_seconds_since(start) * 1e3);
        }
    }
    CHECK(was_under_way);
    CHECK(test_directory_entry_count(test_user_path(&files, "cache")) == 0);
    app_begin_again(1000, 400, 1.0f, nullptr, 0);
    CHECK(app.project_count == 1);
    if (app.project_count == 1) {
        const Project *project = &app.projects[app.active_project_index];
        CHECK(project->tab_count == FILE_LIMIT);
        for (uint32_t position = 0; position < project->tab_count; position += 1) {
            const AppDocument *entry = &app.documents[app.tabs[project->tab_indices[position]].document_index];
            char name[32];
            snprintf(name, sizeof(name), "large %02u.txt", position);
            CHECK(entry->is_loaded && entry->document.size == file_size);
            CHECK(string_equals(app_document_name(&app, app.tabs[project->tab_indices[position]].document_index),
                                string_from_c_string(name)));
        }
    }
    app_end();
}

int main() {
    app_tests_begin();
    make_files();
    test_loads_asked_together();
    test_quit_with_loads_under_way();
    test_files_end(&files);
    return test_finish("app_load_cancel");
}
