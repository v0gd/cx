#include "app/status_line.h"

#include <math.h>

#include "app/app.h"
#include "text/unicode.h"
#include "text/utf8.h"

StringBuilder status_line_begin_message(App *app, MessageKind kind) {
    StatusLine *line = &app->status_line;
    if (line->message_size > 0 && kind < line->message_kind) return {};
    line->message_size = 0;
    line->message_kind = kind;
    line->message_sequence += 1;
    app->is_draw_needed = true;
    StringBuilder builder = {};
    builder.data = line->message;
    builder.capacity = STATUS_MESSAGE_SIZE_LIMIT;
    return builder;
}

void status_line_end_message(App *app, const StringBuilder *message) {
    StatusLine *line = &app->status_line;
    if (message->data != line->message) return;
    uint64_t size = minimum<uint64_t>(message->size, STATUS_MESSAGE_SIZE_LIMIT);
    // A message that was cut may end inside a code point, which would be drawn as escapes.
    if (message->is_truncated) size = utf8_step_start({line->message, size}, size);
    line->message_size = (uint32_t)size;
}

void status_line_set_message(App *app, MessageKind kind, String text) {
    if (text.size == 0) {
        StatusLine *line = &app->status_line;
        line->message_size = 0;
        line->message_kind = kind;
        line->message_sequence += 1;
        app->is_draw_needed = true;
        return;
    }
    StringBuilder message = status_line_begin_message(app, kind);
    string_builder_append(&message, text);
    status_line_end_message(app, &message);
}

void status_line_append_path(StringBuilder *message, String path) {
    if (path.size > STATUS_MESSAGE_PATH_SIZE_LIMIT) {
        uint64_t start_offset = path.size - STATUS_MESSAGE_PATH_SIZE_LIMIT;
        // Forward to where a code point starts: at most three continuation bytes are skipped.
        while (start_offset < path.size && (path.data[start_offset] & 0xC0) == 0x80) start_offset += 1;
        string_builder_append(message, string_literal("\xE2\x80\xA6"));
        path = string_slice(path, start_offset, path.size);
    }
    string_builder_append(message, path);
}

void status_line_dismiss_problem(App *app) {
    StatusLine *line = &app->status_line;
    if (line->message_kind == MessageKind::Information || line->message_size == 0) return;
    line->message_size = 0;
    line->message_sequence += 1;
    app->is_draw_needed = true;
}

String status_line_message(const App *app) {
    return {app->status_line.message, app->status_line.message_size};
}

void status_line_add_item(App *app, String text, ThemeColor color) {
    StatusLine *line = &app->status_line;
    if (line->item_count == STATUS_ITEM_LIMIT) return;
    StatusItem *item = &line->items[line->item_count];
    uint64_t size = minimum<uint64_t>(text.size, STATUS_ITEM_SIZE_LIMIT);
    size = utf8_step_start(text, size);
    memcpy(item->text, text.data, size);
    item->text_size = (uint32_t)size;
    item->color = color;
    item->command = Command::None;
    item->is_continuation = false;
    item->is_left_out = false;
    line->item_count += 1;
}

void status_line_add_button_item(App *app, String text, ThemeColor color, Command command) {
    StatusLine *line = &app->status_line;
    uint32_t item_count = line->item_count;
    status_line_add_item(app, text, color);
    if (line->item_count > item_count) line->items[item_count].command = command;
}

void status_line_continue_item(App *app, String text, ThemeColor color) {
    StatusLine *line = &app->status_line;
    uint32_t item_count = line->item_count;
    if (item_count == 0) return;
    status_line_add_item(app, text, color);
    if (line->item_count > item_count) line->items[item_count].is_continuation = true;
}

static void status_line_add_built_item(App *app, const StringBuilder *text) {
    status_line_add_item(app, string_builder_string(text), ThemeColor::TextDim);
}

static void status_line_add_progress_item(App *app, const AppDocument *entry) {
    uint32_t job_index = entry->load_job_index != INVALID_INDEX ? entry->load_job_index : entry->save_job_index;
    if (job_index == INVALID_INDEX) return;
    uint8_t bytes[STATUS_ITEM_SIZE_LIMIT];
    StringBuilder text = {bytes, 0, sizeof(bytes), false};
    string_builder_append(&text,
                          entry->load_job_index != INVALID_INDEX ? string_literal("loading ") : string_literal("saving "));
    string_builder_append_uint64(&text, job_progress_percent(&app->jobs.items[job_index]));
    string_builder_append_byte(&text, '%');
    status_line_add_item(app, string_builder_string(&text), ThemeColor::Text);
}

uint64_t status_line_place_offset(const Document *document, uint64_t line, uint64_t column) {
    line = minimum(maximum<uint64_t>(line, 1), document_line_count(document)) - 1;
    LineRange line_range = document_line_range(document, line);
    uint64_t content_size = line_range.content_end_offset - line_range.start_offset;
    // A cluster that starts within the first SEGMENT_SIZE_LIMIT bytes is read whole.
    uint8_t bytes[SEGMENT_SIZE_LIMIT + CLUSTER_SIZE_LIMIT];
    uint64_t read_size = minimum<uint64_t>(content_size, sizeof(bytes));
    document_read(document, line_range.start_offset, bytes, read_size);
    uint64_t offset = 0;
    uint64_t cluster_count = 0;
    while (cluster_count + 1 < column && offset < content_size && offset < SEGMENT_SIZE_LIMIT) {
        offset += cluster_next(bytes + offset, read_size - offset).size;
        cluster_count += 1;
    }
    if (cluster_count + 1 < column && offset < content_size) offset = maximum(column - 1, offset);
    return line_range.start_offset + minimum(offset, content_size);
}

static void status_line_add_caret_items(App *app, const Tab *tab, const AppDocument *entry) {
    const Document *document = &entry->document;
    const View *view = &tab->view;
    uint8_t bytes[STATUS_ITEM_SIZE_LIMIT];
    StringBuilder text = {bytes, 0, sizeof(bytes), false};
    if (view->selections.count > 0 && view->main_selection_index < view->selections.count) {
        uint64_t caret_offset = minimum(view->selections.items[view->main_selection_index].caret_offset, document->size);
        uint64_t line = document_line_at_offset(document, caret_offset);
        uint64_t size_in_line = caret_offset - document_line_range(document, line).start_offset;
        string_builder_append(&text, string_literal("line "));
        string_builder_append_uint64(&text, line + 1);
        if (size_in_line <= SEGMENT_SIZE_LIMIT) {
            uint8_t line_bytes[SEGMENT_SIZE_LIMIT];
            document_read(document, caret_offset - size_in_line, line_bytes, size_in_line);
            uint64_t cluster_count = 0;
            for (uint64_t offset = 0; offset < size_in_line; cluster_count += 1) {
                offset += cluster_next(line_bytes + offset, size_in_line - offset).size;
            }
            string_builder_append(&text, string_literal(", column "));
            string_builder_append_uint64(&text, cluster_count + 1);
        } else {
            string_builder_append(&text, string_literal(", byte "));
            string_builder_append_uint64(&text, size_in_line + 1);
        }
        status_line_add_built_item(app, &text);
    }
    uint64_t selected_size = 0;
    for (uint64_t index = 0; index < view->selections.count; index += 1) {
        const Selection *selection = &view->selections.items[index];
        selected_size += maximum(selection->anchor_offset, selection->caret_offset) -
                         minimum(selection->anchor_offset, selection->caret_offset);
    }
    if (view->selections.count > 1) {
        text.size = 0;
        string_builder_append_uint64(&text, view->selections.count);
        string_builder_append(&text, string_literal(" selections"));
        status_line_add_built_item(app, &text);
    }
    if (selected_size > 0) {
        text.size = 0;
        string_builder_append_uint64(&text, selected_size);
        string_builder_append(&text,
                              selected_size == 1 ? string_literal(" byte selected") : string_literal(" bytes selected"));
        status_line_add_built_item(app, &text);
    }
}

static void status_line_add_document_items(App *app, const AppDocument *entry) {
    uint8_t bytes[STATUS_ITEM_SIZE_LIMIT];
    StringBuilder text = {bytes, 0, sizeof(bytes), false};
    String encoding = string_literal("UTF-8");
    if (entry->encoding == FileEncoding::Utf16LittleEndian) encoding = string_literal("UTF-16 LE");
    if (entry->encoding == FileEncoding::Utf16BigEndian) encoding = string_literal("UTF-16 BE");
    if (entry->encoding == FileEncoding::Utf8 && entry->has_byte_order_mark) encoding = string_literal("UTF-8 BOM");
    status_line_add_item(app, encoding, ThemeColor::TextDim);
    bool is_line_feed = entry->line_terminator == LineTerminator::LineFeed;
    String line_terminator = is_line_feed ? string_literal("LF") : string_literal("CRLF");
    if (entry->content.text.has_mixed_line_terminators) {
        line_terminator = is_line_feed ? string_literal("LF and CRLF") : string_literal("CRLF and LF");
    }
    status_line_add_item(app, line_terminator, ThemeColor::TextDim);
    if (entry->should_indent_with_spaces) {
        string_builder_append_uint64(&text, entry->indent_width);
        string_builder_append(&text, entry->indent_width == 1 ? string_literal(" space") : string_literal(" spaces"));
        status_line_add_built_item(app, &text);
    } else {
        status_line_add_item(app, string_literal("tab characters"), ThemeColor::TextDim);
    }
    status_line_add_item(app, language_name(entry->language), ThemeColor::TextDim);
}

void status_line_draw(App *app, Rectangle rectangle) {
    Ui *ui = &app->ui;
    const UiMetrics *metrics = &ui->metrics;
    StatusLine *line = &app->status_line;
    line->item_count = 0;
    uint32_t tab_index = app_active_tab(app);
    project_git_add_status_items(app);
    uint32_t git_item_count = line->item_count;
    uint32_t property_first_index = line->item_count;
    if (tab_index != INVALID_INDEX) {
        const Tab *tab = &app->tabs[tab_index];
        const AppDocument *entry = &app->documents[tab->document_index];
        status_line_add_progress_item(app, entry);
        if (entry->is_loaded) status_line_add_caret_items(app, tab, entry);
        property_first_index = line->item_count;
        if (entry->is_loaded) status_line_add_document_items(app, entry);
    }

    draw_list_push_clip(ui->draw_list, rectangle);
    draw_list_add_rectangle(ui->draw_list, rectangle, app->theme.colors[(uint32_t)ThemeColor::PanelBackground]);
    draw_list_add_rectangle(ui->draw_list, {rectangle.x, rectangle.y, rectangle.width, metrics->border},
                            app->theme.colors[(uint32_t)ThemeColor::Border]);

    float text_y = rectangle.y + metrics->border + metrics->padding_y;
    float message_x = rectangle.x + metrics->padding_x;
    String message = status_line_message(app);
    float message_room = 0.0f;
    if (message.size > 0) {
        float wanted_width = (float)text_cell_count(message) * metrics->cell_width + metrics->padding_x;
        message_room = minimum(wanted_width, floorf(rectangle.width * STATUS_MESSAGE_WIDTH_SHARE));
    }
    // The width of an item with its continuations, at the index of the item.
    float widths[STATUS_ITEM_LIMIT] = {};
    float items_width = 0.0f;
    uint32_t item_index = 0;
    for (uint32_t index = 0; index < line->item_count; index += 1) {
        if (!line->items[index].is_continuation) {
            item_index = index;
            widths[index] = 2.0f * metrics->padding_x + metrics->border;
            items_width += widths[index];
        }
        float width = (float)text_cell_count({line->items[index].text, line->items[index].text_size}) * metrics->cell_width;
        widths[item_index] += width;
        items_width += width;
    }
    float items_room = rectangle.x + rectangle.width - message_x - message_room;
    const uint32_t range_starts[3] = {property_first_index, 0, git_item_count};
    const uint32_t range_ends[3] = {line->item_count, git_item_count, property_first_index};
    for (uint32_t range = 0; range < 3; range += 1) {
        for (uint32_t index = range_starts[range]; index < range_ends[range] && items_width > items_room; index += 1) {
            line->items[index].is_left_out = true;
            items_width -= widths[index];
        }
    }
    for (uint32_t index = 1; index < line->item_count; index += 1) {
        if (line->items[index].is_continuation) line->items[index].is_left_out = line->items[index - 1].is_left_out;
    }
    // Items are placed from the right.
    float item_x = rectangle.x + rectangle.width;
    uint32_t end_index = line->item_count;
    while (end_index > 0) {
        uint32_t first_index = end_index - 1;
        while (first_index > 0 && line->items[first_index].is_continuation) first_index -= 1;
        if (line->items[first_index].is_left_out) {
            end_index = first_index;
            continue;
        }
        float width = widths[first_index];
        item_x -= width;
        const StatusItem *first_item = &line->items[first_index];
        if (first_item->command != Command::None) {
            Rectangle button = {item_x + metrics->border, rectangle.y + metrics->border, width - metrics->border,
                                rectangle.height - metrics->border};
            UiItemState state = ui_item(ui, ui_id(string_literal("status item"), first_index), button, false);
            ThemeColor background = ThemeColor::ControlBackground;
            if (state.is_hovered) background = ThemeColor::ControlBackgroundHovered;
            if (state.is_pressed) background = ThemeColor::ControlBackgroundPressed;
            draw_list_add_rectangle(ui->draw_list, button, app->theme.colors[(uint32_t)background]);
            if (state.was_activated) app_defer_command(app, first_item->command);
        }
        draw_list_add_rectangle(ui->draw_list, {item_x, rectangle.y + metrics->border, metrics->border, rectangle.height},
                                app->theme.colors[(uint32_t)ThemeColor::Border]);
        float part_x = item_x + metrics->border + metrics->padding_x;
        for (uint32_t index = first_index; index < end_index; index += 1) {
            const StatusItem *item = &line->items[index];
            uint32_t drawn_cell_count =
                ui_text(ui, part_x, text_y, {item->text, item->text_size}, item->color, FontStyle::Regular, UINT32_MAX);
            part_x += (float)drawn_cell_count * metrics->cell_width;
        }
        end_index = first_index;
    }

    float message_width = item_x - metrics->padding_x - message_x;
    if (message_width >= metrics->cell_width) {
        ThemeColor color = ThemeColor::Text;
        if (line->message_kind == MessageKind::Warning) color = ThemeColor::WarningText;
        if (line->message_kind == MessageKind::Error) color = ThemeColor::ErrorText;
        uint32_t cell_limit = (uint32_t)minimum(message_width / metrics->cell_width, 4096.0f);
        app_draw_text(app, message_x, text_y, message, color, FontStyle::Regular, cell_limit);
    }
    draw_list_pop_clip(ui->draw_list);
}
