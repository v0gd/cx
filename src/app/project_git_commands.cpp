#include <math.h>

#include "app/app.h"
#include "app/project_git_internal.h"

bool project_git_tab_shows_ghost_rows(const App *app, uint32_t tab_index) {
    const ProjectGitTab *tab_git = &app->tabs[tab_index].git;
    return tab_git->has_ghost_rows_choice ? tab_git->should_show_ghost_rows : app->settings.should_show_ghost_rows;
}

static void project_git_report(App *app, uint32_t tab_index, MessageKind kind, String text) {
    StringBuilder message = status_line_begin_message(app, kind);
    status_line_append_path(&message, app_document_name(app, app->tabs[tab_index].document_index));
    string_builder_append(&message, text);
    status_line_end_message(app, &message);
}

static bool project_git_toggle_ghost_rows(App *app, uint32_t tab_index) {
    ProjectGitTab *tab_git = &app->tabs[tab_index].git;
    bool should_show = !project_git_tab_shows_ghost_rows(app, tab_index);
    tab_git->has_ghost_rows_choice = true;
    tab_git->should_show_ghost_rows = should_show;
    project_git_report(app, tab_index, MessageKind::Information,
                       should_show ? string_literal(": removed lines are shown as ghost rows")
                                   : string_literal(": removed lines are only marked in the gutter"));
    app->is_draw_needed = true;
    return true;
}

// The line the caret goes to for a hunk: its first document line, and for lines removed at the
// end of the document the last line.
static uint64_t project_git_hunk_line(const DiffHunk *hunk, uint64_t line_count) {
    return minimum(hunk->document_first_line, line_count - 1);
}

// The first hunk whose document_first_line is at least `line`; the count when there is none.
static uint64_t project_git_find_hunk(const DocumentDiff *diff, uint64_t line) {
    uint64_t first = 0;
    uint64_t count = diff->hunks.count;
    while (count > 0) {
        uint64_t half = count / 2;
        if (diff->hunks.items[first + half].document_first_line < line) {
            first += half + 1;
            count -= half + 1;
        } else {
            count = half;
        }
    }
    return first;
}

// Puts the caret on `line` and the row of the line a third of the viewport below its top.
static void project_git_show_line(App *app, uint32_t tab_index, uint64_t line) {
    Tab *tab = &app->tabs[tab_index];
    AppDocument *entry = &app->documents[tab->document_index];
    Document *document = &entry->document;
    View *view = &tab->view;
    uint64_t offset = document_line_range(document, line).start_offset;
    view_select_range(view, document, offset, offset);

    Settings settings = app->settings;
    settings.should_show_ghost_rows = project_git_tab_shows_ghost_rows(app, tab_index);
    EditorArea area = {};
    area.view = view;
    area.document = document;
    area.diff_base = project_git_tab_diff_base(app, tab_index);
    area.diff = &tab->diff;
    area.settings = &settings;
    EditorAreaGeometry geometry =
        editor_area_geometry(&app->ui.metrics, app->layout.editor_area, document_line_count(document), &settings);
    Layout layout = editor_area_layout(&area, &geometry);
    view->scroll.top_offset = offset;
    view->scroll.top_ghost_offset = 0;
    view->scroll.is_top_ghost = false;
    view->scroll.top_row_fraction = 0.0f;
    view->scroll.first_cell = 0.0f;
    // Ghost rows of the hunk stand above the line and come into the third above it.
    view_scroll_by(view, &layout, -floorf((float)geometry.viewport_row_count / 3.0f), 0.0f, geometry.viewport_row_count,
                   geometry.viewport_cell_count);
    tab->should_scroll_to_caret = false;
    app->caret_blink_start_nanoseconds = app_time_nanoseconds(app);
    app->is_draw_needed = true;
}

static bool project_git_go_to_hunk(App *app, uint32_t tab_index, bool is_forward) {
    Tab *tab = &app->tabs[tab_index];
    const AppDocument *entry = &app->documents[tab->document_index];
    const Document *document = &entry->document;
    DocumentDiff *diff = &tab->diff;
    if (app->editing.unfinished_tab_index == tab_index) return false;
    editing_end_composition(app);
    view_follow_document(&tab->view, document);
    if (diff->base_kind != DiffBaseKind::None) document_diff_follow(diff, document);
    if (diff->base_kind == DiffBaseKind::None || !diff->has_hunks) {
        project_git_report(app, tab_index, MessageKind::Information,
                           diff->base_kind == DiffBaseKind::None ? string_literal(" is not compared with a base: no hunks")
                                                                 : string_literal(" is being compared: no hunks yet"));
        return false;
    }
    if (diff->hunks.count == 0) {
        project_git_report(app, tab_index, MessageKind::Information,
                           string_literal(" does not differ from the base: no hunks"));
        return false;
    }
    uint64_t line_count = document_line_count(document);
    const Selection *selection = &tab->view.selections.items[tab->view.main_selection_index];
    uint64_t caret_line = document_line_at_offset(document, selection->caret_offset);
    uint64_t hunk_index = 0;
    bool has_wrapped = false;
    if (is_forward) {
        hunk_index = project_git_find_hunk(diff, caret_line + 1);
        has_wrapped = hunk_index == diff->hunks.count ||
                      project_git_hunk_line(&diff->hunks.items[hunk_index], line_count) <= caret_line;
        if (has_wrapped) hunk_index = 0;
    } else {
        hunk_index = project_git_find_hunk(diff, caret_line);
        has_wrapped = hunk_index == 0;
        hunk_index = has_wrapped ? diff->hunks.count - 1 : hunk_index - 1;
    }
    project_git_show_line(app, tab_index, project_git_hunk_line(&diff->hunks.items[hunk_index], line_count));
    String below = string_literal("no hunk below: went on at the first hunk");
    String above = string_literal("no hunk above: went on at the last hunk");
    String message = status_line_message(app);
    if (has_wrapped) {
        status_line_set_message(app, MessageKind::Information, is_forward ? below : above);
    } else if (string_equals(message, below) || string_equals(message, above)) {
        // What the last hunk command said is no longer true of where the caret is.
        status_line_set_message(app, MessageKind::Information, {});
    }
    return true;
}

bool project_git_handle_command(App *app, Command command) {
    if (command == Command::ChooseBase) {
        if (app->active_project_index == INVALID_INDEX) return false;
        return project_git_open_base_picker(app, app->active_project_index);
    }
    uint32_t tab_index = app_active_tab(app);
    if (tab_index == INVALID_INDEX || !app->documents[app->tabs[tab_index].document_index].is_loaded) return false;
    switch (command) {
    case Command::NextHunk: return project_git_go_to_hunk(app, tab_index, true);
    case Command::PreviousHunk: return project_git_go_to_hunk(app, tab_index, false);
    case Command::ToggleGhostRows: return project_git_toggle_ghost_rows(app, tab_index);
    default: break;
    }
    return false;
}

bool project_git_handle_key(App *app, const PlatformEvent *event) {
    return project_git_picker_handle_key(app, event);
}

void project_git_draw(App *app, Rectangle rectangle) {
    project_git_picker_draw(app, rectangle);
}
