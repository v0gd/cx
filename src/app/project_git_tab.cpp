#include "app/app.h"
#include "app/project_git_internal.h"
#include "text/line_hash.h"

static_assert(PROJECT_GIT_DIFF_BASE_LIMIT == 2 * APP_TAB_LIMIT + JOB_LIMIT);

// Room for what git_object_read allocates beside the content.
constexpr uint64_t DIFF_BASE_ARENA_SLACK_SIZE = 1ull << 16;

uint32_t project_git_diff_base_allocate(App *app) {
    for (uint32_t index = 0; index < PROJECT_GIT_DIFF_BASE_LIMIT; index += 1) {
        ProjectGitDiffBase *diff_base = &app->git_tables.diff_bases[index];
        if (diff_base->is_used) continue;
        *diff_base = {};
        diff_base->is_used = true;
        diff_base->arena = arena_create(PROJECT_GIT_BASE_SIZE_LIMIT + DIFF_BASE_ARENA_SLACK_SIZE);
        return index;
    }
    return INVALID_INDEX;
}

static void project_git_diff_base_finish_releasing(App *app, uint32_t diff_base_index) {
    ProjectGitDiffBase *diff_base = &app->git_tables.diff_bases[diff_base_index];
    if (!diff_base->is_released || diff_base->job_count > 0) return;
    // Returning a large base to the system takes as long as it is large, so a job does it and holds
    // the entry until it is taken.
    uint64_t size = diff_base->arena.used_size + diff_base->base.hashes.count * sizeof(uint64_t);
    uint32_t job_index = INVALID_INDEX;
    if (size > PROJECT_GIT_INLINE_RELEASE_SIZE_LIMIT && !app->is_closing) {
        job_index = job_allocate(app, (uint8_t)ProjectGitJobKind::DiffBaseRelease);
    }
    if (job_index == INVALID_INDEX) {
        diff_base_destroy(&diff_base->base);
        arena_destroy(&diff_base->arena);
        *diff_base = {};
        return;
    }
    ProjectGitJobParameters *parameters = &app->jobs.items[job_index].project_git_parameters;
    parameters->diff_base_index = diff_base_index;
    parameters->diff_base = diff_base;
    diff_base->job_count = 1;
    job_set_background(app, job_index);
    job_start(app, job_index, JOB_LANE_NONE);
}

void project_git_diff_base_add_job(App *app, uint32_t diff_base_index) {
    app->git_tables.diff_bases[diff_base_index].job_count += 1;
}

void project_git_diff_base_remove_job(App *app, uint32_t diff_base_index) {
    ProjectGitDiffBase *diff_base = &app->git_tables.diff_bases[diff_base_index];
    ASSERT(diff_base->is_used && diff_base->job_count > 0);
    diff_base->job_count -= 1;
    project_git_diff_base_finish_releasing(app, diff_base_index);
}

void project_git_diff_base_release(App *app, uint32_t diff_base_index) {
    ProjectGitDiffBase *diff_base = &app->git_tables.diff_bases[diff_base_index];
    ASSERT(diff_base->is_used && !diff_base->is_released);
    diff_base->is_released = true;
    project_git_diff_base_finish_releasing(app, diff_base_index);
}

static void project_git_tab_release_diff_bases(App *app, uint32_t tab_index) {
    ProjectGitTab *tab_git = &app->tabs[tab_index].git;
    if (tab_git->diff_base_index != INVALID_INDEX) project_git_diff_base_release(app, tab_git->diff_base_index);
    if (tab_git->next_diff_base_index != INVALID_INDEX) project_git_diff_base_release(app, tab_git->next_diff_base_index);
    tab_git->diff_base_index = INVALID_INDEX;
    tab_git->next_diff_base_index = INVALID_INDEX;
}

void project_git_create_tab(App *app, uint32_t tab_index) {
    Tab *tab = &app->tabs[tab_index];
    ProjectGitTables *tables = &app->git_tables;
    tables->last_tab_id = tables->last_tab_id == UINT32_MAX ? 1 : tables->last_tab_id + 1;
    tab->git = {};
    tab->git.id = tables->last_tab_id;
    // No project has this generation: the first update looks the file up.
    tab->git.base_generation = UINT64_MAX;
    tab->git.load_job_index = INVALID_INDEX;
    tab->git.diff_base_index = INVALID_INDEX;
    tab->git.next_diff_base_index = INVALID_INDEX;
    tab->git.compute_job_index = INVALID_INDEX;
    app->projects[tab->project_index].git.has_waiting_tabs = true;
}

void project_git_destroy_tab(App *app, uint32_t tab_index) {
    ProjectGitTab *tab_git = &app->tabs[tab_index].git;
    if (tab_git->id == 0) return;
    if (tab_git->load_job_index != INVALID_INDEX) job_request_cancel(app, tab_git->load_job_index);
    if (tab_git->compute_job_index != INVALID_INDEX) job_request_cancel(app, tab_git->compute_job_index);
    project_git_tab_release_diff_bases(app, tab_index);
    *tab_git = {};
}

const DiffBase *project_git_tab_diff_base(const App *app, uint32_t tab_index) {
    const Tab *tab = &app->tabs[tab_index];
    if (tab->git.id == 0 || tab->git.diff_base_index == INVALID_INDEX) return nullptr;
    if (tab->diff.base_kind != DiffBaseKind::Present) return nullptr;
    return &app->git_tables.diff_bases[tab->git.diff_base_index].base;
}

// False when no job or no entry of the diff base table is free.
static bool project_git_tab_start_loading(App *app, uint32_t tab_index) {
    Tab *tab = &app->tabs[tab_index];
    ProjectGitTab *tab_git = &tab->git;
    const ProjectGit *git = &app->projects[tab->project_index].git;
    uint32_t diff_base_index = project_git_diff_base_allocate(app);
    if (diff_base_index == INVALID_INDEX) return false;
    uint32_t job_index = job_allocate(app, (uint8_t)ProjectGitJobKind::TabBaseLoad);
    Job *job = job_index != INVALID_INDEX ? &app->jobs.items[job_index] : nullptr;
    ProjectGitJobParameters *parameters = job != nullptr ? &job->project_git_parameters : nullptr;
    if (job != nullptr) parameters->path = string_copy(app_document_path(app, tab->document_index), &job->arena);
    if (job == nullptr || parameters->path.data == nullptr) {
        if (job != nullptr) job_discard(app, job_index);
        project_git_diff_base_release(app, diff_base_index);
        return false;
    }
    job->project_index = tab->project_index;
    job->tab_index = tab_index;
    parameters->repository_index = git->repository_index;
    parameters->repository = &app->git_tables.repositories[git->repository_index];
    parameters->base_index = git->base_index;
    parameters->base = &app->git_tables.bases[git->base_index];
    parameters->tab_id = tab_git->id;
    parameters->base_generation = git->base_generation;
    parameters->diff_base_index = diff_base_index;
    parameters->diff_base = &app->git_tables.diff_bases[diff_base_index];
    uint32_t known_index =
        tab_git->next_diff_base_index != INVALID_INDEX ? tab_git->next_diff_base_index : tab_git->diff_base_index;
    if (tab_git->base_kind == DiffBaseKind::Present && known_index != INVALID_INDEX) {
        parameters->has_known_blob = true;
        parameters->known_blob_id = app->git_tables.diff_bases[known_index].blob_id;
    }
    project_git_repository_add_job(app, git->repository_index);
    project_git_base_add_job(app, git->base_index);
    project_git_diff_base_add_job(app, diff_base_index);
    tab_git->load_job_index = job_index;
    tab_git->base_generation = git->base_generation;
    job_start(app, job_index, project_git_lane(git->repository_index, ProjectGitCalls::Short));
    return true;
}

static void project_git_tab_report_problem(App *app, uint32_t tab_index) {
    const Tab *tab = &app->tabs[tab_index];
    const ProjectGit *git = &app->projects[tab->project_index].git;
    // A result of a compute job may be taken after the project let go of its repository.
    const GitRepository *repository =
        git->repository_index != INVALID_INDEX
            ? &app->git_tables.repositories[git->repository_index].values[(uint32_t)ProjectGitCalls::Short]
            : nullptr;
    StringBuilder message = tab->project_index == app->active_project_index
                                ? status_line_begin_message(app, MessageKind::Warning)
                                : project_git_begin_message(app, tab->project_index, MessageKind::Warning);
    status_line_append_path(&message, path_file_name(app_document_path(app, tab->document_index)));
    string_builder_append(&message, string_literal(": no diff, "));
    project_git_append_problem(&message, tab->git.problem, tab->git.problem_result, repository);
    status_line_end_message(app, &message);
}

static void project_git_tab_report_hunk_limit(App *app, uint32_t tab_index) {
    const Tab *tab = &app->tabs[tab_index];
    StringBuilder message = status_line_begin_message(app, MessageKind::Warning);
    status_line_append_path(&message, path_file_name(app_document_path(app, tab->document_index)));
    string_builder_append(&message, string_literal(": coarse diff, more than "));
    string_builder_append_uint64(&message, app->projects[tab->project_index].git.diff_hunk_limit);
    string_builder_append(&message, string_literal(" hunks: the last hunk holds every line below the others"));
    status_line_end_message(app, &message);
}

void project_git_handle_diff_base_release(App *app, uint32_t job_index) {
    project_git_diff_base_remove_job(app, app->jobs.items[job_index].project_git_parameters.diff_base_index);
    job_set_unchanged(app, job_index);
}

void project_git_handle_tab_base_load(App *app, uint32_t job_index) {
    const Job *job = &app->jobs.items[job_index];
    const ProjectGitJobParameters *parameters = &job->project_git_parameters;
    const ProjectGitJobResult *result = &job->project_git_result;
    uint32_t tab_index = job->tab_index;
    Tab *tab = &app->tabs[tab_index];
    ProjectGitTab *tab_git = &tab->git;
    bool is_diff_base_taken = false;
    // A tab of another project in the entry has another id, so the project is the job's.
    if (!app->is_closing && tab->is_used && tab_git->id == parameters->tab_id) {
        ProjectGit *git = &app->projects[tab->project_index].git;
        tab_git->load_job_index = INVALID_INDEX;
        git->has_waiting_tabs = true;
        bool is_wanted = result->result == GitResult::Ok && parameters->base_generation == git->base_generation &&
                         parameters->base_generation == tab_git->base_generation;
        if (!is_wanted) {
            // Looked up again in the update: the base or the path of the document changed meanwhile,
            // or the job was cancelled for it.
            tab_git->base_generation = UINT64_MAX;
        } else if (!result->is_blob_known) {
            bool is_problem_new = result->problem != tab_git->problem || result->problem_result != tab_git->problem_result;
            tab_git->base_kind = result->base_kind;
            tab_git->problem = result->problem;
            tab_git->problem_result = result->problem_result;
            if (tab_git->next_diff_base_index != INVALID_INDEX)
                project_git_diff_base_release(app, tab_git->next_diff_base_index);
            tab_git->next_diff_base_index = INVALID_INDEX;
            if (result->base_kind == DiffBaseKind::Present) {
                tab_git->next_diff_base_index = parameters->diff_base_index;
                tab_git->has_refusal = false;
                is_diff_base_taken = true;
            }
            if (project_git_problem_is_warning(tab_git->problem) && is_problem_new)
                project_git_tab_report_problem(app, tab_index);
        }
    }
    project_git_diff_base_remove_job(app, parameters->diff_base_index);
    if (!is_diff_base_taken) project_git_diff_base_release(app, parameters->diff_base_index);
    project_git_base_remove_job(app, parameters->base_index);
    project_git_repository_remove_job(app, parameters->repository_index);
}

// False when no job is free. The snapshot costs O(pieces of the document) on this thread, 4 ms at
// DOCUMENT_PIECE_LIMIT (text/document.h).
static bool project_git_tab_start_computing(App *app, uint32_t tab_index, uint32_t diff_base_index) {
    Tab *tab = &app->tabs[tab_index];
    ProjectGitTab *tab_git = &tab->git;
    uint32_t job_index = job_allocate(app, (uint8_t)ProjectGitJobKind::DiffCompute);
    if (job_index == INVALID_INDEX) return false;
    Job *job = &app->jobs.items[job_index];
    ProjectGitJobParameters *parameters = &job->project_git_parameters;
    // False while the document is about to be replaced by a reload: the next frame asks again.
    bool is_counted = app_document_begin_job(app, tab->document_index);
    if (!is_counted ||
        !document_snapshot_create(&parameters->snapshot, &app->documents[tab->document_index].document, &job->arena)) {
        if (is_counted) app_document_end_job(app, tab->document_index);
        job_discard(app, job_index);
        return false;
    }
    job->project_index = tab->project_index;
    job->tab_index = tab_index;
    job->document_index = tab->document_index;
    parameters->tab_id = tab_git->id;
    parameters->diff_base_index = diff_base_index;
    parameters->diff_base = &app->git_tables.diff_bases[diff_base_index];
    parameters->document_generation = app->documents[tab->document_index].generation;
    parameters->diff_hunk_limit = app->projects[tab->project_index].git.diff_hunk_limit;
    project_git_diff_base_add_job(app, diff_base_index);
    tab_git->compute_job_index = job_index;
    tab_git->has_computed = true;
    tab_git->compute_started_nanoseconds = app_time_nanoseconds(app);
    job_start(app, job_index, JOB_LANE_NONE);
    return true;
}

static bool diff_has_ghost_rows_above_first_line(const DocumentDiff *diff) {
    if (!diff->has_hunks || diff->hunks.count == 0) return false;
    return diff->hunks.items[0].document_first_line == 0 && diff->hunks.items[0].base_line_count > 0;
}

static bool view_is_as_opened(const View *view) {
    const ScrollPosition *scroll = &view->scroll;
    const Selection *selection = &view->selections.items[0];
    return scroll->top_offset == 0 && !scroll->is_top_ghost && scroll->top_row_fraction == 0.0f &&
           scroll->first_cell == 0.0f && view->selections.count == 1 && selection->anchor_offset == 0 &&
           selection->caret_offset == 0;
}

void project_git_handle_diff_compute(App *app, uint32_t job_index) {
    Job *job = &app->jobs.items[job_index];
    const ProjectGitJobParameters *parameters = &job->project_git_parameters;
    ProjectGitJobResult *result = &job->project_git_result;
    uint32_t tab_index = job->tab_index;
    Tab *tab = &app->tabs[tab_index];
    ProjectGitTab *tab_git = &tab->git;
    uint32_t diff_base_index = parameters->diff_base_index;
    if (!app->is_closing && tab->is_used && tab_git->id == parameters->tab_id) {
        tab_git->compute_job_index = INVALID_INDEX;
        app->projects[tab->project_index].git.has_waiting_tabs = true;
        const AppDocument *entry = &app->documents[tab->document_index];
        bool is_next = diff_base_index == tab_git->next_diff_base_index;
        bool is_wanted = entry->is_loaded && entry->generation == parameters->document_generation &&
                         result->compute_result != DocumentDiffResult::Cancelled &&
                         (is_next || diff_base_index == tab_git->diff_base_index);
        if (is_wanted && is_next) {
            if (tab_git->diff_base_index != INVALID_INDEX) project_git_diff_base_release(app, tab_git->diff_base_index);
            tab_git->diff_base_index = diff_base_index;
            tab_git->next_diff_base_index = INVALID_INDEX;
            document_diff_set_base(&tab->diff, &entry->document, DiffBaseKind::Present,
                                   parameters->diff_base->base.hashes.count);
        }
        if (is_wanted) {
            bool is_too_long = result->compute_result == DocumentDiffResult::TooManyLines;
            // What is not compared has no hunks: those that followed the document so far go.
            if (is_too_long && !is_next) {
                document_diff_set_base(&tab->diff, &entry->document, DiffBaseKind::Present,
                                       parameters->diff_base->base.hashes.count);
            }
            bool had_ghost_rows_above = diff_has_ghost_rows_above_first_line(&tab->diff);
            bool is_installed = !is_too_long && document_diff_take_hunks(&tab->diff, &entry->document, &result->hunks,
                                                                         parameters->snapshot.change_sequence);
            // Ghost rows above the first line stand where a view that begins at that line does not
            // show them. The document of a removed file is empty and has nothing else to show.
            bool has_new_ghost_rows_above =
                is_installed && !had_ghost_rows_above && diff_has_ghost_rows_above_first_line(&tab->diff);
            if (is_installed && (entry->is_removed_file || (has_new_ghost_rows_above && view_is_as_opened(&tab->view)))) {
                tab->view.scroll = {};
                tab->view.scroll.is_top_ghost = true;
            }
            // What is refused although nothing changed since the snapshot is refused again.
            bool is_refused = !is_installed && entry->document.change_sequence == parameters->snapshot.change_sequence;
            ProjectGitProblem problem = is_too_long ? ProjectGitProblem::TooManyLines : ProjectGitProblem::None;
            bool is_problem_new = problem != tab_git->problem;
            tab_git->has_refusal = is_refused;
            tab_git->refused_change_sequence = parameters->snapshot.change_sequence;
            tab_git->problem = problem;
            tab_git->problem_result = GitResult::Ok;
            if (is_too_long && is_problem_new) project_git_tab_report_problem(app, tab_index);
            if (is_installed || is_too_long) {
                bool was_hunk_limit_reached = tab_git->is_hunk_limit_reached;
                tab_git->is_hunk_limit_reached = is_installed && result->compute_result == DocumentDiffResult::TooManyHunks;
                if (tab_git->is_hunk_limit_reached && !was_hunk_limit_reached) {
                    project_git_tab_report_hunk_limit(app, tab_index);
                }
            }
            app->is_draw_needed = true;
        }
    }
    array_destroy(&result->hunks);
    app_document_end_job(app, job->document_index);
    project_git_diff_base_remove_job(app, diff_base_index);
}

// Gives Tab.diff a base without a file at the base to compare with.
static void project_git_tab_set_base_kind(App *app, uint32_t tab_index, DiffBaseKind base_kind) {
    Tab *tab = &app->tabs[tab_index];
    if (tab->git.compute_job_index != INVALID_INDEX) job_request_cancel(app, tab->git.compute_job_index);
    project_git_tab_release_diff_bases(app, tab_index);
    tab->git.is_hunk_limit_reached = false;
    if (tab->diff.base_kind == base_kind) return;
    document_diff_set_base(&tab->diff, &app->documents[tab->document_index].document, base_kind, 0);
    app->is_draw_needed = true;
}

bool project_git_tab_update(App *app, uint32_t tab_index) {
    Tab *tab = &app->tabs[tab_index];
    ProjectGitTab *tab_git = &tab->git;
    const ProjectGit *git = &app->projects[tab->project_index].git;
    const AppDocument *entry = &app->documents[tab->document_index];
    uint64_t path_hash = line_hash(app_document_path(app, tab->document_index));
    if (tab_git->path_size != entry->path_size || tab_git->path_hash != path_hash) {
        tab_git->path_size = entry->path_size;
        tab_git->path_hash = path_hash;
        tab_git->base_generation = UINT64_MAX;
    }
    if (tab_git->base_generation != git->base_generation) {
        if (tab_git->load_job_index != INVALID_INDEX) {
            // One load job per tab: the next starts when this one was taken.
            job_request_cancel(app, tab_git->load_job_index);
        } else if (git->base_index == INVALID_INDEX || entry->path_size == 0) {
            tab_git->base_generation = git->base_generation;
            tab_git->base_kind = DiffBaseKind::None;
            tab_git->problem = ProjectGitProblem::None;
            tab_git->problem_result = GitResult::Ok;
        } else if (!project_git_tab_start_loading(app, tab_index)) {
            return true;
        }
    }

    if (entry->is_loaded && (!tab_git->has_seen_saved_state || tab_git->seen_saved_state_id != entry->saved_state_id)) {
        // Saved, or loaded again: the file on disk is another one, and so may be the changed files.
        if (tab_git->has_seen_saved_state && git->base_index != INVALID_INDEX)
            project_git_want_list(app, tab->project_index, 0);
        tab_git->has_seen_saved_state = true;
        tab_git->seen_saved_state_id = entry->saved_state_id;
    }
    // A document that is not loaded has a diff without a base, which is what None asks for.
    if (!entry->is_loaded && tab_git->base_kind != DiffBaseKind::None) return true;
    if (tab_git->base_kind != DiffBaseKind::Present) {
        project_git_tab_set_base_kind(app, tab_index, tab_git->base_kind);
        return false;
    }

    DocumentDiff *diff = &tab->diff;
    const Document *document = &entry->document;
    uint64_t now = app_time_nanoseconds(app);
    if (!tab_git->has_seen_document) {
        tab_git->has_seen_document = true;
        tab_git->seen_change_sequence = document->change_sequence;
    } else if (tab_git->seen_change_sequence != document->change_sequence) {
        tab_git->seen_change_sequence = document->change_sequence;
        tab_git->has_changed = true;
        tab_git->changed_nanoseconds = now;
    }
    if (diff->base_kind != DiffBaseKind::Present && tab_git->next_diff_base_index == INVALID_INDEX) {
        // The core started the diff over, for a document that was loaded again: the base is
        // installed once more, with its first hunks.
        tab_git->next_diff_base_index = tab_git->diff_base_index;
        tab_git->diff_base_index = INVALID_INDEX;
    }
    bool is_refused = tab_git->has_refusal && tab_git->refused_change_sequence == document->change_sequence;
    if (tab_git->next_diff_base_index != INVALID_INDEX) {
        if (tab_git->compute_job_index != INVALID_INDEX) {
            const Job *job = &app->jobs.items[tab_git->compute_job_index];
            // One compute job per tab: the one for the next base starts when this one was taken.
            if (job->project_git_parameters.diff_base_index != tab_git->next_diff_base_index) {
                job_request_cancel(app, tab_git->compute_job_index);
            }
            return false;
        }
        if (is_refused) return false;
        return !project_git_tab_start_computing(app, tab_index, tab_git->next_diff_base_index);
    }
    if (tab_git->diff_base_index == INVALID_INDEX) return false;

    if (tab_index == app_active_tab(app)) document_diff_follow(diff, document);
    if (!diff->needs_compute || tab_git->compute_job_index != INVALID_INDEX || is_refused) return false;
    uint64_t quiet_nanoseconds = tab_git->changed_nanoseconds + PROJECT_GIT_COMPUTE_QUIET_NANOSECONDS;
    uint64_t interval_nanoseconds = tab_git->compute_started_nanoseconds + PROJECT_GIT_COMPUTE_INTERVAL_NANOSECONDS;
    bool is_quiet = !tab_git->has_changed || now >= quiet_nanoseconds;
    bool is_interval_over = !tab_git->has_computed || now >= interval_nanoseconds;
    if (!is_quiet && !is_interval_over) {
        app_request_frame_at(app, minimum(quiet_nanoseconds, interval_nanoseconds));
        return true;
    }
    if (!project_git_tab_start_computing(app, tab_index, tab_git->diff_base_index)) return true;
    diff->needs_compute = false;
    return false;
}
