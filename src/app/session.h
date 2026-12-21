#pragma once

#include "app/job_kind.h"
#include "base/base.h"
#include "platform/platform.h"

struct App;
struct Job;

// LATER PART: what outlasts a run and what changes underneath it. Saving the projects, tabs and
// view positions and restoring them at the next start (Settings.should_restore_session, a start
// without paths); reading the settings and the theme again when their files change; and offering
// the in-place rewrites that did not finish (file_recovery_list). Until the part is written
// nothing is saved, restored or read again.
//
// State: Session, one for the application (App.session). Only this part writes it. Of the core's
// state it opens projects and tabs through app_open_path, sets view positions of tabs it
// restored, and replaces App.settings and App.theme through the functions the core has for that.

enum struct SessionJobKind : uint8_t {
    First = JOB_KIND_SESSION_FIRST,
};

struct SessionJobParameters {
    uint8_t unused;
};

struct SessionJobResult {
    uint8_t unused;
};

struct Session {
    uint8_t unused;
};

// Called once when the application starts, after the paths of the command line were opened, and
// once when it ends, before the projects are closed: the last moment to write the session, which
// must not start a job then (file_write_all is bounded by the size of the session file).
void session_create(App *app);
void session_destroy(App *app);
// As the functions of the same names in app/project_files.h.
void session_update(App *app);
void session_execute_job(Job *job);
void session_handle_job(App *app, uint32_t job_index);
void session_handle_directory_change(App *app, const PlatformEvent *event);
