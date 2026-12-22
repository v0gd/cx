#include "app/project_git.h"

#include "app/app.h"
#include "app/project_git_internal.h"

static_assert(PROJECT_GIT_REPOSITORY_LIMIT == 2 * APP_PROJECT_LIMIT);

void git_result_append_message(StringBuilder *message, GitResult result) {
    String text = {};
    switch (result) {
    case GitResult::Ok: text = string_literal("no error"); break;
    case GitResult::NotFound: text = string_literal("it was not found"); break;
    case GitResult::ObjectMissing: text = string_literal("an object is missing"); break;
    case GitResult::InSubmodule: text = string_literal("it lies in a submodule"); break;
    case GitResult::NotARepository: text = string_literal("it is not a repository"); break;
    case GitResult::UnsupportedFormat: text = string_literal("it uses a format this editor does not read"); break;
    case GitResult::Corrupt: text = string_literal("it is damaged"); break;
    case GitResult::TooLarge: text = string_literal("it is too large"); break;
    case GitResult::LimitExceeded: text = string_literal("it is beyond what this editor reads"); break;
    case GitResult::ArenaFull: text = string_literal("not enough memory is set aside for it"); break;
    case GitResult::SystemError: text = string_literal("the system reported an error"); break;
    case GitResult::Cancelled: text = string_literal("cancelled"); break;
    }
    string_builder_append(message, text);
}

bool project_git_problem_is_warning(ProjectGitProblem problem) {
    return problem != ProjectGitProblem::None && problem != ProjectGitProblem::OutsideWorkTree &&
           problem != ProjectGitProblem::OtherRepository;
}

bool project_git_problem_may_mend(ProjectGitProblem problem) {
    return problem == ProjectGitProblem::ObjectMissing || problem == ProjectGitProblem::Unreadable;
}

void project_git_append_problem(StringBuilder *message, ProjectGitProblem problem, GitResult result,
                                const GitRepository *repository) {
    switch (problem) {
    case ProjectGitProblem::None: break;
    case ProjectGitProblem::RefGone:
        string_builder_append(message, string_literal("the base ref no longer exists; choose another base"));
        break;
    case ProjectGitProblem::NoCommonCommit:
        string_builder_append(message, string_literal("the base ref and HEAD share no commit"));
        break;
    case ProjectGitProblem::MergeBaseTooFar:
        string_builder_append(message, string_literal("the merge base is more than "));
        string_builder_append_uint64(message, PROJECT_GIT_MERGE_BASE_COMMIT_LIMIT);
        string_builder_append(message, string_literal(" commits away"));
        break;
    case ProjectGitProblem::TooManyFiles:
        string_builder_append(message, string_literal("the base has too many files"));
        break;
    case ProjectGitProblem::ObjectMissing:
        if (repository != nullptr && repository->is_partial_clone)
            string_builder_append(message, string_literal("an object of the base is missing because the clone is partial"));
        else if (repository != nullptr && repository->is_shallow)
            string_builder_append(message, string_literal("an object of the base is missing because the clone is shallow"));
        else
            string_builder_append(message, string_literal("an object of the base is missing from the repository"));
        break;
    case ProjectGitProblem::Unreadable:
        string_builder_append(message, string_literal("the base could not be read: "));
        git_result_append_message(message, result);
        break;
    case ProjectGitProblem::OutsideWorkTree:
        string_builder_append(message, string_literal("it is outside the work tree"));
        break;
    case ProjectGitProblem::OtherRepository:
        string_builder_append(message, string_literal("it belongs to another repository"));
        break;
    case ProjectGitProblem::SymbolicLink:
        string_builder_append(message, string_literal("it is a symbolic link at the base"));
        break;
    case ProjectGitProblem::Submodule:
        string_builder_append(message, string_literal("it is a submodule at the base"));
        break;
    case ProjectGitProblem::StoredInLfs:
        string_builder_append(message, string_literal("the base version is stored in Git LFS"));
        break;
    case ProjectGitProblem::TooLarge:
        string_builder_append(message, string_literal("the base version is too large, more than "));
        string_builder_append_uint64(message, PROJECT_GIT_BASE_SIZE_LIMIT >> 20);
        string_builder_append(message, string_literal(" MB"));
        break;
    case ProjectGitProblem::TooManyLines:
        string_builder_append(message, string_literal("too many lines to compare, more than "));
        string_builder_append_uint64(message, DOCUMENT_DIFF_LINE_LIMIT);
        break;
    }
}

StringBuilder project_git_begin_message(App *app, uint32_t project_index, MessageKind kind) {
    StringBuilder message = status_line_begin_message(app, kind);
    status_line_append_path(&message, path_file_name(project_path(app, project_index)));
    string_builder_append(&message, string_literal(": "));
    return message;
}

uint32_t project_git_lane(uint32_t repository_index, ProjectGitCalls calls) {
    return PROJECT_GIT_LANE_FIRST + 2 * repository_index + (uint32_t)calls;
}

void project_git_repository_add_job(App *app, uint32_t repository_index) {
    app->git_tables.repositories[repository_index].job_count += 1;
}

static void project_git_repository_finish_closing(App *app, uint32_t repository_index) {
    ProjectGitRepository *entry = &app->git_tables.repositories[repository_index];
    if (!entry->is_closing || entry->job_count > 0) return;
    for (uint32_t index = 0; index < (uint32_t)ProjectGitCalls::Count; index += 1)
        git_repository_close(&entry->values[index]);
    git_changed_files_destroy(&entry->changed_files);
    *entry = {};
}

void project_git_repository_let_go(App *app, uint32_t repository_index) {
    app->git_tables.repositories[repository_index].is_closing = true;
    project_git_repository_finish_closing(app, repository_index);
}

void project_git_repository_remove_job(App *app, uint32_t repository_index) {
    ProjectGitRepository *entry = &app->git_tables.repositories[repository_index];
    ASSERT(entry->is_used && entry->job_count > 0);
    entry->job_count -= 1;
    project_git_repository_finish_closing(app, repository_index);
}

// Starts the open job of a project that waits for one; it stays Unopened when no job or no entry
// of the repository table is free, and the next frame tries again.
static void project_git_start_opening(App *app, uint32_t project_index) {
    ProjectGit *git = &app->projects[project_index].git;
    uint32_t repository_index = INVALID_INDEX;
    for (uint32_t index = 0; index < PROJECT_GIT_REPOSITORY_LIMIT && repository_index == INVALID_INDEX; index += 1) {
        if (!app->git_tables.repositories[index].is_used) repository_index = index;
    }
    if (repository_index == INVALID_INDEX) return;
    uint32_t job_index = job_allocate(app, (uint8_t)ProjectGitJobKind::RepositoryOpen);
    if (job_index == INVALID_INDEX) return;
    Job *job = &app->jobs.items[job_index];
    job->project_index = project_index;
    job->project_git_parameters.repository_index = repository_index;
    job->project_git_parameters.path = string_copy(project_path(app, project_index), &job->arena);
    if (job->project_git_parameters.path.data == nullptr) {
        job_discard(app, job_index);
        return;
    }
    job->project_git_parameters.repository = &app->git_tables.repositories[repository_index];
    app->git_tables.repositories[repository_index].is_used = true;
    project_git_repository_add_job(app, repository_index);
    git->repository_state = ProjectGitRepositoryState::Opening;
    git->repository_index = repository_index;
    git->open_job_index = job_index;
    job_start(app, job_index, project_git_lane(repository_index, ProjectGitCalls::Long));
}

static void project_git_set_open_problem(ProjectGit *git, GitResult result, String unsupported_reason) {
    StringBuilder text = {git->open_problem, 0, PROJECT_GIT_OPEN_PROBLEM_SIZE_LIMIT, false};
    string_builder_append(&text, string_literal("the repository could not be read: "));
    git_result_append_message(&text, result);
    if (result == GitResult::UnsupportedFormat && unsupported_reason.size > 0) {
        string_builder_append(&text, string_literal(" ("));
        string_builder_append(&text, unsupported_reason);
        string_builder_append(&text, string_literal(")"));
    }
    git->open_problem_size = (uint32_t)text.size;
}

static void project_git_handle_repository_open(App *app, uint32_t job_index) {
    const Job *job = &app->jobs.items[job_index];
    uint32_t repository_index = job->project_git_parameters.repository_index;
    ProjectGitRepository *entry = &app->git_tables.repositories[repository_index];
    GitResult result = job->project_git_result.result;
    if (!entry->is_closing && !app->is_closing) {
        uint32_t project_index = job->project_index;
        ProjectGit *git = &app->projects[project_index].git;
        git->open_job_index = INVALID_INDEX;
        bool was_absent = git->found_repository_state == ProjectGitRepositoryState::Absent;
        if (result == GitResult::Ok) {
            git->repository_state = ProjectGitRepositoryState::Open;
            git->base_state = ProjectGitBaseState::Unresolved;
            git->reported_open_result = GitResult::Ok;
            git->has_been_open = true;
            git->open_problem_size = 0;
        } else if (result == GitResult::NotARepository) {
            // A directory that never was in a work tree is nothing to talk about.
            if (git->has_been_open && git->reported_open_result != result) {
                StringBuilder message = project_git_begin_message(app, project_index, MessageKind::Warning);
                string_builder_append(&message, string_literal("no diff, the repository is gone"));
                status_line_end_message(app, &message);
            }
            git->reported_open_result = git->has_been_open ? result : GitResult::Ok;
            git->open_problem_size = 0;
            if (was_absent) job_set_unchanged(app, job_index);
        } else {
            project_git_set_open_problem(git, result, entry->values[0].unsupported_reason);
            git->reported_open_result = GitResult::Ok;
            app->is_draw_needed = true;
        }
        if (result != GitResult::Ok) {
            git->repository_state = result == GitResult::NotARepository ? ProjectGitRepositoryState::Absent
                                                                        : ProjectGitRepositoryState::Unreadable;
            git->repository_index = INVALID_INDEX;
            entry->is_closing = true;
        }
        git->found_repository_state = result == GitResult::Ok ? ProjectGitRepositoryState::Unopened : git->repository_state;
    }
    project_git_repository_remove_job(app, repository_index);
}

ProjectGitRepositoryState project_git_shown_repository_state(const ProjectGit *git) {
    bool is_looked_at = git->repository_state == ProjectGitRepositoryState::Unopened ||
                        git->repository_state == ProjectGitRepositoryState::Opening;
    bool was_found = git->found_repository_state != ProjectGitRepositoryState::Unopened;
    return is_looked_at && was_found ? git->found_repository_state : git->repository_state;
}

void project_git_create(App *app, uint32_t project_index) {
    ProjectGit *git = &app->projects[project_index].git;
    *git = {};
    git->repository_index = INVALID_INDEX;
    git->open_job_index = INVALID_INDEX;
    git->resolve_job_index = INVALID_INDEX;
    git->base_index = INVALID_INDEX;
    git->check_job_index = INVALID_INDEX;
    for (uint32_t index = 0; index < PROJECT_GIT_WATCH_LIMIT; index += 1) git->watch_ids[index] = INVALID_INDEX;
    git->changed_list_index = INVALID_INDEX;
    git->list_job_index = INVALID_INDEX;
    git->hashed_file_size_limit = PROJECT_GIT_HASHED_FILE_SIZE_LIMIT;
    git->hashed_size_limit = PROJECT_GIT_HASHED_SIZE_LIMIT;
    git->diff_hunk_limit = DOCUMENT_DIFF_HUNK_LIMIT;
}

void project_git_destroy(App *app, uint32_t project_index) {
    ProjectGit *git = &app->projects[project_index].git;
    if (git->open_job_index != INVALID_INDEX) job_request_cancel(app, git->open_job_index);
    if (app->git_tables.base_picker.project_index == project_index) project_git_picker_destroy(app);
    project_git_check_destroy(app, project_index);
    project_git_changed_destroy(app, project_index);
    project_git_base_destroy(app, project_index);
    if (git->repository_index != INVALID_INDEX) project_git_repository_let_go(app, git->repository_index);
    *git = {};
}

static void project_git_update_tabs(App *app, uint32_t project_index) {
    Project *project = &app->projects[project_index];
    bool has_waiting_tabs = false;
    for (uint32_t position = 0; position < project->tab_count; position += 1) {
        if (project_git_tab_update(app, project->tab_indices[position])) has_waiting_tabs = true;
    }
    project->git.has_waiting_tabs = has_waiting_tabs;
}

void project_git_update(App *app) {
    project_git_check_update(app);
    for (uint32_t position = 0; position < app->project_count; position += 1) {
        uint32_t project_index = app->project_order[position];
        const ProjectGit *git = &app->projects[project_index].git;
        project_git_check_update_project(app, project_index);
        if (git->repository_state == ProjectGitRepositoryState::Unopened) {
            // No frame is asked for when it cannot start: a job or an entry is missing only while
            // jobs run, and the frame that takes one of them comes here again.
            project_git_start_opening(app, project_index);
        }
        project_git_base_update(app, project_index);
        project_git_changed_update(app, project_index);
        if (git->has_waiting_tabs) project_git_update_tabs(app, project_index);
    }
    project_git_picker_update(app);
    // The tab that is shown is looked at in every frame: nothing tells the part that its document
    // changed.
    uint32_t active_tab_index = app_active_tab(app);
    if (active_tab_index != INVALID_INDEX && project_git_tab_update(app, active_tab_index)) {
        app->projects[app->tabs[active_tab_index].project_index].git.has_waiting_tabs = true;
    }
}

void project_git_handle_job(App *app, uint32_t job_index) {
    switch ((ProjectGitJobKind)app->jobs.items[job_index].kind) {
    case ProjectGitJobKind::RepositoryOpen: project_git_handle_repository_open(app, job_index); break;
    case ProjectGitJobKind::BaseResolve: project_git_handle_base_resolve(app, job_index); break;
    case ProjectGitJobKind::BaseCheck: project_git_handle_base_check(app, job_index); break;
    case ProjectGitJobKind::TabBaseLoad: project_git_handle_tab_base_load(app, job_index); break;
    case ProjectGitJobKind::DiffCompute: project_git_handle_diff_compute(app, job_index); break;
    case ProjectGitJobKind::ChangedFilesList: project_git_handle_changed_files_list(app, job_index); break;
    case ProjectGitJobKind::RefsList: project_git_handle_refs_list(app, job_index); break;
    case ProjectGitJobKind::DiffBaseRelease: project_git_handle_diff_base_release(app, job_index); break;
    }
}
