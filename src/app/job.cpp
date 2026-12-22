#include "app/job.h"

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#include "app/app.h"

// A job arena that grew beyond this returns its memory to the OS when the job is released.
constexpr uint64_t JOB_ARENA_KEPT_SIZE = 1ull << 20;
constexpr uint32_t JOB_CLOSE_POLL_MICROSECONDS = 500;
// Unfinished in-place rewrites a save job looks through for its own.
constexpr uint32_t DOCUMENT_RECOVERY_LIMIT = 256;

static void document_load_execute(Job *job) {
    const DocumentLoadParameters *parameters = &job->document_load_parameters;
    DocumentLoadResult *result = &job->document_load_result;
    result->result = file_load(parameters->path, DOCUMENT_FILE_SIZE_LIMIT, &result->content, &job->control);
    if (result->result != FileResult::Ok) return;
    job->control.done_size.store(0, std::memory_order_relaxed);
    job_control_set_total_size(&job->control, result->content.text.bytes.size);
    String bytes = result->content.text.bytes;
    if (!document_create(&result->document, bytes, parameters->first_change_sequence, &job->control)) {
        file_content_destroy(&result->content);
        result->result = FileResult::Cancelled;
        return;
    }
    result->indentation = indentation_detect({bytes.data, minimum(bytes.size, APP_DOCUMENT_SAMPLE_SIZE)});
}

static void document_save_execute(Job *job) {
    DocumentSaveResult *result = &job->document_save_result;
    const FileSaveRequest *request = &job->document_save_parameters.request;
    result->result = file_save(request, &result->outcome, &job->control);
    if (result->result == FileResult::AccessDenied) {
        FileIdentity identity = {};
        bool is_file = file_identity_read(request->path, &identity) == FileResult::Ok && identity.is_present;
        result->is_file_read_only =
            is_file && faccessat(AT_FDCWD, (const char *)request->path.data, W_OK, AT_EACCESS) != 0 && errno == EACCES;
        result->is_file_unreadable = result->is_file_read_only &&
                                     faccessat(AT_FDCWD, (const char *)request->path.data, R_OK, AT_EACCESS) != 0 &&
                                     errno == EACCES;
    } else if (result->result == FileResult::ChangedOnDisk) {
        if (file_identity_read(request->path, &result->found_identity) != FileResult::Ok) result->found_identity = {};
    } else if (result->result == FileResult::InPlaceRewriteIncomplete) {
        FileRecovery *recoveries = nullptr;
        uint32_t recovery_count = 0;
        FileResult list_result = file_recovery_list(DOCUMENT_RECOVERY_LIMIT, &job->arena, &recoveries, &recovery_count);
        for (uint32_t index = 0; index < recovery_count && list_result == FileResult::Ok; index += 1) {
            if (string_equals(recoveries[index].path, request->path))
                result->recovery_path = recoveries[index].recovery_path;
        }
    }
}

static void document_check_execute(Job *job) {
    DocumentCheckParameters *parameters = &job->document_check_parameters;
    for (uint32_t index = 0; index < parameters->item_count; index += 1) {
        DocumentCheckItem *item = &parameters->items[index];
        item->result = job_control_is_cancel_requested(&job->control) ? FileResult::Cancelled
                                                                      : file_identity_read(item->path, &item->identity);
    }
}

static void document_dispose_execute(Job *job) {
    document_destroy(&job->document_dispose_parameters.document);
    file_content_destroy(&job->document_dispose_parameters.content);
}

void job_execute(Job *job) {
    uint8_t kind = job->kind;
    if (kind == (uint8_t)JobKind::DocumentLoad)
        document_load_execute(job);
    else if (kind == (uint8_t)JobKind::DocumentSave)
        document_save_execute(job);
    else if (kind == (uint8_t)JobKind::DocumentCheck)
        document_check_execute(job);
    else if (kind == (uint8_t)JobKind::DocumentDispose)
        document_dispose_execute(job);
    else if (kind < JOB_KIND_PROJECT_FILES_FIRST)
        return;
    else if (kind < JOB_KIND_PROJECT_GIT_FIRST)
        project_files_execute_job(job);
    else if (kind < JOB_KIND_SIDE_PANEL_FIRST)
        project_git_execute_job(job);
    else if (kind < JOB_KIND_FIND_STRIP_FIRST)
        side_panel_execute_job(job);
    else if (kind < JOB_KIND_QUICK_OPEN_FIRST)
        find_strip_execute_job(job);
    else if (kind < JOB_KIND_SESSION_FIRST)
        quick_open_execute_job(job);
    else if (kind < JOB_KIND_END)
        session_execute_job(job);
}

static void job_handle(App *app, uint32_t job_index) {
    uint8_t kind = app->jobs.items[job_index].kind;
    if (kind < JOB_KIND_PROJECT_FILES_FIRST)
        app_document_handle_job(app, job_index);
    else if (kind < JOB_KIND_PROJECT_GIT_FIRST)
        project_files_handle_job(app, job_index);
    else if (kind < JOB_KIND_SIDE_PANEL_FIRST)
        project_git_handle_job(app, job_index);
    else if (kind < JOB_KIND_FIND_STRIP_FIRST)
        side_panel_handle_job(app, job_index);
    else if (kind < JOB_KIND_QUICK_OPEN_FIRST)
        find_strip_handle_job(app, job_index);
    else if (kind < JOB_KIND_SESSION_FIRST)
        quick_open_handle_job(app, job_index);
    else if (kind < JOB_KIND_END)
        session_handle_job(app, job_index);
}

static void *job_worker_thread_entry(void *parameter) {
    Jobs *jobs = (Jobs *)parameter;
    for (;;) {
        uint32_t job_index = job_queue_wait(&jobs->queue);
        if (job_index == INVALID_INDEX) break;
        job_execute(&jobs->items[job_index]);
        job_queue_finish(&jobs->queue, job_index);
        platform_wake();
    }
    return nullptr;
}

void jobs_create(App *app) {
    Jobs *jobs = &app->jobs;
    job_queue_create(&jobs->queue);
    int64_t core_count = sysconf(_SC_NPROCESSORS_ONLN);
    uint32_t wanted_count = (uint32_t)clamp<int64_t>(core_count - 2, JOB_FOREGROUND_WORKER_COUNT + 1, JOB_WORKER_LIMIT);
    for (uint32_t index = 0; index < wanted_count; index += 1) {
        if (pthread_create(&jobs->workers[jobs->worker_count], nullptr, job_worker_thread_entry, jobs) != 0) break;
        jobs->worker_count += 1;
    }
    // Without a worker no file could be loaded or saved; the OS refuses a thread only when the
    // process is out of resources, as it refuses memory (memory_reserve).
    ASSERT(jobs->worker_count > 0);
    uint32_t background_count =
        jobs->worker_count > JOB_FOREGROUND_WORKER_COUNT ? jobs->worker_count - JOB_FOREGROUND_WORKER_COUNT : 1;
    job_queue_set_background_limit(&jobs->queue, background_count);
}

static void job_release(App *app, uint32_t job_index) {
    Job *job = &app->jobs.items[job_index];
    bool is_large = job->arena.used_size > JOB_ARENA_KEPT_SIZE;
    arena_rewind(&job->arena, 0);
    if (is_large) arena_release_unused(&job->arena);
    job->kind = JOB_KIND_NONE;
    job_queue_release(&app->jobs.queue, job_index);
}

void jobs_destroy(App *app) {
    Jobs *jobs = &app->jobs;
    if (!jobs->queue.is_created) return;
    for (uint32_t job_index = 0; job_index < JOB_LIMIT; job_index += 1) {
        if (jobs->items[job_index].kind != (uint8_t)JobKind::DocumentSave) job_request_cancel(app, job_index);
    }
    // Every started job runs to its end, cancelled or not: closing the queue earlier would leave
    // queued saves unwritten.
    while (job_queue_unfinished_count(&jobs->queue) > 0) usleep(JOB_CLOSE_POLL_MICROSECONDS);
    job_queue_close(&jobs->queue);
    for (uint32_t index = 0; index < jobs->worker_count; index += 1) pthread_join(jobs->workers[index], nullptr);
    jobs_take_finished(app);
    job_queue_destroy(&jobs->queue);
    for (uint32_t job_index = 0; job_index < JOB_LIMIT; job_index += 1) arena_destroy(&jobs->items[job_index].arena);
    memset((void *)jobs, 0, sizeof(*jobs));
}

uint32_t job_allocate(App *app, uint8_t kind) {
    uint32_t job_index = job_queue_allocate(&app->jobs.queue);
    if (job_index == INVALID_INDEX) return INVALID_INDEX;
    Job *job = &app->jobs.items[job_index];
    Arena arena = job->arena;
    memset((void *)job, 0, sizeof(*job));
    job->arena = arena;
    if (job->arena.memory == nullptr) job->arena = arena_create(JOB_ARENA_SIZE);
    job->kind = kind;
    job->document_index = INVALID_INDEX;
    job->project_index = INVALID_INDEX;
    job->tab_index = INVALID_INDEX;
    return job_index;
}

void job_set_background(App *app, uint32_t job_index) {
    job_queue_set_background(&app->jobs.queue, job_index);
}

void job_start(App *app, uint32_t job_index, uint32_t lane) {
    app->jobs.started_count += 1;
    job_queue_start(&app->jobs.queue, job_index, lane);
}

void job_discard(App *app, uint32_t job_index) {
    job_release(app, job_index);
}

void job_request_cancel(App *app, uint32_t job_index) {
    app->jobs.items[job_index].control.is_cancel_requested.store(true, std::memory_order_relaxed);
}

void job_set_unchanged(App *app, uint32_t job_index) {
    app->jobs.items[job_index].is_unchanged = true;
}

uint32_t jobs_take_finished(App *app) {
    uint32_t taken_count = 0;
    app->jobs.taken_changed_count = 0;
    for (;;) {
        uint32_t job_index = job_queue_take_finished(&app->jobs.queue);
        if (job_index == INVALID_INDEX) break;
        app->jobs.started_count -= 1;
        job_handle(app, job_index);
        app->jobs.taken_changed_count += app->jobs.items[job_index].is_unchanged ? 0 : 1;
        job_release(app, job_index);
        taken_count += 1;
    }
    return taken_count;
}

uint32_t job_progress_percent(const Job *job) {
    uint64_t total_size = job->control.total_size.load(std::memory_order_relaxed);
    uint64_t done_size = job->control.done_size.load(std::memory_order_relaxed);
    if (total_size == 0) return 0;
    if (done_size >= total_size) return 100;
    return (uint32_t)((double)done_size * 100.0 / (double)total_size);
}
