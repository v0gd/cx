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
// Worker threads that background jobs (app/job_queue.h) leave alone, so that a job the user waits
// for at the keyboard (the load of a file that was opened, a search, the hunks of a tab) starts at
// once however many projects are being listed.
constexpr uint32_t JOB_FOREGROUND_WORKER_COUNT = 2;
// The lanes of project_git, two per entry of its repository table, for the jobs that read a
// GitRepository (app/project_git.h).
constexpr uint32_t JOB_LANE_PROJECT_FIRST = 0;

// Larger files are refused (FileResult::TooLarge): no tab opens, and the status line says "cannot
// load <file name>: it is too large". A file of this size, 256 GB, loads in four minutes where the
// volume reads 1 GB per second, with "loading <percent>%" in the status line; its document then
// takes 640 MB of memory, 512 MB for the newline table (text/document.h) and 128 MB for the page
// tables of the mapping (file/file.h), measured by tests/test_app_huge_files.cpp.
constexpr uint64_t DOCUMENT_FILE_SIZE_LIMIT = 1ull << 38;

struct DocumentLoadParameters {
    String path;                       // resolved, in the job's arena
    uint64_t first_change_sequence;    // for document_create
};

// After Ok the job hands over `content` and `document`, which was created from content.text.bytes;
// after every other result both are zero-filled. The control counts two passes over the file, the
// load and the scan for newlines, each from 0 to total_size. `indentation` is what the first
// APP_DOCUMENT_SAMPLE_SIZE bytes of the text use.
//
// A load that is asked to stop reads at most one megabyte more and scans at most four, whichever
// way the file is loaded (into memory, through a clone or a full copy) and in whichever attempt
// at a file that changes meanwhile; one that is asked before it begins reads nothing
// (tests/test_file_load_cancel_ways.cpp). Then it gives back what it has read of a private copy
// (file/file.h), which is work of the system in proportion to that: up to 9 ms per GB where it
// was measured (tests/test_file_load_cancel.cpp), 54 ms for a file of 8 GB that was read whole.
// Whoever waits for the job, as a quit does, waits that long.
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
    // With is_file_read_only: the process may not read the file either, so the file that replaces
    // it gets neither its extended attributes nor its access control list (file/file.h).
    bool is_file_unreadable;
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
    bool is_unchanged;   // job_set_unchanged was called for it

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
    // Of the jobs the last jobs_take_finished took: those whose handler did not call job_set_unchanged.
    uint32_t taken_changed_count;
};

// Starts the worker threads: the cores of the machine minus two, at least
// JOB_FOREGROUND_WORKER_COUNT + 1 and at most JOB_WORKER_LIMIT. All but JOB_FOREGROUND_WORKER_COUNT
// of them run background jobs.
void jobs_create(App *app);
// Requests cancellation of every job but the saves, waits until every started job has run to its
// end (a cancelled job that was still queued ends at its first look at its job control), ends the
// worker threads and hands every finished job to its handler with App.is_closing set, so that
// results that own memory are freed. A save is never cancelled: the process must not end while
// file_save runs, and a save that was asked for is written. The wait is as long as the longest
// save, or as the longest a cancelled job takes to end: the stretch it runs without looking at
// its job control and what it then gives back (DocumentLoadResult states that of a load). Jobs
// that run end side by side: ten loads of 1 GB that were asked together had ended after 3 ms
// where one had after 1 ms (tests/test_app_load_cancel.cpp).
void jobs_destroy(App *app);

// A Preparing job of `kind` with zero-filled control, parameters and results, an empty arena and
// its three indices INVALID_INDEX; INVALID_INDEX when all JOB_LIMIT jobs are in use.
//
// Without a free job, what the user asked for by name (open, save, reload, replace all) is refused
// with a message that says "too many jobs are running; try again". Everything else keeps what it
// wants and tries again whenever its update runs: a job becomes free only in a frame that takes a
// finished job, and that frame updates every part. Nobody asks for a frame or a time because of
// a missing job.
uint32_t job_allocate(App *app, uint8_t kind);
// Makes a job that was allocated and is not started yet a background job (app/job_queue.h). For
// work that grows with a project, a repository or a file beyond FILE_MEMORY_LOAD_SIZE_LIMIT, and
// for work nobody waits for.
void job_set_background(App *app, uint32_t job_index);
// Hands the job to the worker threads. Jobs of one lane run one at a time in the order they were
// started; JOB_LANE_NONE for a job that needs no order.
void job_start(App *app, uint32_t job_index, uint32_t lane);
// For a job that was allocated and is not started after all.
void job_discard(App *app, uint32_t job_index);
// Asks a started job to stop early; it is still taken and handled like every other job.
void job_request_cancel(App *app, uint32_t job_index);
// For the handler of a job whose result changed nothing that is drawn (a periodic check that found
// everything as it was): the frame that takes the job is not drawn because of it.
void job_set_unchanged(App *app, uint32_t job_index);
// Takes every finished job, calls the handler of its kind and releases it. Returns the number of
// jobs taken. Called once per frame; O(JOB_LIMIT) per job taken. A job that wrote more than 1 MB
// into its arena has that memory given back to the system here: 8 microseconds per MB, 2 ms for an
// arena that was filled (JOB_ARENA_SIZE).
uint32_t jobs_take_finished(App *app);

// Runs on a worker thread: executes the job through a switch on its kind.
void job_execute(Job *job);

// The progress of a job in percent, 0 to 100; 0 while its total size is not known.
uint32_t job_progress_percent(const Job *job);
