#pragma once

#include <sys/stat.h>
#include <unistd.h>

#include "app/session.h"
#include "app_test_helpers.h"

// What the tests of the session share: the session file as the next start would read it, and the
// state of the application as a model that is made without the functions of the session.

static inline String session_file() {
    return test_user_path(&files, "state/session");
}

// The session file, parsed; false when there is none or it cannot be used.
static inline bool session_read(SessionContent *content) {
    *content = {};
    String text = test_file_bytes(&files, session_file());
    uint32_t left_out_block_count = 0;
    if (text.data == nullptr) return false;
    return session_content_parse(text, &files.arena, content, &left_out_block_count) == SessionParseResult::Ok &&
           left_out_block_count == 0;
}

// Lets the delay of a write pass and runs the write that is due then.
static inline void session_pass_delay() {
    app.headless_time_nanoseconds += SESSION_WRITE_DELAY_NANOSECONDS;
    app_run_frame(&app, nullptr, 0);
    app_run_until_idle(&app);
}

static inline String make_directory(const char *name) {
    String path = test_path(&files, name);
    CHECK(mkdir(test_c_string(path), 0755) == 0);
    String resolved = {};
    CHECK(file_path_resolve(path, &files.arena, &resolved) == FileResult::Ok);
    return resolved;
}

static inline String make_file(String directory, const char *name, String content) {
    String path = join(directory, name);
    CHECK(test_file_write(path, content));
    return path;
}

// `line_count` lines "<name> line <n>" of text.
static inline String make_lines(const char *name, uint32_t line_count) {
    StringBuilder text = string_builder_create((uint64_t)line_count * 64 + 1, &files.arena);
    for (uint32_t line = 0; line < line_count; line += 1) {
        string_builder_append(&text, string_from_c_string(name));
        string_builder_append(&text, string_literal(" line "));
        string_builder_append_uint64(&text, line);
        string_builder_append_byte(&text, '\n');
    }
    return string_builder_string(&text);
}

// Line and byte in the line of an offset, counted in the bytes of the document.
static inline void model_place(String bytes, uint64_t offset, uint64_t *line, uint64_t *line_offset) {
    *line = 0;
    uint64_t line_start = 0;
    for (uint64_t index = 0; index < offset && index < bytes.size; index += 1) {
        if (bytes.data[index] != '\n') continue;
        *line += 1;
        line_start = index + 1;
    }
    *line_offset = minimum(offset, bytes.size) - line_start;
}

// When not empty: every document is this block of whole lines, repeated, and too large to copy.
static String model_repeated_block;

static inline void model_place_in_document(const Document *document, uint64_t offset, uint64_t *line,
                                           uint64_t *line_offset) {
    uint64_t used_size = files.arena.used_size;
    if (model_repeated_block.size == 0) {
        model_place(document_bytes(document, &files.arena), offset, line, line_offset);
    } else {
        offset = minimum(offset, document->size);
        model_place(model_repeated_block, offset % model_repeated_block.size, line, line_offset);
        *line += offset / model_repeated_block.size * test_newline_count(model_repeated_block);
    }
    arena_rewind(&files.arena, used_size);
}

// The positions of a loaded tab's view, from the bytes of its document.
static inline SessionPositions model_positions(uint32_t tab_index) {
    const Tab *tab = &app.tabs[tab_index];
    const Document *document = &app.documents[tab->document_index].document;
    SessionPositions positions = {};
    const View *view = &tab->view;
    CHECK(view->selections.count <= SESSION_SELECTION_LIMIT);
    positions.selection_count = (uint32_t)view->selections.count;
    positions.main_selection_index = view->main_selection_index;
    for (uint32_t index = 0; index < positions.selection_count; index += 1) {
        SessionSelection *selection = &positions.selections[index];
        model_place_in_document(document, view->selections.items[index].anchor_offset, &selection->anchor_line,
                                &selection->anchor_line_offset);
        model_place_in_document(document, view->selections.items[index].caret_offset, &selection->caret_line,
                                &selection->caret_line_offset);
    }
    model_place_in_document(document, view->scroll.top_offset, &positions.top_line, &positions.top_line_offset);
    positions.top_row_fraction = view->scroll.top_row_fraction;
    positions.first_cell = view->scroll.first_cell;
    return positions;
}

static inline bool positions_equal(const SessionPositions *a, const SessionPositions *b) {
    if (a->selection_count != b->selection_count || a->main_selection_index != b->main_selection_index) return false;
    if (a->top_line != b->top_line || a->top_line_offset != b->top_line_offset) return false;
    if (a->top_row_fraction != b->top_row_fraction || a->first_cell != b->first_cell) return false;
    return memcmp(a->selections, b->selections, sizeof(SessionSelection) * a->selection_count) == 0;
}

// The application as the session should describe it: every project in the order of the buttons,
// every tab with a file in the order of the tabs, the positions of every loaded tab.
struct ModelTab {
    String path;
    bool is_active;
    bool is_preview;
    bool has_positions;
    SessionPositions positions;
};

struct ModelProject {
    String path;
    bool is_active;
    uint32_t first_tab;
    uint32_t tab_count;
};

struct Model {
    float chosen_font_size;
    bool should_wrap_lines;
    bool is_side_panel_visible;
    uint32_t side_panel_cell_count;
    ModelProject projects[APP_PROJECT_LIMIT];
    uint32_t project_count;
    ModelTab *tabs;
    uint32_t tab_count;
};

static inline void model_take(Model *model) {
    *model = {};
    model->tabs = arena_allocate_array<ModelTab>(&files.arena, APP_TAB_LIMIT);
    CHECK(model->tabs != nullptr);
    model->chosen_font_size = app.chosen_font_size;
    model->should_wrap_lines = app.settings.should_wrap_lines;
    model->is_side_panel_visible = app.is_side_panel_visible;
    model->side_panel_cell_count = app.side_panel_cell_count;
    for (uint32_t position = 0; position < app.project_count; position += 1) {
        uint32_t project_index = app.project_order[position];
        const Project *project = &app.projects[project_index];
        ModelProject *model_project = &model->projects[model->project_count];
        model->project_count += 1;
        model_project->path = string_copy(project_path(&app, project_index), &files.arena);
        model_project->is_active = project_index == app.active_project_index;
        model_project->first_tab = model->tab_count;
        for (uint32_t tab_position = 0; tab_position < project->tab_count; tab_position += 1) {
            uint32_t tab_index = project->tab_indices[tab_position];
            const AppDocument *entry = &app.documents[app.tabs[tab_index].document_index];
            if (entry->path_size == 0) continue;
            ModelTab *tab = &model->tabs[model->tab_count];
            model->tab_count += 1;
            model_project->tab_count += 1;
            tab->path = string_copy({entry->path, entry->path_size}, &files.arena);
            tab->is_active = tab_position == project->active_tab_position;
            tab->is_preview = app.tabs[tab_index].is_preview;
            tab->has_positions = entry->is_loaded;
            if (entry->is_loaded) tab->positions = model_positions(tab_index);
        }
    }
}

static inline void positions_print(const char *name, const SessionPositions *positions) {
    fprintf(stderr, "  %s: top %llu+%llu fraction %g first cell %g, %u selections, main %u:", name,
            (unsigned long long)positions->top_line, (unsigned long long)positions->top_line_offset,
            (double)positions->top_row_fraction, (double)positions->first_cell, positions->selection_count,
            positions->main_selection_index);
    for (uint32_t index = 0; index < positions->selection_count; index += 1) {
        const SessionSelection *selection = &positions->selections[index];
        fprintf(stderr, " %llu+%llu..%llu+%llu", (unsigned long long)selection->anchor_line,
                (unsigned long long)selection->anchor_line_offset, (unsigned long long)selection->caret_line,
                (unsigned long long)selection->caret_line_offset);
    }
    fprintf(stderr, "\n");
}

// Says where two models differ, for a test that found them different.
static inline void models_print_difference(const Model *a, const Model *b) {
    fprintf(stderr, "font size %g %g, wrap %d %d, side panel %d %d, %u %u cells, %u %u projects, %u %u tabs\n",
            (double)a->chosen_font_size, (double)b->chosen_font_size, a->should_wrap_lines, b->should_wrap_lines,
            a->is_side_panel_visible, b->is_side_panel_visible, a->side_panel_cell_count, b->side_panel_cell_count,
            a->project_count, b->project_count, a->tab_count, b->tab_count);
    for (uint32_t index = 0; index < a->project_count && index < b->project_count; index += 1) {
        const ModelProject *first = &a->projects[index];
        const ModelProject *second = &b->projects[index];
        if (string_equals(first->path, second->path) && first->is_active == second->is_active &&
            first->tab_count == second->tab_count) {
            continue;
        }
        fprintf(stderr, "project %u: %.*s active %d, %u tabs; %.*s active %d, %u tabs\n", index, (int)first->path.size,
                (const char *)first->path.data, first->is_active, first->tab_count, (int)second->path.size,
                (const char *)second->path.data, second->is_active, second->tab_count);
    }
    for (uint32_t index = 0; index < a->tab_count && index < b->tab_count; index += 1) {
        const ModelTab *first = &a->tabs[index];
        const ModelTab *second = &b->tabs[index];
        bool is_equal = string_equals(first->path, second->path) && first->is_active == second->is_active &&
                        first->is_preview == second->is_preview && first->has_positions == second->has_positions &&
                        positions_equal(&first->positions, &second->positions);
        if (is_equal) continue;
        fprintf(stderr, "tab %u: %.*s active %d preview %d; %.*s active %d preview %d\n", index, (int)first->path.size,
                (const char *)first->path.data, first->is_active, first->is_preview, (int)second->path.size,
                (const char *)second->path.data, second->is_active, second->is_preview);
        positions_print("first ", &first->positions);
        positions_print("second", &second->positions);
    }
}

static inline bool models_equal(const Model *a, const Model *b) {
    bool is_equal = a->chosen_font_size == b->chosen_font_size && a->should_wrap_lines == b->should_wrap_lines &&
                    a->is_side_panel_visible == b->is_side_panel_visible &&
                    a->side_panel_cell_count == b->side_panel_cell_count && a->project_count == b->project_count &&
                    a->tab_count == b->tab_count;
    for (uint32_t index = 0; index < a->project_count && is_equal; index += 1) {
        const ModelProject *first = &a->projects[index];
        const ModelProject *second = &b->projects[index];
        is_equal = string_equals(first->path, second->path) && first->is_active == second->is_active &&
                   first->first_tab == second->first_tab && first->tab_count == second->tab_count;
    }
    for (uint32_t index = 0; index < a->tab_count && is_equal; index += 1) {
        const ModelTab *first = &a->tabs[index];
        const ModelTab *second = &b->tabs[index];
        is_equal = string_equals(first->path, second->path) && first->is_active == second->is_active &&
                   first->is_preview == second->is_preview && first->has_positions == second->has_positions &&
                   (!first->has_positions || positions_equal(&first->positions, &second->positions));
    }
    return is_equal;
}

// True when the session file describes the model: the oracle of every write.
static inline bool session_file_is(const Model *model) {
    SessionContent content = {};
    if (!session_read(&content)) return false;
    bool is_equal = content.chosen_font_size == model->chosen_font_size && content.has_side_panel &&
                    content.is_side_panel_visible == model->is_side_panel_visible &&
                    content.side_panel_cell_count == model->side_panel_cell_count &&
                    content.project_count == model->project_count && content.tab_count == model->tab_count;
    for (uint32_t index = 0; index < model->project_count && is_equal; index += 1) {
        const ModelProject *project = &model->projects[index];
        const SessionProject *kept = &content.projects[index];
        is_equal = string_equals(project->path, kept->path) && project->is_active == kept->is_active &&
                   project->first_tab == kept->first_tab && project->tab_count == kept->tab_count;
    }
    for (uint32_t index = 0; index < model->tab_count && is_equal; index += 1) {
        const ModelTab *tab = &model->tabs[index];
        const SessionTab *kept = &content.tabs[index];
        is_equal =
            string_equals(tab->path, kept->path) && tab->is_active == kept->is_active && tab->is_preview == kept->is_preview;
    }
    return is_equal;
}

static SessionProject wanted_projects[SESSION_PROJECT_LIMIT];
static SessionTab wanted_tabs[SESSION_TAB_LIMIT];
static SessionContent wanted;

// A session that a test makes up: wanted_write makes it what the last run left.
static inline void wanted_begin() {
    memset((void *)wanted_projects, 0, sizeof(wanted_projects));
    memset((void *)wanted_tabs, 0, sizeof(wanted_tabs));
    wanted = {};
    wanted.projects = wanted_projects;
    wanted.tabs = wanted_tabs;
    wanted.has_side_panel = true;
    wanted.is_side_panel_visible = true;
    wanted.side_panel_cell_count = SIDE_PANEL_CELL_COUNT_DEFAULT;
}

static inline SessionProject *wanted_add_project(String path) {
    SessionProject *project = &wanted_projects[wanted.project_count];
    wanted.project_count += 1;
    project->path = path;
    project->first_tab = wanted.tab_count;
    return project;
}

// A tab of the project added last.
static inline SessionTab *wanted_add_tab(String path) {
    SessionTab *tab = &wanted_tabs[wanted.tab_count];
    wanted.tab_count += 1;
    wanted_projects[wanted.project_count - 1].tab_count += 1;
    tab->path = path;
    return tab;
}

static inline void wanted_set_caret(SessionTab *tab, uint64_t line, uint64_t line_offset) {
    tab->positions.selection_count = 1;
    tab->positions.selections[0] = {line, line_offset, line, line_offset};
    tab->positions.top_line = line;
}

static inline void write_session_text(String text) {
    mkdir(test_c_string(test_user_path(&files, "state")), 0700);
    CHECK(test_file_write(session_file(), text));
}

// Makes the session file say `wanted`, as the only thing the last run left.
static inline void wanted_write() {
    app_forget_last_run();
    String text = {};
    uint32_t left_out_tab_count = 0;
    CHECK(session_content_format(&wanted, SESSION_FILE_SIZE_LIMIT, &files.arena, &text, &left_out_tab_count));
    CHECK(left_out_tab_count == 0);
    write_session_text(text);
}

static inline bool text_matches_naming(String text, String expected, const String *paths, uint32_t path_count) {
    String placeholder = string_literal("<name>");
    uint64_t offset = string_find(expected, placeholder, 0);
    if (offset == INVALID_OFFSET) return string_equals(text, expected);
    if (text.size < offset || !string_equals({text.data, offset}, {expected.data, offset})) return false;
    String text_rest = {text.data + offset, text.size - offset};
    String expected_rest = {expected.data + offset + placeholder.size, expected.size - offset - placeholder.size};
    for (uint32_t index = 0; index < path_count; index += 1) {
        String name = path_file_name(paths[index]);
        if (text_rest.size < name.size || !string_equals({text_rest.data, name.size}, name)) continue;
        if (text_matches_naming({text_rest.data + name.size, text_rest.size - name.size}, expected_rest, paths, path_count))
            return true;
    }
    return false;
}

// The message of the status line is `expected`, which has "<name>" where the message names a file:
// there stands the file name of one of `paths`. Which file a restore finds first is a matter of
// the order in which it opens tabs and in which loads end.
static inline bool message_is_naming(const char *expected, const String *paths, uint32_t path_count) {
    String message = status_line_message(&app);
    bool is_expected = text_matches_naming(message, string_from_c_string(expected), paths, path_count);
    if (!is_expected) {
        fprintf(stderr, "the status line says: %.*s\n   and not, for a file of %u: %s\n", (int)message.size,
                (const char *)message.data, path_count, expected);
    }
    return is_expected;
}

static inline uint32_t project_tab_count(uint32_t position) {
    return app.projects[app.project_order[position]].tab_count;
}

static inline const Tab *tab_at(uint32_t project_position, uint32_t tab_position) {
    return &app.tabs[app.projects[app.project_order[project_position]].tab_indices[tab_position]];
}

static inline String tab_path(uint32_t project_position, uint32_t tab_position) {
    return app_document_path(&app, tab_at(project_position, tab_position)->document_index);
}
