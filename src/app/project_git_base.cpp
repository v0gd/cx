#include "app/app.h"
#include "app/project_git_internal.h"

uint32_t project_git_base_allocate(App *app) {
    for (uint32_t index = 0; index < PROJECT_GIT_BASE_LIMIT; index += 1) {
        ProjectGitBase *base = &app->git_tables.bases[index];
        if (base->is_used) continue;
        *base = {};
        base->is_used = true;
        base->arena = arena_create(PROJECT_GIT_BASE_ARENA_SIZE);
        return index;
    }
    return INVALID_INDEX;
}

static void project_git_base_finish_releasing(App *app, uint32_t base_index) {
    ProjectGitBase *base = &app->git_tables.bases[base_index];
    if (!base->is_released || base->job_count > 0) return;
    arena_destroy(&base->arena);
    *base = {};
}

void project_git_base_add_job(App *app, uint32_t base_index) {
    app->git_tables.bases[base_index].job_count += 1;
}

void project_git_base_remove_job(App *app, uint32_t base_index) {
    ProjectGitBase *base = &app->git_tables.bases[base_index];
    ASSERT(base->is_used && base->job_count > 0);
    base->job_count -= 1;
    project_git_base_finish_releasing(app, base_index);
}

void project_git_base_release(App *app, uint32_t base_index) {
    ProjectGitBase *base = &app->git_tables.bases[base_index];
    ASSERT(base->is_used && !base->is_released);
    base->is_released = true;
    project_git_base_finish_releasing(app, base_index);
}

void project_git_set_base(App *app, uint32_t project_index, uint32_t base_index) {
    ProjectGit *git = &app->projects[project_index].git;
    if (git->base_index != INVALID_INDEX) project_git_base_release(app, git->base_index);
    git->base_index = base_index;
    git->base_generation += 1;
    git->has_waiting_tabs = true;
    app->is_draw_needed = true;
    project_git_changed_handle_base(app, project_index);
}

static void project_git_start_resolving(App *app, uint32_t project_index) {
    ProjectGit *git = &app->projects[project_index].git;
    // A job of an earlier choice is cancelled and still running: its entry of the lane is free
    // when it is taken, and the frame that takes it comes here again.
    if (git->resolve_job_index != INVALID_INDEX) return;
    uint32_t base_index = project_git_base_allocate(app);
    if (base_index == INVALID_INDEX) return;
    uint32_t job_index = job_allocate(app, (uint8_t)ProjectGitJobKind::BaseResolve);
    Job *job = job_index != INVALID_INDEX ? &app->jobs.items[job_index] : nullptr;
    ProjectGitJobParameters *parameters = job != nullptr ? &job->project_git_parameters : nullptr;
    const ProjectGitBaseChoice *choice = &git->base_choice;
    if (job != nullptr) parameters->ref_name = string_copy({choice->ref_name, choice->ref_name_size}, &job->arena);
    if (job == nullptr || parameters->ref_name.data == nullptr) {
        if (job != nullptr) job_discard(app, job_index);
        project_git_base_release(app, base_index);
        return;
    }
    job->project_index = project_index;
    parameters->repository_index = git->repository_index;
    parameters->repository = &app->git_tables.repositories[git->repository_index];
    parameters->base_kind = choice->kind;
    parameters->ref_kind = choice->ref_kind;
    parameters->base_index = base_index;
    parameters->base = &app->git_tables.bases[base_index];
    if (git->base_index != INVALID_INDEX) {
        parameters->has_known_tree = true;
        parameters->known_tree_id = app->git_tables.bases[git->base_index].tree_id;
    }
    project_git_repository_add_job(app, git->repository_index);
    git->base_state = ProjectGitBaseState::Resolving;
    git->resolve_job_index = job_index;
    job_set_background(app, job_index);
    job_start(app, job_index, project_git_lane(git->repository_index, ProjectGitCalls::Long));
}

static ProjectGitProblem project_git_resolve_problem(const ProjectGitJobResult *result) {
    GitResult git_result = result->result;
    if (git_result == GitResult::ObjectMissing) return ProjectGitProblem::ObjectMissing;
    switch (result->failed_step) {
    case ProjectGitStep::Ref:
        if (git_result == GitResult::NotFound) return ProjectGitProblem::RefGone;
        break;
    case ProjectGitStep::MergeBase:
        if (git_result == GitResult::NotFound) return ProjectGitProblem::NoCommonCommit;
        if (git_result == GitResult::LimitExceeded) return ProjectGitProblem::MergeBaseTooFar;
        break;
    case ProjectGitStep::Files:
        if (git_result == GitResult::ArenaFull || git_result == GitResult::LimitExceeded)
            return ProjectGitProblem::TooManyFiles;
        break;
    default: break;
    }
    return ProjectGitProblem::Unreadable;
}

void project_git_handle_base_resolve(App *app, uint32_t job_index) {
    const Job *job = &app->jobs.items[job_index];
    const ProjectGitJobParameters *parameters = &job->project_git_parameters;
    const ProjectGitJobResult *result = &job->project_git_result;
    const ProjectGitRepository *repository = &app->git_tables.repositories[parameters->repository_index];
    bool is_base_taken = false;
    if (!app->is_closing && !repository->is_closing) {
        uint32_t project_index = job->project_index;
        ProjectGit *git = &app->projects[project_index].git;
        git->resolve_job_index = INVALID_INDEX;
        // Unresolved by now: the choice changed while the job ran, and the next one starts in the update.
        bool is_wanted = git->base_state == ProjectGitBaseState::Resolving;
        ProjectGitProblem said_problem = git->problem;
        GitResult said_result = git->problem_result;
        if (is_wanted && result->result == GitResult::Cancelled) git->base_state = ProjectGitBaseState::Unresolved;
        if (is_wanted && result->result != GitResult::Cancelled) {
            git->head_commit_id = result->head_commit_id;
            git->is_head_unborn = result->is_head_unborn;
            git->head = result->head;
            git->is_ref_found = result->is_ref_found;
            git->ref_commit_id = result->ref_commit_id;
            git->has_base_commit = result->has_base_commit;
            git->base_commit_id = result->base_commit_id;
            git->problem = ProjectGitProblem::None;
            git->problem_result = GitResult::Ok;
        }
        if (is_wanted && result->result == GitResult::Ok) {
            git->base_state = ProjectGitBaseState::Resolved;
            if (!result->is_tree_known) {
                project_git_set_base(app, project_index, parameters->base_index);
                is_base_taken = true;
            }
        } else if (is_wanted && result->result != GitResult::Cancelled) {
            git->base_state = ProjectGitBaseState::Failed;
            git->problem = project_git_resolve_problem(result);
            git->problem_result = result->result;
            git->has_base_commit = false;
            project_git_set_base(app, project_index, INVALID_INDEX);
            if (git->problem != said_problem || git->problem_result != said_result) {
                StringBuilder message = project_git_begin_message(app, project_index, MessageKind::Warning);
                string_builder_append(&message, string_literal("no diff, "));
                project_git_append_problem(&message, git->problem, git->problem_result,
                                           &repository->values[(uint32_t)ProjectGitCalls::Short]);
                status_line_end_message(app, &message);
            }
        }
    }
    if (!is_base_taken) project_git_base_release(app, parameters->base_index);
    project_git_repository_remove_job(app, parameters->repository_index);
}

void project_git_base_update(App *app, uint32_t project_index) {
    const ProjectGit *git = &app->projects[project_index].git;
    if (git->repository_state != ProjectGitRepositoryState::Open) return;
    if (git->base_state == ProjectGitBaseState::Unresolved) project_git_start_resolving(app, project_index);
}

void project_git_base_destroy(App *app, uint32_t project_index) {
    ProjectGit *git = &app->projects[project_index].git;
    if (git->resolve_job_index != INVALID_INDEX) job_request_cancel(app, git->resolve_job_index);
    if (git->base_index != INVALID_INDEX) project_git_base_release(app, git->base_index);
    git->base_index = INVALID_INDEX;
}

bool project_git_set_base_choice(App *app, uint32_t project_index, const ProjectGitBaseChoice *choice) {
    ProjectGit *git = &app->projects[project_index].git;
    bool has_ref = choice->kind != ProjectGitBaseKind::Head;
    if (has_ref && (choice->ref_name_size == 0 || choice->ref_name_size > PROJECT_GIT_REF_NAME_SIZE_LIMIT)) return false;
    git->base_choice = {};
    git->base_choice.kind = choice->kind;
    if (has_ref) {
        git->base_choice.ref_kind = choice->ref_kind;
        memcpy(git->base_choice.ref_name, choice->ref_name, choice->ref_name_size);
        git->base_choice.ref_name_size = choice->ref_name_size;
    }
    git->base_state = ProjectGitBaseState::Unresolved;
    git->problem = ProjectGitProblem::None;
    git->problem_result = GitResult::Ok;
    if (git->resolve_job_index != INVALID_INDEX) job_request_cancel(app, git->resolve_job_index);
    app_request_frame(app);
    return true;
}

static const String PROJECT_GIT_REF_KIND_WORDS[3] = {string_literal("branch"), string_literal("remote-branch"),
                                                     string_literal("tag")};
static const GitRefKind PROJECT_GIT_REF_KINDS[3] = {GitRefKind::LocalBranch, GitRefKind::RemoteBranch, GitRefKind::Tag};

void project_git_base_choice_append_text(StringBuilder *text, const ProjectGitBaseChoice *choice) {
    if (choice->kind == ProjectGitBaseKind::Head) {
        string_builder_append(text, string_literal("head"));
        return;
    }
    string_builder_append(text, choice->kind == ProjectGitBaseKind::RefTip ? string_literal("tip ")
                                                                           : string_literal("merge-base "));
    for (uint32_t index = 0; index < 3; index += 1) {
        if (PROJECT_GIT_REF_KINDS[index] == choice->ref_kind) string_builder_append(text, PROJECT_GIT_REF_KIND_WORDS[index]);
    }
    string_builder_append_byte(text, ' ');
    string_builder_append(text, {choice->ref_name, choice->ref_name_size});
}

// Takes the word in front of the first space off `text`. False when there is no space.
static bool project_git_take_word(String *text, String *word) {
    uint64_t space_offset = string_find_byte(*text, ' ', 0);
    if (space_offset == INVALID_OFFSET) return false;
    *word = string_slice(*text, 0, space_offset);
    *text = string_slice(*text, space_offset + 1, text->size);
    return true;
}

bool project_git_base_choice_parse(String text, ProjectGitBaseChoice *choice) {
    *choice = {};
    if (string_equals(text, string_literal("head"))) return true;
    String kind_word = {};
    String ref_kind_word = {};
    if (!project_git_take_word(&text, &kind_word) || !project_git_take_word(&text, &ref_kind_word)) return false;
    bool is_tip = string_equals(kind_word, string_literal("tip"));
    if (!is_tip && !string_equals(kind_word, string_literal("merge-base"))) return false;
    uint32_t ref_kind_index = 0;
    while (ref_kind_index < 3 && !string_equals(ref_kind_word, PROJECT_GIT_REF_KIND_WORDS[ref_kind_index]))
        ref_kind_index += 1;
    if (ref_kind_index == 3 || text.size == 0 || text.size > PROJECT_GIT_REF_NAME_SIZE_LIMIT) return false;
    for (uint64_t offset = 0; offset < text.size; offset += 1) {
        if (text.data[offset] <= ' ' || text.data[offset] == 0x7F) return false;
    }
    choice->kind = is_tip ? ProjectGitBaseKind::RefTip : ProjectGitBaseKind::MergeBase;
    choice->ref_kind = PROJECT_GIT_REF_KINDS[ref_kind_index];
    memcpy(choice->ref_name, text.data, text.size);
    choice->ref_name_size = (uint32_t)text.size;
    return true;
}

void project_git_append_session_text(const App *app, uint32_t project_index, StringBuilder *text) {
    const ProjectGitBaseChoice *choice = &app->projects[project_index].git.base_choice;
    if (choice->kind != ProjectGitBaseKind::Head) project_git_base_choice_append_text(text, choice);
}

void project_git_restore_session_text(App *app, uint32_t project_index, String text) {
    ProjectGitBaseChoice choice = {};
    if (project_git_base_choice_parse(text, &choice)) project_git_set_base_choice(app, project_index, &choice);
}
