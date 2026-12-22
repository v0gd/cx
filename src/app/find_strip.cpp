#include "app/find_strip.h"

#include <math.h>

#include "app/app.h"
#include "text/unicode.h"

constexpr uint32_t FIND_STRIP_COUNT_CELL_COUNT = 14;
constexpr uint32_t FIND_STRIP_FIELD_CELL_MINIMUM = 8;
constexpr uint32_t FIND_STRIP_FIELD_CELL_WANTED = 24;

// The active tab when its document is loaded: what every search and replacement works on.
struct FindTarget {
    uint32_t tab_index;
    Tab *tab;
    AppDocument *entry;
    Document *document;
    View *view;
};

static bool find_target(App *app, FindTarget *target) {
    *target = {};
    uint32_t tab_index = app_active_tab(app);
    if (tab_index == INVALID_INDEX) return false;
    Tab *tab = &app->tabs[tab_index];
    AppDocument *entry = &app->documents[tab->document_index];
    if (!entry->is_loaded) return false;
    *target = {tab_index, tab, entry, &entry->document, &tab->view};
    return true;
}

static String find_strip_pattern(const FindStrip *strip) {
    return ui_text_field_text(&strip->pattern_field);
}

static UiTextField *find_strip_focused_field(FindStrip *strip) {
    if (strip->is_line_popup_open) return &strip->line_field;
    return strip->focused_field == FindStripField::Replacement ? &strip->replacement_field : &strip->pattern_field;
}

static void find_strip_report(App *app, MessageKind kind, String text) {
    status_line_set_message(app, kind, text);
    app->is_draw_needed = true;
}

static const Selection *find_main_selection(const FindTarget *target) {
    return &target->view->selections.items[target->view->main_selection_index];
}

void find_strip_create(App *app) {
    FindStrip *strip = &app->find_strip;
    *strip = {};
    strip->clipboard_arena = arena_create(UI_TEXT_FIELD_INSERT_SIZE_LIMIT + 1);
    strip->tab_index = INVALID_INDEX;
    strip->document_index = INVALID_INDEX;
    strip->replace_job_index = INVALID_INDEX;
    strip->replace_document_index = INVALID_INDEX;
}

// One caret at `offset`, or at the start of the cluster that `offset` lies inside.
static void find_strip_put_caret(const FindTarget *target, uint64_t offset) {
    view_select_range(target->view, target->document, offset, offset);
    const Selection *selection = find_main_selection(target);
    uint64_t start_offset = minimum(selection->anchor_offset, selection->caret_offset);
    if (selection->anchor_offset != selection->caret_offset) {
        view_select_range(target->view, target->document, start_offset, start_offset);
    }
}

static bool find_strip_is_current(const FindStrip *strip, const FindTarget *target) {
    return strip->tab_index == target->tab_index && strip->document_index == target->tab->document_index &&
           strip->document_generation == target->entry->generation &&
           strip->change_sequence == target->document->change_sequence &&
           strip->pattern_generation == strip->pattern_field.text_generation &&
           strip->searched_options.is_case_sensitive == strip->options.is_case_sensitive &&
           strip->searched_options.is_whole_word == strip->options.is_whole_word;
}

// Everything derived from the document and the pattern is dropped, and `target` with the pattern
// as it is now becomes what the next searches are made for.
static void find_strip_start_over(App *app, const FindTarget *target) {
    FindStrip *strip = &app->find_strip;
    strip->tab_index = target != nullptr ? target->tab_index : INVALID_INDEX;
    strip->document_index = target != nullptr ? target->tab->document_index : INVALID_INDEX;
    strip->document_generation = target != nullptr ? target->entry->generation : 0;
    strip->change_sequence = target != nullptr ? target->document->change_sequence : 0;
    strip->pattern_generation = strip->pattern_field.text_generation;
    strip->searched_options = strip->options;
    strip->search_kind = FindStripSearchKind::None;
    strip->has_selected_match = false;
    strip->match_count = 0;
    strip->count_offset = 0;
    strip->is_count_finished = false;
    strip->has_no_match = false;
    app->is_draw_needed = true;
}

// The match this part selected is still what the main selection of `target` shows.
static bool find_strip_has_selected_match(const FindStrip *strip, const FindTarget *target) {
    const Selection *selection = find_main_selection(target);
    return strip->has_selected_match && find_strip_is_current(strip, target) &&
           selection->anchor_offset == strip->selected_anchor_offset &&
           selection->caret_offset == strip->selected_caret_offset;
}

// Begins a search of `target`, whose view has followed its document. Next looks for the first
// match that starts at or behind `origin_offset`; Previous for the last one that ends at or in
// front of it.
static void find_strip_begin_search(App *app, const FindTarget *target, FindStripSearchKind kind, uint64_t origin_offset) {
    FindStrip *strip = &app->find_strip;
    if (!find_strip_is_current(strip, target)) find_strip_start_over(app, target);
    uint64_t pattern_size = find_strip_pattern(strip).size;
    uint64_t size = target->document->size;
    strip->search_kind = kind;
    strip->has_search_wrapped = false;
    strip->has_no_match = false;
    if (kind == FindStripSearchKind::Previous) {
        strip->search_origin_offset =
            minimum(origin_offset, size) + 1 - minimum(minimum(origin_offset, size) + 1, pattern_size);
        strip->search_end_offset = 0;
    } else {
        strip->search_origin_offset = minimum(origin_offset, size);
        strip->search_end_offset = size;
    }
    strip->search_offset = strip->search_origin_offset;
    app_request_frame(app);
    app->is_draw_needed = true;
}

// Where a search of `kind` starts when nothing else says so: at the selected match or the main
// selection of `target`.
static uint64_t find_strip_search_origin(const FindStrip *strip, const FindTarget *target, FindStripSearchKind kind) {
    const Selection *selection = find_main_selection(target);
    uint64_t start_offset = minimum(selection->anchor_offset, selection->caret_offset);
    uint64_t end_offset = maximum(selection->anchor_offset, selection->caret_offset);
    if (find_strip_has_selected_match(strip, target)) {
        start_offset = strip->selected_match_offset;
        end_offset = start_offset + find_strip_pattern(strip).size;
    }
    return kind == FindStripSearchKind::Next ? end_offset : start_offset;
}

// The text of the main selection becomes the pattern when a field can hold it as it is.
static void find_strip_take_pattern_from_selection(App *app, const FindTarget *target) {
    FindStrip *strip = &app->find_strip;
    view_follow_document(target->view, target->document);
    const Selection *selection = find_main_selection(target);
    uint64_t start_offset = minimum(selection->anchor_offset, selection->caret_offset);
    uint64_t end_offset = maximum(selection->anchor_offset, selection->caret_offset);
    uint64_t size = end_offset - start_offset;
    if (size == 0 || size > UI_TEXT_FIELD_SIZE_LIMIT) return;
    if (document_line_at_offset(target->document, start_offset) != document_line_at_offset(target->document, end_offset))
        return;
    uint8_t bytes[UI_TEXT_FIELD_SIZE_LIMIT];
    document_read(target->document, start_offset, bytes, size);
    UiTextField field_before = strip->pattern_field;
    ui_text_field_set_text(&strip->pattern_field, {bytes, size});
    if (!string_equals(find_strip_pattern(strip), {bytes, size})) {
        strip->pattern_field = field_before;
        return;
    }
    find_strip_start_over(app, target);
    find_strip_begin_search(app, target, FindStripSearchKind::First,
                            find_strip_search_origin(strip, target, FindStripSearchKind::First));
}

// Ends the composition of every field that does not have the keyboard focus, and gives the input
// method back to the caret of the editor area when none of the fields has it.
static void find_strip_follow_focus(App *app) {
    FindStrip *strip = &app->find_strip;
    UiTextField *focused_field = app->focus == Focus::FindStrip && (strip->is_open || strip->is_line_popup_open)
                                     ? find_strip_focused_field(strip)
                                     : nullptr;
    UiTextField *fields[3] = {&strip->pattern_field, &strip->replacement_field, &strip->line_field};
    for (uint32_t index = 0; index < 3; index += 1) {
        if (fields[index] == focused_field || fields[index]->composition_size == 0) continue;
        platform_end_text_composition();
        ui_text_field_set_composition(fields[index], {});
        app->is_draw_needed = true;
    }
    if (focused_field != nullptr || strip->text_input_rectangle.height == 0.0f) return;
    strip->text_input_rectangle = {};
    Rectangle editor_caret = app->editing.text_input_rectangle;
    if (editor_caret.height > 0.0f) platform_set_text_input_rectangle(editor_caret);
}

// Tells the platform where the caret of `field`, which has the keyboard focus and was drawn in
// `rectangle`, stands in front of a composition.
static void find_strip_tell_caret(App *app, Rectangle rectangle, const UiTextField *field) {
    const UiMetrics *metrics = &app->ui.metrics;
    uint32_t caret_cell = text_cell_count(string_slice(ui_text_field_text(field), 0, field->caret_offset));
    float text_x = floorf(rectangle.x + metrics->border + metrics->padding_x);
    float x = text_x + (float)(caret_cell - minimum(caret_cell, field->first_cell)) * metrics->cell_width;
    float right = rectangle.x + rectangle.width - metrics->border - metrics->padding_x;
    // Told in every frame: the editor area may have told its own caret since.
    app->find_strip.text_input_rectangle = {minimum(x, maximum(right, text_x)),
                                            floorf(rectangle.y + (rectangle.height - metrics->cell_height) / 2.0f),
                                            metrics->cell_width, metrics->cell_height};
    platform_set_text_input_rectangle(app->find_strip.text_input_rectangle);
}

static void find_strip_close_line_popup(App *app, Focus focus) {
    FindStrip *strip = &app->find_strip;
    if (!strip->is_line_popup_open) return;
    strip->is_line_popup_open = false;
    if (app->focus == Focus::FindStrip)
        app->focus = focus == Focus::FindStrip && !strip->is_open ? Focus::EditorArea : focus;
    find_strip_follow_focus(app);
    app->is_draw_needed = true;
}

static bool find_strip_open(App *app, bool has_replacement_row) {
    FindStrip *strip = &app->find_strip;
    FindTarget target;
    if (!find_target(app, &target)) {
        find_strip_report(app, MessageKind::Warning, string_literal("there is no document to search"));
        return false;
    }
    editing_end_composition(app);
    find_strip_close_line_popup(app, Focus::EditorArea);
    strip->is_open = true;
    strip->has_replacement_row = has_replacement_row;
    strip->focused_field = FindStripField::Pattern;
    app->focus = Focus::FindStrip;
    find_strip_follow_focus(app);
    find_strip_take_pattern_from_selection(app, &target);
    ui_text_field_select_all(&strip->pattern_field);
    app->caret_blink_start_nanoseconds = app_time_nanoseconds(app);
    app->is_draw_needed = true;
    return true;
}

void find_strip_close(App *app) {
    FindStrip *strip = &app->find_strip;
    if (!strip->is_open) return;
    strip->is_open = false;
    if (app->focus == Focus::FindStrip && !strip->is_line_popup_open) app->focus = Focus::EditorArea;
    find_strip_follow_focus(app);
    app->caret_blink_start_nanoseconds = app_time_nanoseconds(app);
    app->is_draw_needed = true;
}

static bool find_strip_open_line_popup(App *app) {
    FindStrip *strip = &app->find_strip;
    FindTarget target;
    if (!find_target(app, &target)) {
        find_strip_report(app, MessageKind::Warning, string_literal("there is no document to go to a line of"));
        return false;
    }
    if (strip->is_line_popup_open) return true;
    editing_end_composition(app);
    strip->is_line_popup_open = true;
    strip->is_line_refused = false;
    strip->line_focus_before = app->focus;
    ui_text_field_set_text(&strip->line_field, {});
    app->focus = Focus::FindStrip;
    find_strip_follow_focus(app);
    app->caret_blink_start_nanoseconds = app_time_nanoseconds(app);
    app->is_draw_needed = true;
    return true;
}

// True, with a message, when nothing may be replaced in `target` now.
static bool find_strip_is_refused(App *app, const FindTarget *target) {
    FindStrip *strip = &app->find_strip;
    String reason = {};
    if (target->entry->is_read_only) {
        reason = string_literal(" is read-only: nothing is replaced in it");
    } else if (strip->replace_state != FindStripReplaceState::Idle) {
        reason = string_literal(": a replace all is still at work");
    } else if (find_strip_pattern(strip).size == 0) {
        reason = string_literal(": there is no pattern to replace");
    } else if (target->document->is_undo_unfinished || target->document->is_redo_unfinished) {
        reason = string_literal(": an undo is still at work");
    }
    if (reason.size == 0) return false;
    StringBuilder message = status_line_begin_message(app, MessageKind::Warning);
    string_builder_append(&message, app_document_name(app, target->tab->document_index));
    string_builder_append(&message, reason);
    status_line_end_message(app, &message);
    app->is_draw_needed = true;
    return true;
}

static const char *const FIND_SAVE_MESSAGE = "; save it to go on (it is reloaded then, and its undo history ends)";

static void find_strip_report_refused_edit(App *app, const FindTarget *target, uint64_t inserted_size) {
    const Document *document = target->document;
    bool has_no_room =
        document->piece_count + 2 > DOCUMENT_PIECE_LIMIT || inserted_size > DOCUMENT_ADDED_SIZE_LIMIT - document->added.size;
    StringBuilder message = status_line_begin_message(app, MessageKind::Warning);
    string_builder_append(&message, app_document_name(app, target->tab->document_index));
    if (has_no_room) {
        // Only a save followed by a reload gives the document a new piece list and an empty added store.
        target->entry->should_reload_after_save = true;
        string_builder_append(&message, string_literal(" has no room for more edits: nothing was replaced"));
        string_builder_append(&message, string_from_c_string(FIND_SAVE_MESSAGE));
    } else {
        string_builder_append(&message, string_literal(" refused the edit, which would exceed one of its limits: "
                                                       "nothing was replaced"));
    }
    status_line_end_message(app, &message);
    app->is_draw_needed = true;
}

static bool find_strip_find_relative(App *app, FindStripSearchKind kind) {
    FindStrip *strip = &app->find_strip;
    FindTarget target;
    if (!find_target(app, &target)) {
        find_strip_report(app, MessageKind::Warning, string_literal("there is no document to search"));
        return false;
    }
    if (find_strip_pattern(strip).size == 0) {
        find_strip_report(app, MessageKind::Warning, string_literal("there is no pattern to search for: Command+F"));
        return false;
    }
    if (strip->replace_state == FindStripReplaceState::Applying || strip->replace_state == FindStripReplaceState::Reverting)
        return false;
    view_follow_document(target.view, target.document);
    find_strip_begin_search(app, &target, kind, find_strip_search_origin(strip, &target, kind));
    return true;
}

bool find_strip_handle_command(App *app, Command command) {
    switch (command) {
    case Command::Find: return find_strip_open(app, false);
    case Command::Replace: return find_strip_open(app, true);
    case Command::FindNext: return find_strip_find_relative(app, FindStripSearchKind::Next);
    case Command::FindPrevious: return find_strip_find_relative(app, FindStripSearchKind::Previous);
    case Command::GoToLine: return find_strip_open_line_popup(app);
    default: return false;
    }
}

static void find_strip_copy_field(App *app, UiTextField *field, bool should_remove) {
    String text = ui_text_field_selected_text(field);
    if (text.size == 0) return;
    if (platform_write_clipboard_text(text) != ClipboardResult::Ok) {
        find_strip_report(app, MessageKind::Error, string_literal("the clipboard did not take the text"));
        return;
    }
    if (should_remove) ui_text_field_insert_text(field, {});
}

static void find_strip_paste_field(App *app, UiTextField *field) {
    Arena *arena = &app->find_strip.clipboard_arena;
    arena_rewind(arena, 0);
    String text = {};
    ClipboardResult result = platform_read_clipboard_text(arena, &text);
    if (result == ClipboardResult::Ok) {
        ui_text_field_insert_text(field, text);
        bool has_spaces_made = string_find_byte(text, '\n', 0) != INVALID_OFFSET ||
                               string_find_byte(text, '\r', 0) != INVALID_OFFSET ||
                               string_find_byte(text, '\t', 0) != INVALID_OFFSET;
        if (has_spaces_made && field != &app->find_strip.line_field) {
            find_strip_report(app, MessageKind::Warning,
                              string_literal("a field holds one line of text: the line terminators and tab characters of "
                                             "the clipboard became spaces"));
        }
    } else if (result == ClipboardResult::TooLarge) {
        find_strip_report(app, MessageKind::Warning,
                          string_literal("the clipboard holds more than a text field takes: nothing was pasted"));
    } else if (result == ClipboardResult::Empty) {
        find_strip_report(app, MessageKind::Information, string_literal("the clipboard holds no text"));
    } else {
        find_strip_report(app, MessageKind::Error, string_literal("the clipboard could not be read"));
    }
    arena_rewind(arena, 0);
}

// Decimal digits only; a number above UINT64_MAX is UINT64_MAX, which is behind every line and column.
static bool find_strip_parse_number(String text, uint64_t *value) {
    uint64_t number = 0;
    for (uint64_t index = 0; index < text.size; index += 1) {
        uint8_t byte = text.data[index];
        if (byte < '0' || byte > '9') return false;
        uint64_t digit = byte - '0';
        number = number > (UINT64_MAX - digit) / 10 ? UINT64_MAX : number * 10 + digit;
    }
    *value = number;
    return text.size > 0;
}

// "line" or "line:column", each a decimal number above 0.
static bool find_strip_parse_line(String text, uint64_t *line, uint64_t *column) {
    text = string_trim(text);
    uint64_t separator = string_find_byte(text, ':', 0);
    *column = 1;
    if (separator != INVALID_OFFSET) {
        if (!find_strip_parse_number(string_trim(string_slice(text, separator + 1, text.size)), column)) return false;
        text = string_trim(string_slice(text, 0, separator));
    }
    return find_strip_parse_number(text, line) && *line > 0 && *column > 0;
}

// The offset of `column` (from 1) in the line `line_range`.
static uint64_t find_strip_column_offset(const Document *document, LineRange line_range, uint64_t column) {
    uint64_t content_size = line_range.content_end_offset - line_range.start_offset;
    // A cluster that starts within the first SEGMENT_SIZE_LIMIT bytes is read whole.
    uint8_t bytes[SEGMENT_SIZE_LIMIT + CLUSTER_SIZE_LIMIT + 8];
    uint64_t read_size = minimum<uint64_t>(content_size, sizeof(bytes));
    document_read(document, line_range.start_offset, bytes, read_size);
    uint64_t offset = 0;
    uint64_t cluster_count = 0;
    while (cluster_count + 1 < column && offset < content_size && offset < SEGMENT_SIZE_LIMIT) {
        offset += cluster_next(bytes + offset, read_size - offset).size;
        cluster_count += 1;
    }
    // Behind the clusters that are counted the column is a byte, as in the status line.
    if (cluster_count + 1 < column && offset < content_size) offset = maximum(column - 1, offset);
    return line_range.start_offset + minimum(offset, content_size);
}

static void find_strip_go_to_line(App *app) {
    FindStrip *strip = &app->find_strip;
    FindTarget target;
    if (!find_target(app, &target)) {
        find_strip_close_line_popup(app, Focus::EditorArea);
        return;
    }
    uint64_t line = 0;
    uint64_t column = 0;
    if (!find_strip_parse_line(ui_text_field_text(&strip->line_field), &line, &column)) {
        strip->is_line_refused = true;
        return;
    }
    view_follow_document(target.view, target.document);
    line = minimum(line, document_line_count(target.document)) - 1;
    uint64_t offset = find_strip_column_offset(target.document, document_line_range(target.document, line), column);
    find_strip_put_caret(&target, offset);
    target.tab->should_center_caret = true;
    find_strip_close_line_popup(app, Focus::EditorArea);
}

static void find_strip_handle_field_key(App *app, UiTextField *field, Key key, uint8_t modifiers) {
    if (modifiers == MODIFIER_COMMAND && key == Key::C) {
        find_strip_copy_field(app, field, false);
    } else if (modifiers == MODIFIER_COMMAND && key == Key::X) {
        find_strip_copy_field(app, field, true);
    } else if (modifiers == MODIFIER_COMMAND && key == Key::V) {
        find_strip_paste_field(app, field);
    }
}

static bool find_strip_is_clipboard_key(Key key, uint8_t modifiers) {
    return modifiers == MODIFIER_COMMAND && (key == Key::C || key == Key::X || key == Key::V);
}

bool find_strip_handle_key(App *app, const PlatformEvent *event) {
    FindStrip *strip = &app->find_strip;
    if (app->focus != Focus::FindStrip) return false;
    if (!strip->is_open && !strip->is_line_popup_open) return false;
    UiTextField *field = find_strip_focused_field(strip);
    app->caret_blink_start_nanoseconds = app_time_nanoseconds(app);
    if (event->kind == PlatformEventKind::TextComposition) {
        ui_text_field_set_composition(field, event->text);
        return true;
    }
    status_line_dismiss_problem(app);
    strip->is_line_refused = false;
    if (event->kind == PlatformEventKind::TextInput) {
        ui_text_field_insert_text(field, event->text);
        return true;
    }
    Key key = event->key;
    uint8_t modifiers = event->modifiers;
    if (find_strip_is_clipboard_key(key, modifiers)) {
        find_strip_handle_field_key(app, field, key, modifiers);
        return true;
    }
    if (strip->is_line_popup_open) {
        if (key == Key::Escape) {
            find_strip_close_line_popup(app, strip->line_focus_before);
        } else if (key == Key::Return) {
            find_strip_go_to_line(app);
        } else {
            ui_text_field_handle_key(field, key, modifiers);
        }
        return true;
    }
    if (key == Key::Escape && modifiers == 0) {
        if (strip->replace_state == FindStripReplaceState::Searching) {
            job_request_cancel(app, strip->replace_job_index);
        } else {
            find_strip_close(app);
        }
        return true;
    }
    if (key == Key::Return) {
        if (modifiers == 0) return find_strip_handle_command(app, Command::FindNext) || true;
        if (modifiers == MODIFIER_SHIFT) return find_strip_handle_command(app, Command::FindPrevious) || true;
        if (modifiers == MODIFIER_COMMAND) find_strip_replace(app);
        if (modifiers == (MODIFIER_OPTION | MODIFIER_COMMAND)) find_strip_replace_all(app);
        return true;
    }
    if (key == Key::Tab && (modifiers & ~MODIFIER_SHIFT) == 0) {
        if (strip->has_replacement_row) {
            bool is_pattern = strip->focused_field == FindStripField::Pattern;
            strip->focused_field = is_pattern ? FindStripField::Replacement : FindStripField::Pattern;
            find_strip_follow_focus(app);
            ui_text_field_select_all(find_strip_focused_field(strip));
        }
        return true;
    }
    return ui_text_field_handle_key(field, key, modifiers);
}

static float find_strip_row_gap(const UiMetrics *metrics) {
    return floorf(metrics->cell_height / 4.0f);
}

float find_strip_height(const App *app) {
    const FindStrip *strip = &app->find_strip;
    if (!strip->is_open) return 0.0f;
    const UiMetrics *metrics = &app->ui.metrics;
    float row_count = strip->has_replacement_row ? 2.0f : 1.0f;
    float gap = find_strip_row_gap(metrics);
    return metrics->border + gap + row_count * (metrics->row_height + gap);
}

void find_strip_search_pattern(const App *app, uint32_t, String *pattern, SearchOptions *options) {
    const FindStrip *strip = &app->find_strip;
    *pattern = strip->is_open ? find_strip_pattern(strip) : String{};
    *options = strip->options;
}

// One button of the strip at *x, which moves on behind it.
static bool find_strip_button(App *app, const char *name, float *x, float y, String label, UiButtonOptions options) {
    Ui *ui = &app->ui;
    float width = ui_button_width(ui, label);
    Rectangle rectangle = {*x, y, width, ui->metrics.row_height};
    *x += width + floorf(ui->metrics.cell_width / 2.0f);
    return ui_button(ui, ui_id(string_from_c_string(name), 0), rectangle, label, options);
}

void find_strip_draw(App *app, Rectangle rectangle) {
    Ui *ui = &app->ui;
    const UiMetrics *metrics = &ui->metrics;
    FindStrip *strip = &app->find_strip;
    draw_list_push_clip(ui->draw_list, rectangle);
    draw_list_add_rectangle(ui->draw_list, rectangle, app->theme.colors[(uint32_t)ThemeColor::PanelBackground]);
    draw_list_add_rectangle(ui->draw_list, {rectangle.x, rectangle.y, rectangle.width, metrics->border},
                            app->theme.colors[(uint32_t)ThemeColor::Border]);

    float spacing = floorf(metrics->cell_width / 2.0f);
    float gap = find_strip_row_gap(metrics);
    String case_label = string_literal("Aa");
    String word_label = string_literal("word");
    String previous_label = string_literal("<");
    String next_label = string_literal(">");
    String close_label = string_literal("x");
    // In a narrow strip the count gives up its cells first, then the field, down to its minimum;
    // what still does not fit is cut off at the right.
    float buttons_width = ui_button_width(ui, case_label) + ui_button_width(ui, word_label) +
                          ui_button_width(ui, previous_label) + ui_button_width(ui, next_label) +
                          ui_button_width(ui, close_label) + 8.0f * spacing;
    float field_frame_width = 2.0f * (metrics->border + metrics->padding_x);
    float field_width_minimum = (float)FIND_STRIP_FIELD_CELL_MINIMUM * metrics->cell_width + field_frame_width;
    float field_width_wanted = (float)FIND_STRIP_FIELD_CELL_WANTED * metrics->cell_width + field_frame_width;
    float room = maximum(rectangle.width - buttons_width, 0.0f);
    float count_cell_room = floorf((room - minimum(room, field_width_wanted)) / metrics->cell_width);
    uint32_t count_cell_count = (uint32_t)minimum(count_cell_room, (float)FIND_STRIP_COUNT_CELL_COUNT);
    float count_width = (float)count_cell_count * metrics->cell_width;
    float field_width = maximum(floorf(room - count_width), field_width_minimum);
    bool is_strip_focused =
        app->focus == Focus::FindStrip && !strip->is_line_popup_open && (app->window.is_focused || app->is_headless);
    bool is_busy = strip->replace_state != FindStripReplaceState::Idle;

    float x = rectangle.x + spacing;
    float y = rectangle.y + metrics->border + gap;
    Rectangle pattern_rectangle = {x, y, field_width, metrics->row_height};
    bool is_pattern_focused = is_strip_focused && strip->focused_field == FindStripField::Pattern;
    bool was_pattern_pressed = ui_text_field(ui, ui_id(string_literal("find pattern"), 0), pattern_rectangle,
                                             &strip->pattern_field, is_pattern_focused, string_literal("Find"));
    x += field_width + spacing;
    UiButtonOptions case_options = {};
    case_options.is_active = strip->options.is_case_sensitive;
    bool was_case_pressed = find_strip_button(app, "find match case", &x, y, case_label, case_options);
    UiButtonOptions word_options = {};
    word_options.is_active = strip->options.is_whole_word;
    bool was_word_pressed = find_strip_button(app, "find whole word", &x, y, word_label, word_options);
    bool was_previous_pressed = find_strip_button(app, "find previous", &x, y, previous_label, {});
    bool was_next_pressed = find_strip_button(app, "find next", &x, y, next_label, {});

    uint8_t count_bytes[64];
    String count_text = find_strip_count_text(app, count_bytes, sizeof(count_bytes));
    float text_y = floorf(y + (metrics->row_height - metrics->cell_height) / 2.0f);
    bool is_warning = string_equals(count_text, string_literal("no matches"));
    ThemeColor count_color = is_warning ? ThemeColor::WarningText : ThemeColor::TextDim;
    if (count_cell_count > 0) app_draw_text(app, x, text_y, count_text, count_color, FontStyle::Regular, count_cell_count);
    x += count_width + spacing;
    bool was_close_pressed = find_strip_button(app, "find close", &x, y, close_label, {});

    bool was_replacement_pressed = false;
    bool was_replace_pressed = false;
    bool was_replace_all_pressed = false;
    if (strip->has_replacement_row) {
        x = rectangle.x + spacing;
        y += metrics->row_height + gap;
        Rectangle replacement_rectangle = {x, y, field_width, metrics->row_height};
        bool is_replacement_focused = is_strip_focused && strip->focused_field == FindStripField::Replacement;
        was_replacement_pressed =
            ui_text_field(ui, ui_id(string_literal("find replacement"), 0), replacement_rectangle, &strip->replacement_field,
                          is_replacement_focused, string_literal("Replace with"));
        x += field_width + spacing;
        UiButtonOptions replace_options = {};
        replace_options.is_disabled = is_busy;
        was_replace_pressed = find_strip_button(app, "find replace", &x, y, string_literal("Replace"), replace_options);
        was_replace_all_pressed =
            find_strip_button(app, "find replace all", &x, y, string_literal("Replace all"), replace_options);
    }
    draw_list_pop_clip(ui->draw_list);
    if (app->focus == Focus::FindStrip && !strip->is_line_popup_open) {
        bool is_pattern = strip->focused_field == FindStripField::Pattern;
        Rectangle field_rectangle = pattern_rectangle;
        if (!is_pattern) field_rectangle.y += metrics->row_height + gap;
        find_strip_tell_caret(app, field_rectangle, find_strip_focused_field(strip));
    }

    // The controls act when all of them are drawn: an action may close the strip or change the document.
    if (was_pattern_pressed || was_replacement_pressed) {
        FindStripField field = was_pattern_pressed ? FindStripField::Pattern : FindStripField::Replacement;
        editing_end_composition(app);
        strip->focused_field = field;
        app->focus = Focus::FindStrip;
        find_strip_follow_focus(app);
        app->caret_blink_start_nanoseconds = app_time_nanoseconds(app);
        app->is_draw_needed = true;
    }
    if (was_case_pressed) strip->options.is_case_sensitive = !strip->options.is_case_sensitive;
    if (was_word_pressed) strip->options.is_whole_word = !strip->options.is_whole_word;
    if (was_case_pressed || was_word_pressed) app->is_draw_needed = true;
    if (was_previous_pressed) find_strip_handle_command(app, Command::FindPrevious);
    if (was_next_pressed) find_strip_handle_command(app, Command::FindNext);
    if (was_replace_pressed) find_strip_replace(app);
    if (was_replace_all_pressed) find_strip_replace_all(app);
    if (was_close_pressed) find_strip_close(app);
}

void find_strip_draw_popup(App *app, Rectangle) {
    FindStrip *strip = &app->find_strip;
    if (!strip->is_line_popup_open) return;
    FindTarget target;
    if (!find_target(app, &target)) {
        find_strip_close_line_popup(app, Focus::EditorArea);
        return;
    }
    Ui *ui = &app->ui;
    const UiMetrics *metrics = &ui->metrics;
    Rectangle popup = app_popup_rectangle(app, FIND_STRIP_LINE_FIELD_CELL_COUNT, 3);
    bool was_pressed_outside = ui_popup_begin(ui, ui_id(string_literal("go to line popup"), 0), popup);
    float x = popup.x + metrics->border + metrics->padding_x;
    float y = popup.y + metrics->border + floorf(metrics->row_height / 2.0f);
    float width = popup.width - 2.0f * (metrics->border + metrics->padding_x);
    ui_text(ui, x, y + metrics->padding_y, string_literal("Go to line"), ThemeColor::Text, FontStyle::Regular,
            FIND_STRIP_LINE_FIELD_CELL_COUNT);
    bool is_focused = app->focus == Focus::FindStrip && (app->window.is_focused || app->is_headless);
    Rectangle field_rectangle = {x, y + metrics->row_height, width, metrics->row_height};
    ui_text_field(ui, ui_id(string_literal("go to line field"), 0), field_rectangle, &strip->line_field, is_focused,
                  string_literal("line or line:column"));
    if (app->focus == Focus::FindStrip) find_strip_tell_caret(app, field_rectangle, &strip->line_field);
    uint8_t note_bytes[64];
    StringBuilder note = {note_bytes, 0, sizeof(note_bytes), false};
    if (strip->is_line_refused) {
        string_builder_append(&note, string_literal("not a line: 12 or 12:5"));
    } else {
        uint64_t line_count = document_line_count(target.document);
        string_builder_append_uint64(&note, line_count);
        string_builder_append(&note, line_count == 1 ? string_literal(" line") : string_literal(" lines"));
    }
    ui_text(ui, x, y + 2.0f * metrics->row_height + metrics->padding_y, string_builder_string(&note),
            strip->is_line_refused ? ThemeColor::WarningText : ThemeColor::TextDim, FontStyle::Regular,
            FIND_STRIP_LINE_FIELD_CELL_COUNT);
    ui_popup_end(ui);
    if (was_pressed_outside) find_strip_close_line_popup(app, strip->line_focus_before);
}

static uint32_t find_strip_replace_percent(const App *app) {
    const FindStrip *strip = &app->find_strip;
    if (strip->replace_state == FindStripReplaceState::Searching) {
        return job_progress_percent(&app->jobs.items[strip->replace_job_index]);
    }
    if (strip->replace_edit_count == 0) return 0;
    return (uint32_t)((uint64_t)strip->replace_applied_edit_count * 100 / strip->replace_edit_count);
}

// The position of the selected match among the counted ones, or INVALID_INDEX when no match is
// selected or it is not one of them.
static uint32_t find_strip_selected_match_index(const App *app) {
    const FindStrip *strip = &app->find_strip;
    uint32_t tab_index = app_active_tab(app);
    if (!strip->has_selected_match || tab_index == INVALID_INDEX || tab_index != strip->tab_index) return INVALID_INDEX;
    const Tab *tab = &app->tabs[tab_index];
    const AppDocument *entry = &app->documents[tab->document_index];
    const Selection *selection = &tab->view.selections.items[tab->view.main_selection_index];
    bool is_shown =
        entry->is_loaded && tab->document_index == strip->document_index &&
        entry->generation == strip->document_generation && entry->document.change_sequence == strip->change_sequence &&
        selection->anchor_offset == strip->selected_anchor_offset && selection->caret_offset == strip->selected_caret_offset;
    if (!is_shown) return INVALID_INDEX;
    uint32_t first = 0;
    uint32_t count = minimum(strip->match_count, FIND_STRIP_COUNT_LIMIT);
    while (count > 0) {
        uint32_t half = count / 2;
        if (strip->match_offsets[first + half] < strip->selected_match_offset) {
            first += half + 1;
            count -= half + 1;
        } else {
            count = half;
        }
    }
    bool is_found = first < minimum(strip->match_count, FIND_STRIP_COUNT_LIMIT) &&
                    strip->match_offsets[first] == strip->selected_match_offset;
    return is_found ? first : INVALID_INDEX;
}

String find_strip_count_text(const App *app, uint8_t *buffer, uint64_t buffer_capacity) {
    const FindStrip *strip = &app->find_strip;
    StringBuilder text = {buffer, 0, buffer_capacity, false};
    if (strip->replace_state != FindStripReplaceState::Idle) {
        string_builder_append(&text, string_literal("replacing "));
        string_builder_append_uint64(&text, find_strip_replace_percent(app));
        string_builder_append(&text, string_literal("%"));
        return string_builder_string(&text);
    }
    if (find_strip_pattern(strip).size == 0 || strip->tab_index == INVALID_INDEX) return {};
    bool is_stale = strip->pattern_generation != strip->pattern_field.text_generation;
    if (strip->has_no_match && !is_stale) {
        string_builder_append(&text, string_literal("no matches"));
    } else if (is_stale || strip->search_kind != FindStripSearchKind::None || !strip->is_count_finished) {
        string_builder_append(&text, string_literal("searching"));
    } else if (strip->match_count == 0) {
        string_builder_append(&text, string_literal("no matches"));
    } else if (strip->match_count > FIND_STRIP_COUNT_LIMIT) {
        string_builder_append(&text, string_literal("more than "));
        string_builder_append_uint64(&text, FIND_STRIP_COUNT_LIMIT);
    } else {
        uint32_t selected_index = find_strip_selected_match_index(app);
        if (selected_index != INVALID_INDEX) {
            string_builder_append_uint64(&text, selected_index + 1);
            string_builder_append(&text, string_literal(" of "));
            string_builder_append_uint64(&text, strip->match_count);
        } else {
            string_builder_append_uint64(&text, strip->match_count);
            string_builder_append(&text, strip->match_count == 1 ? string_literal(" match") : string_literal(" matches"));
        }
    }
    return string_builder_string(&text);
}

// What one update may still search.
struct FindBudget {
    uint64_t end_nanoseconds;
    uint64_t remaining_size;   // counts in a headless run only
    bool is_headless;
};

static bool find_budget_is_used_up(const FindBudget *budget) {
    return budget->is_headless ? budget->remaining_size == 0 : time_now_nanoseconds() >= budget->end_nanoseconds;
}

static void find_budget_take(FindBudget *budget, uint64_t size) {
    budget->remaining_size -= minimum(budget->remaining_size, maximum<uint64_t>(size, 1));
}

static const char *const FIND_WRAPPED_FORWARD_MESSAGE = "the search went on from the start of the document";
static const char *const FIND_WRAPPED_BACKWARD_MESSAGE = "the search went on from the end of the document";

static void find_strip_select_match(App *app, const FindTarget *target, uint64_t match_offset) {
    FindStrip *strip = &app->find_strip;
    bool is_backward = strip->search_kind == FindStripSearchKind::Previous;
    strip->search_kind = FindStripSearchKind::None;
    view_select_range(target->view, target->document, match_offset, match_offset + find_strip_pattern(strip).size);
    const Selection *selection = find_main_selection(target);
    strip->has_selected_match = true;
    strip->selected_match_offset = match_offset;
    strip->selected_anchor_offset = selection->anchor_offset;
    strip->selected_caret_offset = selection->caret_offset;
    target->tab->should_scroll_to_caret = true;
    app->caret_blink_start_nanoseconds = app_time_nanoseconds(app);
    app->is_draw_needed = true;

    String forward_message = string_from_c_string(FIND_WRAPPED_FORWARD_MESSAGE);
    String backward_message = string_from_c_string(FIND_WRAPPED_BACKWARD_MESSAGE);
    if (strip->has_search_wrapped) {
        status_line_set_message(app, MessageKind::Information, is_backward ? backward_message : forward_message);
    } else if (string_equals(status_line_message(app), forward_message) ||
               string_equals(status_line_message(app), backward_message)) {
        status_line_set_message(app, MessageKind::Information, {});
    }
}

// Searches ranges for the running search until it has ended or the budget is used up.
static void find_strip_step_search(App *app, const FindTarget *target, FindBudget *budget) {
    FindStrip *strip = &app->find_strip;
    String pattern = find_strip_pattern(strip);
    const Document *document = target->document;
    while (strip->search_kind != FindStripSearchKind::None && !find_budget_is_used_up(budget)) {
        bool is_backward = strip->search_kind == FindStripSearchKind::Previous;
        uint64_t match_offset = INVALID_OFFSET;
        bool is_part_searched = false;
        if (is_backward) {
            uint64_t remaining_size = strip->search_offset - minimum(strip->search_offset, strip->search_end_offset);
            uint64_t range_size = minimum(FIND_STRIP_RANGE_SIZE, remaining_size);
            uint64_t start_offset = strip->search_offset - range_size;
            match_offset = document_search_backward(document, pattern, strip->options, start_offset, strip->search_offset);
            strip->search_offset = start_offset;
            is_part_searched = range_size == remaining_size;
            find_budget_take(budget, range_size);
        } else {
            uint64_t remaining_size = strip->search_end_offset - minimum(strip->search_end_offset, strip->search_offset);
            uint64_t range_size = minimum(FIND_STRIP_RANGE_SIZE, remaining_size);
            uint64_t end_offset = strip->search_offset + range_size;
            match_offset = document_search_forward(document, pattern, strip->options, strip->search_offset, end_offset);
            strip->search_offset = end_offset;
            is_part_searched = range_size == remaining_size;
            find_budget_take(budget, range_size);
        }
        if (match_offset != INVALID_OFFSET) {
            find_strip_select_match(app, target, match_offset);
        } else if (is_part_searched && !strip->has_search_wrapped) {
            strip->has_search_wrapped = true;
            strip->search_offset = is_backward ? document->size : 0;
            strip->search_end_offset = strip->search_origin_offset;
        } else if (is_part_searched) {
            // Every offset of the document was looked at: the count is known as well.
            bool should_report = strip->search_kind != FindStripSearchKind::First || !strip->is_open;
            strip->search_kind = FindStripSearchKind::None;
            strip->has_no_match = true;
            strip->match_count = 0;
            strip->is_count_finished = true;
            if (should_report) find_strip_report(app, MessageKind::Warning, string_literal("the document has no match"));
            app->is_draw_needed = true;
        }
    }
}

// Counts on, in the order document_snapshot_search_matches finds matches: each one at or behind
// the end of the one before it.
static void find_strip_step_count(App *app, const FindTarget *target, FindBudget *budget) {
    FindStrip *strip = &app->find_strip;
    String pattern = find_strip_pattern(strip);
    const Document *document = target->document;
    while (!strip->is_count_finished && !find_budget_is_used_up(budget)) {
        uint64_t end_offset = strip->count_offset + minimum(FIND_STRIP_RANGE_SIZE, document->size - strip->count_offset);
        uint64_t match_offset = document_search_forward(document, pattern, strip->options, strip->count_offset, end_offset);
        uint64_t next_offset = match_offset != INVALID_OFFSET ? match_offset + pattern.size : end_offset;
        find_budget_take(budget, next_offset - strip->count_offset);
        strip->count_offset = next_offset;
        if (match_offset != INVALID_OFFSET && strip->match_count == FIND_STRIP_COUNT_LIMIT) {
            strip->match_count += 1;
            strip->is_count_finished = true;
        } else if (match_offset != INVALID_OFFSET) {
            strip->match_offsets[strip->match_count] = match_offset;
            strip->match_count += 1;
        }
        if (strip->count_offset >= document->size) strip->is_count_finished = true;
        if (strip->is_count_finished) app->is_draw_needed = true;
    }
}

static void find_strip_update_searches(App *app) {
    FindStrip *strip = &app->find_strip;
    FindTarget target;
    if (!find_target(app, &target)) {
        if (strip->tab_index != INVALID_INDEX) find_strip_start_over(app, nullptr);
        return;
    }
    if (strip->replace_state == FindStripReplaceState::Applying || strip->replace_state == FindStripReplaceState::Reverting)
        return;
    bool has_pattern = find_strip_pattern(strip).size > 0;
    if (!find_strip_is_current(strip, &target)) {
        bool is_pattern_changed = strip->pattern_generation != strip->pattern_field.text_generation ||
                                  strip->searched_options.is_case_sensitive != strip->options.is_case_sensitive ||
                                  strip->searched_options.is_whole_word != strip->options.is_whole_word;
        FindStripSearchKind kind = strip->search_kind;
        if (is_pattern_changed && strip->is_open) kind = FindStripSearchKind::First;
        find_strip_start_over(app, &target);
        if (kind != FindStripSearchKind::None && has_pattern) {
            view_follow_document(target.view, target.document);
            find_strip_begin_search(app, &target, kind, find_strip_search_origin(strip, &target, kind));
        }
    }
    if (!has_pattern) return;

    FindBudget budget = {};
    budget.is_headless = app->is_headless;
    budget.end_nanoseconds = time_now_nanoseconds() + FIND_STRIP_BUDGET_NANOSECONDS;
    budget.remaining_size = FIND_STRIP_HEADLESS_STEP_SIZE;
    bool was_working = strip->search_kind != FindStripSearchKind::None || (strip->is_open && !strip->is_count_finished);
    find_strip_step_search(app, &target, &budget);
    if (strip->is_open && strip->search_kind == FindStripSearchKind::None) find_strip_step_count(app, &target, &budget);
    bool is_working = strip->search_kind != FindStripSearchKind::None || (strip->is_open && !strip->is_count_finished);
    if (is_working) {
        app_request_frame(app);
        uint64_t now = app_time_nanoseconds(app);
        if (now >= strip->progress_drawn_nanoseconds + FIND_STRIP_PROGRESS_INTERVAL_NANOSECONDS) {
            strip->progress_drawn_nanoseconds = now;
            app->is_draw_needed = true;
        }
    } else if (was_working) {
        app->is_draw_needed = true;
    }
}

void find_strip_replace(App *app) {
    FindStrip *strip = &app->find_strip;
    FindTarget target;
    if (!find_target(app, &target)) {
        find_strip_report(app, MessageKind::Warning, string_literal("there is no document to replace in"));
        return;
    }
    if (find_strip_is_refused(app, &target)) return;
    view_follow_document(target.view, target.document);
    if (!find_strip_has_selected_match(strip, &target)) {
        find_strip_find_relative(app, FindStripSearchKind::Next);
        return;
    }
    String replacement = ui_text_field_text(&strip->replacement_field);
    DocumentEdit edit = {strip->selected_match_offset, find_strip_pattern(strip).size, replacement};
    uint64_t undo_group = view_begin_undo_group(target.view, target.document);
    if (!document_apply_edits(target.document, &edit, 1, undo_group)) {
        find_strip_report_refused_edit(app, &target, replacement.size);
        return;
    }
    uint64_t end_offset = edit.offset + replacement.size;
    find_strip_put_caret(&target, end_offset);
    target.tab->should_scroll_to_caret = true;
    find_strip_begin_search(app, &target, FindStripSearchKind::Next, end_offset);
}

void find_strip_replace_all(App *app) {
    FindStrip *strip = &app->find_strip;
    FindTarget target;
    if (!find_target(app, &target)) {
        find_strip_report(app, MessageKind::Warning, string_literal("there is no document to replace in"));
        return;
    }
    if (find_strip_is_refused(app, &target)) return;
    uint32_t document_index = target.tab->document_index;
    if (!app_document_begin_job(app, document_index)) {
        find_strip_report(app, MessageKind::Warning, string_literal("the document is being reloaded: nothing was replaced"));
        return;
    }
    uint32_t job_index = job_allocate(app, (uint8_t)FindStripJobKind::ReplaceAll);
    Job *job = job_index != INVALID_INDEX ? &app->jobs.items[job_index] : nullptr;
    FindReplaceRequest *request = job != nullptr ? &job->find_strip_parameters.request : nullptr;
    bool is_prepared = job != nullptr && document_snapshot_create(&request->snapshot, target.document, &job->arena);
    if (is_prepared) {
        request->pattern = string_copy(find_strip_pattern(strip), &job->arena);
        request->replacement = string_copy(ui_text_field_text(&strip->replacement_field), &job->arena);
        is_prepared = request->pattern.data != nullptr && request->replacement.data != nullptr;
    }
    if (!is_prepared) {
        if (job != nullptr) job_discard(app, job_index);
        app_document_end_job(app, document_index);
        find_strip_report(app, MessageKind::Warning,
                          string_literal("too many jobs are at work: nothing was replaced, try again"));
        return;
    }
    request->options = strip->options;
    request->added_room = DOCUMENT_ADDED_SIZE_LIMIT - target.document->added.size;
    job->document_index = document_index;
    job->tab_index = target.tab_index;
    job->find_strip_parameters.document_generation = target.entry->generation;
    strip->replace_state = FindStripReplaceState::Searching;
    strip->replace_job_index = job_index;
    strip->replace_document_index = document_index;
    strip->replace_document_generation = target.entry->generation;
    strip->has_replace_document_job = true;
    job_start(app, job_index, JOB_LANE_NONE);
    find_strip_report(app, MessageKind::Information,
                      string_literal("replace all is searching; Escape in the find strip cancels it"));
}

void find_strip_execute_job(Job *job) {
    if (job->kind == (uint8_t)FindStripJobKind::Release) {
        arena_destroy(&job->find_strip_parameters.released_arena);
        return;
    }
    FindStripJobResult *result = &job->find_strip_result;
    result->arena = arena_create(FIND_REPLACE_ARENA_SIZE);
    result->result =
        find_replace_plan_create(&result->plan, &job->find_strip_parameters.request, &result->arena, &job->control);
    if (result->result != FindReplaceResult::Ok) arena_destroy(&result->arena);
}

static void find_strip_append_size(StringBuilder *message, uint64_t size) {
    if (size >= 1ull << 30) {
        string_builder_append_double(message, (double)size / (double)(1ull << 30), 1);
        string_builder_append(message, string_literal(" GB"));
    } else if (size >= 1ull << 20) {
        string_builder_append_double(message, (double)size / (double)(1ull << 20), 1);
        string_builder_append(message, string_literal(" MB"));
    } else {
        string_builder_append_uint64(message, size);
        string_builder_append(message, size == 1 ? string_literal(" byte") : string_literal(" bytes"));
    }
}

static void find_strip_append_match_count(StringBuilder *message, uint64_t match_count) {
    string_builder_append_uint64(message, match_count);
    string_builder_append(message, match_count == 1 ? string_literal(" match") : string_literal(" matches"));
}

// The replace all is over: what it held is given back.
static void find_strip_release_arena(App *app, Arena *arena) {
    // Giving a gigabyte back to the system takes milliseconds: a job does it when one is free.
    bool is_large = arena->used_size > FIND_STRIP_APPLIED_SIZE;
    uint32_t job_index =
        is_large && !app->is_closing ? job_allocate(app, (uint8_t)FindStripJobKind::Release) : INVALID_INDEX;
    if (job_index != INVALID_INDEX) {
        app->jobs.items[job_index].find_strip_parameters.released_arena = *arena;
        *arena = {};
        job_start(app, job_index, JOB_LANE_NONE);
    }
    arena_destroy(arena);
}

static void find_strip_end_replace_all(App *app) {
    FindStrip *strip = &app->find_strip;
    find_strip_release_arena(app, &strip->replace_arena);
    strip->replace_state = FindStripReplaceState::Idle;
    strip->replace_job_index = INVALID_INDEX;
    strip->replace_document_index = INVALID_INDEX;
    strip->replace_edits = nullptr;
    strip->replace_edit_count = 0;
    strip->replace_applied_edit_count = 0;
    strip->replace_held_frame_count = 0;
    app->is_draw_needed = true;
    const StatusLine *line = &app->status_line;
    if (app->waiting_events.count > 0 && line->message_size > 0 && line->message_kind != MessageKind::Information &&
        !app->is_closing) {
        memcpy(strip->waiting_problem, line->message, line->message_size);
        strip->waiting_problem_size = line->message_size;
        strip->waiting_problem_sequence = line->message_sequence;
        strip->waiting_problem_kind = line->message_kind;
    }
}

static void find_strip_show_waiting_problem(App *app) {
    FindStrip *strip = &app->find_strip;
    if (strip->waiting_problem_size == 0 || app->waiting_events.count > 0) return;
    const StatusLine *line = &app->status_line;
    bool was_dismissed = line->message_size == 0 && line->message_sequence == strip->waiting_problem_sequence + 1;
    if (was_dismissed) {
        find_strip_report(app, strip->waiting_problem_kind, {strip->waiting_problem, strip->waiting_problem_size});
    }
    strip->waiting_problem_size = 0;
}

// The document of the replace all when it is still the one the job searched and has the state
// this part left it in; null otherwise.
static Document *find_strip_replace_document(App *app) {
    FindStrip *strip = &app->find_strip;
    AppDocument *entry = &app->documents[strip->replace_document_index];
    bool is_same = entry->is_used && entry->is_loaded && !entry->is_closing &&
                   entry->generation == strip->replace_document_generation &&
                   entry->document.state_id == strip->replace_state_id;
    return is_same ? &entry->document : nullptr;
}

void find_strip_handle_job(App *app, uint32_t job_index) {
    FindStrip *strip = &app->find_strip;
    Job *job = &app->jobs.items[job_index];
    if (job->kind == (uint8_t)FindStripJobKind::Release) return;
    FindStripJobResult *result = &job->find_strip_result;
    const FindReplacePlan *plan = &result->plan;
    if (strip->has_replace_document_job) app_document_end_job(app, strip->replace_document_index);
    strip->has_replace_document_job = false;
    strip->replace_state_id = job->find_strip_parameters.request.snapshot.state_id;
    Document *document = find_strip_replace_document(app);
    uint32_t tab_index = document != nullptr ? tab_find_for_document(app, strip->replace_document_index) : INVALID_INDEX;
    bool is_started = false;
    if (app->is_closing) {
        find_strip_release_arena(app, &result->arena);
    } else if (result->result == FindReplaceResult::Cancelled) {
        find_strip_report(app, MessageKind::Information, string_literal("replace all was cancelled: nothing was replaced"));
    } else if (result->result == FindReplaceResult::NoMatches) {
        find_strip_report(app, MessageKind::Warning, string_literal("the document has no match: nothing was replaced"));
    } else if (result->result != FindReplaceResult::Ok) {
        StringBuilder message = status_line_begin_message(app, MessageKind::Warning);
        string_builder_append(&message, string_literal("replace all of "));
        find_strip_append_match_count(&message, plan->match_count);
        string_builder_append(&message, string_literal(" needs "));
        if (plan->text_size == UINT64_MAX) {
            string_builder_append(&message, string_literal("more than 16 EB"));
        } else {
            find_strip_append_size(&message, plan->text_size);
        }
        string_builder_append(&message, string_literal(" of new text, and "));
        if (result->result == FindReplaceResult::NoRoomInDocument) {
            string_builder_append(&message, string_literal("the document has room for "));
            find_strip_append_size(&message, job->find_strip_parameters.request.added_room);
            string_builder_append(&message, string_literal(": nothing was replaced"));
            if (document != nullptr) {
                app->documents[strip->replace_document_index].should_reload_after_save = true;
                string_builder_append(&message, string_from_c_string(FIND_SAVE_MESSAGE));
            }
        } else {
            string_builder_append(&message, string_literal("the limit is "));
            find_strip_append_size(&message, FIND_REPLACE_TEXT_SIZE_LIMIT);
            string_builder_append(&message, string_literal(": nothing was replaced"));
        }
        status_line_end_message(app, &message);
    } else if (document == nullptr || tab_index == INVALID_INDEX) {
        find_strip_release_arena(app, &result->arena);
        find_strip_report(app, MessageKind::Warning,
                          string_literal("the document changed while replace all searched: nothing was replaced"));
    } else if (2 * (uint64_t)plan->edit_count >
                   DOCUMENT_PIECE_LIMIT - minimum(document->piece_count, DOCUMENT_PIECE_LIMIT) ||
               plan->text_size > DOCUMENT_ADDED_SIZE_LIMIT - document->added.size) {
        find_strip_release_arena(app, &result->arena);
        StringBuilder message = status_line_begin_message(app, MessageKind::Warning);
        string_builder_append(&message, app_document_name(app, strip->replace_document_index));
        string_builder_append(&message, string_literal(" has no room for the edits that replace "));
        find_strip_append_match_count(&message, plan->match_count);
        string_builder_append(&message, string_literal(" ("));
        find_strip_append_size(&message, plan->text_size);
        string_builder_append(&message, string_literal(" of new text): nothing was replaced"));
        string_builder_append(&message, string_from_c_string(FIND_SAVE_MESSAGE));
        status_line_end_message(app, &message);
        app->documents[strip->replace_document_index].should_reload_after_save = true;
    } else {
        is_started = true;
    }
    if (!is_started) {
        find_strip_end_replace_all(app);
        return;
    }
    strip->replace_arena = result->arena;
    result->arena = {};
    strip->replace_edits = plan->edits;
    strip->replace_edit_count = plan->edit_count;
    strip->replace_applied_edit_count = 0;
    strip->replace_match_count = plan->match_count;
    strip->replace_state = FindStripReplaceState::Applying;
    strip->replace_job_index = INVALID_INDEX;
    strip->replace_undo_group = view_begin_undo_group(&app->tabs[tab_index].view, document);
    strip->progress_drawn_nanoseconds = app_time_nanoseconds(app);
}

static void find_strip_report_replace_progress(App *app, String verb) {
    FindStrip *strip = &app->find_strip;
    uint64_t now = app_time_nanoseconds(app);
    if (now < strip->progress_drawn_nanoseconds + FIND_STRIP_PROGRESS_INTERVAL_NANOSECONDS) return;
    strip->progress_drawn_nanoseconds = now;
    StringBuilder message = status_line_begin_message(app, MessageKind::Information);
    string_builder_append(&message, verb);
    find_strip_append_match_count(&message, strip->replace_match_count);
    string_builder_append(&message, string_literal(": "));
    string_builder_append_uint64(&message, find_strip_replace_percent(app));
    string_builder_append(&message, string_literal("%"));
    status_line_end_message(app, &message);
    app->is_draw_needed = true;
}

// One step of a replace all: looks after its job, or puts the next edits into the document, or
// takes some back.
static void find_strip_update_replace_all(App *app) {
    FindStrip *strip = &app->find_strip;
    if (strip->replace_state == FindStripReplaceState::Idle) return;
    if (strip->replace_state == FindStripReplaceState::Searching) {
        // A document that is about to be closed or replaced waits for this job.
        const AppDocument *entry = &app->documents[strip->replace_document_index];
        if (entry->is_closing || entry->has_reloaded_document) job_request_cancel(app, strip->replace_job_index);
        uint64_t now = app_time_nanoseconds(app);
        if (!app->is_headless && now >= strip->progress_drawn_nanoseconds + FIND_STRIP_PROGRESS_INTERVAL_NANOSECONDS) {
            strip->progress_drawn_nanoseconds = now;
            app->is_draw_needed = true;
        }
        if (!app->is_headless) {
            app_request_frame_at(app, strip->progress_drawn_nanoseconds + FIND_STRIP_PROGRESS_INTERVAL_NANOSECONDS);
        }
        return;
    }
    Document *document = find_strip_replace_document(app);
    if (document == nullptr) {
        bool is_untouched = strip->replace_state == FindStripReplaceState::Applying && strip->replace_applied_edit_count == 0;
        find_strip_report(app, MessageKind::Warning,
                          is_untouched
                              ? string_literal("the document changed while replace all searched: nothing was replaced")
                              : string_literal("the document was closed or reloaded while its matches were replaced"));
        find_strip_end_replace_all(app);
        return;
    }
    if (strip->replace_state == FindStripReplaceState::Applying &&
        strip->replace_held_frame_count < FIND_STRIP_HELD_FRAME_COUNT) {
        strip->replace_held_frame_count += 1;
        app->is_input_held = true;
        app_request_frame(app);
        return;
    }
    if (strip->replace_state == FindStripReplaceState::Applying) {
        uint32_t remaining_count = strip->replace_edit_count - strip->replace_applied_edit_count;
        uint32_t edit_count = 0;
        uint64_t text_size = 0;
        while (edit_count < minimum(remaining_count, FIND_STRIP_APPLIED_EDIT_LIMIT)) {
            uint64_t edit_text_size = strip->replace_edits[remaining_count - edit_count - 1].inserted.size;
            if (edit_count > 0 && text_size + edit_text_size > FIND_STRIP_APPLIED_SIZE) break;
            text_size += edit_text_size;
            edit_count += 1;
        }
        const DocumentEdit *edits = strip->replace_edits + (remaining_count - edit_count);
        if (document_apply_edits(document, edits, edit_count, strip->replace_undo_group)) {
            strip->replace_applied_edit_count += edit_count;
            strip->replace_state_id = document->state_id;
        } else if (strip->replace_applied_edit_count == 0) {
            StringBuilder message = status_line_begin_message(app, MessageKind::Warning);
            string_builder_append(&message, app_document_name(app, strip->replace_document_index));
            string_builder_append(&message, string_literal(" refused the edits: nothing was replaced"));
            status_line_end_message(app, &message);
            find_strip_end_replace_all(app);
            return;
        } else {
            strip->replace_state = FindStripReplaceState::Reverting;
        }
    } else {
        uint64_t undo_group = 0;
        const DocumentUndoRecord *records = document->undo_records.items;
        bool is_group_left = document->applied_undo_record_count > 0 &&
                             records[document->applied_undo_record_count - 1].undo_group == strip->replace_undo_group;
        DocumentUndoResult result = is_group_left ? document_undo(document, VIEW_UNDO_STEP_EDIT_LIMIT, &undo_group)
                                                  : DocumentUndoResult::NothingToDo;
        strip->replace_state_id = document->state_id;
        if (result != DocumentUndoResult::Unfinished) {
            document_discard_redo(document);
            StringBuilder message = status_line_begin_message(app, MessageKind::Error);
            string_builder_append(&message, app_document_name(app, strip->replace_document_index));
            string_builder_append(&message,
                                  string_literal(" refused a part of the edits: they were taken back, nothing is replaced"));
            status_line_end_message(app, &message);
            find_strip_end_replace_all(app);
            return;
        }
    }
    if (strip->replace_state == FindStripReplaceState::Applying &&
        strip->replace_applied_edit_count == strip->replace_edit_count) {
        StringBuilder message = status_line_begin_message(app, MessageKind::Information);
        string_builder_append(&message, string_literal("replaced "));
        find_strip_append_match_count(&message, strip->replace_match_count);
        status_line_end_message(app, &message);
        find_strip_end_replace_all(app);
        return;
    }
    app->is_input_held = true;
    app_request_frame(app);
    find_strip_report_replace_progress(app, strip->replace_state == FindStripReplaceState::Applying
                                                ? string_literal("replacing ")
                                                : string_literal("taking back the edits of "));
}

void find_strip_update(App *app) {
    find_strip_follow_focus(app);
    find_strip_show_waiting_problem(app);
    find_strip_update_replace_all(app);
    find_strip_update_searches(app);
}

void find_strip_destroy(App *app) {
    FindStrip *strip = &app->find_strip;
    arena_destroy(&strip->replace_arena);
    arena_destroy(&strip->clipboard_arena);
    *strip = {};
}
