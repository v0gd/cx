#include "app/session.h"

#include <unistd.h>

#include "app/app.h"
#include "app/session_internal.h"

constexpr uint64_t SESSION_TEXT_ARENA_SIZE = SESSION_FILE_SIZE_LIMIT + (1ull << 16);
constexpr uint64_t SESSION_SCRATCH_SIZE = 64ull << 20;
constexpr uint64_t SESSION_RESTORE_ARENA_SIZE = 32ull << 20;
constexpr uint64_t SESSION_RECOVERY_ARENA_SIZE = 1ull << 20;
constexpr uint32_t SESSION_JOB_POLL_MICROSECONDS = 500;

FileResult session_file_path(Arena *arena, String *path) {
    String directory = {};
    FileResult result = user_directory_path(UserDirectory::State, arena, &directory);
    if (result != FileResult::Ok) return result;
    *path = path_join(directory, string_literal("session"), arena);
    return path->data != nullptr ? FileResult::Ok : FileResult::ArenaFull;
}

void session_report(App *app, MessageKind kind, String text, FileResult result) {
    StringBuilder message = status_line_begin_message(app, kind);
    string_builder_append(&message, text);
    if (result != FileResult::Ok) file_result_append_message(&message, result);
    status_line_end_message(app, &message);
    app->is_draw_needed = true;
}

static SessionSelection session_selection_of_offsets(const Document *document, uint64_t anchor_offset,
                                                     uint64_t caret_offset) {
    anchor_offset = minimum(anchor_offset, document->size);
    caret_offset = minimum(caret_offset, document->size);
    SessionSelection selection = {};
    selection.anchor_line = document_line_at_offset(document, anchor_offset);
    selection.anchor_line_offset = anchor_offset - document_line_range(document, selection.anchor_line).start_offset;
    selection.caret_line = document_line_at_offset(document, caret_offset);
    selection.caret_line_offset = caret_offset - document_line_range(document, selection.caret_line).start_offset;
    return selection;
}

// Takes the positions of the tab's view into its state. The view may not have followed its
// document yet, so its offsets are taken as far as the document reaches.
static void session_capture_positions(App *app, uint32_t tab_index) {
    if (tab_index == INVALID_INDEX) return;
    const Tab *tab = &app->tabs[tab_index];
    SessionTabState *state = &app->session.tab_states.items[tab_index];
    if (!tab->is_used || state->is_restore_pending) return;
    const AppDocument *entry = &app->documents[tab->document_index];
    if (!entry->is_loaded || tab->view.selections.count == 0) return;
    const Document *document = &entry->document;
    const View *view = &tab->view;
    SessionPositions *positions = &state->positions;
    *positions = {};
    bool is_whole = view->selections.count <= SESSION_SELECTION_LIMIT;
    uint64_t first_kept = is_whole ? 0 : view->main_selection_index;
    positions->selection_count = is_whole ? (uint32_t)view->selections.count : 1;
    positions->main_selection_index = is_whole ? view->main_selection_index : 0;
    for (uint32_t index = 0; index < positions->selection_count; index += 1) {
        const Selection *selection = &view->selections.items[first_kept + index];
        positions->selections[index] =
            session_selection_of_offsets(document, selection->anchor_offset, selection->caret_offset);
    }
    SessionSelection top = session_selection_of_offsets(document, view->scroll.top_offset, view->scroll.top_offset);
    positions->top_line = top.anchor_line;
    positions->top_line_offset = top.anchor_line_offset;
    float fraction = view->scroll.top_row_fraction;
    float first_cell = view->scroll.first_cell;
    positions->top_row_fraction = fraction >= 0.0f && fraction <= 1.0f ? fraction : 0.0f;
    positions->first_cell = first_cell >= 0.0f && first_cell <= (float)VIEW_FIRST_CELL_LIMIT ? first_cell : 0.0f;
}

// The text of one part for a project, or an empty string when there is none or it does not fit.
static String session_part_text(StringBuilder *builder, Arena *arena, uint64_t used_size) {
    if (builder->is_truncated || builder->size == 0) {
        arena_rewind(arena, used_size);
        return {};
    }
    return string_builder_string(builder);
}

bool session_content_gather(App *app, Arena *arena, SessionContent *content) {
    Session *session = &app->session;
    uint64_t used_size = arena->used_size;
    *content = {};
    session_capture_positions(app, session->followed_tab_index);
    content->chosen_font_size = app->chosen_font_size;
    content->has_soft_wrap = app->settings.should_wrap_lines != session->should_wrap_lines_by_settings;
    content->should_wrap_lines = content->has_soft_wrap && app->settings.should_wrap_lines;
    content->has_side_panel = true;
    content->is_side_panel_visible = app->is_side_panel_visible;
    content->side_panel_cell_count = minimum(app->side_panel_cell_count, SESSION_SIDE_PANEL_CELL_LIMIT);
    content->projects = arena_allocate_array<SessionProject>(arena, SESSION_PROJECT_LIMIT);
    content->tabs = arena_allocate_array<SessionTab>(arena, SESSION_TAB_LIMIT);
    bool has_room = content->projects != nullptr && content->tabs != nullptr;
    uint32_t project_count = minimum(app->project_count, SESSION_PROJECT_LIMIT);
    for (uint32_t position = 0; position < project_count && has_room; position += 1) {
        uint32_t project_index = app->project_order[position];
        const Project *project = &app->projects[project_index];
        SessionProject *kept = &content->projects[content->project_count];
        kept->path = string_copy(project_path(app, project_index), arena);
        has_room = kept->path.data != nullptr;
        kept->is_active = project_index == app->active_project_index;
        uint64_t text_used_size = arena->used_size;
        StringBuilder text = string_builder_create(SESSION_PART_TEXT_SIZE_LIMIT, arena);
        has_room = has_room && text.capacity > 0;
        project_git_append_session_text(app, project_index, &text);
        kept->project_git_text = session_part_text(&text, arena, text_used_size);
        text_used_size = arena->used_size;
        text = string_builder_create(SESSION_PART_TEXT_SIZE_LIMIT, arena);
        has_room = has_room && text.capacity > 0;
        side_panel_append_session_text(app, project_index, &text);
        kept->side_panel_text = session_part_text(&text, arena, text_used_size);
        kept->first_tab = content->tab_count;
        for (uint32_t tab_position = 0; tab_position < project->tab_count && has_room; tab_position += 1) {
            uint32_t tab_index = project->tab_indices[tab_position];
            String path = app_document_path(app, app->tabs[tab_index].document_index);
            if (path.size == 0 || content->tab_count == SESSION_TAB_LIMIT) continue;
            const SessionTabState *state = &session->tab_states.items[tab_index];
            SessionTab *tab = &content->tabs[content->tab_count];
            tab->path = string_copy(path, arena);
            has_room = tab->path.data != nullptr;
            tab->is_active = tab_position == project->active_tab_position;
            tab->use_sequence = state->use_sequence;
            tab->positions = state->positions;
            content->tab_count += 1;
            kept->tab_count += 1;
        }
        content->project_count += 1;
    }
    if (has_room) return true;
    *content = {};
    arena_rewind(arena, used_size);
    return false;
}

void session_request_write(App *app) {
    Session *session = &app->session;
    if (!session->is_created) return;
    session->is_write_requested = true;
    session->write_due_nanoseconds = app_time_nanoseconds(app) + SESSION_WRITE_DELAY_NANOSECONDS;
    if (session->is_restore_step_running) return;
    uint32_t tab_index = app_active_tab(app);
    if (tab_index == session->followed_tab_index) return;
    session_capture_positions(app, session->followed_tab_index);
    session->followed_tab_index = tab_index;
    if (tab_index == INVALID_INDEX) return;
    session->use_sequence += 1;
    session->tab_states.items[tab_index].use_sequence = session->use_sequence;
}

void session_forget_tab(App *app, uint32_t tab_index) {
    Session *session = &app->session;
    if (!session->is_created) return;
    SessionTabState *state = &session->tab_states.items[tab_index];
    if (state->is_restore_pending) session->restore_pending_position_count -= 1;
    *state = {};
    if (session->followed_tab_index == tab_index) session->followed_tab_index = INVALID_INDEX;
}

static void session_set_written_text(Session *session, String text) {
    arena_rewind(&session->text_arena, 0);
    session->written_text = string_copy(text, &session->text_arena);
}

static void session_report_left_out_tabs(App *app, uint32_t left_out_tab_count) {
    Session *session = &app->session;
    if (left_out_tab_count == session->last_left_out_tab_count) return;
    session->last_left_out_tab_count = left_out_tab_count;
    if (left_out_tab_count == 0) return;
    StringBuilder message = status_line_begin_message(app, MessageKind::Warning);
    string_builder_append(&message, string_literal("the session file is full: the "));
    string_builder_append_uint64(&message, left_out_tab_count);
    string_builder_append(&message,
                          left_out_tab_count == 1
                              ? string_literal(" tab that was shown longest ago is not kept for the next start")
                              : string_literal(" tabs that were shown longest ago are not kept for the next start"));
    status_line_end_message(app, &message);
    app->is_draw_needed = true;
}

static void session_start_write(App *app) {
    Session *session = &app->session;
    uint32_t job_index = job_allocate(app, (uint8_t)SessionJobKind::Write);
    if (job_index == INVALID_INDEX) {
        session->write_due_nanoseconds = app_time_nanoseconds(app) + SESSION_WRITE_DELAY_NANOSECONDS;
        return;
    }
    Job *job = &app->jobs.items[job_index];
    session->is_write_requested = false;
    if (!session_content_gather(app, &job->arena, &job->session_parameters.content)) {
        job_discard(app, job_index);
        session_report(app, MessageKind::Error, string_literal("the session was not written: "), FileResult::ArenaFull);
        return;
    }
    job->session_parameters.written_text = session->written_text;
    session->write_job_index = job_index;
    job_start(app, job_index, JOB_LANE_NONE);
}

static void session_execute_write(Job *job) {
    const SessionJobParameters *parameters = &job->session_parameters;
    SessionJobResult *result = &job->session_result;
    String path = {};
    result->write_result = session_file_path(&job->arena, &path);
    if (result->write_result != FileResult::Ok) return;
    String text = {};
    if (!session_content_format(&parameters->content, SESSION_FILE_SIZE_LIMIT, &job->arena, &text,
                                &result->left_out_tab_count)) {
        result->write_result = FileResult::TooLarge;
        return;
    }
    result->text = text;
    if (parameters->written_text.data != nullptr && string_equals(text, parameters->written_text)) return;
    if (job_control_is_cancel_requested(&job->control)) {
        result->write_result = FileResult::Cancelled;
        return;
    }
    result->write_result = file_write_all(path, text);
    result->is_written = result->write_result == FileResult::Ok;
}

static void session_handle_write(App *app, uint32_t job_index) {
    Session *session = &app->session;
    const SessionJobResult *result = &app->jobs.items[job_index].session_result;
    session->write_job_index = INVALID_INDEX;
    if (result->write_result == FileResult::Cancelled) {
        session->is_write_requested = true;
        return;
    }
    if (result->is_written) session_set_written_text(session, result->text);
    if (app->is_closing) return;
    if (result->write_result == FileResult::Ok) session_report_left_out_tabs(app, result->left_out_tab_count);
    if (result->write_result != FileResult::Ok && result->write_result != session->last_write_result) {
        session_report(app, MessageKind::Error, string_literal("the session was not written: "), result->write_result);
    }
    session->last_write_result = result->write_result;
}

void session_execute_job(Job *job) {
    if (job->kind == (uint8_t)SessionJobKind::Write) {
        session_execute_write(job);
    } else if (job->kind == (uint8_t)SessionJobKind::Start) {
        session_execute_start(job);
    } else if (job->kind == (uint8_t)SessionJobKind::DiscardRecovery) {
        file_recovery_discard(job->session_parameters.recovery_path);
    }
}

void session_handle_job(App *app, uint32_t job_index) {
    uint8_t kind = app->jobs.items[job_index].kind;
    if (!app->session.is_created) return;
    if (kind == (uint8_t)SessionJobKind::Write) {
        session_handle_write(app, job_index);
    } else if (kind == (uint8_t)SessionJobKind::Start) {
        session_handle_start(app, job_index);
    }
}

void session_handle_directory_change(App *app, const PlatformEvent *event) {
    Session *session = &app->session;
    if (!session->is_created || app->settings_watch_id == INVALID_INDEX) return;
    if (event->watch_id == app->settings_watch_id) session->should_read_wrap_setting = true;
}

void session_update(App *app) {
    Session *session = &app->session;
    if (!session->is_created) return;
    if (session->should_read_wrap_setting) {
        session->should_read_wrap_setting = false;
        session->should_wrap_lines_by_settings = app->settings.should_wrap_lines;
    }
    session_update_restore(app);
    session_update_recoveries(app);
    if (!session->is_write_requested || session->write_job_index != INVALID_INDEX || session->is_restore_running) return;
    if (app_time_nanoseconds(app) >= session->write_due_nanoseconds) {
        session_start_write(app);
    }
    // In a headless run the delay is no timer: it would let every `wait` step of a script move
    // the time on by a second.
    if (session->is_write_requested && !app->is_headless) app_request_frame_at(app, session->write_due_nanoseconds);
}

void session_create(App *app) {
    Session *session = &app->session;
    *session = {};
    session->text_arena = arena_create(SESSION_TEXT_ARENA_SIZE);
    session->scratch = arena_create(SESSION_SCRATCH_SIZE);
    session->restore_arena = arena_create(SESSION_RESTORE_ARENA_SIZE);
    session->recovery_arena = arena_create(SESSION_RECOVERY_ARENA_SIZE);
    session->tab_states = array_create<SessionTabState>(APP_TAB_LIMIT);
    SessionTabState *states = array_append(&session->tab_states, APP_TAB_LIMIT);
    ASSERT(states != nullptr);
    session->write_job_index = INVALID_INDEX;
    session->followed_tab_index = INVALID_INDEX;
    session->should_wrap_lines_by_settings = app->settings.should_wrap_lines;
    session->is_created = true;
    session_begin_start(app);
    if (app->settings.should_restore_session) session_restore(app);
}

void session_destroy(App *app) {
    Session *session = &app->session;
    if (session->is_created) {
        // The text is made first: taking jobs below frees the documents that were still loading.
        String text = {};
        uint32_t left_out_tab_count = 0;
        SessionContent content = {};
        bool is_write_due = session->is_write_requested || session->write_job_index != INVALID_INDEX;
        bool has_text =
            is_write_due && !session->is_restore_running && session_content_gather(app, &session->scratch, &content) &&
            session_content_format(&content, SESSION_FILE_SIZE_LIMIT, &session->scratch, &text, &left_out_tab_count);
        if (session->write_job_index != INVALID_INDEX) job_request_cancel(app, session->write_job_index);
        while (session->write_job_index != INVALID_INDEX) {
            if (jobs_take_finished(app) == 0) usleep(SESSION_JOB_POLL_MICROSECONDS);
        }
        String path = {};
        bool is_same = session->written_text.data != nullptr && string_equals(text, session->written_text);
        if (has_text && !is_same && session_file_path(&session->scratch, &path) == FileResult::Ok)
            file_write_all(path, text);
    }
    array_destroy(&session->tab_states);
    arena_destroy(&session->recovery_arena);
    arena_destroy(&session->restore_arena);
    arena_destroy(&session->scratch);
    arena_destroy(&session->text_arena);
    *session = {};
}
