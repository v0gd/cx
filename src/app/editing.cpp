#include "app/editing.h"

#include "app/app.h"
#include "text/utf8.h"

// Lines of hunks that one frame compares again (document_diff_refine): about 1 ms.
constexpr uint64_t EDITING_REFINE_LINE_LIMIT = 4096;
constexpr uint64_t EDITING_HUNK_DETAIL_BUDGET_NANOSECONDS = 1000000;

// The active tab when its document can be edited and shown.
struct EditingTarget {
    uint32_t tab_index;
    Tab *tab;
    AppDocument *entry;
    ViewOptions options;
    // The settings of the application with the choices of the tab (project_git_tab_shows_ghost_rows).
    Settings settings;
    // What the editor area of the tab showed in the last frame, for commands that move by rows.
    EditorArea area;
    EditorAreaGeometry geometry;
    Layout layout;
};

static bool editing_target_for_tab(App *app, uint32_t tab_index, Rectangle rectangle, EditingTarget *target) {
    *target = {};
    if (tab_index == INVALID_INDEX) return false;
    Tab *tab = &app->tabs[tab_index];
    AppDocument *entry = &app->documents[tab->document_index];
    if (!entry->is_loaded) return false;
    target->tab_index = tab_index;
    target->tab = tab;
    target->entry = entry;
    target->options = app_document_view_options(app, tab->document_index);

    EditorArea *area = &target->area;
    area->view = &tab->view;
    area->document = &entry->document;
    area->diff_base = project_git_tab_diff_base(app, tab_index);
    if (tab->diff.base_kind != DiffBaseKind::None) {
        area->diff = &tab->diff;
        area->hunk_details = &tab->hunk_details;
    }
    area->syntax_states = &entry->syntax_states;
    area->language = entry->language;
    target->settings = app->settings;
    target->settings.should_show_ghost_rows = project_git_tab_shows_ghost_rows(app, tab_index);
    area->settings = &target->settings;
    area->is_focused = app->focus == Focus::EditorArea && (app->window.is_focused || app->is_headless);
    area->is_caret_visible = app->is_caret_visible;
    area->composition = {app->editing.composition, app->editing.composition_size};
    area->composition_selection_offset = app->editing.composition_selection_offset;
    area->composition_selection_size = app->editing.composition_selection_size;
    find_strip_search_pattern(app, tab_index, &area->search_pattern, &area->search_options);
    area->is_main_selection_match = area->search_pattern.size > 0 && find_strip_is_main_selection_match(app, tab_index);
    area->scratch = &app->frame_arena;
    area->detail_budget_nanoseconds = EDITING_HUNK_DETAIL_BUDGET_NANOSECONDS;
    target->geometry =
        editor_area_geometry(&app->ui.metrics, rectangle, document_line_count(&entry->document), &app->settings);
    target->layout = editor_area_layout(area, &target->geometry);
    return true;
}

static bool editing_target(App *app, EditingTarget *target) {
    return editing_target_for_tab(app, app_active_tab(app), app->layout.editor_area, target);
}

static void editing_report(App *app, MessageKind kind, String prefix, const EditingTarget *target, String suffix) {
    StringBuilder message = status_line_begin_message(app, kind);
    string_builder_append(&message, prefix);
    if (target != nullptr) status_line_append_path(&message, app_document_name(app, target->tab->document_index));
    string_builder_append(&message, suffix);
    status_line_end_message(app, &message);
}

// True, with a message, when the document must not be changed.
static bool editing_is_refused_for_read_only(App *app, const EditingTarget *target) {
    if (!target->entry->is_read_only) return false;
    editing_report(app, MessageKind::Warning, {}, target,
                   target->entry->is_removed_file
                       ? string_literal(" is removed from disk: what is shown is the file as the base has it")
                       : string_literal(" is read-only: it starts with a byte order mark and is kept byte for byte"));
    return true;
}

static void editing_show_caret(App *app, EditingTarget *target) {
    app->caret_blink_start_nanoseconds = app_time_nanoseconds(app);
    app->is_draw_needed = true;
    target->tab->should_scroll_to_caret = true;
}

static void editing_report_refused(App *app, const EditingTarget *target, String what) {
    // An edit takes up to two pieces per selection and the bytes it inserts. When that room is
    // gone, only a save followed by a reload brings it back.
    const Document *document = &target->entry->document;
    bool is_out_of_pieces = document->piece_count + 2 * target->tab->view.selections.count > DOCUMENT_PIECE_LIMIT;
    bool is_out_of_added_bytes = document->added.size + EDITING_CLIPBOARD_SIZE_LIMIT > DOCUMENT_ADDED_SIZE_LIMIT;
    if (is_out_of_pieces || is_out_of_added_bytes) {
        target->entry->should_reload_after_save = true;
        editing_report(app, MessageKind::Warning, {}, target,
                       string_literal(" has no room for more edits: save it to go on (it is reloaded then, and its undo "
                                      "history ends)"));
        return;
    }
    StringBuilder message = status_line_begin_message(app, MessageKind::Warning);
    string_builder_append(&message, what);
    string_builder_append(&message,
                          string_literal(" was refused: it would exceed a limit of the document or of its selections"));
    status_line_end_message(app, &message);
}

void editing_create(App *app) {
    app->editing = {};
    app->editing.unfinished_tab_index = INVALID_INDEX;
    app->editing.clipboard_arena = arena_create(EDITING_CLIPBOARD_SIZE_LIMIT + 1);
}

void editing_destroy(App *app) {
    arena_destroy(&app->editing.clipboard_arena);
    app->editing = {};
}

void editing_end_composition(App *app) {
    if (app->editing.composition_size == 0) return;
    app->editing.composition_size = 0;
    app->editing.composition_selection_offset = 0;
    app->editing.composition_selection_size = 0;
    platform_end_text_composition();
    app->is_draw_needed = true;
}

void editing_set_composition(App *app, const PlatformEvent *event) {
    Editing *editing = &app->editing;
    EditingTarget target;
    bool has_target = editing_target(app, &target) && !target.entry->is_read_only;
    String text = has_target ? event->text : String{};
    uint64_t size = minimum<uint64_t>(text.size, EDITING_COMPOSITION_SIZE_LIMIT);
    size = utf8_step_start(text, size);
    if (size > 0) memcpy(editing->composition, text.data, size);
    editing->composition_size = (uint32_t)size;
    editing->composition_selection_offset = (uint32_t)minimum<uint64_t>(event->composition_selection_offset, size);
    editing->composition_selection_size =
        (uint32_t)minimum<uint64_t>(event->composition_selection_size, size - editing->composition_selection_offset);
    app->caret_blink_start_nanoseconds = app_time_nanoseconds(app);
    app->is_draw_needed = true;
}

static void editing_handle_view_result(App *app, EditingTarget *target, ViewCommand command, ViewResult result) {
    if (result == ViewResult::Ok) {
        editing_show_caret(app, target);
    } else if (result == ViewResult::Refused) {
        editing_report_refused(app, target, command_name((Command)((uint32_t)command + 1)));
    } else if (result == ViewResult::Unfinished) {
        app->editing.unfinished_tab_index = target->tab_index;
        app->editing.unfinished_command = command;
        app->editing.has_stepped_this_frame = true;
        // The events behind this one wait until the undo has finished (see the frame in app/app.h).
        app->is_input_held = true;
    }
}

void editing_execute_view_command(App *app, ViewCommand command, bool should_extend_selection) {
    EditingTarget target;
    if (!editing_target(app, &target)) return;
    bool is_edit = command >= ViewCommand::DeleteLeft;
    if (is_edit && editing_is_refused_for_read_only(app, &target)) return;
    editing_end_composition(app);
    view_follow_document(&target.tab->view, &target.entry->document);
    ViewResult result =
        view_execute_command(&target.tab->view, &target.entry->document, &target.layout, &target.options, command,
                             should_extend_selection, maximum(target.geometry.viewport_row_count, 1u));
    editing_handle_view_result(app, &target, command, result);
    // A movement that has nowhere to go still answers the key: the caret comes into view.
    if (result == ViewResult::NothingToDo && !is_edit) editing_show_caret(app, &target);
}

void editing_insert_text(App *app, String text) {
    EditingTarget target;
    app->editing.composition_size = 0;
    if (!editing_target(app, &target) || editing_is_refused_for_read_only(app, &target)) return;
    view_follow_document(&target.tab->view, &target.entry->document);
    uint64_t now = app_time_nanoseconds(app);
    if (now - minimum(now, app->editing.last_text_nanoseconds) > EDITING_TYPING_PAUSE_NANOSECONDS) {
        view_begin_undo_group(&target.tab->view, &target.entry->document);
    }
    app->editing.last_text_nanoseconds = now;
    ViewResult result = view_insert_text(&target.tab->view, &target.entry->document, &target.options, text);
    if (result == ViewResult::Ok) editing_show_caret(app, &target);
    if (result == ViewResult::Refused) editing_report_refused(app, &target, string_literal("the text"));
}

static void editing_empty_clipboard_arena(App *app) {
    Arena *arena = &app->editing.clipboard_arena;
    bool is_large = arena->used_size > EDITING_CLIPBOARD_KEPT_SIZE;
    arena_rewind(arena, 0);
    if (is_large) arena_release_unused(arena);
}

static bool view_has_selected_text(const View *view) {
    for (uint64_t index = 0; index < view->selections.count; index += 1) {
        if (view->selections.items[index].anchor_offset != view->selections.items[index].caret_offset) return true;
    }
    return false;
}

// Puts the selected text on the clipboard. False with a message when it did not get there.
static bool editing_copy_selection(App *app, EditingTarget *target, bool is_cut) {
    Arena *arena = &app->editing.clipboard_arena;
    arena_rewind(arena, 0);
    view_follow_document(&target->tab->view, &target->entry->document);
    String text = {};
    bool is_copied = view_copy_text(&target->tab->view, &target->entry->document, &target->options, arena, &text) &&
                     text.size <= EDITING_CLIPBOARD_SIZE_LIMIT;
    if (!is_copied) {
        editing_empty_clipboard_arena(app);
        // With nothing selected it is the lines of the carets that were to be copied.
        editing_report(
            app, MessageKind::Warning,
            view_has_selected_text(&target->tab->view) ? string_literal("more than 8 MB are selected")
                                                       : string_literal("the lines of the carets hold more than 8 MB"),
            nullptr,
            is_cut ? string_literal(": nothing was cut, the text is still there") : string_literal(": nothing was copied"));
        return false;
    }
    ClipboardResult result = platform_write_clipboard_text(text);
    editing_empty_clipboard_arena(app);
    if (result == ClipboardResult::Ok) return true;
    editing_report(app, MessageKind::Error, string_literal("the clipboard did not take the text"), nullptr, {});
    return false;
}

void editing_copy(App *app) {
    EditingTarget target;
    if (editing_target(app, &target)) editing_copy_selection(app, &target, false);
}

void editing_cut(App *app) {
    EditingTarget target;
    if (!editing_target(app, &target) || editing_is_refused_for_read_only(app, &target)) return;
    editing_end_composition(app);
    if (!editing_copy_selection(app, &target, true)) return;
    View *view = &target.tab->view;
    // With nothing selected the whole lines of the carets were copied, so they are what is removed.
    if (!view_has_selected_text(view)) {
        view_execute_command(view, &target.entry->document, &target.layout, &target.options, ViewCommand::SelectLines, false,
                             1);
    }
    ViewResult result = view_execute_command(view, &target.entry->document, &target.layout, &target.options,
                                             ViewCommand::DeleteLeft, false, 1);
    if (result == ViewResult::Ok) editing_show_caret(app, &target);
    if (result == ViewResult::Refused) editing_report_refused(app, &target, string_literal("cut"));
}

void editing_paste(App *app) {
    EditingTarget target;
    if (!editing_target(app, &target) || editing_is_refused_for_read_only(app, &target)) return;
    editing_end_composition(app);
    Arena *arena = &app->editing.clipboard_arena;
    arena_rewind(arena, 0);
    String text = {};
    ClipboardResult clipboard_result = platform_read_clipboard_text(arena, &text);
    if (clipboard_result == ClipboardResult::Ok && text.size > EDITING_CLIPBOARD_SIZE_LIMIT)
        clipboard_result = ClipboardResult::TooLarge;
    if (clipboard_result == ClipboardResult::TooLarge) {
        editing_report(app, MessageKind::Warning, string_literal("the clipboard holds more than 8 MB: nothing was pasted"),
                       nullptr, {});
    } else if (clipboard_result == ClipboardResult::Empty) {
        editing_report(app, MessageKind::Information, string_literal("the clipboard holds no text"), nullptr, {});
    } else if (clipboard_result == ClipboardResult::Failed) {
        editing_report(app, MessageKind::Error, string_literal("the clipboard could not be read"), nullptr, {});
    } else {
        view_follow_document(&target.tab->view, &target.entry->document);
        ViewResult result =
            view_paste_text(&target.tab->view, &target.entry->document, &target.options, text, &app->frame_arena);
        if (text.size > EDITING_CLIPBOARD_KEPT_SIZE) arena_release_unused(&app->frame_arena);
        if (result == ViewResult::Ok) editing_show_caret(app, &target);
        if (result == ViewResult::Refused) editing_report_refused(app, &target, string_literal("paste"));
    }
    editing_empty_clipboard_arena(app);
}

void editing_update(App *app) {
    Editing *editing = &app->editing;
    uint32_t tab_index = editing->unfinished_tab_index;
    if (tab_index == INVALID_INDEX) return;
    if (editing->has_stepped_this_frame) {
        editing->has_stepped_this_frame = false;
        app->is_input_held = true;
        app_request_frame(app);
        return;
    }
    editing->unfinished_tab_index = INVALID_INDEX;
    EditingTarget target;
    if (!app->tabs[tab_index].is_used || !editing_target_for_tab(app, tab_index, app->layout.editor_area, &target)) return;
    view_follow_document(&target.tab->view, &target.entry->document);
    ViewResult result = view_execute_command(&target.tab->view, &target.entry->document, &target.layout, &target.options,
                                             editing->unfinished_command, false, 1);
    if (result == ViewResult::Unfinished) {
        editing->unfinished_tab_index = tab_index;
        app->is_input_held = true;
        app_request_frame(app);
    } else {
        editing_show_caret(app, &target);
    }
}

void editing_draw(App *app, uint32_t tab_index, Rectangle rectangle) {
    Tab *tab = &app->tabs[tab_index];
    AppDocument *entry = &app->documents[tab->document_index];
    app->editing.is_main_caret_shown = false;
    if (!entry->is_loaded) return;
    view_follow_document(&tab->view, &entry->document);
    if (tab->view.dropped_selection_count > 0) {
        tab->view.dropped_selection_count = 0;
        status_line_set_message(app, MessageKind::Warning,
                                string_literal("Selections were given up: placing them in this text would take too long"));
        app_request_frame(app);
    }
    const DiffBase *diff_base = project_git_tab_diff_base(app, tab_index);
    if (tab->diff.base_kind != DiffBaseKind::None) {
        document_diff_follow(&tab->diff, &entry->document);
        bool is_refine_unfinished =
            diff_base != nullptr &&
            document_diff_refine(&tab->diff, &entry->document, diff_base, EDITING_REFINE_LINE_LIMIT, &app->frame_arena);
        // The hunks drawn now are not final: the next frame is drawn too, as app_draw clears
        // is_draw_needed before it calls this.
        if (is_refine_unfinished) app->is_draw_needed = true;
    }
    EditingTarget target;
    if (!editing_target_for_tab(app, tab_index, rectangle, &target)) return;
    if (tab->should_scroll_to_caret && target.geometry.viewport_row_count > 0) {
        view_scroll_to_caret(&tab->view, &target.layout, target.geometry.viewport_row_count,
                             target.geometry.viewport_cell_count);
    }
    if (tab->should_center_caret && target.geometry.viewport_row_count > 0) {
        View *view = &tab->view;
        view->scroll = {};
        view->scroll.top_offset = view->selections.items[view->main_selection_index].caret_offset;
        view_scroll_by(view, &target.layout, -(float)(target.geometry.viewport_row_count / 2), 0.0f,
                       target.geometry.viewport_row_count, target.geometry.viewport_cell_count);
        view_scroll_to_caret(view, &target.layout, target.geometry.viewport_row_count, target.geometry.viewport_cell_count);
    }
    tab->should_scroll_to_caret = false;
    tab->should_center_caret = false;
    uint64_t now = app_time_nanoseconds(app);
    target.area.nanoseconds_since_previous_frame = now - minimum(now, app->editing.editor_area_drawn_nanoseconds);
    app->editing.editor_area_drawn_nanoseconds = now;

    EditorAreaResult result =
        editor_area_update(&app->ui, ui_id(string_literal("editor area"), tab_index), &target.area, &target.geometry);
    if (result.was_pressed) {
        app->focus = Focus::EditorArea;
        app->caret_blink_start_nanoseconds = app_time_nanoseconds(app);
        editing_end_composition(app);
        status_line_dismiss_problem(app);
    }
    if (result.needs_another_frame) app->is_draw_needed = true;
    Rectangle caret = result.main_caret_rectangle;
    app->editing.is_main_caret_shown = caret.height > 0.0f;
    if (caret.height > 0.0f) app->editing.main_caret_rectangle = caret;
}
