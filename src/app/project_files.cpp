#include "app/project_files.h"

#include "app/app.h"

// An index with an arena up to this size is unmapped on the main loop thread; one of 3.6 MB took 20 us.
constexpr uint64_t PROJECT_FILE_INLINE_RELEASE_SIZE_LIMIT = 1ull << 20;
constexpr uint32_t CHANGED_SLOT_COUNT = 2 * PROJECT_FILE_CHANGED_DIRECTORY_LIMIT;

static const ProjectFileIndex EMPTY_INDEX = {};

static uint32_t pool_allocate(App *app) {
    ProjectFileIndexPool *pool = &app->project_file_indexes;
    for (uint32_t pool_index = 0; pool_index < PROJECT_FILE_INDEX_LIMIT; pool_index += 1) {
        if (pool->holder_counts[pool_index] != 0) continue;
        pool->holder_counts[pool_index] = 1;
        return pool_index;
    }
    return INVALID_INDEX;
}

static void pool_release(App *app, uint32_t pool_index) {
    ProjectFileIndexPool *pool = &app->project_file_indexes;
    ASSERT(pool_index < PROJECT_FILE_INDEX_LIMIT && pool->holder_counts[pool_index] > 0);
    if (pool->holder_counts[pool_index] > 1) {
        pool->holder_counts[pool_index] -= 1;
        return;
    }
    // Unmapping a large index takes as long as it is large, so a job does it and holds the entry
    // until it is taken.
    uint32_t job_index = INVALID_INDEX;
    bool is_large = pool->items[pool_index].arena.reserved_size > PROJECT_FILE_INLINE_RELEASE_SIZE_LIMIT;
    if (is_large && !app->is_closing) job_index = job_allocate(app, (uint8_t)ProjectFilesJobKind::Release);
    if (job_index == INVALID_INDEX) {
        project_file_index_destroy(&pool->items[pool_index]);
        pool->holder_counts[pool_index] = 0;
        return;
    }
    ProjectFilesJobParameters *parameters = &app->jobs.items[job_index].project_files_parameters;
    parameters->index = &pool->items[pool_index];
    parameters->pool_index = pool_index;
    job_set_background(app, job_index);
    job_start(app, job_index, JOB_LANE_NONE);
}

const ProjectFileIndex *project_files_index(const App *app, uint32_t project_index) {
    const ProjectFiles *files = &app->projects[project_index].files;
    if (!files->is_created || files->pool_index == INVALID_INDEX) return &EMPTY_INDEX;
    return &app->project_file_indexes.items[files->pool_index];
}

bool project_files_is_building(const App *app, uint32_t project_index) {
    const ProjectFiles *files = &app->projects[project_index].files;
    return files->is_created && (files->build_job_index != INVALID_INDEX || files->has_changes);
}

const ProjectFileIndex *project_files_lend_index(App *app, uint32_t project_index) {
    const ProjectFiles *files = &app->projects[project_index].files;
    if (!files->is_created || files->pool_index == INVALID_INDEX) return nullptr;
    app->project_file_indexes.holder_counts[files->pool_index] += 1;
    return &app->project_file_indexes.items[files->pool_index];
}

void project_files_return_index(App *app, const ProjectFileIndex *index) {
    pool_release(app, (uint32_t)(index - app->project_file_indexes.items));
}

static void files_note_change(App *app, ProjectFiles *files) {
    uint64_t now = app_time_nanoseconds(app);
    if (!files->has_changes) files->first_change_nanoseconds = now;
    files->has_changes = true;
    files->last_change_nanoseconds = now;
}

static void files_clear_changes(ProjectFiles *files) {
    files->has_changes = false;
    files->is_everything_changed = false;
    files->should_build_at_once = false;
    files->changed_count = 0;
    files->changed_text_size = 0;
    memset(files->changed_slots, 0, sizeof(files->changed_slots));
}

static void files_add_change(App *app, ProjectFiles *files, String directory, bool is_subtree_changed) {
    files_note_change(app, files);
    if (files->is_everything_changed) return;
    if (directory.size == 0 && is_subtree_changed) {
        files->is_everything_changed = true;
        return;
    }
    uint32_t slot = (uint32_t)(hash_bytes(directory.data, directory.size) % CHANGED_SLOT_COUNT);
    while (files->changed_slots[slot] != 0) {
        uint32_t index = files->changed_slots[slot] - 1u;
        String changed = {files->changed_text + files->changed_offsets[index], files->changed_sizes[index]};
        if (string_equals(changed, directory)) {
            files->changed_is_subtree[index] = files->changed_is_subtree[index] || is_subtree_changed;
            return;
        }
        slot = (slot + 1) % CHANGED_SLOT_COUNT;
    }
    if (files->changed_count == PROJECT_FILE_CHANGED_DIRECTORY_LIMIT ||
        directory.size > PROJECT_FILE_CHANGED_TEXT_SIZE_LIMIT - files->changed_text_size) {
        files->is_everything_changed = true;
        return;
    }
    uint32_t index = files->changed_count;
    files->changed_count += 1;
    files->changed_offsets[index] = files->changed_text_size;
    files->changed_sizes[index] = (uint32_t)directory.size;
    files->changed_is_subtree[index] = is_subtree_changed;
    memcpy(files->changed_text + files->changed_text_size, directory.data, directory.size);
    files->changed_text_size += (uint32_t)directory.size;
    files->changed_slots[slot] = (uint16_t)(index + 1);
}

static String files_requested_directory(const ProjectFiles *files, uint32_t index) {
    return {files->requested_text + files->requested_offsets[index], files->requested_sizes[index]};
}

static uint32_t files_find_requested_directory(const ProjectFiles *files, String relative_path) {
    for (uint32_t index = 0; index < files->requested_count; index += 1) {
        if (string_equals(files_requested_directory(files, index), relative_path)) return index;
    }
    return INVALID_INDEX;
}

static void files_remove_requested_directory(ProjectFiles *files, uint32_t index) {
    uint32_t offset = files->requested_offsets[index];
    uint32_t size = files->requested_sizes[index];
    memmove(files->requested_text + offset, files->requested_text + offset + size,
            files->requested_text_size - offset - size);
    files->requested_text_size -= size;
    for (uint32_t other = index + 1; other < files->requested_count; other += 1) {
        files->requested_offsets[other - 1] = files->requested_offsets[other] - size;
        files->requested_sizes[other - 1] = files->requested_sizes[other];
    }
    files->requested_count -= 1;
}

static void files_build_at_once(App *app, ProjectFiles *files) {
    files_note_change(app, files);
    files->should_build_at_once = true;
    app_request_frame(app);
}

bool project_files_is_directory_requested(const App *app, uint32_t project_index, String relative_path) {
    const ProjectFiles *files = &app->projects[project_index].files;
    return files->is_created && files_find_requested_directory(files, relative_path) != INVALID_INDEX;
}

bool project_files_add_requested_directory(App *app, uint32_t project_index, String relative_path) {
    ProjectFiles *files = &app->projects[project_index].files;
    if (!files->is_created) return false;
    if (files_find_requested_directory(files, relative_path) != INVALID_INDEX) return true;
    bool is_full = files->requested_count == PROJECT_FILE_REQUESTED_DIRECTORY_LIMIT ||
                   relative_path.size > PROJECT_FILE_REQUESTED_TEXT_SIZE_LIMIT - files->requested_text_size;
    const ProjectFileIndex *index = project_files_index(app, project_index);
    if (is_full && index->is_complete) {
        for (uint32_t other = files->requested_count; other > 0; other -= 1) {
            uint32_t entry_index = project_file_index_find(index, files_requested_directory(files, other - 1));
            bool is_there = entry_index != INVALID_INDEX && index->entries[entry_index].kind == ProjectFileKind::Directory;
            if (!is_there) files_remove_requested_directory(files, other - 1);
        }
        is_full = files->requested_count == PROJECT_FILE_REQUESTED_DIRECTORY_LIMIT ||
                  relative_path.size > PROJECT_FILE_REQUESTED_TEXT_SIZE_LIMIT - files->requested_text_size;
    }
    if (is_full) {
        StringBuilder message = status_line_begin_message(app, MessageKind::Error);
        string_builder_append(&message, string_literal("cannot list "));
        status_line_append_path(&message, relative_path);
        string_builder_append(&message, string_literal(": too many ignored directories are listed; collapse one first"));
        status_line_end_message(app, &message);
        return false;
    }
    uint32_t index_in_set = files->requested_count;
    files->requested_count += 1;
    files->requested_offsets[index_in_set] = files->requested_text_size;
    files->requested_sizes[index_in_set] = (uint32_t)relative_path.size;
    memcpy(files->requested_text + files->requested_text_size, relative_path.data, relative_path.size);
    files->requested_text_size += (uint32_t)relative_path.size;
    files_build_at_once(app, files);
    return true;
}

void project_files_remove_requested_directory(App *app, uint32_t project_index, String relative_path) {
    ProjectFiles *files = &app->projects[project_index].files;
    if (!files->is_created) return;
    uint32_t index = files_find_requested_directory(files, relative_path);
    if (index == INVALID_INDEX) return;
    files_remove_requested_directory(files, index);
    files_build_at_once(app, files);
}

void project_files_rebuild(App *app, uint32_t project_index) {
    ProjectFiles *files = &app->projects[project_index].files;
    if (!files->is_created) return;
    files->is_everything_changed = true;
    files_build_at_once(app, files);
}

void project_files_create(App *app, uint32_t project_index) {
    ProjectFiles *files = &app->projects[project_index].files;
    *files = {};
    files->is_created = true;
    files->pool_index = INVALID_INDEX;
    files->build_job_index = INVALID_INDEX;
    files->limits = project_file_limits_default();
    files->refresh_nanoseconds = PROJECT_FILE_REFRESH_NANOSECONDS;
    files->next_refresh_nanoseconds = app_time_nanoseconds(app) + files->refresh_nanoseconds;
    files->was_window_focused = app->window.is_focused;
    files->is_everything_changed = true;
    files_build_at_once(app, files);
    if (app->projects[project_index].watch_id == INVALID_INDEX) {
        StringBuilder message = status_line_begin_message(app, MessageKind::Warning);
        string_builder_append(&message, string_literal("changes in "));
        status_line_append_path(&message, project_path(app, project_index));
        string_builder_append(&message, string_literal(" are not reported: its files are listed again every few seconds"));
        status_line_end_message(app, &message);
    }
}

void project_files_destroy(App *app, uint32_t project_index) {
    ProjectFiles *files = &app->projects[project_index].files;
    if (files->is_created) {
        if (files->build_job_index != INVALID_INDEX) job_request_cancel(app, files->build_job_index);
        if (files->pool_index != INVALID_INDEX) pool_release(app, files->pool_index);
    }
    *files = {};
}

// False when no job or no index is free, or the job's arena cannot hold the request: the changes
// stay and the build is tried again.
static bool files_start_build(App *app, uint32_t project_index) {
    Project *project = &app->projects[project_index];
    ProjectFiles *files = &project->files;
    ProjectFileIndexPool *pool = &app->project_file_indexes;
    uint32_t pool_index = pool_allocate(app);
    if (pool_index == INVALID_INDEX) return false;
    uint32_t job_index = job_allocate(app, (uint8_t)ProjectFilesJobKind::Build);
    if (job_index == INVALID_INDEX) {
        pool_release(app, pool_index);
        return false;
    }
    Job *job = &app->jobs.items[job_index];
    ProjectFilesJobParameters *parameters = &job->project_files_parameters;
    ProjectFileIndexRequest *request = &parameters->request;
    // Everything changed: one change that names the project directory with all that lies below it.
    uint32_t change_count = files->is_everything_changed ? 1 : files->changed_count;
    ProjectFileChange *changes = arena_allocate_array<ProjectFileChange>(&job->arena, change_count);
    String *requested_directories = arena_allocate_array<String>(&job->arena, files->requested_count);
    String changed_text = string_copy({files->changed_text, files->changed_text_size}, &job->arena);
    String requested_text = string_copy({files->requested_text, files->requested_text_size}, &job->arena);
    request->project_path = string_copy(project_path(app, project_index), &job->arena);
    if (changes == nullptr || requested_directories == nullptr || changed_text.data == nullptr ||
        requested_text.data == nullptr || request->project_path.data == nullptr) {
        job_discard(app, job_index);
        pool_release(app, pool_index);
        return false;
    }
    for (uint32_t index = 0; index < change_count; index += 1) {
        if (files->is_everything_changed) {
            changes[index].is_subtree_changed = true;
        } else {
            changes[index].directory = {changed_text.data + files->changed_offsets[index], files->changed_sizes[index]};
            changes[index].is_subtree_changed = files->changed_is_subtree[index];
        }
    }
    for (uint32_t index = 0; index < files->requested_count; index += 1) {
        requested_directories[index] = {requested_text.data + files->requested_offsets[index],
                                        files->requested_sizes[index]};
    }
    request->changes = changes;
    request->change_count = change_count;
    request->requested_directories = requested_directories;
    request->requested_directory_count = files->requested_count;
    request->limits = files->limits;
    pool->generation += 1;
    request->generation = pool->generation;
    parameters->previous_pool_index = INVALID_INDEX;
    if (files->pool_index != INVALID_INDEX) {
        pool->holder_counts[files->pool_index] += 1;
        parameters->previous_pool_index = files->pool_index;
        request->previous = &pool->items[files->pool_index];
        // A complete index is not given up for a part of the next one.
        if (request->previous->is_complete) request->limits.build_nanoseconds_limit = UINT64_MAX;
    }
    parameters->project_generation = project->generation;
    parameters->pool_index = pool_index;
    parameters->index = &pool->items[pool_index];
    job->project_index = project_index;
    files->build_job_index = job_index;
    files_clear_changes(files);
    job_set_background(app, job_index);
    job_start(app, job_index, JOB_LANE_NONE);
    return true;
}

void project_files_update(App *app) {
    uint64_t now = app_time_nanoseconds(app);
    bool is_focused = app->window.is_focused;
    for (uint32_t project_index = 0; project_index < APP_PROJECT_LIMIT; project_index += 1) {
        ProjectFiles *files = &app->projects[project_index].files;
        if (!app->projects[project_index].is_used || !files->is_created) continue;
        bool is_watched =
            app->projects[project_index].watch_id != INVALID_INDEX && !app->projects[project_index].is_watch_refused;
        bool has_gained_focus = is_focused && !files->was_window_focused;
        files->was_window_focused = is_focused;
        // The timer renews itself, so a headless run does not arm it (app_request_frame_at).
        bool is_refresh_due = !is_watched && is_focused && !app->is_headless && now >= files->next_refresh_nanoseconds;
        if (has_gained_focus || is_refresh_due) {
            // While the window was without the focus the user was elsewhere: the rules outside the
            // project directory are looked at again, and everything when nothing reports changes.
            if (!is_watched) files->is_everything_changed = true;
            files->next_refresh_nanoseconds = now + files->refresh_nanoseconds;
            files_build_at_once(app, files);
        }
        if (!is_watched && is_focused && !app->is_headless) app_request_frame_at(app, files->next_refresh_nanoseconds);
        if (!files->has_changes || files->build_job_index != INVALID_INDEX) continue;
        uint64_t due = minimum(files->last_change_nanoseconds + PROJECT_FILE_QUIET_NANOSECONDS,
                               files->first_change_nanoseconds + PROJECT_FILE_WAIT_NANOSECONDS_LIMIT);
        if (!files->should_build_at_once && now < due) {
            app_request_frame_at(app, due);
        } else {
            files_start_build(app, project_index);
        }
    }
}

void project_files_execute_job(Job *job) {
    ProjectFilesJobParameters *parameters = &job->project_files_parameters;
    if (job->kind == (uint8_t)ProjectFilesJobKind::Release) {
        project_file_index_destroy(parameters->index);
        return;
    }
    job->project_files_result.result =
        project_file_index_create(parameters->index, &parameters->request, &job->arena, &job->control);
}

// The project as the messages of its git state name it: by the name of its directory.
static void files_append_project_name(const App *app, uint32_t project_index, StringBuilder *message) {
    String path = project_path(app, project_index);
    String name = path_file_name(path);
    status_line_append_path(message, name.size > 0 ? name : path);
}

static void files_report_index(App *app, uint32_t project_index) {
    ProjectFiles *files = &app->projects[project_index].files;
    const ProjectFileIndex *index = project_files_index(app, project_index);
    bool is_unreadable = index->entries[PROJECT_FILE_ROOT_INDEX].is_unreadable;
    if (is_unreadable && !files->is_unreadable_reported) {
        StringBuilder message = status_line_begin_message(app, MessageKind::Error);
        string_builder_append(&message, string_literal("cannot list the files of "));
        status_line_append_path(&message, project_path(app, project_index));
        string_builder_append(&message, string_literal(": the directory cannot be read"));
        status_line_end_message(app, &message);
    } else if (index->is_truncated && !files->is_truncation_reported) {
        StringBuilder message = status_line_begin_message(app, MessageKind::Warning);
        string_builder_append(&message, string_literal("not all files of "));
        status_line_append_path(&message, project_path(app, project_index));
        string_builder_append(&message, string_literal(" are listed: there are too many"));
        status_line_end_message(app, &message);
    }
    if (index->is_ignore_truncated && !files->is_ignore_truncation_reported && !is_unreadable && !index->is_truncated) {
        StringBuilder message = status_line_begin_message(app, MessageKind::Warning);
        string_builder_append(&message, string_literal("the ignore rules of "));
        files_append_project_name(app, project_index, &message);
        string_builder_append(&message,
                              string_literal(" are too many or too long: some ignored files are shown as not ignored"));
        status_line_end_message(app, &message);
    }
    if (index->is_repository_unreadable && !files->is_repository_unreadable_reported && !is_unreadable &&
        !index->is_truncated) {
        StringBuilder message = status_line_begin_message(app, MessageKind::Warning);
        string_builder_append(&message, string_literal("the ignore rules of "));
        files_append_project_name(app, project_index, &message);
        string_builder_append(&message, string_literal(" are not applied: its git repository cannot be read"));
        status_line_end_message(app, &message);
    }
    files->is_unreadable_reported = is_unreadable;
    files->is_truncation_reported = index->is_truncated;
    files->is_ignore_truncation_reported = index->is_ignore_truncated;
    files->is_repository_unreadable_reported = index->is_repository_unreadable;
}

void project_files_handle_job(App *app, uint32_t job_index) {
    const Job *job = &app->jobs.items[job_index];
    const ProjectFilesJobParameters *parameters = &job->project_files_parameters;
    if (job->kind == (uint8_t)ProjectFilesJobKind::Release) {
        app->project_file_indexes.holder_counts[parameters->pool_index] = 0;
        job_set_unchanged(app, job_index);
        return;
    }
    ProjectFileBuildResult result = job->project_files_result.result;
    if (parameters->previous_pool_index != INVALID_INDEX) pool_release(app, parameters->previous_pool_index);
    Project *project = &app->projects[job->project_index];
    ProjectFiles *files = &project->files;
    bool is_wanted = project->is_used && project->generation == parameters->project_generation && files->is_created &&
                     files->build_job_index == job_index;
    if (is_wanted) files->build_job_index = INVALID_INDEX;
    if (!is_wanted || app->is_closing || result != ProjectFileBuildResult::Built) {
        pool_release(app, parameters->pool_index);
        if (!is_wanted || app->is_closing) return;
        if (result == ProjectFileBuildResult::Unchanged) {
            files->build_count += 1;
            job_set_unchanged(app, job_index);
            return;
        }
        // The index in use knows nothing of the changes this build was told, and they are gone:
        // the next build takes nothing for granted.
        files->is_everything_changed = true;
        if (result == ProjectFileBuildResult::Cancelled) files_build_at_once(app, files);
        if (result == ProjectFileBuildResult::ScratchFull) {
            StringBuilder message = status_line_begin_message(app, MessageKind::Error);
            string_builder_append(&message, string_literal("cannot list the files of "));
            status_line_append_path(&message, project_path(app, job->project_index));
            string_builder_append(&message, string_literal(": not enough memory is set aside for it"));
            status_line_end_message(app, &message);
        }
        return;
    }
    if (files->pool_index != INVALID_INDEX) pool_release(app, files->pool_index);
    files->pool_index = parameters->pool_index;
    files->build_count += 1;
    app->is_draw_needed = true;
    if (!parameters->index->is_complete) files_build_at_once(app, files);
    files_report_index(app, job->project_index);
}

void project_files_handle_directory_change(App *app, const PlatformEvent *event) {
    for (uint32_t project_index = 0; project_index < APP_PROJECT_LIMIT; project_index += 1) {
        ProjectFiles *files = &app->projects[project_index].files;
        if (!app->projects[project_index].is_used || !files->is_created ||
            app->projects[project_index].watch_id != event->watch_id)
            continue;
        files_add_change(app, files, event->text, event->is_subtree_changed);
    }
}
