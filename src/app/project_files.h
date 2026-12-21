#pragma once

#include "app/command.h"
#include "app/job_kind.h"
#include "base/base.h"
#include "platform/platform.h"

struct App;
struct Job;

// LATER PART: the files of a project. The directories and files below the project's directory,
// listed by jobs and kept current through a directory watch; what the side panel shows and quick
// open searches. Until the part is written every function here does nothing.
//
// State: ProjectFiles, one per project (Project.files). Only this part writes it; the side panel
// and quick open read it. The part may read everything else of App and changes nothing else,
// except through the functions of the core (status_line_set_message, job_allocate, job_start).

enum struct ProjectFilesJobKind : uint8_t {
    First = JOB_KIND_PROJECT_FILES_FIRST,
};

// What a job of this part reads and writes, beside Job.arena. A job reads nothing else.
struct ProjectFilesJobParameters {
    uint8_t unused;
};

struct ProjectFilesJobResult {
    uint8_t unused;
};

struct ProjectFiles {
    uint8_t unused;
};

// Called when the project `project_index` was added, after its Project is filled in; and before
// it is removed, when none of its tabs exists any more. Destroy requests cancellation of the
// part's jobs for the project and leaves the state zero-filled; a job of the project that is
// taken later finds Project.is_used false, or another project in its place: jobs carry
// Project.generation to tell.
void project_files_create(App *app, uint32_t project_index);
void project_files_destroy(App *app, uint32_t project_index);
// Once per frame, after the events and the finished jobs of the frame were handled and before
// anything is drawn. Bounded work only (CLAUDE.md rule 7). To be called again without an event,
// the part calls app_request_frame; to be called at a time, app_request_frame_at.
void project_files_update(App *app);
// On a worker thread, for a job whose kind is in the range of this part. Reads the job's
// parameters and what they point to, writes its result and arena, looks at job->control.
void project_files_execute_job(Job *job);
// On the main loop thread, for a finished job of this part, exactly once per started job, also
// when it was cancelled and while the application closes (App.is_closing: free what the result
// owns, start nothing). The core releases the job afterwards.
void project_files_handle_job(App *app, uint32_t job_index);
// For every DirectoryChange event, whatever watch it names: the part looks at event->watch_id.
// The watch on the directory of a project is Project.watch_id, which the core owns. event->text is
// valid during the call only.
void project_files_handle_directory_change(App *app, const PlatformEvent *event);
