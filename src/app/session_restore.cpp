#include <sys/stat.h>

#include "app/app.h"
#include "app/session_internal.h"

static uint64_t session_offset_of_place(const Document *document, uint64_t line, uint64_t line_offset) {
    LineRange range = document_line_range(document, minimum(line, document_line_count(document) - 1));
    uint64_t room = range.content_end_offset - range.start_offset;
    return range.start_offset + minimum(line_offset, room);
}

// Gives the view of a loaded tab the positions its state holds, as far as the document has them.
static void session_apply_positions(App *app, uint32_t tab_index) {
    Tab *tab = &app->tabs[tab_index];
    const SessionPositions *positions = &app->session.tab_states.items[tab_index].positions;
    const Document *document = &app->documents[tab->document_index].document;
    View *view = &tab->view;
    if (positions->selection_count == 0) return;
    uint32_t selection_count = minimum(positions->selection_count, SESSION_SELECTION_LIMIT);
    uint32_t main_selection_index = positions->main_selection_index < selection_count ? positions->main_selection_index : 0;
    Selection selections[SESSION_SELECTION_LIMIT] = {};
    bool is_ascending = true;
    uint64_t previous_end_offset = 0;
    for (uint32_t index = 0; index < selection_count; index += 1) {
        const SessionSelection *kept = &positions->selections[index];
        selections[index].anchor_offset = session_offset_of_place(document, kept->anchor_line, kept->anchor_line_offset);
        selections[index].caret_offset = session_offset_of_place(document, kept->caret_line, kept->caret_line_offset);
        uint64_t start_offset = minimum(selections[index].anchor_offset, selections[index].caret_offset);
        is_ascending = is_ascending && start_offset >= previous_end_offset;
        previous_end_offset = maximum(selections[index].anchor_offset, selections[index].caret_offset);
    }
    // Selections in an order no view has them in were not written by a view: the main one is enough.
    if (!is_ascending) {
        selections[0] = selections[main_selection_index];
        selection_count = 1;
        main_selection_index = 0;
    }
    array_clear(&view->selections);
    Selection *view_selections = array_append(&view->selections, selection_count);
    ASSERT(view_selections != nullptr);
    memcpy(view_selections, selections, selection_count * sizeof(Selection));
    view->main_selection_index = main_selection_index;
    view->scroll = {};
    view->scroll.top_offset = session_offset_of_place(document, positions->top_line, positions->top_line_offset);
    view->scroll.top_row_fraction = positions->top_row_fraction < 1.0f ? positions->top_row_fraction : 0.0f;
    view->scroll.first_cell = positions->first_cell;
    // A change sequence the document does not have makes the view take every offset anew: onto
    // cluster boundaries, with selections that came to touch joined.
    view->followed_change_sequence = document->change_sequence + 1;
    view_follow_document(view, document);
    tab->should_scroll_to_caret = false;
    app->is_draw_needed = true;
}

static void session_append_count(StringBuilder *message, uint32_t *part_count, uint32_t count, String singular,
                                 String plural) {
    if (count == 0) return;
    if (*part_count > 0) string_builder_append(message, string_literal(", "));
    *part_count += 1;
    string_builder_append_uint64(message, count);
    string_builder_append(message, count == 1 ? singular : plural);
}

void session_keep_reported_name(uint8_t *name, uint32_t *name_size, String path) {
    String file_name = path_file_name(path);
    if (*name_size > 0 || file_name.size > SESSION_REPORTED_NAME_SIZE_LIMIT) return;
    memcpy(name, file_name.data, file_name.size);
    *name_size = (uint32_t)file_name.size;
}

// " (<name>)" behind the count of one file, " (<name> and <count - 1> more)" behind that of several.
static void session_append_reported_name(StringBuilder *message, uint32_t count, String name) {
    if (count == 0 || name.size == 0) return;
    string_builder_append(message, string_literal(" ("));
    status_line_append_path(message, name);
    if (count > 1) {
        string_builder_append(message, string_literal(" and "));
        string_builder_append_uint64(message, count - 1);
        string_builder_append(message, string_literal(" more"));
    }
    string_builder_append(message, string_literal(")"));
}

uint32_t session_restore_tab_position(const Session *session, uint32_t order_position) {
    if (session->restore_first_slot == INVALID_INDEX) return order_position;
    const SessionProject *first = &session->restore_content.projects[session->restore_first_slot];
    if (order_position == 0) return session->restore_first_tab;
    if (order_position < first->tab_count) {
        uint32_t tab_position = first->first_tab + order_position - 1;
        return tab_position < session->restore_first_tab ? tab_position : tab_position + 1;
    }
    uint32_t tab_position = order_position - first->tab_count;
    return tab_position < first->first_tab ? tab_position : tab_position + first->tab_count;
}

uint32_t session_restore_order_position(const Session *session, uint32_t tab_position) {
    if (session->restore_first_slot == INVALID_INDEX) return tab_position;
    const SessionProject *first = &session->restore_content.projects[session->restore_first_slot];
    if (tab_position < first->first_tab) return tab_position + first->tab_count;
    if (tab_position >= first->first_tab + first->tab_count) return tab_position;
    if (tab_position == session->restore_first_tab) return 0;
    return tab_position - first->first_tab + (tab_position < session->restore_first_tab ? 1 : 0);
}

static void session_finish_restore(App *app) {
    Session *session = &app->session;
    session->is_restore_running = false;
    session->is_restore_message_due = true;
    session->restore_first_slot = INVALID_INDEX;
    session->restore_first_tab_index = INVALID_INDEX;
    session->restore_content = {};
    arena_rewind(&session->restore_arena, 0);
    arena_release_unused(&session->restore_arena);
}

static void session_report_restore(App *app) {
    Session *session = &app->session;
    uint32_t diff_count = 0;
    for (uint32_t slot = 0; slot < SESSION_PROJECT_LIMIT; slot += 1) {
        uint32_t project_index = session->restore_project_indices[slot];
        // A slot that was never used names no project: a project in use has a generation above 0.
        if (session->restore_project_generations[slot] == 0 || project_index == INVALID_INDEX) continue;
        const Project *project = &app->projects[project_index];
        if (!project->is_used || project->generation != session->restore_project_generations[slot]) continue;
        const ProjectGit *git = &project->git;
        bool is_open = git->repository_state == ProjectGitRepositoryState::Open;
        bool is_unreadable = git->repository_state == ProjectGitRepositoryState::Unreadable;
        if (is_unreadable || (is_open && git->base_state == ProjectGitBaseState::Failed)) diff_count += 1;
    }
    uint32_t problem_count = session->restore_missing_project_count + session->restore_missing_file_count +
                             session->restore_refused_tab_count + session->restore_left_out_block_count +
                             session->restore_unloadable_file_count + diff_count;
    // An error that is shown keeps its place (status_line.h): the message waits behind it.
    const StatusLine *line = &app->status_line;
    if (problem_count > 0 && line->message_size > 0 && line->message_kind == MessageKind::Error) return;
    session->is_restore_message_due = false;
    if (problem_count == 0) return;
    StringBuilder message = status_line_begin_message(app, MessageKind::Warning);
    string_builder_append(&message, string_literal("restored without: "));
    uint32_t part_count = 0;
    session_append_count(&message, &part_count, session->restore_missing_project_count, string_literal(" project gone"),
                         string_literal(" projects gone"));
    session_append_count(&message, &part_count, session->restore_missing_file_count, string_literal(" file gone"),
                         string_literal(" files gone"));
    session_append_reported_name(&message, session->restore_missing_file_count,
                                 {session->restore_missing_file_name, session->restore_missing_file_name_size});
    session_append_count(&message, &part_count, session->restore_refused_tab_count, string_literal(" tab without room"),
                         string_literal(" tabs without room"));
    session_append_count(&message, &part_count, session->restore_left_out_block_count,
                         string_literal(" damaged part of the session file"),
                         string_literal(" damaged parts of the session file"));
    session_append_count(&message, &part_count, session->restore_unloadable_file_count,
                         string_literal(" file that cannot be loaded"), string_literal(" files that cannot be loaded"));
    session_append_reported_name(&message, session->restore_unloadable_file_count,
                                 {session->restore_unloadable_file_name, session->restore_unloadable_file_name_size});
    if (diff_count > 0) {
        if (part_count > 0) string_builder_append(&message, string_literal(", "));
        string_builder_append(&message, diff_count == 1 ? string_literal("the diff of ") : string_literal("the diffs of "));
        string_builder_append_uint64(&message, diff_count);
        string_builder_append(&message, diff_count == 1 ? string_literal(" project") : string_literal(" projects"));
    }
    status_line_end_message(app, &message);
    app->is_draw_needed = true;
}

static uint32_t session_free_job_count(const App *app) {
    return JOB_LIMIT - minimum(app->jobs.started_count, JOB_LIMIT);
}

// The resolved path of a file that exists and is no directory; false otherwise.
static bool session_resolve_file(String path, Arena *arena, String *resolved_path) {
    FileIdentity identity = {};
    if (file_path_resolve(path, arena, resolved_path) != FileResult::Ok) return false;
    if (file_identity_read(*resolved_path, &identity) != FileResult::Ok || !identity.is_present) return false;
    return (identity.mode & S_IFMT) != S_IFDIR;
}

// Opens the tab `tab_position` of the session in its project and leaves active what was active,
// unless the session says that this tab is and nobody chose another one since.
static void session_restore_tab(App *app, uint32_t slot, uint32_t tab_position, String resolved_path) {
    Session *session = &app->session;
    const SessionTab *tab = &session->restore_content.tabs[tab_position];
    uint32_t project_index = session->restore_project_indices[slot];
    Project *project = &app->projects[project_index];
    uint32_t previous_project_index = app->active_project_index;
    uint32_t previous_tab_count = project->tab_count;
    uint32_t previous_tab_index =
        previous_tab_count > 0 ? project->tab_indices[project->active_tab_position] : INVALID_INDEX;
    StatusLine status_line = app->status_line;
    // A project has one preview tab: another one that the file names is a tab like every other.
    uint32_t preview_tab_index = project_preview_tab(app, project_index);
    bool is_preview =
        tab->is_preview && (preview_tab_index == INVALID_INDEX ||
                            app->tabs[preview_tab_index].document_index == app_document_find(app, resolved_path));
    uint32_t tab_index =
        is_preview ? tab_open_preview(app, project_index, resolved_path) : tab_open(app, project_index, resolved_path);
    if (tab_index == INVALID_INDEX) {
        app->status_line = status_line;
        session->restore_refused_tab_count += 1;
        return;
    }
    if (project->tab_count > previous_tab_count) {
        SessionTabState *state = &session->tab_states.items[tab_index];
        state->is_restored = true;
        state->use_sequence = tab->use_sequence;
        state->positions = tab->positions;
        session->use_sequence = maximum(session->use_sequence, tab->use_sequence);
        if (app->documents[app->tabs[tab_index].document_index].is_loaded) {
            session_apply_positions(app, tab_index);
        } else if (tab->positions.selection_count > 0) {
            state->is_restore_pending = true;
            session->restore_pending_position_count += 1;
        }
        bool is_of_first_project = slot == session->restore_first_slot;
        uint32_t first_tab_index = session->restore_first_tab_index;
        if (is_of_first_project && tab_position == session->restore_first_tab) {
            session->restore_first_tab_index = tab_index;
        } else if (is_of_first_project && tab_position < session->restore_first_tab && first_tab_index != INVALID_INDEX) {
            uint32_t position = 0;
            while (project->tab_indices[position] != first_tab_index) position += 1;
            memmove(&project->tab_indices[position + 1], &project->tab_indices[position],
                    (project->tab_count - 1 - position) * sizeof(uint32_t));
            project->tab_indices[position] = tab_index;
        }
    }
    bool is_chosen_by_restore = previous_tab_index == session->restore_active_tab_indices[slot];
    bool is_left_active = previous_tab_index == INVALID_INDEX || (tab->is_active && is_chosen_by_restore);
    if (is_left_active) session->restore_active_tab_indices[slot] = tab_index;
    // Also for the tab that is active already: its position may be another one now.
    tab_select(app, is_left_active ? tab_index : previous_tab_index);
    if (previous_project_index != INVALID_INDEX) project_select(app, previous_project_index);
}

// Opens tabs of the session that wait: at most `tab_limit`, only while jobs are free for the
// documents they load, and once it has looked at one tab only for `time_limit_nanoseconds`.
static void session_restore_tabs(App *app, uint32_t tab_limit, uint64_t time_limit_nanoseconds) {
    Session *session = &app->session;
    const SessionContent *content = &session->restore_content;
    session_request_write(app);
    session->is_restore_step_running = true;
    uint64_t start_nanoseconds = time_now_nanoseconds();
    uint32_t first_tab = session->restore_next_tab;
    uint32_t opened_count = 0;
    bool is_waiting_for_jobs = false;
    while (session->restore_next_tab < content->tab_count && opened_count < tab_limit) {
        is_waiting_for_jobs = session_free_job_count(app) < SESSION_JOB_RESERVE_COUNT;
        if (is_waiting_for_jobs) break;
        bool has_time =
            time_limit_nanoseconds == UINT64_MAX || time_now_nanoseconds() - start_nanoseconds < time_limit_nanoseconds;
        if (session->restore_next_tab > first_tab && !has_time) break;
        uint32_t tab_position = session_restore_tab_position(session, session->restore_next_tab);
        uint32_t slot = 0;
        while (tab_position >= content->projects[slot].first_tab + content->projects[slot].tab_count) slot += 1;
        session->restore_next_tab += 1;
        uint32_t project_index = session->restore_project_indices[slot];
        if (project_index == INVALID_INDEX) continue;
        const Project *project = &app->projects[project_index];
        if (!project->is_used || project->generation != session->restore_project_generations[slot]) continue;
        uint64_t used_size = session->scratch.used_size;
        String resolved_path = {};
        if (session_resolve_file(content->tabs[tab_position].path, &session->scratch, &resolved_path)) {
            session_restore_tab(app, slot, tab_position, resolved_path);
            opened_count += 1;
        } else {
            session->restore_missing_file_count += 1;
            session_keep_reported_name(session->restore_missing_file_name, &session->restore_missing_file_name_size,
                                       content->tabs[tab_position].path);
        }
        arena_rewind(&session->scratch, used_size);
    }
    session->is_restore_step_running = false;
    session->followed_tab_index = app_active_tab(app);
    if (session->restore_next_tab == content->tab_count) {
        session_finish_restore(app);
    } else if (!is_waiting_for_jobs) {
        // A job that ends wakes the main loop, so waiting for jobs needs no frame of its own.
        app_request_frame(app);
    }
}

// A file may say that a tab was used later than Session.use_sequence can count on from: then the
// tabs get their ranks in that order instead. O(tab_count).
constexpr uint64_t SESSION_USE_SEQUENCE_LIMIT = 1ull << 62;

static void session_renumber_use_sequences(SessionContent *content, Arena *scratch) {
    uint64_t largest_use_sequence = 0;
    for (uint32_t index = 0; index < content->tab_count; index += 1) {
        largest_use_sequence = maximum(largest_use_sequence, content->tabs[index].use_sequence);
    }
    if (largest_use_sequence <= SESSION_USE_SEQUENCE_LIMIT) return;
    uint64_t used_size = scratch->used_size;
    // Twice the room, as sort_pairs_by_key takes the other half from the same arena.
    uint64_t *use_sequences = arena_allocate_array<uint64_t>(scratch, 2ull * content->tab_count);
    uint32_t *tab_indices = arena_allocate_array<uint32_t>(scratch, 2ull * content->tab_count);
    bool has_room = use_sequences != nullptr && tab_indices != nullptr;
    arena_rewind(scratch, used_size);
    if (has_room) {
        use_sequences = arena_allocate_array<uint64_t>(scratch, content->tab_count);
        tab_indices = arena_allocate_array<uint32_t>(scratch, content->tab_count);
    }
    for (uint32_t index = 0; index < content->tab_count; index += 1) {
        // Without room for the order nothing says which tab was shown last.
        if (has_room) use_sequences[index] = content->tabs[index].use_sequence;
        if (has_room) tab_indices[index] = index;
        content->tabs[index].use_sequence = 0;
    }
    if (has_room) sort_pairs_by_key(use_sequences, tab_indices, content->tab_count, scratch);
    for (uint32_t index = 0; index < content->tab_count && has_room; index += 1) {
        if (use_sequences[index] > 0) content->tabs[tab_indices[index]].use_sequence = index + 1;
    }
    arena_rewind(scratch, used_size);
}

static void session_restore_header(App *app, const SessionContent *content) {
    if (content->chosen_font_size > 0.0f) {
        float font_size = app_font_size(app);
        app->chosen_font_size = clamp(content->chosen_font_size, FONT_SIZE_MINIMUM, FONT_SIZE_MAXIMUM);
        if (app_font_size(app) != font_size) app_create_glyph_atlas(app);
    }
    if (content->has_soft_wrap && content->should_wrap_lines != app->settings.should_wrap_lines) {
        // The command says what it did, which a start does not: the status line keeps what it said.
        StatusLine status_line = app->status_line;
        app_toggle_soft_wrap(app);
        app->status_line = status_line;
    }
    if (content->has_side_panel) {
        app->is_side_panel_visible = content->is_side_panel_visible;
        app->side_panel_cell_count =
            clamp(content->side_panel_cell_count, SIDE_PANEL_CELL_COUNT_MINIMUM, SESSION_SIDE_PANEL_CELL_LIMIT);
    }
}

static void session_restore_projects(App *app) {
    Session *session = &app->session;
    SessionContent *content = &session->restore_content;
    uint32_t active_project_index = INVALID_INDEX;
    uint32_t active_slot = INVALID_INDEX;
    for (uint32_t slot = 0; slot < content->project_count; slot += 1) {
        const SessionProject *kept = &content->projects[slot];
        session->restore_project_indices[slot] = INVALID_INDEX;
        session->restore_active_tab_indices[slot] = INVALID_INDEX;
        uint64_t used_size = session->scratch.used_size;
        String resolved_path = {};
        FileIdentity identity = {};
        bool is_directory = file_path_resolve(kept->path, &session->scratch, &resolved_path) == FileResult::Ok &&
                            file_identity_read(resolved_path, &identity) == FileResult::Ok && identity.is_present &&
                            (identity.mode & S_IFMT) == S_IFDIR;
        uint32_t previous_project_count = app->project_count;
        StatusLine status_line = app->status_line;
        uint32_t project_index = is_directory ? project_add(app, resolved_path) : INVALID_INDEX;
        arena_rewind(&session->scratch, used_size);
        if (project_index == INVALID_INDEX) {
            app->status_line = status_line;
            session->restore_missing_project_count += is_directory ? 0 : 1;
            session->restore_refused_tab_count += is_directory ? kept->tab_count : 0;
            continue;
        }
        session->restore_project_indices[slot] = project_index;
        session->restore_project_generations[slot] = app->projects[project_index].generation;
        if (kept->is_active) active_project_index = project_index;
        if (app->project_count == previous_project_count) continue;
        if (kept->project_git_text.size > 0) project_git_restore_session_text(app, project_index, kept->project_git_text);
        if (kept->side_panel_text.size > 0) side_panel_restore_session_text(app, project_index, kept->side_panel_text);
    }
    if (active_project_index != INVALID_INDEX) project_select(app, active_project_index);
    // The project that is shown: the last one when the file calls none active that is still there.
    // Where the file names it twice, what it says first holds.
    for (uint32_t slot = 0; slot < content->project_count && app->active_project_index != INVALID_INDEX; slot += 1) {
        bool is_shown = session->restore_project_indices[slot] == app->active_project_index;
        if (is_shown && active_slot == INVALID_INDEX) active_slot = slot;
    }
    if (active_slot == INVALID_INDEX || content->projects[active_slot].tab_count == 0) return;
    // A file may call several tabs of a project active, of which the last one ends up active: only
    // that one is called so from here on, as it is opened first and nothing would take over from it.
    const SessionProject *first = &content->projects[active_slot];
    session->restore_first_slot = active_slot;
    session->restore_first_tab = first->first_tab;
    for (uint32_t index = 0; index < first->tab_count; index += 1) {
        if (content->tabs[first->first_tab + index].is_active) session->restore_first_tab = first->first_tab + index;
        content->tabs[first->first_tab + index].is_active = false;
    }
    content->tabs[session->restore_first_tab].is_active = true;
}

void session_restore(App *app) {
    Session *session = &app->session;
    Arena *arena = &session->restore_arena;
    String path = {};
    String text = {};
    FileResult result = session_file_path(arena, &path);
    if (result == FileResult::Ok) result = file_read_all(path, SESSION_FILE_SIZE_LIMIT, arena, &text);
    if (result == FileResult::NotFound) {
        arena_rewind(arena, 0);
        return;
    }
    SessionParseResult parse_result = SessionParseResult::Ok;
    if (result == FileResult::Ok) {
        parse_result = session_content_parse(text, arena, &session->restore_content, &session->restore_left_out_block_count);
    }
    if (result == FileResult::TooLarge) {
        session_report(app, MessageKind::Warning, string_literal("the session file is larger than 4 MB and was not used"),
                       FileResult::Ok);
    } else if (result != FileResult::Ok) {
        session_report(app, MessageKind::Warning, string_literal("the session file was not read: "), result);
    } else if (parse_result == SessionParseResult::OtherVersion) {
        session_report(app, MessageKind::Warning,
                       string_literal("the session file is from another version of cx and was not used"), FileResult::Ok);
    } else if (parse_result != SessionParseResult::Ok) {
        session_report(app, MessageKind::Warning, string_literal("the session file is damaged and was not used"),
                       FileResult::Ok);
    }
    session->should_set_file_aside =
        result != FileResult::Ok || parse_result != SessionParseResult::Ok || session->restore_left_out_block_count > 0;
    if (result != FileResult::Ok || parse_result != SessionParseResult::Ok) {
        session->restore_content = {};
        arena_rewind(arena, 0);
        return;
    }
    arena_rewind(&session->text_arena, 0);
    session->written_text = string_copy(text, &session->text_arena);
    session_renumber_use_sequences(&session->restore_content, &session->scratch);
    session_restore_header(app, &session->restore_content);
    session_restore_projects(app);
    for (uint32_t index = 0; index < session->restore_content.tab_count; index += 1) {
        session->use_sequence = maximum(session->use_sequence, session->restore_content.tabs[index].use_sequence);
    }
    session->is_restore_running = true;
    session_restore_tabs(app, UINT32_MAX, app->is_headless ? UINT64_MAX : SESSION_RESTORE_START_NANOSECONDS);
}

void session_update_restore(App *app) {
    Session *session = &app->session;
    if (session->is_restore_running) {
        session_restore_tabs(app, SESSION_RESTORE_TABS_PER_FRAME, session->restore_step_nanoseconds);
    }
    // The frame that takes the last job comes here.
    if (session->is_restore_message_due && app->jobs.started_count == 0) session_report_restore(app);
    if (session->restore_pending_position_count == 0) return;
    for (uint32_t tab_index = 0; tab_index < APP_TAB_LIMIT; tab_index += 1) {
        SessionTabState *state = &session->tab_states.items[tab_index];
        if (!state->is_restore_pending) continue;
        const Tab *tab = &app->tabs[tab_index];
        if (!app->documents[tab->document_index].is_loaded) continue;
        state->is_restore_pending = false;
        session->restore_pending_position_count -= 1;
        session_apply_positions(app, tab_index);
    }
}
