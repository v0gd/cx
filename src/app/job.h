#pragma once

#include <pthread.h>

#include "app/find_strip.h"
#include "app/indentation.h"
#include "app/job_kind.h"
#include "app/job_queue.h"
#include "app/project_files.h"
#include "app/project_git.h"
#include "app/quick_open.h"
#include "app/session.h"
#include "app/side_panel.h"
#include "base/base.h"
#include "base/job_control.h"
#include "base/memory.h"
#include "file/file.h"
#include "text/document.h"

struct App;

// Jobs: work that is proportional to a file, a repository or a directory runs on a worker thread.
// App.jobs is a table indexed like App.job_queue (app/job_queue.h); the state of a job in the
// queue says which thread may touch its entry.
//
//     main loop thread                               worker thread (job_execute)
//     index = job_allocate(app, kind);
//     <fill app->jobs[index] parameters, copying
//      what they point to into its arena>
//     job_start(app, index, lane);                   reads the parameters, writes the results
//     ... a later frame takes it when finished:      and the arena, looks at control
//     <part>_handle_job(app, index)                  platform_wake()
//     (the core then releases the job)
//
// What the parameters of a job point to is immutable while the job runs: a DocumentSnapshot, a
// path copied into the job's arena, a DiffBase. Whoever lends such data counts the jobs it lent it
// to and is not destroyed or reused before every one of them was taken. To close something that
// jobs still use, request their cancellation (job_request_cancel) and finish closing when the
// last one is taken.
//
// Kinds. A kind is a number; each part of the application owns a range of them and declares its
// own kinds, parameters and results in its own header, so that a new kind touches only that
// part's files: its enum, its two structs, and its <part>_execute_job and <part>_handle_job.

// The kinds of the core.
enum struct JobKind : uint8_t {
    DocumentLoad = JOB_KIND_CORE_FIRST,
    DocumentSave,
    DocumentCheck,
    DocumentDispose,
};

constexpr uint64_t JOB_ARENA_SIZE = 256ull << 20;
constexpr uint32_t JOB_WORKER_LIMIT = 8;
// The lanes of project_git, two per entry of its repository table, for the jobs that read a
// GitRepository (app/project_git.h).
constexpr uint32_t JOB_LANE_PROJECT_FIRST = 0;

// Larger files are refused (FileResult::TooLarge).
constexpr uint64_t DOCUMENT_FILE_SIZE_LIMIT = 1ull << 38;

struct DocumentLoadParameters {
    String path;                       // resolved, in the job's arena
    uint64_t first_change_sequence;    // for document_create
};

// After Ok the job hands over `content` and `document`, which was created from content.text.bytes;
// after every other result both are zero-filled. The control counts two passes over the file, the
// load and the scan for newlines, each from 0 to total_size. `indentation` is what the first
// APP_DOCUMENT_SAMPLE_SIZE bytes of the text use.
struct DocumentLoadResult {
    FileResult result;
    FileContent content;
    Document document;
    IndentationStyle indentation;
};

struct DocumentSaveParameters {
    FileSaveRequest request;           // its path and snapshot are in the job's arena
    DocumentSnapshot snapshot;
};

// Beside what file_save returned, what the application needs to decide how to go on, found by the
// job because it takes system calls:
struct DocumentSaveResult {
    FileResult result;
    FileSaveOutcome outcome;
    // After AccessDenied: the file exists and the process may not write to it, which is what
    // FileSaveRequest.should_replace_read_only_file overcomes.
    bool is_file_read_only;
    // After ChangedOnDisk: what the path holds now (file_identity_read).
    FileIdentity found_identity;
    // After InPlaceRewriteIncomplete: the recovery file that holds the complete content, in the
    // job's arena; empty when file_recovery_list does not name one for the path.
    String recovery_path;
};

// One document whose file a check job looks at: file_identity_read of `path`.
struct DocumentCheckItem {
    uint32_t document_index;
    FileIdentity expected_identity;   // AppDocument.identity when the job started
    String path;               // in the job's arena
    FileResult result;
    FileIdentity identity;
};

struct DocumentCheckParameters {
    DocumentCheckItem *items;  // in the job's arena; the job fills in result and identity
    uint32_t item_count;
};

// A Document and its FileContent that nobody uses any more: the job destroys them, which costs
// O(size) of system calls.
struct DocumentDisposeParameters {
    Document document;
    FileContent content;
};

struct Job {
    uint8_t kind;
    JobControl control;
    // Parameters and results beyond the structs below. Created when the entry is first used,
    // emptied when the job is released.
    Arena arena;
    // What the job is for, as the main loop thread needs it when the job is taken; INVALID_INDEX
    // where it does not apply. The worker thread does not read them.
    uint32_t document_index;
    uint32_t project_index;
    uint32_t tab_index;

    DocumentLoadParameters document_load_parameters;
    DocumentLoadResult document_load_result;
    DocumentSaveParameters document_save_parameters;
    DocumentSaveResult document_save_result;
    DocumentCheckParameters document_check_parameters;
    DocumentDisposeParameters document_dispose_parameters;

    ProjectFilesJobParameters project_files_parameters;
    ProjectFilesJobResult project_files_result;
    ProjectGitJobParameters project_git_parameters;
    ProjectGitJobResult project_git_result;
    SidePanelJobParameters side_panel_parameters;
    SidePanelJobResult side_panel_result;
    FindStripJobParameters find_strip_parameters;
    FindStripJobResult find_strip_result;
    QuickOpenJobParameters quick_open_parameters;
    QuickOpenJobResult quick_open_result;
    SessionJobParameters session_parameters;
    SessionJobResult session_result;
};

struct Jobs {
    JobQueue queue;
    Job items[JOB_LIMIT];
    pthread_t workers[JOB_WORKER_LIMIT];
    uint32_t worker_count;
    // Jobs started and not yet taken; the main loop thread counts them.
    uint32_t started_count;
};

// Starts the worker threads: the cores of the machine minus two, at least 1 and at most
// JOB_WORKER_LIMIT.
void jobs_create(App *app);
// Requests cancellation of every job but the saves, waits until every started job has run to its
// end (a cancelled job that was still queued ends at its first look at its job control), ends the
// worker threads and hands every finished job to its handler with App.is_closing set, so that
// results that own memory are freed. A save is never cancelled: the process must not end while
// file_save runs, and a save that was asked for is written. The wait is as long as the longest
// save, or the longest stretch a job runs without looking at its job control.
void jobs_destroy(App *app);

// A Preparing job of `kind` with zero-filled control, parameters and results, an empty arena and
// its three indices INVALID_INDEX; INVALID_INDEX when all JOB_LIMIT jobs are in use, in which case
// the caller reports it or tries again in a later frame.
uint32_t job_allocate(App *app, uint8_t kind);
// Hands the job to the worker threads. Jobs of one lane run one at a time in the order they were
// started; JOB_LANE_NONE for a job that needs no order.
void job_start(App *app, uint32_t job_index, uint32_t lane);
// For a job that was allocated and is not started after all.
void job_discard(App *app, uint32_t job_index);
// Asks a started job to stop early; it is still taken and handled like every other job.
void job_request_cancel(App *app, uint32_t job_index);
// Takes every finished job, calls the handler of its kind and releases it. Returns the number of
// jobs taken. Called once per frame; O(JOB_LIMIT) per job taken.
uint32_t jobs_take_finished(App *app);

// Runs on a worker thread: executes the job through a switch on its kind.
void job_execute(Job *job);

// The progress of a job in percent, 0 to 100; 0 while its total size is not known.
uint32_t job_progress_percent(const Job *job);
