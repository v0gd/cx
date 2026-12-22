#include "test_app_measure.h"

// Jobs as the user meets them: which jobs are background jobs, how long a job the user waits for
// waits while many projects are being listed, how soon a cancelled job ends, and what happens while
// no job is free. Times are the clock and are only printed; what is judged is state and order.
// CX_MEASURE_FULL=1 uses fifteen projects of 100,000 files beside the one that is worked in, and
// CX_JOB_WAITS_WITHOUT_LIMIT=1 lets every worker run background jobs, to see what the limit is for.

constexpr uint32_t WORK_FILE_COUNT = 120;
constexpr uint64_t WAIT_NANOSECONDS_LIMIT = 60ull * 1000 * 1000 * 1000;

static String work_repository;
static String many_directories[APP_PROJECT_LIMIT];
static uint32_t many_count;
static uint32_t many_file_count;

struct SeenKind {
    uint32_t foreground_count;
    uint32_t background_count;
};

static SeenKind seen_kinds[256];
static uint64_t seen_sequences[JOB_LIMIT];

// Counts every job that is started and was not counted yet. A job that a frame starts is in the
// table at least until the next frame takes it.
static void note_jobs() {
    pthread_mutex_lock(&app.jobs.queue.mutex);
    for (uint32_t job_index = 0; job_index < JOB_LIMIT; job_index += 1) {
        JobState state = app.jobs.queue.states[job_index];
        if (state == JobState::Free || state == JobState::Preparing) continue;
        if (seen_sequences[job_index] == app.jobs.queue.start_sequences[job_index]) continue;
        seen_sequences[job_index] = app.jobs.queue.start_sequences[job_index];
        SeenKind *seen = &seen_kinds[app.jobs.items[job_index].kind];
        if (app.jobs.queue.is_background[job_index]) {
            seen->background_count += 1;
        } else {
            seen->foreground_count += 1;
        }
    }
    pthread_mutex_unlock(&app.jobs.queue.mutex);
}

static uint32_t unfinished_background_count() {
    uint32_t count = 0;
    pthread_mutex_lock(&app.jobs.queue.mutex);
    for (uint32_t job_index = 0; job_index < JOB_LIMIT; job_index += 1) {
        JobState state = app.jobs.queue.states[job_index];
        bool is_unfinished = state == JobState::Queued || state == JobState::Running;
        count += is_unfinished && app.jobs.queue.is_background[job_index] ? 1 : 0;
    }
    pthread_mutex_unlock(&app.jobs.queue.mutex);
    return count;
}

// One frame with the events that are there; waits a moment for a job when nothing is due.
static void run_frame_noting() {
    static PlatformEvent events[64];
    double timeout_seconds = app_wait_timeout_seconds(&app);
    double wait_seconds = timeout_seconds != 0.0 && app.jobs.started_count > 0 ? 0.002 : 0.0;
    uint32_t event_count = platform_wait_events(events, minimum<uint32_t>(app_event_capacity(&app), 64), wait_seconds);
    app_run_frame(&app, events, event_count);
    note_jobs();
}

static void run_until_idle_noting() {
    uint64_t start = time_now_nanoseconds();
    while (time_now_nanoseconds() - start < WAIT_NANOSECONDS_LIMIT) {
        if (app_wait_timeout_seconds(&app) < 0.0 && app.jobs.started_count == 0) break;
        run_frame_noting();
    }
}

static void send_noting(PlatformEvent event) {
    app_run_frame(&app, &event, 1);
    note_jobs();
}

static void work_repository_create() {
    work_repository = repository_create("work", "");
    uint64_t used_size = git_arena.used_size;
    String text = measure_source_text(&git_arena, 400, 0);
    String changed_text = measure_source_text(&git_arena, 400, 50);
    char name[32];
    for (uint32_t index = 0; index < WORK_FILE_COUNT; index += 1) {
        snprintf(name, sizeof(name), "work%03u.cpp", index);
        CHECK(test_file_write(path_in(work_repository, name), text));
    }
    commit_all(work_repository, "first");
    for (uint32_t index = 0; index < WORK_FILE_COUNT; index += 1) {
        snprintf(name, sizeof(name), "work%03u.cpp", index);
        CHECK(test_file_write(path_in(work_repository, name), changed_text));
    }
    arena_rewind(&git_arena, used_size);
}

static uint32_t kind_foreground(uint8_t kind) {
    return seen_kinds[kind].foreground_count;
}

static uint32_t kind_background(uint8_t kind) {
    return seen_kinds[kind].background_count;
}

// Work that grows with a project, a repository or a large file is a background job, and what the
// user waits for at the keyboard is none.
static void test_background_kinds() {
    memset(seen_kinds, 0, sizeof(seen_kinds));
    memset(seen_sequences, 0xFF, sizeof(seen_sequences));
    String large = test_path(&files, "large.txt");
    int32_t descriptor = open(test_c_string(large), O_CREAT | O_WRONLY, 0644);
    bool has_large = descriptor >= 0 && ftruncate(descriptor, (off_t)FILE_MEMORY_LOAD_SIZE_LIMIT + 1) == 0;
    if (descriptor >= 0) close(descriptor);

    app_begin(1200, 800, 2.0f, nullptr, 0);
    CHECK(app_open_path(&app, work_repository));
    note_jobs();
    run_until_idle_noting();
    CHECK(app_open_path(&app, path_in(work_repository, "work000.cpp")));
    note_jobs();
    run_until_idle_noting();
    CHECK(app.jobs.worker_count > JOB_FOREGROUND_WORKER_COUNT);
    CHECK(app.jobs.queue.background_limit == app.jobs.worker_count - JOB_FOREGROUND_WORKER_COUNT);
    CHECK(kind_foreground((uint8_t)JobKind::DocumentLoad) == 1 && kind_background((uint8_t)JobKind::DocumentLoad) == 0);
    CHECK(kind_background((uint8_t)ProjectFilesJobKind::Build) >= 1 &&
          kind_foreground((uint8_t)ProjectFilesJobKind::Build) == 0);
    CHECK(kind_foreground((uint8_t)ProjectGitJobKind::RepositoryOpen) == 1);
    CHECK(kind_background((uint8_t)ProjectGitJobKind::RepositoryOpen) == 0);
    CHECK(kind_background((uint8_t)ProjectGitJobKind::BaseResolve) >= 1);
    CHECK(kind_foreground((uint8_t)ProjectGitJobKind::BaseResolve) == 0);
    CHECK(kind_background((uint8_t)ProjectGitJobKind::ChangedFilesList) >= 1);
    CHECK(kind_foreground((uint8_t)ProjectGitJobKind::ChangedFilesList) == 0);
    CHECK(kind_foreground((uint8_t)ProjectGitJobKind::TabBaseLoad) == 1 &&
          kind_background((uint8_t)ProjectGitJobKind::TabBaseLoad) == 0);
    CHECK(kind_foreground((uint8_t)ProjectGitJobKind::DiffCompute) >= 1 &&
          kind_background((uint8_t)ProjectGitJobKind::DiffCompute) == 0);

    send_noting(text_event("typed "));
    send_noting(key_event(Key::S, MODIFIER_COMMAND, false));
    run_until_idle_noting();
    CHECK(kind_foreground((uint8_t)JobKind::DocumentSave) == 1 && kind_background((uint8_t)JobKind::DocumentSave) == 0);

    if (has_large) {
        CHECK(app_open_path(&app, large));
        note_jobs();
        run_until_idle_noting();
        CHECK(kind_background((uint8_t)JobKind::DocumentLoad) == 1 && kind_foreground((uint8_t)JobKind::DocumentLoad) == 1);
        CHECK(active_file_is("large.txt") && app.documents[active_document()].is_loaded);
        // Its memory is given back by a job nobody waits for.
        send_noting(key_event(Key::W, MODIFIER_COMMAND, false));
        run_until_idle_noting();
        CHECK(kind_background((uint8_t)JobKind::DocumentDispose) >= 1 &&
              kind_foreground((uint8_t)JobKind::DocumentDispose) == 0);
    } else {
        printf("  no sparse file on this volume: the load of a large file is not looked at\n");
    }
    app_end();
    unlink(test_c_string(large));
}

// While no job is free, what wants one keeps wanting it without asking for a frame or a time, and
// gets it in the frame that takes a finished job.
static void test_no_free_job() {
    String paths[] = {work_repository, path_in(work_repository, "work000.cpp")};
    app_begin(1200, 800, 2.0f, paths, 2);
    CHECK(run("wait\nkey Command+P\ntext work00\nwait"));
    const QuickOpen *quick_open = &app.quick_open;
    uint32_t row_count = quick_open->row_count;
    CHECK(quick_open->is_open && quick_open->are_rows_matches && row_count > 1);

    static uint32_t held_jobs[JOB_LIMIT];
    uint32_t held_count = 0;
    for (uint32_t job_index = job_allocate(&app, JOB_KIND_NONE); job_index != INVALID_INDEX;
         job_index = job_allocate(&app, JOB_KIND_NONE)) {
        held_jobs[held_count] = job_index;
        held_count += 1;
    }
    CHECK(held_count == JOB_LIMIT);

    // The search of the next pattern, the write of the session, the check of the files that the
    // focus asks for and a list of the files of the project all want a job.
    PlatformEvent event = text_event("1");
    app_run_frame(&app, &event, 1);
    uint32_t project_index = project_of(work_repository);
    platform_test_add_watch_change(app.projects[project_index].watch_id, work_repository, true);
    for (uint32_t frame = 0; frame < 8; frame += 1) {
        static PlatformEvent events[64];
        app.headless_time_nanoseconds += 2 * SESSION_WRITE_DELAY_NANOSECONDS;
        uint32_t event_count = platform_wait_events(events, 64, 0.0);
        app_run_frame(&app, events, event_count);
    }
    const ProjectFiles *project_files = &app.projects[project_index].files;
    CHECK(quick_open->is_search_wanted && !quick_open->has_job && quick_open->row_count == row_count);
    CHECK(app.session.is_write_requested && app.session.write_job_index == INVALID_INDEX);
    CHECK(project_files->has_changes && project_files->build_job_index == INVALID_INDEX);
    CHECK(app.jobs.started_count == 0);
    // Nothing is due: the main loop sleeps until a job finishes.
    double timeout_seconds = app_wait_timeout_seconds(&app);
    CHECK(timeout_seconds < 0.0);
    if (timeout_seconds >= 0.0) printf("  with no free job a frame is due in %.3f s\n", timeout_seconds);

    // The jobs finish: the frame that takes them starts everything that waited.
    uint64_t build_count = project_files->build_count;
    for (uint32_t index = 0; index < held_count; index += 1) job_start(&app, held_jobs[index], JOB_LANE_NONE);
    app_run_until_idle(&app);
    CHECK(!quick_open->is_search_wanted && !quick_open->has_job && quick_open->are_rows_matches &&
          quick_open->row_count == 1);
    CHECK(!app.session.is_write_requested);
    CHECK(!project_files->has_changes && project_files->build_count > build_count);
    CHECK(run("key Escape\nwait"));
    app_end();
}

// The frame that takes a job gives the memory of its arena back to the system (app/job.h,
// jobs_take_finished): what the main loop thread pays when a job has filled its arena.
static void test_release_of_filled_arena() {
    app_begin(1200, 800, 2.0f, nullptr, 0);
    CHECK(run("wait"));
    uint64_t sizes[] = {16ull << 20, measure_scale(JOB_ARENA_SIZE, JOB_ARENA_SIZE, 32ull << 20)};
    for (uint32_t index = 0; index < 2; index += 1) {
        uint32_t job_index = job_allocate(&app, JOB_KIND_NONE);
        CHECK(job_index != INVALID_INDEX);
        if (job_index == INVALID_INDEX) break;
        Arena *arena = &app.jobs.items[job_index].arena;
        uint8_t *bytes = arena_allocate(arena, sizes[index], 1);
        CHECK(bytes != nullptr);
        if (bytes != nullptr) memset(bytes, 1, sizes[index]);
        uint64_t footprint = physical_footprint();
        job_start(&app, job_index, JOB_LANE_NONE);
        uint64_t worst_nanoseconds = 0;
        while (app.jobs.started_count > 0) {
            static PlatformEvent events[64];
            uint32_t event_count = platform_wait_events(events, 64, 1.0);
            uint64_t start = thread_processor_nanoseconds();
            app_run_frame(&app, events, event_count);
            worst_nanoseconds = maximum(worst_nanoseconds, thread_processor_nanoseconds() - start);
        }
        printf("  the frame that takes a job whose arena holds %llu MB: %.3f ms of the main loop thread; footprint %.1f MB "
               "before, %.1f MB after\n",
               (unsigned long long)(sizes[index] >> 20), (double)worst_nanoseconds / 1e6, (double)footprint / 1048576.0,
               (double)physical_footprint() / 1048576.0);
        CHECK(arena->used_size == 0);
        if (!memory_is_guarded()) CHECK(physical_footprint() + sizes[index] / 2 < footprint);
        if (test_is_measuring()) CHECK(worst_nanoseconds < APP_HEADLESS_FRAME_NANOSECONDS);
    }
    app_end();
}

struct WaitSamples {
    double seconds[256];
    uint32_t count;
    uint32_t busy_count;   // samples taken while every worker that runs background jobs ran one
};

static void samples_add(WaitSamples *samples, uint64_t start, bool is_busy) {
    if (samples->count == 256) return;
    samples->seconds[samples->count] = test_seconds_since(start);
    samples->count += 1;
    samples->busy_count += is_busy ? 1 : 0;
}

static void samples_print(const char *what, WaitSamples *samples) {
    for (uint32_t index = 1; index < samples->count; index += 1) {
        for (uint32_t other = index; other > 0 && samples->seconds[other] < samples->seconds[other - 1]; other -= 1) {
            double swapped = samples->seconds[other];
            samples->seconds[other] = samples->seconds[other - 1];
            samples->seconds[other - 1] = swapped;
        }
    }
    if (samples->count == 0) {
        printf("  %-44s no sample\n", what);
        return;
    }
    printf("  %-44s %3u samples, %3u with every background worker busy: median %8.2f ms, worst %8.2f ms\n", what,
           samples->count, samples->busy_count, samples->seconds[samples->count / 2] * 1e3,
           samples->seconds[samples->count - 1] * 1e3);
}

static bool are_many_projects_listed() {
    for (uint32_t project = 0; project < many_count; project += 1) {
        uint32_t project_index = project_of(many_directories[project]);
        if (project_index == INVALID_INDEX) return false;
        const ProjectGit *git = &app.projects[project_index].git;
        if (!project_files_index(&app, project_index)->is_complete || !git->has_listed) return false;
    }
    return true;
}

// The user works in a small project while fifteen large ones are opened beside it: what the user
// asks for there (a file, its hunks, a search in quick open) does not wait for the lists.
static void test_waits_beside_many_projects() {
    measure_many_projects(many_count, many_file_count, many_directories);
    String paths[] = {work_repository, path_in(work_repository, "work000.cpp")};
    app_begin(1600, 1000, 2.0f, paths, 2);
    CHECK(run("wait"));
    uint32_t work_project = project_of(work_repository);
    uint64_t start = time_now_nanoseconds();
    for (uint32_t project = 0; project < many_count; project += 1) CHECK(app_open_path(&app, many_directories[project]));
    project_select(&app, work_project);
    // For comparison: every worker runs background jobs, as before there were any.
    const char *comparison = getenv("CX_JOB_WAITS_WITHOUT_LIMIT");
    if (comparison != nullptr && comparison[0] == '1')
        job_queue_set_background_limit(&app.jobs.queue, app.jobs.worker_count);
    uint32_t background_limit = app.jobs.queue.background_limit;

    static WaitSamples load_samples, hunk_samples, search_samples, frame_samples;
    load_samples = hunk_samples = search_samples = frame_samples = {};
    uint32_t round = 0;
    uint32_t busy_round_count = 0;
    bool is_listed = false;
    double listed_seconds = 0.0;
    char name[32];
    while (round + 1 < WORK_FILE_COUNT && test_seconds_since(start) < 120.0) {
        if (!is_listed && are_many_projects_listed()) {
            is_listed = true;
            listed_seconds = test_seconds_since(start);
        }
        if (is_listed && round >= 8) break;
        round += 1;
        bool is_busy = unfinished_background_count() >= background_limit;
        busy_round_count += is_busy ? 1 : 0;

        // A file that was not open yet, and its hunks.
        snprintf(name, sizeof(name), "work%03u.cpp", round);
        uint64_t used_size = git_arena.used_size;
        uint64_t sample_start = time_now_nanoseconds();
        CHECK(app_open_path(&app, path_in(work_repository, name)));
        arena_rewind(&git_arena, used_size);
        uint32_t document_index = active_document();
        while (!app.documents[document_index].is_loaded && test_seconds_since(sample_start) < 60.0) run_frame_noting();
        samples_add(&load_samples, sample_start, is_busy);
        const Tab *tab = &app.tabs[app_active_tab(&app)];
        while (!tab->diff.has_hunks && test_seconds_since(sample_start) < 60.0) run_frame_noting();
        samples_add(&hunk_samples, sample_start, is_busy);
        CHECK(app.documents[document_index].is_loaded && tab->diff.has_hunks && tab->diff.hunks.count > 0);

        // A search in quick open.
        send_noting(key_event(Key::P, MODIFIER_COMMAND, false));
        snprintf(name, sizeof(name), "work%03u", round);
        sample_start = time_now_nanoseconds();
        send_noting(text_event(name));
        const QuickOpen *quick_open = &app.quick_open;
        while ((quick_open->is_search_wanted || quick_open->has_job) && test_seconds_since(sample_start) < 60.0) {
            run_frame_noting();
        }
        samples_add(&search_samples, sample_start, is_busy);
        CHECK(quick_open->are_rows_matches && quick_open->row_count == 1);
        send_noting(key_event(Key::Escape, 0, false));

        // A frame that scrolls: the clock, for what the workers take from the main loop thread.
        sample_start = time_now_nanoseconds();
        send_noting(key_event(Key::PageDown, 0, false));
        samples_add(&frame_samples, sample_start, is_busy);
        for (uint32_t frame = 0; frame < 4; frame += 1) run_frame_noting();
    }
    while (!are_many_projects_listed() && test_seconds_since(start) < 300.0) run_frame_noting();
    if (!is_listed) listed_seconds = test_seconds_since(start);
    CHECK(are_many_projects_listed());
    printf("  %u projects of %u files beside the project that is worked in: listed after %.2f s; %u workers, %u of them "
           "for background jobs\n",
           many_count, many_file_count, listed_seconds, app.jobs.worker_count, background_limit);
    printf("  %u rounds, %u of them begun with every background worker busy\n", round, busy_round_count);
    samples_print("a file opened until it is loaded", &load_samples);
    samples_print("a file opened until its hunks are there", &hunk_samples);
    samples_print("a pattern typed in quick open until its rows", &search_samples);
    samples_print("a frame that scrolls by a page (clock)", &frame_samples);
    run_until_idle_noting();
    app_end();
}

struct CancelledKind {
    uint32_t count;
    double worst_seconds;
};

static const char *kind_name(uint8_t kind) {
    if (kind == (uint8_t)JobKind::DocumentLoad) return "load of a document";
    if (kind == (uint8_t)JobKind::DocumentDispose) return "disposal of a document";
    if (kind == (uint8_t)ProjectFilesJobKind::Build) return "list of the files of a project";
    if (kind == (uint8_t)ProjectFilesJobKind::Release) return "release of a list of files";
    if (kind == (uint8_t)ProjectGitJobKind::RepositoryOpen) return "open of a repository";
    if (kind == (uint8_t)ProjectGitJobKind::BaseResolve) return "files of the base";
    if (kind == (uint8_t)ProjectGitJobKind::BaseCheck) return "check of the base";
    if (kind == (uint8_t)ProjectGitJobKind::ChangedFilesList) return "list of the changed files";
    if (kind == (uint8_t)ProjectGitJobKind::TabBaseLoad) return "base of a tab";
    if (kind == (uint8_t)ProjectGitJobKind::DiffCompute) return "hunks of a tab";
    if (kind == (uint8_t)QuickOpenJobKind::Search) return "search of quick open";
    if (kind == (uint8_t)SessionJobKind::Start) return "start of the session";
    return "another job";
}

// Every job that runs while many projects are being listed and a large file is being loaded is
// asked to stop, as closing its project or tab asks it: how long until it has ended.
static void test_cancellation() {
    String large = test_path(&files, "larger.txt");
    int32_t descriptor = open(test_c_string(large), O_CREAT | O_WRONLY, 0644);
    uint64_t large_size = measure_scale(8ull << 30, 1ull << 30, 96ull << 20);
    bool has_large = descriptor >= 0 && ftruncate(descriptor, (off_t)large_size) == 0;
    if (descriptor >= 0) close(descriptor);

    static CancelledKind cancelled_kinds[256];
    memset(cancelled_kinds, 0, sizeof(cancelled_kinds));
    double worst_seconds = 0.0;
    uint32_t cancelled_count = 0;
    // The jobs of a start come one after another (open, files of the base, changed files), so the
    // start is cut short at several moments.
    for (uint32_t attempt = 0; attempt < 4; attempt += 1) {
        String paths[APP_PROJECT_LIMIT + 1];
        for (uint32_t project = 0; project < many_count; project += 1) paths[project] = many_directories[project];
        paths[many_count] = large;
        measure_app_begin_starting(1200, 800, paths, many_count + (has_large ? 1 : 0), true);
        uint64_t run_start = time_now_nanoseconds();
        uint64_t run_nanoseconds = (uint64_t)attempt * measure_scale(400000000, 20000000, 5000000);
        run_frame_noting();
        while (time_now_nanoseconds() - run_start < run_nanoseconds) run_frame_noting();

        static uint8_t kinds[JOB_LIMIT];
        static bool is_waited_for[JOB_LIMIT];
        uint32_t waited_count = 0;
        pthread_mutex_lock(&app.jobs.queue.mutex);
        for (uint32_t job_index = 0; job_index < JOB_LIMIT; job_index += 1) {
            JobState state = app.jobs.queue.states[job_index];
            is_waited_for[job_index] = state == JobState::Queued || state == JobState::Running;
            kinds[job_index] = app.jobs.items[job_index].kind;
            waited_count += is_waited_for[job_index] ? 1 : 0;
        }
        pthread_mutex_unlock(&app.jobs.queue.mutex);
        uint64_t cancel_start = time_now_nanoseconds();
        for (uint32_t job_index = 0; job_index < JOB_LIMIT; job_index += 1) {
            if (is_waited_for[job_index]) job_request_cancel(&app, job_index);
        }
        while (waited_count > 0 && test_seconds_since(cancel_start) < 60.0) {
            usleep(50);
            pthread_mutex_lock(&app.jobs.queue.mutex);
            double seconds = test_seconds_since(cancel_start);
            for (uint32_t job_index = 0; job_index < JOB_LIMIT; job_index += 1) {
                if (!is_waited_for[job_index] || app.jobs.queue.states[job_index] != JobState::Finished) continue;
                is_waited_for[job_index] = false;
                waited_count -= 1;
                CancelledKind *cancelled = &cancelled_kinds[kinds[job_index]];
                cancelled->count += 1;
                cancelled->worst_seconds = maximum(cancelled->worst_seconds, seconds);
                worst_seconds = maximum(worst_seconds, seconds);
                cancelled_count += 1;
            }
            pthread_mutex_unlock(&app.jobs.queue.mutex);
        }
        CHECK(waited_count == 0);
        uint64_t end_start = time_now_nanoseconds();
        app_end();
        printf("  cut short %4.0f ms after the start: the application ended in %.1f ms\n", (double)run_nanoseconds / 1e6,
               test_seconds_since(end_start) * 1e3);
    }
    printf("  %u jobs asked to stop while %u projects of %u files were listed%s; the last ended after %.2f ms\n",
           cancelled_count, many_count, many_file_count, has_large ? " and a sparse file was loaded" : "",
           worst_seconds * 1e3);
    for (uint32_t kind = 0; kind < 256; kind += 1) {
        if (cancelled_kinds[kind].count == 0) continue;
        printf("    %-32s %4u jobs, the slowest ended after %8.2f ms\n", kind_name((uint8_t)kind),
               cancelled_kinds[kind].count, cancelled_kinds[kind].worst_seconds * 1e3);
    }
    unlink(test_c_string(large));
}

int main() {
    project_git_tests_begin();
    measure_print_load();
    many_count = (uint32_t)measure_scale(APP_PROJECT_LIMIT - 1, 6, 2);
    many_file_count = (uint32_t)measure_scale(100000, 3000, 100);
    work_repository_create();

    test_background_kinds();
    test_no_free_job();
    test_release_of_filled_arena();
    test_waits_beside_many_projects();
    test_cancellation();

    measure_print_load();
    project_git_tests_end();
    return test_finish("app_job_waits");
}
