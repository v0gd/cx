#include "app/session.h"

#include <stdio.h>
#include <sys/stat.h>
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

// Adds the tabs of the session being restored that still wait to be opened in the project of
// `kept`, where session_restore_tab would place them and active as it would leave them. False
// when `arena` is full.
static bool session_content_add_waiting_tabs(const App *app, uint32_t project_index, Arena *arena, SessionContent *content,
                                             SessionProject *kept) {
    const Session *session = &app->session;
    const SessionContent *restored = &session->restore_content;
    const Project *project = &app->projects[project_index];
    uint32_t active_tab_index = project->tab_count > 0 ? project->tab_indices[project->active_tab_position] : INVALID_INDEX;
    uint32_t active_kept_tab = INVALID_INDEX;
    for (uint32_t index = 0; index < kept->tab_count; index += 1) {
        if (content->tabs[kept->first_tab + index].is_active) active_kept_tab = kept->first_tab + index;
    }
    bool has_tab = project->tab_count > 0;
    bool is_active_tab_waiting = false;
    for (uint32_t slot = 0; slot < restored->project_count; slot += 1) {
        const SessionProject *waiting = &restored->projects[slot];
        if (session->restore_project_indices[slot] != project_index) continue;
        if (session->restore_project_generations[slot] != project->generation) continue;
        bool is_chosen_by_restore = !is_active_tab_waiting && active_tab_index == session->restore_active_tab_indices[slot];
        bool is_first_slot = slot == session->restore_first_slot;
        uint32_t first_order_position = is_first_slot ? 0 : session_restore_order_position(session, waiting->first_tab);
        uint32_t end_order_position = first_order_position + waiting->tab_count;
        uint32_t next_order_position = maximum(first_order_position, session->restore_next_tab);
        // The tabs that go in front of the first tab get their room there: [front_tab, front_end_tab).
        uint32_t front_tab = content->tab_count;
        uint32_t front_count = 0;
        bool is_first_tab_waiting = is_first_slot && session->restore_next_tab == 0;
        if (is_first_slot && (is_first_tab_waiting || session->restore_first_tab_index != INVALID_INDEX)) {
            if (!is_first_tab_waiting) front_tab = kept->first_tab;
            for (uint32_t position = 0; !is_first_tab_waiting; position += 1) {
                uint32_t tab_index = project->tab_indices[position];
                if (tab_index == session->restore_first_tab_index) break;
                if (app_document_path(app, app->tabs[tab_index].document_index).size > 0) front_tab += 1;
            }
            uint32_t front_end_order_position = session->restore_first_tab - waiting->first_tab + 1;
            uint32_t front_order_position = maximum(next_order_position, 1u);
            front_count = front_end_order_position - minimum(front_order_position, front_end_order_position);
            front_count = minimum(front_count, SESSION_TAB_LIMIT - content->tab_count);
            memmove((void *)&content->tabs[front_tab + front_count], (void *)&content->tabs[front_tab],
                    (content->tab_count - front_tab) * sizeof(SessionTab));
            if (active_kept_tab != INVALID_INDEX && active_kept_tab >= front_tab) active_kept_tab += front_count;
            content->tab_count += front_count;
            kept->tab_count += front_count;
        }
        uint32_t front_end_tab = front_tab + front_count;
        for (uint32_t order_position = next_order_position; order_position < end_order_position; order_position += 1) {
            uint32_t tab_position = session_restore_tab_position(session, order_position);
            uint32_t place = content->tab_count;
            if (is_first_slot && tab_position < session->restore_first_tab && front_tab < front_end_tab) {
                place = front_tab;
                front_tab += 1;
            } else if (content->tab_count == SESSION_TAB_LIMIT) {
                continue;
            } else {
                content->tab_count += 1;
                kept->tab_count += 1;
            }
            SessionTab *tab = &content->tabs[place];
            *tab = restored->tabs[tab_position];
            tab->path = string_copy(tab->path, arena);
            if (tab->path.data == nullptr) return false;
            tab->is_active = !has_tab || (tab->is_active && is_chosen_by_restore);
            if (tab->is_active) {
                if (active_kept_tab != INVALID_INDEX) content->tabs[active_kept_tab].is_active = false;
                active_kept_tab = place;
                is_chosen_by_restore = true;
                is_active_tab_waiting = true;
            }
            has_tab = true;
        }
    }
    return true;
}

bool session_content_gather(App *app, Arena *arena, SessionContent *content) {
    Session *session = &app->session;
    uint64_t used_size = arena->used_size;
    *content = {};
    session_capture_positions(app, session->followed_tab_index);
    content->chosen_font_size = app->chosen_font_size;
    content->has_soft_wrap = app->settings.should_wrap_lines != app->should_wrap_lines_by_settings;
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
            tab->is_preview = app->tabs[tab_index].is_preview;
            tab->use_sequence = state->use_sequence;
            tab->positions = state->positions;
            content->tab_count += 1;
            kept->tab_count += 1;
        }
        if (session->is_restore_running && has_room) {
            has_room = session_content_add_waiting_tabs(app, project_index, arena, content, kept);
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

void session_drop_pending_positions(App *app, uint32_t tab_index) {
    Session *session = &app->session;
    if (!session->is_created) return;
    SessionTabState *state = &session->tab_states.items[tab_index];
    if (!state->is_restore_pending) return;
    state->is_restore_pending = false;
    session->restore_pending_position_count -= 1;
}

bool session_take_load_failure(App *app, uint32_t document_index) {
    Session *session = &app->session;
    if (!session->is_created || (!session->is_restore_running && !session->is_restore_message_due)) return false;
    bool has_tab = false;
    for (uint32_t tab_index = 0; tab_index < APP_TAB_LIMIT; tab_index += 1) {
        const Tab *tab = &app->tabs[tab_index];
        if (!tab->is_used || tab->document_index != document_index) continue;
        if (!session->tab_states.items[tab_index].is_restored) return false;
        has_tab = true;
    }
    if (has_tab) {
        session->restore_unloadable_file_count += 1;
        session_keep_reported_name(session->restore_unloadable_file_name, &session->restore_unloadable_file_name_size,
                                   app_document_path(app, document_index));
    }
    return has_tab;
}

void session_forget_tab(App *app, uint32_t tab_index) {
    Session *session = &app->session;
    if (!session->is_created) return;
    SessionTabState *state = &session->tab_states.items[tab_index];
    if (state->is_restore_pending) session->restore_pending_position_count -= 1;
    *state = {};
    if (session->followed_tab_index == tab_index) session->followed_tab_index = INVALID_INDEX;
    if (session->restore_first_tab_index == tab_index) session->restore_first_tab_index = INVALID_INDEX;
    // Another tab may get this index: it is not the one the restoring left active.
    for (uint32_t slot = 0; slot < SESSION_PROJECT_LIMIT; slot += 1) {
        if (session->restore_active_tab_indices[slot] == tab_index) {
            session->restore_active_tab_indices[slot] = INVALID_INDEX;
        }
    }
}

uint32_t session_restored_active_tab(const App *app, uint32_t project_index, bool *is_restore_running) {
    const Session *session = &app->session;
    *is_restore_running = session->is_restore_running;
    // A slot that was never used names no project: a project in use has a generation above 0.
    for (uint32_t slot = 0; slot < SESSION_PROJECT_LIMIT; slot += 1) {
        if (session->restore_project_indices[slot] != project_index) continue;
        if (session->restore_project_generations[slot] != app->projects[project_index].generation) continue;
        return session->restore_active_tab_indices[slot];
    }
    return INVALID_INDEX;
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
    if (job_index == INVALID_INDEX) return;
    Job *job = &app->jobs.items[job_index];
    session->is_write_requested = false;
    if (!session_content_gather(app, &job->arena, &job->session_parameters.content)) {
        job_discard(app, job_index);
        session_report(app, MessageKind::Error, string_literal("the session was not written: "), FileResult::ArenaFull);
        return;
    }
    // Without room for the copy the job has nothing to compare with and writes.
    job->session_parameters.written_text = string_copy(session->written_text, &job->arena);
    job->session_parameters.should_set_file_aside = session->should_set_file_aside;
    session->write_job_index = job_index;
    job_start(app, job_index, JOB_LANE_NONE);
}

// Renames the session file `path` to "session.unused" beside it; true when that happened.
static bool session_set_file_aside(String path, Arena *scratch) {
    uint64_t used_size = scratch->used_size;
    String suffix = string_literal(".unused");
    StringBuilder aside_path = string_builder_create(path.size + suffix.size + 1, scratch);
    string_builder_append(&aside_path, path);
    string_builder_append(&aside_path, suffix);
    string_builder_append_byte(&aside_path, 0);
    const char *from = string_to_c_string(path, scratch);
    bool is_set_aside = from != nullptr && aside_path.capacity > 0 && !aside_path.is_truncated &&
                        rename(from, (const char *)aside_path.data) == 0;
    arena_rewind(scratch, used_size);
    return is_set_aside;
}

// file_write_all, and the file for the user alone afterwards. Uses `scratch`.
static FileResult session_file_write(String path, String text, Arena *scratch) {
    FileResult result = file_write_all(path, text);
    if (result != FileResult::Ok) return result;
    uint64_t used_size = scratch->used_size;
    const char *name = string_to_c_string(path, scratch);
    if (name != nullptr) chmod(name, 0600);
    arena_rewind(scratch, used_size);
    return result;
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
    if (parameters->should_set_file_aside) result->is_file_set_aside = session_set_file_aside(path, &job->arena);
    result->write_result = session_file_write(path, text, &job->arena);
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
    if (result->is_file_set_aside || result->is_written) session->should_set_file_aside = false;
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
    } else if (job->kind == (uint8_t)SessionJobKind::Owner) {
        session_execute_owner(job);
    } else if (job->kind == (uint8_t)SessionJobKind::Start) {
        session_execute_start(job);
    } else if (job->kind == (uint8_t)SessionJobKind::DiscardRecovery) {
        file_recovery_discard(job->session_parameters.recovery_path);
    } else if (job->kind == (uint8_t)SessionJobKind::DocumentRecovery) {
        document_recovery_execute_job(job);
    } else if (job->kind == (uint8_t)SessionJobKind::LoadDocumentRecovery) {
        session_execute_load_recovery(job);
    }
}

void session_handle_job(App *app, uint32_t job_index) {
    uint8_t kind = app->jobs.items[job_index].kind;
    // Only what was read at the start is drawn; a write that has something to say asks for its own draw.
    if (kind != (uint8_t)SessionJobKind::Start) job_set_unchanged(app, job_index);
    if (kind == (uint8_t)SessionJobKind::DocumentRecovery) document_recovery_handle_job(app, job_index);
    if (kind == (uint8_t)SessionJobKind::Write) {
        if (app->session.is_created) session_handle_write(app, job_index);
    } else if (kind == (uint8_t)SessionJobKind::Owner) {
        session_handle_owner(app, job_index);
    } else if (kind == (uint8_t)SessionJobKind::Start) {
        session_handle_start(app, job_index);
    } else if (kind == (uint8_t)SessionJobKind::LoadDocumentRecovery) {
        session_handle_load_recovery(app, job_index);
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
        // Reading settings that changed took the soft wrap the user toggled, which the session kept.
        session->should_read_wrap_setting = false;
        session_request_write(app);
    }
    session_update_restore(app);
    session_update_recoveries(app);
    document_recovery_update(app);
    if (!session->is_write_requested || session->write_job_index != INVALID_INDEX || session->is_abandoned) return;
    if (app_time_nanoseconds(app) >= session->write_due_nanoseconds) {
        session_start_write(app);
    } else if (!app->is_headless) {
        // In a headless run the delay is no timer: it would let every `wait` step of a script move
        // the time on by a second.
        app_request_frame_at(app, session->write_due_nanoseconds);
    }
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
    session->start_job_index = INVALID_INDEX;
    session->restore_job_index = INVALID_INDEX;
    session->restore_document_index = INVALID_INDEX;
    session->followed_tab_index = INVALID_INDEX;
    session->restore_first_slot = INVALID_INDEX;
    session->restore_first_tab_index = INVALID_INDEX;
    session->restore_step_nanoseconds = app->is_headless ? UINT64_MAX : SESSION_RESTORE_FRAME_NANOSECONDS;
    session->is_created = true;
    document_recovery_create(app);
    session_begin_start(app);
    if (app->settings.should_restore_session) session_restore(app);
}

void session_abandon(App *app) {
    app->session.is_abandoned = true;
    document_recovery_abandon(app);
}

void session_destroy(App *app) {
    Session *session = &app->session;
    if (session->is_created && !session->is_abandoned) {
        // The text is made first: taking jobs below frees the documents that were still loading.
        String text = {};
        uint32_t left_out_tab_count = 0;
        SessionContent content = {};
        bool is_write_due = session->is_write_requested || session->write_job_index != INVALID_INDEX;
        bool has_text =
            is_write_due && session_content_gather(app, &session->scratch, &content) &&
            session_content_format(&content, SESSION_FILE_SIZE_LIMIT, &session->scratch, &text, &left_out_tab_count);
        if (session->write_job_index != INVALID_INDEX) job_request_cancel(app, session->write_job_index);
        uint64_t wait_start_nanoseconds = time_now_nanoseconds();
        while (session->write_job_index != INVALID_INDEX &&
               time_now_nanoseconds() - wait_start_nanoseconds < SESSION_END_WAIT_NANOSECONDS) {
            if (jobs_take_finished(app) == 0) usleep(SESSION_JOB_POLL_MICROSECONDS);
        }
        String path = {};
        bool is_same = session->written_text.data != nullptr && string_equals(text, session->written_text);
        if (has_text && !is_same && session_file_path(&session->scratch, &path) == FileResult::Ok) {
            if (session->should_set_file_aside) session_set_file_aside(path, &session->scratch);
            session_file_write(path, text, &session->scratch);
        }
    }
    if (session->is_created) {
        document_recovery_destroy(app);
        session_destroy_restore(app);
    }
    array_destroy(&session->tab_states);
    arena_destroy(&session->recovery_arena);
    arena_destroy(&session->restore_arena);
    arena_destroy(&session->scratch);
    arena_destroy(&session->text_arena);
    *session = {};
}
