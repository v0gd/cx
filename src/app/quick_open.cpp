#include "app/quick_open.h"

#include <math.h>

#include "app/app.h"
#include "text/unicode.h"
#include "view/layout.h"

constexpr uint64_t ROW_TEXT_SIZE = (uint64_t)QUICK_OPEN_MATCH_LIMIT * PROJECT_FILE_PATH_SIZE_LIMIT;
constexpr uint64_t ROW_OFFSET_COUNT = (uint64_t)QUICK_OPEN_MATCH_LIMIT * QUICK_OPEN_PATTERN_SIZE_LIMIT;
// More text than a field looks at is not read from the clipboard.
constexpr uint64_t CLIPBOARD_SIZE_LIMIT = UI_TEXT_FIELD_INSERT_SIZE_LIMIT;
constexpr uint64_t QUICK_OPEN_ARENA_SIZE = QUICK_OPEN_MATCH_LIMIT * sizeof(QuickOpenRow) + ROW_TEXT_SIZE +
                                           ROW_OFFSET_COUNT * sizeof(uint32_t) + CLIPBOARD_SIZE_LIMIT + 4096;
// The cells beside the field that are kept for the note, which is at most "1,048,576 of 1,048,576
// ignored files" and a cell in front of it, and the cells a field has at least beside a note.
constexpr uint32_t NOTE_CELL_COUNT = 38;
constexpr uint32_t FIELD_CELL_COUNT_MINIMUM = 24;

static_assert(PROJECT_TAB_LIMIT <= QUICK_OPEN_MATCH_LIMIT);
static_assert(PROJECT_FILE_PATH_SIZE_LIMIT <= UINT16_MAX);

void quick_open_create(App *app) {
    QuickOpen *quick_open = &app->quick_open;
    *quick_open = {};
    quick_open->arena = arena_create(QUICK_OPEN_ARENA_SIZE);
    quick_open->rows = arena_allocate_array<QuickOpenRow>(&quick_open->arena, QUICK_OPEN_MATCH_LIMIT);
    quick_open->row_text = arena_allocate(&quick_open->arena, ROW_TEXT_SIZE, 1);
    quick_open->row_offsets = arena_allocate_array<uint32_t>(&quick_open->arena, ROW_OFFSET_COUNT);
    ASSERT(quick_open->rows != nullptr && quick_open->row_text != nullptr && quick_open->row_offsets != nullptr);
    quick_open->shown_tab_index = INVALID_INDEX;
}

void quick_open_destroy(App *app) {
    arena_destroy(&app->quick_open.arena);
    app->quick_open = {};
}

static String row_path(const QuickOpen *quick_open, uint32_t row_index) {
    const QuickOpenRow *row = &quick_open->rows[row_index];
    return {quick_open->row_text + row->path_offset, row->path_size};
}

// The rows are what the pattern of the field finds: its tabs, or the matches of a search for it.
static bool quick_open_has_current_rows(const QuickOpen *quick_open) {
    String pattern = {quick_open->pattern, quick_open->pattern_size};
    if (quick_open->is_pattern_too_long) return false;
    if (pattern.size == 0) return !quick_open->are_rows_matches;
    return quick_open->are_rows_matches && string_equals(pattern, {quick_open->row_pattern, quick_open->row_offset_count});
}

// The project the popup was opened for is still there and is the active one.
static bool quick_open_has_project(const App *app) {
    const QuickOpen *quick_open = &app->quick_open;
    const Project *project = &app->projects[quick_open->project_index];
    return app->active_project_index == quick_open->project_index && project->is_used &&
           project->generation == quick_open->project_generation;
}

static void quick_open_select_row(App *app, uint32_t row_index) {
    QuickOpen *quick_open = &app->quick_open;
    quick_open->selected_row = row_index;
    quick_open->should_show_selected_row = true;
    app->is_draw_needed = true;
}

static void quick_open_close(App *app, Focus focus) {
    QuickOpen *quick_open = &app->quick_open;
    if (!quick_open->is_open) return;
    quick_open->is_open = false;
    quick_open->is_search_wanted = false;
    quick_open->is_choice_waiting = false;
    quick_open->row_count = 0;
    if (quick_open->has_job) job_request_cancel(app, quick_open->job_index);
    if (quick_open->field.composition_size > 0) platform_end_text_composition();
    ui_text_field_set_composition(&quick_open->field, {});
    if (app->focus == Focus::QuickOpen) app->focus = focus;
    app->is_draw_needed = true;
}

// Who gets the keys when the popup is dismissed without a row: whoever had them, when that part
// can still take them.
static Focus quick_open_focus_before(const App *app) {
    Focus focus = app->quick_open.focus_before;
    bool can_take =
        (focus == Focus::SidePanel && app->is_side_panel_visible) || (focus == Focus::FindStrip && app->find_strip.is_open);
    return can_take ? focus : Focus::EditorArea;
}

// Strips ":<line>", ":<line>:<column>" and what is typed of one from the end of `text`.
static String text_parse_place(String text, bool *has_line, uint64_t *line, uint64_t *column) {
    *has_line = false;
    *line = 0;
    *column = 0;
    uint64_t end = text.size;
    uint64_t digits_start = end;
    while (digits_start > 0 && text.data[digits_start - 1] >= '0' && text.data[digits_start - 1] <= '9') digits_start -= 1;
    if (digits_start == 0 || text.data[digits_start - 1] != ':') return text;
    String last_number = string_slice(text, digits_start, end);
    end = digits_start - 1;
    digits_start = end;
    while (digits_start > 0 && text.data[digits_start - 1] >= '0' && text.data[digits_start - 1] <= '9') digits_start -= 1;
    String line_number = last_number;
    String column_number = {};
    if (digits_start < end && digits_start > 0 && text.data[digits_start - 1] == ':') {
        line_number = string_slice(text, digits_start, end);
        column_number = last_number;
        end = digits_start - 1;
    }
    // A number too large for 64 bits names the last line or the end of the line all the same.
    if (line_number.size > 0) {
        *has_line = true;
        if (!string_parse_uint64(line_number, line)) *line = UINT64_MAX;
    }
    if (column_number.size > 0 && !string_parse_uint64(column_number, column)) *column = UINT64_MAX;
    return string_slice(text, 0, end);
}

// Takes the pattern and the place from the text of the field. True when the pattern changed.
static bool quick_open_read_field(QuickOpen *quick_open) {
    quick_open->text_generation = quick_open->field.text_generation;
    String pattern = text_parse_place(ui_text_field_text(&quick_open->field), &quick_open->has_line, &quick_open->line,
                                      &quick_open->column);
    bool is_too_long = pattern.size > QUICK_OPEN_PATTERN_SIZE_LIMIT;
    if (is_too_long) pattern = {};
    bool is_changed = is_too_long != quick_open->is_pattern_too_long ||
                      !string_equals(pattern, {quick_open->pattern, quick_open->pattern_size});
    quick_open->is_pattern_too_long = is_too_long;
    if (pattern.size > 0) memcpy(quick_open->pattern, pattern.data, pattern.size);
    quick_open->pattern_size = (uint32_t)pattern.size;
    return is_changed;
}

// What a row shows of a tab: the path of its file below the project directory, the whole path of a
// file that lies elsewhere, the name of a document without a file. Of a path that has no room in
// a row's text the end is kept.
static String tab_row_path(const App *app, uint32_t project_index, uint32_t document_index) {
    String path = app_document_path(app, document_index);
    if (path.size == 0) return app_document_name(app, document_index);
    String directory = project_path(app, project_index);
    if (path_is_inside(directory, path) && path.size > directory.size) path = path_relative_to(directory, path);
    if (path.size > PROJECT_FILE_PATH_SIZE_LIMIT)
        path = string_slice(path, path.size - PROJECT_FILE_PATH_SIZE_LIMIT, path.size);
    return path;
}

static uint16_t path_name_offset(String path) {
    uint64_t separator = string_find_last_byte(path, '/');
    return separator == INVALID_OFFSET ? 0 : (uint16_t)(separator + 1);
}

// The rows of an empty pattern: the tabs of the project, the one shown last first. The active tab
// is left out unless the text names a line, which then is a line of that tab.
static void quick_open_list_tabs(App *app) {
    QuickOpen *quick_open = &app->quick_open;
    const Project *project = &app->projects[quick_open->project_index];
    // The selected row stays on its tab, unless a line was typed or taken away: the first row is
    // then the tab the line is meant for.
    uint32_t selected_tab_index = INVALID_INDEX;
    bool is_same_list = !quick_open->are_rows_matches && quick_open->is_active_tab_listed == quick_open->has_line;
    if (is_same_list && quick_open->selected_row < quick_open->row_count) {
        selected_tab_index = quick_open->rows[quick_open->selected_row].tab_index;
    }
    uint32_t active_tab_index = project->tab_count > 0 ? project->tab_indices[project->active_tab_position] : INVALID_INDEX;
    uint32_t tab_indices[PROJECT_TAB_LIMIT];
    uint64_t sequences[PROJECT_TAB_LIMIT];
    uint32_t count = 0;
    for (uint32_t position = 0; position < project->tab_count; position += 1) {
        uint32_t tab_index = project->tab_indices[position];
        bool is_active = tab_index == active_tab_index;
        if (is_active && !quick_open->has_line) continue;
        bool is_known = quick_open->tab_shown_documents[tab_index] == app->tabs[tab_index].document_index;
        uint64_t sequence = is_active ? UINT64_MAX : (is_known ? quick_open->tab_shown_sequences[tab_index] : 0);
        // Insertion keeps tabs of one sequence in the order of the tab strip.
        uint32_t place = count;
        while (place > 0 && sequences[place - 1] < sequence) {
            sequences[place] = sequences[place - 1];
            tab_indices[place] = tab_indices[place - 1];
            place -= 1;
        }
        sequences[place] = sequence;
        tab_indices[place] = tab_index;
        count += 1;
    }
    uint32_t text_size = 0;
    for (uint32_t index = 0; index < count; index += 1) {
        String path = tab_row_path(app, quick_open->project_index, app->tabs[tab_indices[index]].document_index);
        QuickOpenRow *row = &quick_open->rows[index];
        memcpy(quick_open->row_text + text_size, path.data, path.size);
        row->path_offset = text_size;
        row->path_size = (uint16_t)path.size;
        row->name_offset = path_name_offset(path);
        row->tab_index = tab_indices[index];
        text_size += (uint32_t)path.size;
    }
    quick_open->row_count = count;
    quick_open->row_offset_count = 0;
    quick_open->are_rows_matches = false;
    quick_open->is_active_tab_listed = quick_open->has_line;
    uint32_t selected_row = 0;
    for (uint32_t index = 0; index < count; index += 1) {
        if (tab_indices[index] == selected_tab_index) selected_row = index;
    }
    if (selected_row != quick_open->selected_row || !is_same_list) quick_open_select_row(app, selected_row);
}

// Puts the caret of the tab that was opened with a line there, once its document is loaded.
static void quick_open_update_target(App *app) {
    QuickOpen *quick_open = &app->quick_open;
    if (!quick_open->has_target) return;
    Tab *tab = &app->tabs[quick_open->target_tab_index];
    if (!tab->is_used || tab->document_index != quick_open->target_document_index) {
        quick_open->has_target = false;
        return;
    }
    const AppDocument *entry = &app->documents[tab->document_index];
    // The selections of a tab whose undo is unfinished belong to that undo.
    if (!entry->is_loaded || app->editing.unfinished_tab_index == quick_open->target_tab_index) return;
    quick_open->has_target = false;
    const Document *document = &entry->document;
    uint64_t offset = status_line_place_offset(document, quick_open->target_line, quick_open->target_column);
    view_select_range(&tab->view, document, offset, offset);
    // A byte inside a cluster has selected the cluster: the caret goes in front of it.
    Selection selection = tab->view.selections.items[tab->view.main_selection_index];
    if (selection.anchor_offset != selection.caret_offset) {
        offset = minimum(selection.anchor_offset, selection.caret_offset);
        view_select_range(&tab->view, document, offset, offset);
    }
    tab->should_scroll_to_caret = true;
    app->is_draw_needed = true;
}

static void quick_open_set_target(App *app, uint32_t tab_index) {
    QuickOpen *quick_open = &app->quick_open;
    if (!quick_open->has_line || tab_index == INVALID_INDEX) return;
    quick_open->has_target = true;
    quick_open->target_tab_index = tab_index;
    quick_open->target_document_index = app->tabs[tab_index].document_index;
    quick_open->target_line = quick_open->line;
    quick_open->target_column = quick_open->column;
    session_drop_pending_positions(app, tab_index);
    app_request_frame(app);
}

// Opens what the selected row stands for and closes the popup; a file that cannot be opened leaves
// the popup open under the message that says why.
static void quick_open_choose_row(App *app, uint32_t row_index) {
    QuickOpen *quick_open = &app->quick_open;
    if (row_index >= quick_open->row_count) return;
    const QuickOpenRow *row = &quick_open->rows[row_index];
    if (!quick_open->are_rows_matches) {
        const Tab *tab = &app->tabs[row->tab_index];
        if (!tab->is_used || tab->project_index != quick_open->project_index) return;
        tab_select(app, row->tab_index);
        quick_open_set_target(app, row->tab_index);
        quick_open_close(app, Focus::EditorArea);
        return;
    }
    Arena *arena = &app->frame_arena;
    uint64_t used_size = arena->used_size;
    String path = path_join(project_path(app, quick_open->project_index), row_path(quick_open, row_index), arena);
    if (path.data == nullptr) {
        status_line_set_message(app, MessageKind::Error,
                                string_literal("cannot open the file: not enough memory is set aside for it"));
    } else if (app_open_path(app, path)) {
        String resolved_path = {};
        uint32_t tab_index = app_active_tab(app);
        bool is_resolved = quick_open->has_line && file_path_resolve(path, arena, &resolved_path) == FileResult::Ok;
        uint32_t document_index = is_resolved ? app_document_find(app, resolved_path) : INVALID_INDEX;
        if (quick_open->has_line && !is_resolved) {
            status_line_set_message(app, MessageKind::Warning,
                                    string_literal("the line was not gone to: its file was not found again"));
        }
        if (tab_index != INVALID_INDEX && document_index != INVALID_INDEX &&
            app->tabs[tab_index].document_index == document_index) {
            quick_open_set_target(app, tab_index);
        }
        quick_open_close(app, Focus::EditorArea);
    }
    arena_rewind(arena, used_size);
}

// Strips ":<number>" from the end of `text`; false when it does not end in one.
static bool text_strip_number(String *text, uint64_t *number) {
    uint64_t digits_start = text->size;
    while (digits_start > 0 && text->data[digits_start - 1] >= '0' && text->data[digits_start - 1] <= '9') digits_start -= 1;
    if (digits_start == text->size || digits_start == 0 || text->data[digits_start - 1] != ':') return false;
    if (!string_parse_uint64(string_slice(*text, digits_start, text->size), number)) *number = UINT64_MAX;
    *text = string_slice(*text, 0, digits_start - 1);
    return true;
}

static bool path_names_something(String path) {
    FileIdentity identity = {};
    return file_identity_read(path, &identity) == FileResult::Ok && identity.is_present;
}

bool quick_open_open_path_at_place(App *app, String path) {
    QuickOpen *quick_open = &app->quick_open;
    String file_path = path;
    uint64_t line = 0;
    uint64_t column = 0;
    if (path_names_something(path) || !text_strip_number(&file_path, &line)) return app_open_path(app, path);
    if (!path_names_something(file_path)) {
        column = line;
        if (!text_strip_number(&file_path, &line) || !path_names_something(file_path)) return app_open_path(app, path);
    }
    if (!app_open_path(app, file_path)) return false;
    Arena *arena = &app->frame_arena;
    uint64_t used_size = arena->used_size;
    String resolved_path = {};
    uint32_t tab_index = app_active_tab(app);
    bool is_resolved = file_path_resolve(file_path, arena, &resolved_path) == FileResult::Ok;
    uint32_t document_index = is_resolved ? app_document_find(app, resolved_path) : INVALID_INDEX;
    if (!is_resolved) {
        status_line_set_message(app, MessageKind::Warning,
                                string_literal("the line was not gone to: its file was not found again"));
    }
    if (tab_index != INVALID_INDEX && document_index != INVALID_INDEX &&
        app->tabs[tab_index].document_index == document_index) {
        quick_open->has_target = true;
        quick_open->target_tab_index = tab_index;
        quick_open->target_document_index = document_index;
        quick_open->target_line = line;
        quick_open->target_column = column;
        session_drop_pending_positions(app, tab_index);
        app_request_frame(app);
    }
    arena_rewind(arena, used_size);
    return true;
}

// Brings the pattern, the place and the rows of tabs up to date with the text of the field. A key
// that acts on the rows comes in the frame of the text before it, ahead of the update.
static void quick_open_follow_field(App *app) {
    QuickOpen *quick_open = &app->quick_open;
    if (quick_open->field.text_generation != quick_open->text_generation) {
        app->is_draw_needed = true;
        quick_open->is_choice_waiting = false;
        if (quick_open_read_field(quick_open)) {
            quick_open->is_search_wanted = quick_open->pattern_size > 0;
            if (quick_open->has_job) job_request_cancel(app, quick_open->job_index);
            if (quick_open->is_pattern_too_long) {
                quick_open->row_count = 0;
                quick_open->row_offset_count = 0;
                quick_open->are_rows_matches = true;
                quick_open->file_count = 0;
                quick_open->matching_file_count = 0;
            }
        }
    }
    if (quick_open->pattern_size == 0 && !quick_open->is_pattern_too_long) quick_open_list_tabs(app);
}

static void quick_open_move_selected_row(App *app, int64_t step) {
    const QuickOpen *quick_open = &app->quick_open;
    if (quick_open->row_count == 0) return;
    int64_t row = clamp<int64_t>((int64_t)quick_open->selected_row + step, 0, (int64_t)quick_open->row_count - 1);
    quick_open_select_row(app, (uint32_t)row);
}

static void quick_open_copy_field(App *app, bool should_cut) {
    UiTextField *field = &app->quick_open.field;
    String text = ui_text_field_selected_text(field);
    if (text.size == 0) return;
    if (platform_write_clipboard_text(text) != ClipboardResult::Ok) {
        status_line_set_message(app, MessageKind::Error, string_literal("the clipboard did not take the text"));
    } else if (should_cut) {
        ui_text_field_insert_text(field, {});
    }
}

static void quick_open_paste_field(App *app) {
    QuickOpen *quick_open = &app->quick_open;
    uint64_t used_size = quick_open->arena.used_size;
    String text = {};
    ClipboardResult result = platform_read_clipboard_text(&quick_open->arena, &text);
    if (result == ClipboardResult::Ok) {
        ui_text_field_insert_text(&quick_open->field, text);
    } else if (result == ClipboardResult::TooLarge) {
        status_line_set_message(app, MessageKind::Warning,
                                string_literal("the clipboard holds too much text for a pattern"));
    } else if (result == ClipboardResult::Failed) {
        status_line_set_message(app, MessageKind::Error, string_literal("the clipboard could not be read"));
    }
    arena_rewind(&quick_open->arena, used_size);
}

bool quick_open_handle_key(App *app, const PlatformEvent *event) {
    QuickOpen *quick_open = &app->quick_open;
    if (!quick_open->is_open || app->focus != Focus::QuickOpen) return false;
    // The rows are of a project that an event before this one closed or left: the key is meant
    // for a popup that the update of this frame would have closed.
    if (!quick_open_has_project(app)) {
        quick_open_close(app, quick_open_focus_before(app));
        return true;
    }
    if (event->kind == PlatformEventKind::TextInput) {
        ui_text_field_insert_text(&quick_open->field, event->text);
        return true;
    }
    if (event->kind == PlatformEventKind::TextComposition) {
        ui_text_field_set_composition_of_event(&quick_open->field, event);
        return true;
    }
    if (event->kind != PlatformEventKind::KeyPress) return false;
    quick_open_follow_field(app);
    Key key = event->key;
    uint8_t modifiers = event->modifiers;
    int64_t page_row_count = maximum<uint32_t>(quick_open->visible_row_count, 1);
    const KeyBinding *binding = command_find_key_binding(key, modifiers);
    if (key == Key::Escape || (binding != nullptr && binding->command == Command::QuickOpen)) {
        quick_open_close(app, quick_open_focus_before(app));
    } else if (key == Key::Return) {
        status_line_dismiss_problem(app);
        if (quick_open_has_current_rows(quick_open)) {
            quick_open_choose_row(app, quick_open->selected_row);
        } else {
            quick_open->is_choice_waiting = !quick_open->is_pattern_too_long;
        }
    } else if ((key == Key::Up || key == Key::Down) && modifiers == 0) {
        quick_open_move_selected_row(app, key == Key::Up ? -1 : 1);
    } else if ((key == Key::Up || key == Key::Down) && modifiers == MODIFIER_COMMAND) {
        quick_open_move_selected_row(app, key == Key::Up ? -(int64_t)QUICK_OPEN_MATCH_LIMIT : QUICK_OPEN_MATCH_LIMIT);
    } else if ((key == Key::PageUp || key == Key::PageDown) && modifiers == 0) {
        quick_open_move_selected_row(app, key == Key::PageUp ? -page_row_count : page_row_count);
    } else if ((key == Key::X || key == Key::C) && modifiers == MODIFIER_COMMAND) {
        quick_open_copy_field(app, key == Key::X);
    } else if (key == Key::V && modifiers == MODIFIER_COMMAND) {
        quick_open_paste_field(app);
    } else {
        ui_text_field_handle_key(&quick_open->field, key, modifiers);
    }
    return true;
}

bool quick_open_handle_command(App *app, Command command) {
    QuickOpen *quick_open = &app->quick_open;
    if (command != Command::QuickOpen) return false;
    if (quick_open->is_open) {
        quick_open_close(app, quick_open_focus_before(app));
        return true;
    }
    if (app->question.is_open) return false;
    if (app->active_project_index == INVALID_INDEX) {
        status_line_set_message(app, MessageKind::Warning,
                                string_literal("quick open needs a project: add one first (Shift+Command+O)"));
        return false;
    }
    editing_end_composition(app);
    quick_open->is_open = true;
    quick_open->project_index = app->active_project_index;
    quick_open->project_generation = app->projects[app->active_project_index].generation;
    uint64_t text_generation = quick_open->field.text_generation;
    quick_open->field = {};
    quick_open->field.text_generation = text_generation + 1;
    quick_open_read_field(quick_open);
    quick_open->is_search_wanted = false;
    quick_open->is_choice_waiting = false;
    quick_open->row_count = 0;
    quick_open->row_offset_count = 0;
    quick_open->are_rows_matches = false;
    quick_open->selected_row = 0;
    quick_open->scroll_y = 0.0;
    quick_open->should_show_selected_row = false;
    quick_open_list_tabs(app);
    quick_open->focus_before = app->focus;
    app->focus = Focus::QuickOpen;
    app->is_draw_needed = true;
    return true;
}

// False when no job is free: the search stays wanted (app/job.h, job_allocate).
static bool quick_open_start_search(App *app) {
    QuickOpen *quick_open = &app->quick_open;
    uint32_t job_index = job_allocate(app, (uint8_t)QuickOpenJobKind::Search);
    if (job_index == INVALID_INDEX) return false;
    const ProjectFileIndex *index = project_files_lend_index(app, quick_open->project_index);
    if (index == nullptr) {
        job_discard(app, job_index);
        return false;
    }
    Job *job = &app->jobs.items[job_index];
    QuickOpenJobParameters *parameters = &job->quick_open_parameters;
    parameters->index = index;
    parameters->project_generation = quick_open->project_generation;
    memcpy(parameters->pattern, quick_open->pattern, quick_open->pattern_size);
    parameters->pattern_size = quick_open->pattern_size;
    job->project_index = quick_open->project_index;
    quick_open->has_job = true;
    quick_open->job_index = job_index;
    quick_open->is_search_wanted = false;
    quick_open->searched_index_generation = index->generation;
    job_start(app, job_index, JOB_LANE_NONE);
    return true;
}

static void quick_open_note_shown_tab(App *app) {
    QuickOpen *quick_open = &app->quick_open;
    uint32_t tab_index = app_active_tab(app);
    if (tab_index != INVALID_INDEX) {
        uint32_t document_index = app->tabs[tab_index].document_index;
        if (tab_index != quick_open->shown_tab_index || quick_open->tab_shown_documents[tab_index] != document_index) {
            quick_open->shown_sequence += 1;
            quick_open->tab_shown_sequences[tab_index] = quick_open->shown_sequence;
            quick_open->tab_shown_documents[tab_index] = document_index;
        }
    }
    quick_open->shown_tab_index = tab_index;
}

void quick_open_update(App *app) {
    QuickOpen *quick_open = &app->quick_open;
    quick_open_note_shown_tab(app);
    quick_open_update_target(app);
    if (!quick_open->is_open) return;
    if (!quick_open_has_project(app) || (app->focus != Focus::QuickOpen && app->focus != Focus::Question)) {
        quick_open_close(app, quick_open_focus_before(app));
        return;
    }
    quick_open_follow_field(app);
    if (quick_open->pattern_size == 0) return;
    const ProjectFileIndex *index = project_files_index(app, quick_open->project_index);
    if (index->generation != quick_open->searched_index_generation) quick_open->is_search_wanted = true;
    if (!quick_open->is_search_wanted || quick_open->has_job || index->generation == 0) return;
    quick_open_start_search(app);
}

void quick_open_execute_job(Job *job) {
    const QuickOpenJobParameters *parameters = &job->quick_open_parameters;
    QuickOpenJobResult *result = &job->quick_open_result;
    result->result = quick_open_search_index(parameters->index, {parameters->pattern, parameters->pattern_size}, &job->arena,
                                             &result->search, &job->control);
}

// The rows become the matches of a search. The selected row stays on its path when the rows
// before were found for the same pattern and the path is among the new ones.
static void quick_open_set_matches(App *app, const QuickOpenSearch *search, String pattern) {
    QuickOpen *quick_open = &app->quick_open;
    Arena *arena = &app->frame_arena;
    uint64_t used_size = arena->used_size;
    bool is_same_pattern = quick_open->are_rows_matches && quick_open->selected_row < quick_open->row_count &&
                           string_equals(pattern, {quick_open->row_pattern, quick_open->row_offset_count});
    String selected_path = {};
    if (is_same_pattern) selected_path = string_copy(row_path(quick_open, quick_open->selected_row), arena);
    uint32_t selected_row = selected_path.data != nullptr ? quick_open->selected_row : 0;
    uint32_t text_size = 0;
    for (uint32_t index = 0; index < search->match_count; index += 1) {
        const QuickOpenMatch *match = &search->matches[index];
        QuickOpenRow *row = &quick_open->rows[index];
        memcpy(quick_open->row_text + text_size, search->text + match->path_offset, match->path_size);
        row->path_offset = text_size;
        row->path_size = match->path_size;
        row->name_offset = match->name_offset;
        row->tab_index = INVALID_INDEX;
        text_size += match->path_size;
        if (selected_path.data != nullptr && string_equals(selected_path, row_path(quick_open, index))) selected_row = index;
    }
    if (pattern.size > 0 && search->match_count > 0) {
        memcpy(quick_open->row_offsets, search->offsets, (uint64_t)search->match_count * pattern.size * sizeof(uint32_t));
    }
    memcpy(quick_open->row_pattern, pattern.data, pattern.size);
    quick_open->row_count = search->match_count;
    quick_open->row_offset_count = (uint32_t)pattern.size;
    quick_open->are_rows_matches = true;
    quick_open->file_count = search->file_count;
    quick_open->matching_file_count = search->matching_file_count;
    quick_open->is_ignored = search->is_ignored;
    quick_open_select_row(app, search->match_count > 0 ? minimum(selected_row, search->match_count - 1) : 0);
    arena_rewind(arena, used_size);
    if (quick_open->is_choice_waiting) {
        quick_open->is_choice_waiting = false;
        quick_open_choose_row(app, quick_open->selected_row);
    }
}

void quick_open_handle_job(App *app, uint32_t job_index) {
    QuickOpen *quick_open = &app->quick_open;
    const Job *job = &app->jobs.items[job_index];
    const QuickOpenJobParameters *parameters = &job->quick_open_parameters;
    const QuickOpenJobResult *result = &job->quick_open_result;
    project_files_return_index(app, parameters->index);
    ASSERT(quick_open->has_job && quick_open->job_index == job_index);
    quick_open->has_job = false;
    if (app->is_closing || !quick_open->is_open || !quick_open_has_project(app)) return;
    // Text that came in this frame is in the field already: what was found for the text before it
    // is not shown, and a Return before it does not open a row of it.
    quick_open_follow_field(app);
    String pattern = {parameters->pattern, parameters->pattern_size};
    bool is_wanted = quick_open->project_index == job->project_index &&
                     quick_open->project_generation == parameters->project_generation &&
                     string_equals(pattern, {quick_open->pattern, quick_open->pattern_size});
    if (!is_wanted) return;
    if (result->result == QuickOpenSearchResult::Done) {
        quick_open_set_matches(app, &result->search, pattern);
    } else if (result->result == QuickOpenSearchResult::ArenaFull) {
        quick_open->is_choice_waiting = false;
        status_line_set_message(app, MessageKind::Error,
                                string_literal("cannot search the files: not enough memory is set aside for it"));
    } else {
        // Cancelled for a pattern that the text has come back to since.
        quick_open->is_search_wanted = true;
    }
}

static uint32_t cluster_drawn_cell_count(Cluster cluster) {
    return cluster.kind == ClusterKind::TabCharacter ? 1 : cluster.cell_count;
}

// Draws `text`, which begins `text_offset` bytes into the path of a row, as one row of cells and
// returns the cells used. The clusters that hold one of the `offsets` of the path are emphasized.
static uint32_t row_draw_text(App *app, float x, float y, String text, uint64_t text_offset, const uint32_t *offsets,
                              uint32_t offset_count, ThemeColor color) {
    Ui *ui = &app->ui;
    uint32_t offset_index = 0;
    uint32_t cell = 0;
    uint64_t offset = 0;
    while (offset < text.size) {
        uint64_t run_start = offset;
        uint32_t run_cell_count = 0;
        bool is_run_emphasized = false;
        while (offset < text.size) {
            Cluster cluster = cluster_next(text.data + offset, text.size - offset);
            while (offset_index < offset_count && offsets[offset_index] < text_offset + offset) offset_index += 1;
            bool is_emphasized = offset_index < offset_count && offsets[offset_index] < text_offset + offset + cluster.size;
            if (offset > run_start && is_emphasized != is_run_emphasized) break;
            is_run_emphasized = is_emphasized;
            run_cell_count += cluster_drawn_cell_count(cluster);
            offset += cluster.size;
        }
        ui_text(ui, x + (float)cell * ui->metrics.cell_width, y, string_slice(text, run_start, offset),
                is_run_emphasized ? ThemeColor::AccentText : color, is_run_emphasized ? FontStyle::Bold : FontStyle::Regular,
                run_cell_count);
        cell += run_cell_count;
    }
    return cell;
}

// The offset at which the longest start of `text` ends that has at most `cell_limit` cells.
static uint64_t text_start_within(String text, uint32_t cell_limit) {
    uint32_t cell = 0;
    uint64_t offset = 0;
    while (offset < text.size) {
        Cluster cluster = cluster_next(text.data + offset, text.size - offset);
        uint32_t cell_count = cluster_drawn_cell_count(cluster);
        if (cell_count > cell_limit - cell) break;
        cell += cell_count;
        offset += cluster.size;
    }
    return offset;
}

// The offset at which the longest end of `text` begins that has at most `cell_limit` cells, of the
// clusters of the whole text. `text_cells` is text_cell_count(text).
static uint64_t text_end_within(String text, uint32_t text_cells, uint32_t cell_limit) {
    uint32_t cell = text_cells;
    uint64_t offset = 0;
    while (offset < text.size && cell > cell_limit) {
        Cluster cluster = cluster_next(text.data + offset, text.size - offset);
        cell -= minimum(cluster_drawn_cell_count(cluster), cell);
        offset += cluster.size;
    }
    return offset;
}

// One row in `cell_limit` cells: the file name, two cells, the directory. A name that has no room
// ends in "…"; a directory that has no room begins with "…", so that the name is always whole
// when it can be.
static void quick_open_draw_row(App *app, uint32_t row_index, float x, float y, uint32_t cell_limit) {
    const QuickOpen *quick_open = &app->quick_open;
    Ui *ui = &app->ui;
    float cell_width = ui->metrics.cell_width;
    const QuickOpenRow *row = &quick_open->rows[row_index];
    String path = row_path(quick_open, row_index);
    String name = string_slice(path, row->name_offset, path.size);
    String directory = string_slice(path, 0, row->name_offset > 0 ? row->name_offset - 1u : 0);
    const uint32_t *offsets = quick_open->row_offsets + (uint64_t)row_index * quick_open->row_offset_count;
    uint32_t offset_count = quick_open->row_offset_count;
    String ellipsis = string_literal("\xE2\x80\xA6");
    if (cell_limit == 0) return;

    uint32_t name_cells = text_cell_count(name);
    if (name_cells > cell_limit) {
        uint64_t cut_offset = text_start_within(name, cell_limit - 1);
        uint32_t cell = row_draw_text(app, x, y, string_slice(name, 0, cut_offset), row->name_offset, offsets, offset_count,
                                      ThemeColor::Text);
        ui_text(ui, x + (float)cell * cell_width, y, ellipsis, ThemeColor::Text, FontStyle::Regular, 1);
        return;
    }
    row_draw_text(app, x, y, name, row->name_offset, offsets, offset_count, ThemeColor::Text);
    uint32_t directory_cell_limit = cell_limit - name_cells > 2 ? cell_limit - name_cells - 2 : 0;
    if (directory.size == 0 || directory_cell_limit < 2) return;
    float directory_x = x + (float)(name_cells + 2) * cell_width;
    uint32_t directory_cells = text_cell_count(directory);
    uint64_t start_offset = 0;
    if (directory_cells > directory_cell_limit) {
        start_offset = text_end_within(directory, directory_cells, directory_cell_limit - 1);
        ui_text(ui, directory_x, y, ellipsis, ThemeColor::TextDim, FontStyle::Regular, 1);
        directory_x += cell_width;
    }
    row_draw_text(app, directory_x, y, string_slice(directory, start_offset, directory.size), start_offset, offsets,
                  offset_count, ThemeColor::TextDim);
}

// "48,210": digits in groups of three.
static void append_grouped_number(StringBuilder *text, uint64_t value) {
    uint8_t digits[32];
    uint32_t digit_count = 0;
    do {
        digits[digit_count] = (uint8_t)('0' + value % 10);
        digit_count += 1;
        value /= 10;
    } while (value > 0);
    for (uint32_t index = digit_count; index > 0; index -= 1) {
        string_builder_append_byte(text, digits[index - 1]);
        if (index > 1 && (index - 1) % 3 == 0) string_builder_append_byte(text, ',');
    }
}

static QuickOpenNote quick_open_note(const App *app) {
    const QuickOpen *quick_open = &app->quick_open;
    const ProjectFileIndex *index = project_files_index(app, quick_open->project_index);
    if (quick_open->is_pattern_too_long) return QuickOpenNote::PatternTooLong;
    if (index->generation == 0 || !index->is_complete) return QuickOpenNote::ListingFiles;
    if (quick_open->pattern_size == 0) return QuickOpenNote::None;
    return quick_open_has_current_rows(quick_open) ? QuickOpenNote::Count : QuickOpenNote::Searching;
}

static void quick_open_append_note(const QuickOpen *quick_open, StringBuilder *text) {
    if (quick_open->note == QuickOpenNote::ListingFiles) {
        string_builder_append(text, string_literal("listing files"));
    } else if (quick_open->note == QuickOpenNote::Searching) {
        string_builder_append(text, string_literal("searching"));
    } else if (quick_open->note == QuickOpenNote::Count) {
        append_grouped_number(text, quick_open->matching_file_count);
        string_builder_append(text, string_literal(" of "));
        append_grouped_number(text, quick_open->file_count);
        string_builder_append(text, quick_open->is_ignored ? string_literal(" ignored") : string_literal(""));
        string_builder_append(text, quick_open->file_count == 1 ? string_literal(" file") : string_literal(" files"));
    }
}

void quick_open_draw(App *app, Rectangle rectangle) {
    QuickOpen *quick_open = &app->quick_open;
    if (!quick_open->is_open) return;
    Ui *ui = &app->ui;
    const UiMetrics *metrics = &ui->metrics;
    float frame_width = 2.0f * (metrics->border + metrics->padding_x);
    float gap = floorf(metrics->row_height / 2.0f);
    float room_cell_count = floorf((rectangle.width - frame_width) / metrics->cell_width);
    uint32_t cell_count = (uint32_t)clamp(room_cell_count, 1.0f, (float)QUICK_OPEN_CELL_LIMIT);
    // The rows that have room below the title strip, under the field.
    float room_height = rectangle.height - app->layout.title_strip.height - 2.0f * (metrics->border + gap);
    float room_row_count = floorf(room_height / metrics->row_height) - 1.0f;
    uint32_t visible_row_limit = (uint32_t)clamp(room_row_count, 0.0f, (float)QUICK_OPEN_VISIBLE_ROW_LIMIT);
    // The place of the popup with all the rows it can have: the field stays where it is while the
    // rows come and go.
    Rectangle full = app_popup_rectangle(app, cell_count, visible_row_limit + 1);
    float x = full.x;
    float y = full.y;
    float width = full.width;
    float field_y = y + metrics->border + gap;
    float list_y = field_y + metrics->row_height + gap;

    // A row that says why there are none stands in for the rows.
    bool has_notice = quick_open->is_pattern_too_long || (quick_open->row_count == 0 && quick_open->pattern_size > 0 &&
                                                          quick_open_has_current_rows(quick_open));
    uint32_t visible_row_count = minimum(has_notice ? 1u : quick_open->row_count, visible_row_limit);
    quick_open->visible_row_count = visible_row_count;
    float list_height = (float)visible_row_count * metrics->row_height;
    float height = list_y + list_height + metrics->border - y;
    Rectangle popup = {x, y, width, minimum(height, full.height)};

    bool was_pressed_outside = ui_popup_begin(ui, ui_id(string_literal("quick open"), 0), popup);
    uint8_t note_bytes[64];
    StringBuilder note_text = {note_bytes, 0, sizeof(note_bytes), false};
    quick_open->note = quick_open_note(app);
    quick_open_append_note(quick_open, &note_text);
    uint32_t note_cell_count = (uint32_t)note_text.size;
    float inner_x = x + metrics->border + metrics->padding_x;
    float inner_width = width - frame_width;
    // The field keeps its width whatever stands beside it; a narrow popup has the field alone.
    uint32_t reserved_cell_count = cell_count >= NOTE_CELL_COUNT + FIELD_CELL_COUNT_MINIMUM ? NOTE_CELL_COUNT : 0;
    Rectangle field = {inner_x, field_y, inner_width - (float)reserved_cell_count * metrics->cell_width,
                       metrics->row_height};
    ui_text_field(ui, ui_id(string_literal("quick open field"), 0), field, &quick_open->field,
                  app->focus == Focus::QuickOpen, string_literal("open a file by a part of its path"));
    if (note_cell_count > 0 && note_cell_count < reserved_cell_count) {
        ui_text(ui, field.x + field.width + metrics->cell_width, field_y + metrics->padding_y,
                string_builder_string(&note_text), ThemeColor::TextDim, FontStyle::Regular, note_cell_count);
    }

    bool has_scrollbar = !has_notice && quick_open->row_count > visible_row_count && visible_row_count > 0;
    float scrollbar_width = has_scrollbar ? floorf(1.5f * metrics->cell_width) : 0.0f;
    Rectangle list = {x + metrics->border, list_y, width - 2.0f * metrics->border - scrollbar_width, list_height};
    uint32_t row_cell_count = cell_count > 2 && has_scrollbar ? cell_count - 2 : cell_count;
    uint32_t chosen_row = INVALID_INDEX;
    if (has_notice && visible_row_count > 0) {
        bool is_too_long = quick_open->is_pattern_too_long;
        app_draw_text(app, inner_x, list_y + metrics->padding_y,
                      is_too_long ? string_literal("the pattern is too long") : string_literal("no file matches"),
                      is_too_long ? ThemeColor::WarningText : ThemeColor::TextDim, FontStyle::Regular, cell_count);
    } else if (visible_row_count > 0) {
        uint64_t list_id = ui_id(string_literal("quick open rows"), 0);
        ui_item(ui, list_id, list, true);
        float delta_x = 0.0f;
        float delta_y = 0.0f;
        if (ui_item_scroll(ui, list_id, &delta_x, &delta_y)) quick_open->scroll_y -= (double)delta_y;
        if (quick_open->should_show_selected_row) {
            double row_y = (double)quick_open->selected_row * (double)metrics->row_height;
            quick_open->scroll_y =
                clamp(quick_open->scroll_y, row_y + (double)metrics->row_height - (double)list_height, row_y);
        }
        UiListLayout layout = ui_list_layout(ui, list, quick_open->row_count, &quick_open->scroll_y);
        if (has_scrollbar) {
            double scroll_limit = (double)(quick_open->row_count - visible_row_count) * (double)metrics->row_height;
            double scroll_fraction = quick_open->scroll_y / scroll_limit;
            double visible_fraction = (double)visible_row_count / (double)quick_open->row_count;
            Rectangle track = {list.x + list.width, list_y, scrollbar_width, list_height};
            if (ui_scrollbar(ui, ui_id(string_literal("quick open scrollbar"), 0), track, visible_fraction,
                             &scroll_fraction)) {
                quick_open->scroll_y = scroll_fraction * scroll_limit;
                layout = ui_list_layout(ui, list, quick_open->row_count, &quick_open->scroll_y);
            }
        }
        draw_list_push_clip(ui->draw_list, list);
        for (uint32_t index = 0; index < layout.row_count; index += 1) {
            uint32_t row_index = (uint32_t)layout.first_row + index;
            Rectangle row = {list.x, layout.first_row_y + (float)index * metrics->row_height, list.width,
                             metrics->row_height};
            UiItemState state = ui_list_row(ui, ui_id(string_literal("quick open row"), row_index), row,
                                            row_index == quick_open->selected_row);
            if (state.was_activated) chosen_row = row_index;
            quick_open_draw_row(app, row_index, inner_x, row.y + metrics->padding_y, row_cell_count);
        }
        draw_list_pop_clip(ui->draw_list);
    }
    quick_open->should_show_selected_row = false;
    ui_popup_end(ui);

    // Applied when the popup is drawn: both change what it shows.
    if (chosen_row != INVALID_INDEX) {
        quick_open_choose_row(app, chosen_row);
    } else if (was_pressed_outside) {
        quick_open_close(app, quick_open_focus_before(app));
    }
}
