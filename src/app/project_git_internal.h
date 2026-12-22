#pragma once

#include "app/project_git.h"
#include "app/status_line.h"

// What the files of project_git share.

// A message that begins with the name of the project: "cx: ".
StringBuilder project_git_begin_message(App *app, uint32_t project_index, MessageKind kind);

// False for no problem and for a file that belongs to no base of the project, which is nothing to
// warn about: the item of the status line says it in dim text, and no message does.
bool project_git_problem_is_warning(ProjectGitProblem problem);

// True for a problem that the files of the repository decide and not the commits HEAD and the
// base ref name: an object that is missing or cannot be read may be there and whole later.
bool project_git_problem_may_mend(ProjectGitProblem problem);

uint32_t project_git_lane(uint32_t repository_index, ProjectGitCalls calls);
// Count a job that was given the entry, and stop counting it when it is taken; the entry is closed
// with the last job of a project that has let go of it.
void project_git_repository_add_job(App *app, uint32_t repository_index);
void project_git_repository_remove_job(App *app, uint32_t repository_index);
// The project lets go of the entry, which is closed at once or with its last job.
void project_git_repository_let_go(App *app, uint32_t repository_index);

// The base table. An entry is taken for a resolve job with an empty arena; whoever uses its files
// counts the jobs it gives them to.
uint32_t project_git_base_allocate(App *app);
void project_git_base_add_job(App *app, uint32_t base_index);
void project_git_base_remove_job(App *app, uint32_t base_index);
// The owner lets go of the entry, which is destroyed at once or with its last job.
void project_git_base_release(App *app, uint32_t base_index);

// Steps of project_git_update and handlers, per project.
void project_git_base_update(App *app, uint32_t project_index);
void project_git_base_destroy(App *app, uint32_t project_index);
void project_git_handle_base_resolve(App *app, uint32_t job_index);

// The diff base table. An entry is taken for a load job with an empty arena.
uint32_t project_git_diff_base_allocate(App *app);
void project_git_diff_base_add_job(App *app, uint32_t diff_base_index);
void project_git_diff_base_remove_job(App *app, uint32_t diff_base_index);
void project_git_diff_base_release(App *app, uint32_t diff_base_index);

// Brings one tab forward: looks its file up when the base of its project changed, gives Tab.diff
// its base, starts the jobs that are due. Returns true while the tab waits for something that no
// job of this part ends: its document, a free job or table entry, a time.
bool project_git_tab_update(App *app, uint32_t tab_index);
void project_git_handle_diff_base_release(App *app, uint32_t job_index);
void project_git_handle_tab_base_load(App *app, uint32_t job_index);
void project_git_handle_diff_compute(App *app, uint32_t job_index);

// Noticing what git commands change (project_git_check.cpp).
// Once per frame, before the projects are updated: the focus and the timer ask for checks.
void project_git_check_update(App *app);
// Per project and frame: makes the watches of an open repository and starts the check job when
// one is wanted and can run.
void project_git_check_update_project(App *app, uint32_t project_index);
void project_git_check_destroy(App *app, uint32_t project_index);
void project_git_handle_base_check(App *app, uint32_t job_index);
// Lets go of the repository, its base and its watches and looks for the repository again: it
// could not be read any more.
void project_git_reopen(App *app, uint32_t project_index);
// The base in use becomes `base_index` (INVALID_INDEX: none), and every tab looks its file up again.
void project_git_set_base(App *app, uint32_t project_index, uint32_t base_index);

// The changed files (project_git_changed.cpp).
// A run is wanted, `delay_nanoseconds` from now at the earliest; 0 for at once.
void project_git_want_list(App *app, uint32_t project_index, uint64_t delay_nanoseconds);
// The base of the project changed: the run under way is cancelled, and a project without a base
// shows no list.
void project_git_changed_handle_base(App *app, uint32_t project_index);
// What a check job read of the git index.
void project_git_changed_handle_fingerprint(App *app, uint32_t project_index, uint64_t index_fingerprint);
void project_git_changed_update(App *app, uint32_t project_index);
void project_git_changed_destroy(App *app, uint32_t project_index);
void project_git_handle_changed_files_list(App *app, uint32_t job_index);

// The base picker (project_git_picker.cpp).
// Once per frame: starts the job that lists the refs and filters the rows within the budget.
void project_git_picker_update(App *app);
void project_git_picker_destroy(App *app);
void project_git_handle_refs_list(App *app, uint32_t job_index);
bool project_git_picker_handle_key(App *app, const PlatformEvent *event);
void project_git_picker_draw(App *app, Rectangle window);
