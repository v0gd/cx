#include "app/app.h"
#include "app/project_git.h"
#include "text/utf8.h"

// What runs on worker threads: a job reads its parameters and what they point to and nothing else.

static void project_git_execute_repository_open(Job *job) {
    const ProjectGitJobParameters *parameters = &job->project_git_parameters;
    ProjectGitJobResult *result = &job->project_git_result;
    for (uint32_t index = 0; index < (uint32_t)ProjectGitCalls::Count; index += 1) {
        if (job_control_is_cancel_requested(&job->control)) {
            result->result = GitResult::Cancelled;
            return;
        }
        result->result = git_repository_open(&parameters->repository->values[index], parameters->path);
        if (result->result != GitResult::Ok) return;
    }
}

static void project_git_fail(ProjectGitJobResult *result, ProjectGitStep step, GitResult git_result) {
    result->failed_step = step;
    result->result = git_result;
}

static void project_git_copy_head(ProjectGitHead *copy, const GitHead *head) {
    copy->is_known = true;
    copy->is_detached = head->is_detached;
    copy->commit_id = head->commit_id;
    uint64_t size = minimum<uint64_t>(head->branch_name.size, PROJECT_GIT_BRANCH_NAME_SIZE_LIMIT);
    size = utf8_step_start(head->branch_name, size);
    if (size > 0) memcpy(copy->branch_name, head->branch_name.data, size);
    copy->branch_name_size = (uint32_t)size;
}

static void project_git_execute_base_resolve(Job *job) {
    const ProjectGitJobParameters *parameters = &job->project_git_parameters;
    ProjectGitJobResult *result = &job->project_git_result;
    GitRepository *repository = &parameters->repository->values[(uint32_t)ProjectGitCalls::Long];
    GitHead head = {};
    GitResult git_result = git_head_read(repository, &job->arena, &head);
    if (git_result != GitResult::Ok) return project_git_fail(result, ProjectGitStep::Head, git_result);
    result->head_commit_id = head.commit_id;
    result->is_head_unborn = head.is_unborn;
    project_git_copy_head(&result->head, &head);
    GitObjectId base_commit_id = head.commit_id;
    bool has_base_commit = !head.is_unborn;
    if (parameters->base_kind != ProjectGitBaseKind::Head) {
        git_result = git_ref_read(repository, parameters->ref_kind, parameters->ref_name, &result->ref_commit_id);
        if (git_result != GitResult::Ok) return project_git_fail(result, ProjectGitStep::Ref, git_result);
        result->is_ref_found = true;
        base_commit_id = result->ref_commit_id;
        has_base_commit = true;
    }
    if (parameters->base_kind == ProjectGitBaseKind::MergeBase) {
        if (head.is_unborn) return project_git_fail(result, ProjectGitStep::MergeBase, GitResult::NotFound);
        git_result = git_merge_base(repository, head.commit_id, result->ref_commit_id, PROJECT_GIT_MERGE_BASE_COMMIT_LIMIT,
                                    &base_commit_id, &job->control);
        if (git_result != GitResult::Ok) return project_git_fail(result, ProjectGitStep::MergeBase, git_result);
    }
    result->has_base_commit = has_base_commit;
    result->base_commit_id = base_commit_id;
    GitObjectId tree_id = {};
    if (has_base_commit) {
        GitCommit commit = {};
        git_result = git_commit_read(repository, base_commit_id, &job->arena, &commit);
        if (git_result != GitResult::Ok) return project_git_fail(result, ProjectGitStep::Commit, git_result);
        tree_id = commit.tree_id;
    }
    if (parameters->has_known_tree && git_object_id_equals(tree_id, parameters->known_tree_id)) {
        result->is_tree_known = true;
        return;
    }
    ProjectGitBase *base = parameters->base;
    base->tree_id = tree_id;
    if (!has_base_commit) return;
    git_result = git_tree_list_files(repository, tree_id, &base->arena, &base->files, &base->file_count, &job->control);
    if (git_result != GitResult::Ok) project_git_fail(result, ProjectGitStep::Files, git_result);
}

static void project_git_refuse(ProjectGitJobResult *result, ProjectGitProblem problem, GitResult git_result) {
    result->base_kind = DiffBaseKind::None;
    result->problem = problem;
    result->problem_result = git_result;
}

// The index of the one file whose path equals `path` ignoring ASCII case, or INVALID_INDEX.
// O(file_count); cancellation is checked every few thousand files.
static uint32_t project_git_find_file_ignoring_case(const ProjectGitBase *base, String path, JobControl *control) {
    uint32_t found_index = INVALID_INDEX;
    for (uint32_t index = 0; index < base->file_count; index += 1) {
        if (index % 4096 == 0 && job_control_is_cancel_requested(control)) return INVALID_INDEX;
        if (!string_equals_ignoring_ascii_case(base->files[index].path, path)) continue;
        if (found_index != INVALID_INDEX) return INVALID_INDEX;
        found_index = index;
    }
    return found_index;
}

static void project_git_execute_tab_base_load(Job *job) {
    const ProjectGitJobParameters *parameters = &job->project_git_parameters;
    ProjectGitJobResult *result = &job->project_git_result;
    GitRepository *repository = &parameters->repository->values[(uint32_t)ProjectGitCalls::Short];
    const ProjectGitBase *base = parameters->base;
    ProjectGitDiffBase *diff_base = parameters->diff_base;
    JobControl *control = &job->control;

    String work_tree_path = {};
    GitResult git_result = git_work_tree_find(parameters->path, &job->arena, &work_tree_path);
    if (git_result == GitResult::NotARepository)
        return project_git_refuse(result, ProjectGitProblem::OutsideWorkTree, GitResult::Ok);
    if (git_result != GitResult::Ok) return project_git_refuse(result, ProjectGitProblem::Unreadable, git_result);
    if (!string_equals(work_tree_path, repository->work_tree_path))
        return project_git_refuse(result, ProjectGitProblem::OtherRepository, GitResult::Ok);
    String path = {};
    if (!git_path_precompose(repository, path_relative_to(work_tree_path, parameters->path), &job->arena, &path)) {
        return project_git_refuse(result, ProjectGitProblem::Unreadable, GitResult::ArenaFull);
    }
    uint32_t file_index = git_tree_files_find(base->files, base->file_count, path);
    if (file_index == INVALID_INDEX && repository->is_case_insensitive) {
        file_index = project_git_find_file_ignoring_case(base, path, control);
    }
    if (job_control_is_cancel_requested(control)) {
        result->result = GitResult::Cancelled;
        return;
    }
    if (file_index == INVALID_INDEX) {
        result->base_kind = DiffBaseKind::Absent;
        return;
    }
    const GitTreeFile *file = &base->files[file_index];
    uint32_t mode_kind = file->mode & GIT_MODE_KIND_MASK;
    if (mode_kind == GIT_MODE_SYMBOLIC_LINK)
        return project_git_refuse(result, ProjectGitProblem::SymbolicLink, GitResult::Ok);
    if (mode_kind == GIT_MODE_SUBMODULE) return project_git_refuse(result, ProjectGitProblem::Submodule, GitResult::Ok);
    result->base_kind = DiffBaseKind::Present;
    if (parameters->has_known_blob && git_object_id_equals(file->id, parameters->known_blob_id)) {
        result->is_blob_known = true;
        return;
    }

    diff_base->blob_id = file->id;
    GitObjectKind kind = GitObjectKind::None;
    String content = {};
    git_result =
        git_object_read(repository, file->id, PROJECT_GIT_BASE_SIZE_LIMIT, &diff_base->arena, &kind, &content, control);
    if (git_result == GitResult::Ok && kind != GitObjectKind::Blob) git_result = GitResult::Corrupt;
    if (git_result == GitResult::Cancelled) {
        result->result = GitResult::Cancelled;
        return;
    }
    if (git_result == GitResult::TooLarge || git_result == GitResult::ArenaFull) {
        return project_git_refuse(result, ProjectGitProblem::TooLarge, git_result);
    }
    if (git_result == GitResult::ObjectMissing)
        return project_git_refuse(result, ProjectGitProblem::ObjectMissing, git_result);
    if (git_result != GitResult::Ok) return project_git_refuse(result, ProjectGitProblem::Unreadable, git_result);
    if (git_blob_is_lfs_pointer(content)) return project_git_refuse(result, ProjectGitProblem::StoredInLfs, GitResult::Ok);

    FileText text = {};
    FileResult file_result = file_text_decode(content, &job->arena, &text, control);
    if (file_result == FileResult::Cancelled) {
        result->result = GitResult::Cancelled;
        return;
    }
    if (file_result != FileResult::Ok) return project_git_refuse(result, ProjectGitProblem::TooLarge, GitResult::ArenaFull);
    bool is_converted = text.bytes.data < content.data || text.bytes.data >= content.data + content.size;
    if (is_converted && text.bytes.size > 0) {
        // The converted text takes the place of the blob, which nothing reads any more.
        arena_rewind(&diff_base->arena, 0);
        uint8_t *kept = arena_allocate(&diff_base->arena, text.bytes.size, 1);
        if (kept == nullptr) return project_git_refuse(result, ProjectGitProblem::TooLarge, GitResult::ArenaFull);
        memcpy(kept, text.bytes.data, text.bytes.size);
        text.bytes.data = kept;
    }
    DiffBaseResult base_result = diff_base_create(&diff_base->base, text.bytes, control);
    if (base_result == DiffBaseResult::Cancelled) result->result = GitResult::Cancelled;
    if (base_result == DiffBaseResult::TooManyLines)
        project_git_refuse(result, ProjectGitProblem::TooManyLines, GitResult::Ok);
}

static void project_git_execute_diff_compute(Job *job) {
    const ProjectGitJobParameters *parameters = &job->project_git_parameters;
    ProjectGitJobResult *result = &job->project_git_result;
    result->hunks = array_create<DiffHunk>(maximum<uint64_t>(parameters->diff_hunk_limit, 1));
    result->compute_result = document_diff_compute(&parameters->snapshot, &parameters->diff_base->base,
                                                   PROJECT_GIT_COMPUTE_WORK_LIMIT, &result->hunks, &job->control);
}

static void project_git_execute_base_check(Job *job) {
    const ProjectGitJobParameters *parameters = &job->project_git_parameters;
    ProjectGitJobResult *result = &job->project_git_result;
    GitRepository *repository = &parameters->repository->values[(uint32_t)ProjectGitCalls::Short];
    GitHead head = {};
    GitResult git_result = git_head_read(repository, &job->arena, &head);
    if (git_result != GitResult::Ok) return project_git_fail(result, ProjectGitStep::Head, git_result);
    result->head_commit_id = head.commit_id;
    result->is_head_unborn = head.is_unborn;
    project_git_copy_head(&result->head, &head);
    result->index_fingerprint = git_index_fingerprint(repository);
    if (parameters->base_kind == ProjectGitBaseKind::Head) return;
    git_result = git_ref_read(repository, parameters->ref_kind, parameters->ref_name, &result->ref_commit_id);
    result->is_ref_found = git_result == GitResult::Ok;
}

// Fills list->folded_items. False when the arena of the list is full.
static bool project_git_fold_changed_files(ProjectGitChangedList *list) {
    uint64_t count = maximum<uint32_t>(list->count, 1);
    list->folded_items = arena_allocate_array<GitChangedFile>(&list->arena, count);
    String *paths = arena_allocate_array<String>(&list->arena, count);
    uint32_t *order = arena_allocate_array<uint32_t>(&list->arena, count);
    if (list->folded_items == nullptr || paths == nullptr || order == nullptr) return false;
    for (uint32_t index = 0; index < list->count; index += 1) {
        String path = list->items[index].path;
        uint8_t *folded = arena_allocate(&list->arena, path.size + 1, 1);
        if (folded == nullptr) return false;
        for (uint64_t offset = 0; offset < path.size; offset += 1) folded[offset] = ascii_to_lower(path.data[offset]);
        folded[path.size] = 0;
        paths[index] = {folded, path.size};
        order[index] = index;
    }
    sort_strings(paths, order, list->count);
    for (uint32_t index = 0; index < list->count; index += 1) {
        list->folded_items[index] = list->items[order[index]];
        list->folded_items[index].path = paths[order[index]];
    }
    return true;
}

// Copies the list of the run into `list`. False when the arena of the list is full.
static bool project_git_copy_changed_files(ProjectGitChangedList *list, const GitChangedFiles *run, String directory_path) {
    list->directory_path = string_copy(directory_path, &list->arena);
    list->items = arena_allocate_array<GitChangedFile>(&list->arena, maximum<uint32_t>(run->count, 1));
    if (list->directory_path.data == nullptr || list->items == nullptr) return false;
    for (uint32_t index = 0; index < run->count; index += 1) {
        const GitChangedFile *item = &run->items[index];
        uint8_t *path = arena_allocate(&list->arena, item->path.size + 1, 1);
        if (path == nullptr) return false;
        memcpy(path, item->path.data, item->path.size);
        path[item->path.size] = 0;
        list->items[index] = *item;
        list->items[index].path = {path, item->path.size};
        list->unverified_count += item->is_unverified ? 1 : 0;
        list->directory_count += item->is_directory ? 1 : 0;
    }
    list->count = run->count;
    list->is_truncated = run->is_truncated;
    return true;
}

static bool project_git_changed_files_equal(const ProjectGitChangedList *list, const GitChangedFiles *run,
                                            String directory_path) {
    if (list->count != run->count || list->is_truncated != run->is_truncated) return false;
    if (!string_equals(list->directory_path, directory_path)) return false;
    for (uint32_t index = 0; index < run->count; index += 1) {
        const GitChangedFile *shown = &list->items[index];
        const GitChangedFile *found = &run->items[index];
        if (shown->kind != found->kind || shown->is_directory != found->is_directory ||
            shown->is_unverified != found->is_unverified || shown->base_file_index != found->base_file_index ||
            !string_equals(shown->path, found->path)) {
            return false;
        }
    }
    return true;
}

static void project_git_execute_changed_files_list(Job *job) {
    const ProjectGitJobParameters *parameters = &job->project_git_parameters;
    ProjectGitJobResult *result = &job->project_git_result;
    GitRepository *repository = &parameters->repository->values[(uint32_t)ProjectGitCalls::Long];
    GitChangedFiles *run = &parameters->repository->changed_files;
    GitChangedFilesRequest request = {};
    request.base_files = parameters->base->files;
    request.base_file_count = parameters->base->file_count;
    request.hashed_file_size_limit = parameters->hashed_file_size_limit;
    request.hashed_size_limit = parameters->hashed_size_limit;
    // A project directory that is no longer in the work tree has no path git would list.
    if (!path_is_inside(repository->work_tree_path, parameters->path)) {
        result->result = GitResult::NotFound;
        return;
    }
    String relative_path = path_relative_to(repository->work_tree_path, parameters->path);
    if (!git_path_precompose(repository, relative_path, &job->arena, &request.directory_path)) {
        result->result = GitResult::ArenaFull;
        return;
    }
    result->result = git_changed_files_list(repository, &request, run, &job->control);
    result->index_fingerprint = git_index_fingerprint(repository);
    if (result->result != GitResult::Ok) return;
    result->is_list_current = !run->has_seen_index_lock && run->index_fingerprint == result->index_fingerprint;
    if (!result->is_list_current) return;
    const ProjectGitChangedList *previous = parameters->previous_list;
    if (previous != nullptr && project_git_changed_files_equal(previous, run, request.directory_path)) {
        result->is_list_unchanged = true;
        return;
    }
    if (!project_git_copy_changed_files(parameters->changed_list, run, request.directory_path) ||
        (repository->is_case_insensitive && !project_git_fold_changed_files(parameters->changed_list))) {
        result->result = GitResult::ArenaFull;
    }
}

static void project_git_execute_refs_list(Job *job) {
    const ProjectGitJobParameters *parameters = &job->project_git_parameters;
    ProjectGitJobResult *result = &job->project_git_result;
    GitRepository *repository = &parameters->repository->values[(uint32_t)ProjectGitCalls::Short];
    arena_rewind(parameters->refs_arena, 0);
    result->result = git_refs_list(repository, parameters->refs_arena, &result->refs, &result->ref_count, &job->control);
    bool has_list = result->result == GitResult::Ok || result->result == GitResult::LimitExceeded;
    result->leading_ref_count = has_list ? project_git_picker_order_refs(result->refs, result->ref_count) : 0;
}

static void project_git_execute_diff_base_release(Job *job) {
    ProjectGitDiffBase *diff_base = job->project_git_parameters.diff_base;
    diff_base_destroy(&diff_base->base);
    arena_destroy(&diff_base->arena);
}

void project_git_execute_job(Job *job) {
    switch ((ProjectGitJobKind)job->kind) {
    case ProjectGitJobKind::RepositoryOpen: project_git_execute_repository_open(job); break;
    case ProjectGitJobKind::BaseResolve: project_git_execute_base_resolve(job); break;
    case ProjectGitJobKind::BaseCheck: project_git_execute_base_check(job); break;
    case ProjectGitJobKind::TabBaseLoad: project_git_execute_tab_base_load(job); break;
    case ProjectGitJobKind::DiffCompute: project_git_execute_diff_compute(job); break;
    case ProjectGitJobKind::ChangedFilesList: project_git_execute_changed_files_list(job); break;
    case ProjectGitJobKind::RefsList: project_git_execute_refs_list(job); break;
    case ProjectGitJobKind::DiffBaseRelease: project_git_execute_diff_base_release(job); break;
    }
}
