#include "app/app.h"
#include "app/project_git_internal.h"

// The tab of the project that shows the removed file `path`, made when there is none: what
// tab_open and, with `is_preview`, tab_open_preview do for a file that is on disk.
static uint32_t project_git_open_removed_file(App *app, uint32_t project_index, String path, bool is_preview) {
    const Project *project = &app->projects[project_index];
    uint32_t known_document_index = app_document_find(app, path);
    for (uint32_t position = 0; position < project->tab_count && known_document_index != INVALID_INDEX; position += 1) {
        uint32_t tab_index = project->tab_indices[position];
        if (app->tabs[tab_index].document_index != known_document_index) continue;
        if (!is_preview) tab_keep(app, tab_index);
        tab_select(app, tab_index);
        return tab_index;
    }
    if (!project_has_room_for_tab(app, project_index)) {
        StringBuilder message = status_line_begin_message(app, MessageKind::Error);
        string_builder_append(&message, string_literal("cannot open "));
        status_line_append_path(&message, path_file_name(path));
        string_builder_append(&message, string_literal(": too many tabs are open; close one first"));
        status_line_end_message(app, &message);
        return INVALID_INDEX;
    }
    uint32_t document_index = app_document_open_removed(app, path);
    if (document_index == INVALID_INDEX) return INVALID_INDEX;
    uint32_t tab_index = tab_open_document(app, project_index, document_index);
    if (is_preview) tab_make_preview(app, tab_index);
    return tab_index;
}

static uint32_t project_git_changed_list_allocate(App *app) {
    for (uint32_t index = 0; index < PROJECT_GIT_CHANGED_LIST_LIMIT; index += 1) {
        ProjectGitChangedList *list = &app->git_tables.changed_lists[index];
        if (list->is_used) continue;
        *list = {};
        list->is_used = true;
        list->arena = arena_create(GIT_CHANGED_FILES_ARENA_SIZE);
        return index;
    }
    return INVALID_INDEX;
}

static void project_git_changed_list_finish_releasing(App *app, uint32_t list_index) {
    ProjectGitChangedList *list = &app->git_tables.changed_lists[list_index];
    if (!list->is_released || list->job_count > 0) return;
    arena_destroy(&list->arena);
    *list = {};
}

static void project_git_changed_list_remove_job(App *app, uint32_t list_index) {
    ProjectGitChangedList *list = &app->git_tables.changed_lists[list_index];
    ASSERT(list->is_used && list->job_count > 0);
    list->job_count -= 1;
    project_git_changed_list_finish_releasing(app, list_index);
}

static void project_git_changed_list_release(App *app, uint32_t list_index) {
    ProjectGitChangedList *list = &app->git_tables.changed_lists[list_index];
    ASSERT(list->is_used && !list->is_released);
    list->is_released = true;
    project_git_changed_list_finish_releasing(app, list_index);
}

ProjectGitChangedFiles project_git_changed_files(const App *app, uint32_t project_index) {
    const ProjectGit *git = &app->projects[project_index].git;
    ProjectGitChangedFiles files = {};
    files.is_listing = git->is_list_wanted || git->list_job_index != INVALID_INDEX;
    if (git->changed_list_index == INVALID_INDEX) return files;
    const ProjectGitChangedList *list = &app->git_tables.changed_lists[git->changed_list_index];
    files.items = list->items;
    files.count = list->count;
    files.generation = list->generation;
    files.is_truncated = list->is_truncated;
    files.unverified_count = list->unverified_count;
    files.directory_path = list->directory_path;
    return files;
}

const ProjectGitChangedList *project_git_lend_changed_list(App *app, uint32_t project_index) {
    const ProjectGit *git = &app->projects[project_index].git;
    if (git->changed_list_index == INVALID_INDEX) return nullptr;
    ProjectGitChangedList *list = &app->git_tables.changed_lists[git->changed_list_index];
    list->job_count += 1;
    return list;
}

void project_git_return_changed_list(App *app, const ProjectGitChangedList *list) {
    project_git_changed_list_remove_job(app, (uint32_t)(list - app->git_tables.changed_lists));
}

void project_git_want_list(App *app, uint32_t project_index, uint64_t delay_nanoseconds) {
    ProjectGit *git = &app->projects[project_index].git;
    uint64_t now = app_time_nanoseconds(app);
    if (!git->is_list_wanted) git->list_wanted_nanoseconds = now;
    git->is_list_wanted = true;
    git->list_due_nanoseconds =
        minimum(now + delay_nanoseconds, git->list_wanted_nanoseconds + PROJECT_GIT_LIST_WAIT_NANOSECONDS_LIMIT);
    // A new reason for a run is a reason to try again, however often git was in the way before.
    git->list_retry_count = 0;
    app_request_frame(app);
}

void project_git_request_changed_files(App *app, uint32_t project_index) {
    project_git_want_list(app, project_index, 0);
}

static void project_git_changed_drop_list(App *app, uint32_t project_index) {
    ProjectGit *git = &app->projects[project_index].git;
    if (git->changed_list_index == INVALID_INDEX) return;
    project_git_changed_list_release(app, git->changed_list_index);
    git->changed_list_index = INVALID_INDEX;
    app->is_draw_needed = true;
}

void project_git_changed_handle_base(App *app, uint32_t project_index) {
    ProjectGit *git = &app->projects[project_index].git;
    // The job is not the project's any more; the next one runs behind it in the lane.
    if (git->list_job_index != INVALID_INDEX) job_request_cancel(app, git->list_job_index);
    git->list_job_index = INVALID_INDEX;
    git->has_listed = false;
    if (git->base_index == INVALID_INDEX) {
        project_git_changed_drop_list(app, project_index);
        git->is_list_wanted = false;
        return;
    }
    project_git_want_list(app, project_index, 0);
}

// As project_git_want_list for a run that only repeats one: the count of the repeats goes on.
static void project_git_want_list_again(App *app, uint32_t project_index, uint64_t delay_nanoseconds) {
    ProjectGit *git = &app->projects[project_index].git;
    uint32_t retry_count = git->list_retry_count;
    project_git_want_list(app, project_index, delay_nanoseconds);
    git->list_retry_count = retry_count;
}

void project_git_changed_handle_fingerprint(App *app, uint32_t project_index, uint64_t index_fingerprint) {
    const ProjectGit *git = &app->projects[project_index].git;
    if (git->base_index == INVALID_INDEX) return;
    // Before the first list a run is wanted or under way already.
    bool is_other_index = git->has_listed && git->list_index_fingerprint != index_fingerprint;
    // The runs gave up on an index that stays locked: every check is a reason to try once more.
    bool has_given_up = git->list_retry_count > PROJECT_GIT_LIST_RETRY_LIMIT;
    if (is_other_index) {
        project_git_want_list(app, project_index, 0);
    } else if (has_given_up && !git->is_list_wanted) {
        project_git_want_list_again(app, project_index, 0);
    }
}

// It stays wanted when no job or no entry of the list table is free: the frame that takes a job
// comes here again.
static void project_git_changed_start_listing(App *app, uint32_t project_index) {
    ProjectGit *git = &app->projects[project_index].git;
    uint32_t list_index = project_git_changed_list_allocate(app);
    if (list_index == INVALID_INDEX) return;
    uint32_t job_index = job_allocate(app, (uint8_t)ProjectGitJobKind::ChangedFilesList);
    Job *job = job_index != INVALID_INDEX ? &app->jobs.items[job_index] : nullptr;
    ProjectGitJobParameters *parameters = job != nullptr ? &job->project_git_parameters : nullptr;
    if (job != nullptr) parameters->path = string_copy(project_path(app, project_index), &job->arena);
    if (job == nullptr || parameters->path.data == nullptr) {
        if (job != nullptr) job_discard(app, job_index);
        project_git_changed_list_release(app, list_index);
        return;
    }
    job->project_index = project_index;
    parameters->repository_index = git->repository_index;
    parameters->repository = &app->git_tables.repositories[git->repository_index];
    parameters->base_index = git->base_index;
    parameters->base = &app->git_tables.bases[git->base_index];
    parameters->base_generation = git->base_generation;
    parameters->changed_list_index = list_index;
    parameters->changed_list = &app->git_tables.changed_lists[list_index];
    parameters->previous_list_index = git->changed_list_index;
    if (git->changed_list_index != INVALID_INDEX) {
        parameters->previous_list = &app->git_tables.changed_lists[git->changed_list_index];
        app->git_tables.changed_lists[git->changed_list_index].job_count += 1;
    }
    parameters->hashed_file_size_limit = git->hashed_file_size_limit;
    parameters->hashed_size_limit = git->hashed_size_limit;
    project_git_repository_add_job(app, git->repository_index);
    project_git_base_add_job(app, git->base_index);
    app->git_tables.changed_lists[list_index].job_count += 1;
    git->is_list_wanted = false;
    git->list_job_index = job_index;
    job_set_background(app, job_index);
    job_start(app, job_index, project_git_lane(git->repository_index, ProjectGitCalls::Long));
}

void project_git_changed_update(App *app, uint32_t project_index) {
    ProjectGit *git = &app->projects[project_index].git;
    if (git->repository_state != ProjectGitRepositoryState::Open || git->base_index == INVALID_INDEX) return;
    if (!git->is_list_wanted || git->list_job_index != INVALID_INDEX) return;
    if (app_time_nanoseconds(app) < git->list_due_nanoseconds) {
        app_request_frame_at(app, git->list_due_nanoseconds);
        return;
    }
    project_git_changed_start_listing(app, project_index);
}

void project_git_changed_destroy(App *app, uint32_t project_index) {
    ProjectGit *git = &app->projects[project_index].git;
    if (git->list_job_index != INVALID_INDEX) job_request_cancel(app, git->list_job_index);
    git->list_job_index = INVALID_INDEX;
    git->is_list_wanted = false;
    project_git_changed_drop_list(app, project_index);
}

static void project_git_changed_report_failure(App *app, uint32_t project_index, GitResult result) {
    ProjectGit *git = &app->projects[project_index].git;
    if (result == git->reported_list_result) return;
    git->reported_list_result = result;
    StringBuilder message = project_git_begin_message(app, project_index, MessageKind::Warning);
    string_builder_append(&message, string_literal("the changed files could not be listed: "));
    if (result == GitResult::NotFound) {
        string_builder_append(&message, string_literal("the directory of the project is not one git lists"));
    } else {
        git_result_append_message(&message, result);
    }
    status_line_end_message(app, &message);
}

// The list of the run is not current: git was at work on its index.
static void project_git_changed_retry(App *app, uint32_t project_index) {
    ProjectGit *git = &app->projects[project_index].git;
    git->list_retry_count += 1;
    if (git->list_retry_count <= PROJECT_GIT_LIST_RETRY_LIMIT) {
        if (!git->is_list_wanted) project_git_want_list_again(app, project_index, PROJECT_GIT_LIST_RETRY_NANOSECONDS);
        return;
    }
    if (git->has_reported_list_lock) return;
    git->has_reported_list_lock = true;
    StringBuilder message = project_git_begin_message(app, project_index, MessageKind::Information);
    string_builder_append(&message, string_literal("the changed files are not current: git keeps its index locked "
                                                   "(index.lock); they are listed again when that changes"));
    status_line_end_message(app, &message);
}

// The list of a run that ended Ok: shown when it is current and differs from the one shown.
// Returns true when the project took the entry of the list.
static bool project_git_changed_install(App *app, uint32_t project_index, const Job *job) {
    const ProjectGitJobParameters *parameters = &job->project_git_parameters;
    const ProjectGitJobResult *result = &job->project_git_result;
    ProjectGitTables *tables = &app->git_tables;
    ProjectGit *git = &app->projects[project_index].git;
    if (!result->is_list_current) {
        git->list_stale_run_count += 1;
        project_git_changed_retry(app, project_index);
        return false;
    }
    git->list_retry_count = 0;
    git->has_reported_list_lock = false;
    git->reported_list_result = GitResult::Ok;
    git->has_listed = true;
    git->list_index_fingerprint = result->index_fingerprint;
    app->is_draw_needed = true;
    if (result->is_list_unchanged) return false;
    project_git_changed_drop_list(app, project_index);
    tables->last_changed_list_generation += 1;
    parameters->changed_list->generation = tables->last_changed_list_generation;
    git->changed_list_index = parameters->changed_list_index;
    return true;
}

void project_git_handle_changed_files_list(App *app, uint32_t job_index) {
    const Job *job = &app->jobs.items[job_index];
    const ProjectGitJobParameters *parameters = &job->project_git_parameters;
    const ProjectGitJobResult *result = &job->project_git_result;
    const ProjectGitRepository *repository = &app->git_tables.repositories[parameters->repository_index];
    bool is_list_taken = false;
    // A job that was cancelled for another base is not the project's any more: the run for that
    // base was asked for when it was cancelled.
    if (!app->is_closing && !repository->is_closing && app->projects[job->project_index].git.list_job_index == job_index) {
        uint32_t project_index = job->project_index;
        ProjectGit *git = &app->projects[project_index].git;
        git->list_job_index = INVALID_INDEX;
        git->list_run_count += 1;
        if (result->result == GitResult::Ok) {
            is_list_taken = project_git_changed_install(app, project_index, job);
        } else if (result->result != GitResult::Cancelled) {
            project_git_changed_report_failure(app, project_index, result->result);
        }
    }
    if (parameters->previous_list_index != INVALID_INDEX)
        project_git_changed_list_remove_job(app, parameters->previous_list_index);
    project_git_changed_list_remove_job(app, parameters->changed_list_index);
    if (!is_list_taken) project_git_changed_list_release(app, parameters->changed_list_index);
    project_git_base_remove_job(app, parameters->base_index);
    project_git_repository_remove_job(app, parameters->repository_index);
}

// Compares the path of an item with `path`, or with `path` and a "/" behind it.
static int32_t project_git_compare_changed_path(String item_path, String path, bool has_slash) {
    uint64_t common_size = minimum(item_path.size, path.size);
    int32_t order = common_size > 0 ? memcmp(item_path.data, path.data, common_size) : 0;
    if (order != 0) return order;
    if (item_path.size <= path.size) return item_path.size < path.size || has_slash ? -1 : 0;
    if (!has_slash) return 1;
    if (item_path.data[path.size] != '/') return item_path.data[path.size] < '/' ? -1 : 1;
    return item_path.size > path.size + 1 ? 1 : 0;
}

// The first item whose path is not in front of `path` (with a "/" behind it).
static uint32_t project_git_find_changed_path(const GitChangedFile *items, uint32_t item_count, String path,
                                              bool has_slash) {
    uint32_t first = 0;
    uint32_t count = item_count;
    while (count > 0) {
        uint32_t half = count / 2;
        if (project_git_compare_changed_path(items[first + half].path, path, has_slash) < 0) {
            first += half + 1;
            count -= half + 1;
        } else {
            count = half;
        }
    }
    return first;
}

static ProjectGitPathState project_git_change_state(GitChangeKind kind) {
    switch (kind) {
    case GitChangeKind::Added: return ProjectGitPathState::Added;
    case GitChangeKind::Untracked: return ProjectGitPathState::Untracked;
    case GitChangeKind::Modified: return ProjectGitPathState::Modified;
    case GitChangeKind::Removed: return ProjectGitPathState::Removed;
    case GitChangeKind::Conflicted: return ProjectGitPathState::Conflicted;
    }
    return ProjectGitPathState::Unchanged;
}

// `path` is relative to the work tree, in the spelling of `items`, which ascend by path.
static ProjectGitPathState project_git_changed_items_state(const GitChangedFile *items, uint32_t count,
                                                           uint32_t directory_count, String path) {
    if (path.size == 0) return count > 0 ? ProjectGitPathState::HoldsChanges : ProjectGitPathState::Unchanged;
    uint32_t index = project_git_find_changed_path(items, count, path, false);
    if (index < count && string_equals(items[index].path, path)) return project_git_change_state(items[index].kind);
    // What lies below the directory `path` follows the item "path/", which is an untracked directory.
    index = project_git_find_changed_path(items, count, path, true);
    if (index < count) {
        String item_path = items[index].path;
        bool is_below = item_path.size > path.size && item_path.data[path.size] == '/' &&
                        memcmp(item_path.data, path.data, path.size) == 0;
        if (is_below) {
            return item_path.size == path.size + 1 ? ProjectGitPathState::Untracked : ProjectGitPathState::HoldsChanges;
        }
    }
    if (directory_count == 0) return ProjectGitPathState::Unchanged;
    for (uint64_t offset = 0; offset < path.size; offset += 1) {
        if (path.data[offset] != '/') continue;
        String directory = string_slice(path, 0, offset);
        index = project_git_find_changed_path(items, count, directory, true);
        if (index < count && items[index].path.size == offset + 1 &&
            project_git_compare_changed_path(items[index].path, directory, true) == 0) {
            return ProjectGitPathState::Untracked;
        }
    }
    return ProjectGitPathState::Unchanged;
}

ProjectGitPathState project_git_path_state(const App *app, uint32_t project_index, String relative_path, Arena *scratch) {
    const ProjectGit *git = &app->projects[project_index].git;
    if (git->changed_list_index == INVALID_INDEX || git->repository_state != ProjectGitRepositoryState::Open) {
        return ProjectGitPathState::Unchanged;
    }
    const ProjectGitChangedList *list = &app->git_tables.changed_lists[git->changed_list_index];
    const GitRepository *repository =
        &app->git_tables.repositories[git->repository_index].values[(uint32_t)ProjectGitCalls::Short];
    uint64_t used_size = scratch->used_size;
    ProjectGitPathState state = ProjectGitPathState::Unchanged;
    String path = {};
    // The item paths carry the directory of the project in front, as the run spelled it.
    bool is_spelled = git_path_precompose(repository, relative_path, scratch, &path);
    if (is_spelled && list->directory_path.size > 0 && path.size > 0) {
        path = path_join(list->directory_path, path, scratch);
        is_spelled = path.data != nullptr;
    } else if (is_spelled && path.size == 0) {
        path = list->directory_path;
    }
    if (is_spelled) state = project_git_changed_items_state(list->items, list->count, list->directory_count, path);
    if (is_spelled && state == ProjectGitPathState::Unchanged && list->folded_items != nullptr) {
        uint8_t *folded = arena_allocate(scratch, path.size + 1, 1);
        if (folded != nullptr) {
            for (uint64_t offset = 0; offset < path.size; offset += 1) folded[offset] = ascii_to_lower(path.data[offset]);
            state =
                project_git_changed_items_state(list->folded_items, list->count, list->directory_count, {folded, path.size});
        }
    }
    arena_rewind(scratch, used_size);
    return state;
}

bool project_git_open_changed_file(App *app, uint32_t project_index, uint32_t changed_file_index, bool is_preview) {
    const ProjectGit *git = &app->projects[project_index].git;
    if (git->changed_list_index == INVALID_INDEX || git->repository_state != ProjectGitRepositoryState::Open) return false;
    const ProjectGitChangedList *list = &app->git_tables.changed_lists[git->changed_list_index];
    if (changed_file_index >= list->count) return false;
    const GitChangedFile *item = &list->items[changed_file_index];
    const GitRepository *repository =
        &app->git_tables.repositories[git->repository_index].values[(uint32_t)ProjectGitCalls::Short];
    Arena *arena = &app->frame_arena;
    uint64_t used_size = arena->used_size;
    bool is_opened = false;
    String path = path_join(repository->work_tree_path, item->path, arena);
    String resolved_path = {};
    FileResult result = path.data != nullptr ? file_path_resolve(path, arena, &resolved_path) : FileResult::ArenaFull;
    if (item->is_directory) {
        StringBuilder message = status_line_begin_message(app, MessageKind::Warning);
        status_line_append_path(&message, item->path);
        string_builder_append(&message, string_literal(" is a directory of untracked files: open them in the files tree"));
        status_line_end_message(app, &message);
    } else if (result == FileResult::Ok) {
        uint32_t tab_index =
            is_preview ? tab_open_preview(app, project_index, resolved_path) : tab_open(app, project_index, resolved_path);
        is_opened = tab_index != INVALID_INDEX;
    } else if (result == FileResult::NotFound && path.size <= APP_PATH_SIZE_LIMIT) {
        // Nothing on disk: the work tree is resolved already and the path is taken as git spells it.
        uint32_t tab_index = project_git_open_removed_file(app, project_index, path, is_preview);
        is_opened = tab_index != INVALID_INDEX;
    } else {
        StringBuilder message = status_line_begin_message(app, MessageKind::Error);
        string_builder_append(&message, string_literal("cannot open "));
        status_line_append_path(&message, item->path);
        string_builder_append(&message, string_literal(": "));
        file_result_append_message(&message, path.size > APP_PATH_SIZE_LIMIT ? FileResult::TooLarge : result);
        status_line_end_message(app, &message);
    }
    arena_rewind(arena, used_size);
    return is_opened;
}
