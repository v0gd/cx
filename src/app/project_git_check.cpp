#include "app/app.h"
#include "app/project_git_internal.h"

void project_git_request_check(App *app, uint32_t project_index) {
    app->projects[project_index].git.is_check_wanted = true;
    app->projects[project_index].git.is_retry_wanted = true;
    app_request_frame(app);
}

static void project_git_request_check_of_all(App *app, bool should_retry) {
    for (uint32_t position = 0; position < app->project_count; position += 1) {
        ProjectGit *git = &app->projects[app->project_order[position]].git;
        git->is_check_wanted = true;
        if (should_retry) git->is_retry_wanted = true;
    }
}

void project_git_check_update(App *app) {
    ProjectGitTables *tables = &app->git_tables;
    bool is_focused = app->window.is_focused;
    if (is_focused && !tables->was_window_focused) project_git_request_check_of_all(app, true);
    tables->was_window_focused = is_focused;
    // A window without the focus needs no timer: getting the focus asks for the check.
    if (app->is_headless || !is_focused || app->project_count == 0) return;
    uint64_t now = app_time_nanoseconds(app);
    if (now >= tables->next_check_nanoseconds) {
        project_git_request_check_of_all(app, false);
        tables->next_check_nanoseconds = now + PROJECT_GIT_CHECK_INTERVAL_NANOSECONDS;
    }
    app_request_frame_at(app, tables->next_check_nanoseconds);
}

static void project_git_remove_watches(App *app, uint32_t project_index) {
    ProjectGit *git = &app->projects[project_index].git;
    for (uint32_t index = 0; index < PROJECT_GIT_WATCH_LIMIT; index += 1) {
        if (git->watch_ids[index] != INVALID_INDEX) platform_unwatch_directory(git->watch_ids[index]);
        git->watch_ids[index] = INVALID_INDEX;
    }
    git->has_watches = false;
}

static void project_git_report_watch(App *app, uint32_t project_index) {
    StringBuilder message = project_git_begin_message(app, project_index, MessageKind::Information);
    string_builder_append(&message, string_literal("the git directory cannot be watched: what git commands change is "
                                                   "noticed every few seconds and when the window gets the focus"));
    status_line_end_message(app, &message);
}

// A watch that the platform refused reports nothing until it is started: the status line is told
// once as for a directory without a watch, and that message is taken back when every watch reports.
static void project_git_update_refused_watches(App *app, uint32_t project_index) {
    ProjectGit *git = &app->projects[project_index].git;
    bool is_refused = false;
    for (uint32_t index = 0; index < PROJECT_GIT_WATCH_LIMIT; index += 1) {
        is_refused = is_refused || (git->has_watches && platform_watch_is_refused(git->watch_ids[index]));
    }
    if (is_refused && !git->has_reported_watch) {
        git->has_reported_watch = true;
        uint32_t sequence_before = app->status_line.message_sequence;
        project_git_report_watch(app, project_index);
        // The same when the status line shows something heavier and dropped the message.
        git->watch_message_sequence =
            app->status_line.message_sequence != sequence_before ? app->status_line.message_sequence : 0;
    }
    if (!is_refused && git->watch_message_sequence != 0) {
        if (git->watch_message_sequence == app->status_line.message_sequence) {
            status_line_set_message(app, MessageKind::Information, {});
        }
        git->watch_message_sequence = 0;
    }
}

// Watches the git directory and the common directory where no watch covers them yet. Without a
// watch the timer alone notices what git does, which the status line is told once.
static void project_git_make_watches(App *app, uint32_t project_index) {
    const Project *project = &app->projects[project_index];
    ProjectGit *git = &app->projects[project_index].git;
    const GitRepository *repository =
        &app->git_tables.repositories[git->repository_index].values[(uint32_t)ProjectGitCalls::Short];
    project_git_remove_watches(app, project_index);
    git->has_watches = true;
    git->has_project_watch = project->watch_id != INVALID_INDEX;
    String directories[PROJECT_GIT_WATCH_LIMIT] = {repository->common_directory_path, repository->git_directory_path};
    bool is_unwatched = false;
    for (uint32_t index = 0; index < PROJECT_GIT_WATCH_LIMIT; index += 1) {
        bool is_covered = git->has_project_watch && path_is_inside(project_path(app, project_index), directories[index]);
        for (uint32_t other = 0; other < index && !is_covered; other += 1) {
            is_covered = git->watch_ids[other] != INVALID_INDEX && path_is_inside(directories[other], directories[index]);
        }
        if (is_covered) continue;
        git->watch_ids[index] = platform_watch_directory(directories[index]);
        if (git->watch_ids[index] == INVALID_INDEX) is_unwatched = true;
    }
    if (is_unwatched && !git->has_reported_watch) {
        git->has_reported_watch = true;
        project_git_report_watch(app, project_index);
    }
}

static void project_git_start_checking(App *app, uint32_t project_index) {
    ProjectGit *git = &app->projects[project_index].git;
    uint32_t job_index = job_allocate(app, (uint8_t)ProjectGitJobKind::BaseCheck);
    if (job_index == INVALID_INDEX) return;
    Job *job = &app->jobs.items[job_index];
    ProjectGitJobParameters *parameters = &job->project_git_parameters;
    const ProjectGitBaseChoice *choice = &git->base_choice;
    parameters->ref_name = string_copy({choice->ref_name, choice->ref_name_size}, &job->arena);
    if (parameters->ref_name.data == nullptr) {
        job_discard(app, job_index);
        return;
    }
    job->project_index = project_index;
    parameters->repository_index = git->repository_index;
    parameters->repository = &app->git_tables.repositories[git->repository_index];
    parameters->base_kind = choice->kind;
    parameters->ref_kind = choice->ref_kind;
    project_git_repository_add_job(app, git->repository_index);
    git->is_check_wanted = false;
    git->check_job_index = job_index;
    job_start(app, job_index, project_git_lane(git->repository_index, ProjectGitCalls::Short));
}

void project_git_check_update_project(App *app, uint32_t project_index) {
    const Project *project = &app->projects[project_index];
    ProjectGit *git = &app->projects[project_index].git;
    if (git->repository_state == ProjectGitRepositoryState::Absent ||
        git->repository_state == ProjectGitRepositoryState::Unreadable) {
        if (git->is_check_wanted) git->repository_state = ProjectGitRepositoryState::Unopened;
        git->is_check_wanted = false;
        return;
    }
    if (git->repository_state != ProjectGitRepositoryState::Open) return;
    bool has_project_watch = project->watch_id != INVALID_INDEX;
    if (!git->has_watches || git->has_project_watch != has_project_watch) project_git_make_watches(app, project_index);
    project_git_update_refused_watches(app, project_index);
    bool is_base_settled =
        git->base_state == ProjectGitBaseState::Resolved || git->base_state == ProjectGitBaseState::Failed;
    // No frame is asked for when no job is free: the frame that takes one comes here again.
    if (git->is_check_wanted && is_base_settled && git->check_job_index == INVALID_INDEX) {
        project_git_start_checking(app, project_index);
    }
}

void project_git_check_destroy(App *app, uint32_t project_index) {
    ProjectGit *git = &app->projects[project_index].git;
    if (git->check_job_index != INVALID_INDEX) job_request_cancel(app, git->check_job_index);
    git->check_job_index = INVALID_INDEX;
    project_git_remove_watches(app, project_index);
}

// The tabs whose file at the base could not be read look it up again.
static void project_git_retry_tabs(App *app, uint32_t project_index) {
    Project *project = &app->projects[project_index];
    for (uint32_t position = 0; position < project->tab_count; position += 1) {
        ProjectGitTab *tab_git = &app->tabs[project->tab_indices[position]].git;
        if (!project_git_problem_may_mend(tab_git->problem)) continue;
        tab_git->base_generation = UINT64_MAX;
        project->git.has_waiting_tabs = true;
    }
}

void project_git_handle_base_check(App *app, uint32_t job_index) {
    const Job *job = &app->jobs.items[job_index];
    const ProjectGitJobParameters *parameters = &job->project_git_parameters;
    const ProjectGitJobResult *result = &job->project_git_result;
    const ProjectGitRepository *repository = &app->git_tables.repositories[parameters->repository_index];
    if (!app->is_closing && !repository->is_closing) {
        uint32_t project_index = job->project_index;
        ProjectGit *git = &app->projects[project_index].git;
        git->check_job_index = INVALID_INDEX;
        bool has_ref = parameters->base_kind != ProjectGitBaseKind::Head;
        bool is_changed = !git_object_id_equals(result->head_commit_id, git->head_commit_id) ||
                          result->is_head_unborn != git->is_head_unborn ||
                          (has_ref && (result->is_ref_found != git->is_ref_found ||
                                       !git_object_id_equals(result->ref_commit_id, git->ref_commit_id)));
        if (result->result != GitResult::Ok) {
            project_git_reopen(app, project_index);
        } else {
            // A branch may be made or switched to without another commit: nothing to resolve.
            bool is_head_shown = memcmp(&git->head, &result->head, sizeof(ProjectGitHead)) == 0;
            git->head = result->head;
            if (is_head_shown && !is_changed) job_set_unchanged(app, job_index);
            if (git->base_state == ProjectGitBaseState::Resolving) {
                // The resolve job that runs may have read HEAD before this job did: its result is
                // compared with the repository once more.
                git->is_check_wanted = true;
            } else if (is_changed || (git->base_state == ProjectGitBaseState::Failed && git->is_retry_wanted &&
                                      project_git_problem_may_mend(git->problem))) {
                git->base_state = ProjectGitBaseState::Unresolved;
            }
            if (git->is_retry_wanted) project_git_retry_tabs(app, project_index);
            git->is_retry_wanted = false;
            project_git_changed_handle_fingerprint(app, project_index, result->index_fingerprint);
        }
    }
    project_git_repository_remove_job(app, parameters->repository_index);
}

// True when a change of the directory `changed_path` may be a change at or below `directory_path`.
static bool project_git_change_concerns(String changed_path, bool is_subtree_changed, String directory_path) {
    return path_is_inside(directory_path, changed_path) ||
           (is_subtree_changed && path_is_inside(changed_path, directory_path));
}

void project_git_handle_directory_change(App *app, const PlatformEvent *event) {
    for (uint32_t position = 0; position < app->project_count; position += 1) {
        uint32_t project_index = app->project_order[position];
        const Project *project = &app->projects[project_index];
        ProjectGit *git = &app->projects[project_index].git;
        bool is_own_watch = false;
        for (uint32_t index = 0; index < PROJECT_GIT_WATCH_LIMIT; index += 1) {
            if (git->has_watches && git->watch_ids[index] == event->watch_id) is_own_watch = true;
        }
        if (is_own_watch) git->is_check_wanted = true;
        if (is_own_watch) git->is_retry_wanted = true;
        if (project->watch_id == INVALID_INDEX || project->watch_id != event->watch_id) continue;
        if (git->repository_state != ProjectGitRepositoryState::Open) {
            // A repository can be made in the project's directory or above it; the directories
            // above are not watched, so that one is found by the timer.
            if (event->text.size == 0) git->is_check_wanted = true;
            continue;
        }
        const GitRepository *repository =
            &app->git_tables.repositories[git->repository_index].values[(uint32_t)ProjectGitCalls::Short];
        uint64_t used_size = app->frame_arena.used_size;
        String changed_path = project_path(app, project_index);
        if (event->text.size > 0) changed_path = path_join(changed_path, event->text, &app->frame_arena);
        // A path that does not fit into the frame's arena counts as a change of the git directory.
        if (changed_path.data == nullptr ||
            project_git_change_concerns(changed_path, event->is_subtree_changed, repository->git_directory_path) ||
            project_git_change_concerns(changed_path, event->is_subtree_changed, repository->common_directory_path)) {
            git->is_check_wanted = true;
            git->is_retry_wanted = true;
        }
        // What git itself writes below its directories is no change of the work tree.
        bool is_git_change =
            changed_path.data != nullptr && (path_is_inside(repository->git_directory_path, changed_path) ||
                                             path_is_inside(repository->common_directory_path, changed_path));
        if (!is_git_change && git->base_index != INVALID_INDEX) {
            project_git_want_list(app, project_index, PROJECT_GIT_LIST_QUIET_NANOSECONDS);
        }
        arena_rewind(&app->frame_arena, used_size);
    }
}

void project_git_reopen(App *app, uint32_t project_index) {
    ProjectGit *git = &app->projects[project_index].git;
    if (git->resolve_job_index != INVALID_INDEX) job_request_cancel(app, git->resolve_job_index);
    if (git->check_job_index != INVALID_INDEX) job_request_cancel(app, git->check_job_index);
    git->resolve_job_index = INVALID_INDEX;
    git->check_job_index = INVALID_INDEX;
    project_git_remove_watches(app, project_index);
    project_git_set_base(app, project_index, INVALID_INDEX);
    project_git_repository_let_go(app, git->repository_index);
    git->repository_index = INVALID_INDEX;
    git->repository_state = ProjectGitRepositoryState::Unopened;
    git->base_state = ProjectGitBaseState::Unresolved;
    git->problem = ProjectGitProblem::None;
    git->problem_result = GitResult::Ok;
    git->has_base_commit = false;
}
