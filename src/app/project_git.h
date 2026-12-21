#pragma once

#include "app/command.h"
#include "app/document_diff.h"
#include "app/job_kind.h"
#include "base/base.h"
#include "platform/platform.h"
#include "render/draw.h"

struct App;
struct Job;

// LATER PART: the repository of a project. Reading HEAD and the base, the files at the base, the
// changed files, the DiffBase of each tab, compute jobs for the document diffs, noticing changes
// (watches, a timer), the base picker popup, next and previous hunk, and the diff items of the
// status line. Until the part is written every function here does nothing and no tab has a base.
//
// State: ProjectGit, one per project (Project.git), and ProjectGitTab, one per tab (Tab.git).
// Only this part writes them. Of the core's state it writes Tab.diff (through document_diff_set_base
// and document_diff_set_hunks) and the view of the active tab (hunk navigation), and nothing else.
// Jobs that read a project's GitRepository are started in the lane of the project
// (JOB_LANE_PROJECT_FIRST + project_index), so that they run one at a time.

enum struct ProjectGitJobKind : uint8_t {
    First = JOB_KIND_PROJECT_GIT_FIRST,
};

struct ProjectGitJobParameters {
    uint8_t unused;
};

struct ProjectGitJobResult {
    uint8_t unused;
};

struct ProjectGit {
    uint8_t unused;
};

struct ProjectGitTab {
    uint8_t unused;
};

// As project_files_create and project_files_destroy (app/project_files.h).
void project_git_create(App *app, uint32_t project_index);
void project_git_destroy(App *app, uint32_t project_index);
// A tab was created: its view and its diff exist, the diff has DiffBaseKind::None, and its
// document may still be loading (AppDocument.is_loaded). The part loads the base when it can and
// sets it with document_diff_set_base.
void project_git_create_tab(App *app, uint32_t tab_index);
// The tab is about to be destroyed. The part requests cancellation of its jobs for the tab; what
// it lent to them (a DiffBase) it keeps until the last of them was taken.
void project_git_destroy_tab(App *app, uint32_t tab_index);
// The file as it is at the base of the tab's project, for document_diff_refine and the editor
// area; null when nothing is compared or the file is not in the base. Valid for the frame.
const DiffBase *project_git_tab_diff_base(const App *app, uint32_t tab_index);

// As the functions of the same names in app/project_files.h.
void project_git_update(App *app);
void project_git_execute_job(Job *job);
void project_git_handle_job(App *app, uint32_t job_index);
void project_git_handle_directory_change(App *app, const PlatformEvent *event);
// A KeyPress, TextInput or TextComposition, before the core looks at it. True when the part took
// it, which it does only while it has the keyboard focus (App.focus is Focus::BasePicker).
bool project_git_handle_key(App *app, const PlatformEvent *event);
// ChooseBase, NextHunk, PreviousHunk and ToggleGhostRows. False when the command is not carried
// out; the part then has said why in the status line, or it is nothing worth a message.
bool project_git_handle_command(App *app, Command command);
// The diff items of the status line for the active tab (added, modified and removed lines, the
// name of the base): the part calls status_line_add_item for each.
void project_git_add_status_items(App *app);
// The base picker popup, when it is open: drawn over the whole window, after everything else.
void project_git_draw(App *app, Rectangle rectangle);
