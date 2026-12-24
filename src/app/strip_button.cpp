#include "app/strip_button.h"

#include <math.h>

#include "app/app.h"

static float strip_button_close_width(const UiMetrics *metrics) {
    return metrics->cell_width + 2.0f * floorf(metrics->cell_width / 2.0f);
}

// Everything but the label: borders, padding, half a cell and the mark, and the close button.
static float strip_button_fixed_width(const UiMetrics *metrics) {
    return 2.0f * metrics->border + metrics->padding_x + floorf(metrics->cell_width / 2.0f) + metrics->cell_width +
           strip_button_close_width(metrics);
}

static float strip_button_width_minimum(const UiMetrics *metrics) {
    return strip_button_fixed_width(metrics) + (float)STRIP_BUTTON_LABEL_CELL_MINIMUM * metrics->cell_width;
}

float strip_button_width(const App *app, String label) {
    const UiMetrics *metrics = &app->ui.metrics;
    uint32_t cell_count = minimum(text_cell_count(label), STRIP_BUTTON_LABEL_CELL_LIMIT);
    return strip_button_fixed_width(metrics) + (float)cell_count * metrics->cell_width;
}

static float strip_row_next_page(const float *button_widths, uint32_t button_count, float border, float scroll_x,
                                 float room_width, float scroll_limit) {
    float start_x = 0.0f;
    for (uint32_t index = 0; index < button_count; index += 1) {
        if (start_x > scroll_x && start_x + button_widths[index] > scroll_x + room_width)
            return minimum(start_x, scroll_limit);
        start_x += button_widths[index] - border;
    }
    return scroll_limit;
}

static float strip_row_previous_page(const float *button_widths, uint32_t button_count, float border, float scroll_x,
                                     float room_width) {
    float start_x = 0.0f;
    float page_x = 0.0f;
    for (uint32_t index = 0; index < button_count && start_x < scroll_x; index += 1) {
        float width = button_widths[index];
        page_x = width > room_width ? start_x : start_x + width - room_width;
        start_x += width - border;
    }
    return maximum(page_x, 0.0f);
}

StripRow strip_row_begin(App *app, uint64_t id, Rectangle rectangle, const float *button_widths, uint32_t button_count,
                         uint32_t active_position, bool should_show_active, float *scroll_x) {
    Ui *ui = &app->ui;
    const UiMetrics *metrics = &ui->metrics;
    // Neighbours share a border, so a button advances by its width less one border.
    float total_width = button_count > 0 ? metrics->border : 0.0f;
    float active_start_x = 0.0f;
    float active_end_x = 0.0f;
    float last_start_x = 0.0f;
    for (uint32_t index = 0; index < button_count; index += 1) {
        last_start_x = total_width - metrics->border;
        if (index == active_position) {
            active_start_x = last_start_x;
            active_end_x = active_start_x + button_widths[index];
        }
        total_width += button_widths[index] - metrics->border;
    }
    StripRow row = {};
    row.buttons = rectangle;
    row.is_scrolling = button_count > 1 && total_width > rectangle.width;
    float scroll_button_width = ui_button_width(ui, string_literal("<"));
    float button_width_minimum = strip_button_width_minimum(metrics);
    // Each scroll button shares a border with the button of the row beside it.
    float buttons_width = rectangle.width - 2.0f * (scroll_button_width - metrics->border);
    bool has_scroll_buttons = row.is_scrolling && buttons_width >= button_width_minimum;
    if (has_scroll_buttons) {
        row.buttons.x = rectangle.x + scroll_button_width - metrics->border;
        row.buttons.width = buttons_width;
    }
    // No further than to the start of the last button: scrolling inside a button that fills the
    // row would show nothing else.
    float scroll_limit = maximum(minimum(total_width - row.buttons.width, last_start_x), 0.0f);
    if (should_show_active && active_position < button_count) {
        if (active_end_x > *scroll_x + row.buttons.width) *scroll_x = active_end_x - row.buttons.width;
        if (active_start_x < *scroll_x) *scroll_x = active_start_x;
    }
    if (!(*scroll_x >= 0.0f)) *scroll_x = 0.0f;
    *scroll_x = floorf(minimum(*scroll_x, scroll_limit));
    if (has_scroll_buttons) {
        Rectangle left = {rectangle.x, rectangle.y, scroll_button_width, rectangle.height};
        Rectangle right = {rectangle.x + rectangle.width - scroll_button_width, rectangle.y, scroll_button_width,
                           rectangle.height};
        UiButtonOptions left_options = {};
        left_options.is_disabled = *scroll_x <= 0.0f;
        UiButtonOptions right_options = {};
        right_options.is_disabled = *scroll_x >= scroll_limit;
        float scrolled_x = *scroll_x;
        if (ui_button(ui, ui_id(string_literal("strip row scroll left"), id), left, string_literal("<"), left_options)) {
            scrolled_x = strip_row_previous_page(button_widths, button_count, metrics->border, *scroll_x, row.buttons.width);
        }
        if (ui_button(ui, ui_id(string_literal("strip row scroll right"), id), right, string_literal(">"), right_options)) {
            scrolled_x = strip_row_next_page(button_widths, button_count, metrics->border, *scroll_x, row.buttons.width,
                                             scroll_limit);
        }
        if (scrolled_x != *scroll_x) {
            *scroll_x = scrolled_x;
            app->is_draw_needed = true;
        }
    }
    row.scroll_x = *scroll_x;
    return row;
}

bool strip_row_button_rectangle(const App *app, const StripRow *row, float start_x, float width, bool is_active,
                                Rectangle *rectangle) {
    const UiMetrics *metrics = &app->ui.metrics;
    float left = maximum(row->buttons.x + start_x - row->scroll_x, row->buttons.x);
    float right = minimum(row->buttons.x + start_x - row->scroll_x + width, row->buttons.x + row->buttons.width);
    float button_width_minimum = strip_button_width_minimum(metrics);
    if (!(right > left)) return false;
    if (right - left < minimum(width, button_width_minimum) && !is_active) return false;
    *rectangle = {left, row->buttons.y, right - left, row->buttons.height};
    return true;
}

static bool strip_button_has_middle_press(const Ui *ui, uint64_t id) {
    UiPointerEvent events[UI_POINTER_EVENT_LIMIT];
    uint32_t event_count = ui_item_pointer_events(ui, id, events, UI_POINTER_EVENT_LIMIT);
    for (uint32_t index = 0; index < event_count; index += 1) {
        if (events[index].kind == UiPointerEventKind::Press && events[index].button == PointerButton::Middle) return true;
    }
    return false;
}

StripButtonResult strip_button_draw(App *app, uint64_t id, Rectangle rectangle, String label, StripButtonOptions options) {
    Ui *ui = &app->ui;
    const UiMetrics *metrics = &ui->metrics;
    StripButtonResult result = {};
    UiItemState state = ui_item(ui, id, rectangle, false);
    result.was_pressed = state.was_pressed;
    for (uint32_t index = 0; index < ui->pointer_event_count && state.was_pressed; index += 1) {
        const UiPointerEvent *event = &ui->pointer_events[index];
        bool is_left_press = event->kind == UiPointerEventKind::Press && event->button == PointerButton::Left;
        if (!is_left_press || event->item_id != id) continue;
        result.press_event_index = index;
        result.press_count = event->press_count;
    }
    uint64_t close_id = ui_id(string_literal("strip button close"), id);

    ThemeColor background = ui_control_background(options.is_active, state.is_hovered, state.is_pressed);
    ui_box(ui, rectangle, background, ThemeColor::ControlBorder);
    if (options.is_active) {
        Rectangle bar = {rectangle.x, rectangle.y, rectangle.width, 2.0f * metrics->border};
        draw_list_add_rectangle(ui->draw_list, bar, app->theme.colors[(uint32_t)ThemeColor::Accent]);
    }

    float close_width = strip_button_close_width(metrics);
    float text_y = floorf(rectangle.y + (rectangle.height - metrics->cell_height) / 2.0f);
    float label_x = rectangle.x + metrics->border + metrics->padding_x;
    float label_width = rectangle.width - strip_button_fixed_width(metrics);
    draw_list_push_clip(ui->draw_list, rectangle);
    if (label_width >= metrics->cell_width) {
        uint32_t cell_limit = (uint32_t)minimum(label_width / metrics->cell_width, (float)STRIP_BUTTON_LABEL_CELL_LIMIT);
        ThemeColor color = ui_control_text_color(ThemeColor::TextDim, options.is_active, state.is_hovered, state.is_pressed);
        app_draw_text(app, label_x, text_y, label, color, options.is_italic ? FontStyle::Italic : FontStyle::Regular,
                      cell_limit);
    }
    // A button narrower than its fixed parts leaves out those that would be cut.
    float close_x = rectangle.x + rectangle.width - metrics->border - close_width;
    float inside_x = rectangle.x + metrics->border;
    if (options.has_mark && close_x - metrics->cell_width >= inside_x) {
        ThemeColor mark_color =
            ui_control_text_color(ThemeColor::AccentText, options.is_active, state.is_hovered, state.is_pressed);
        ui_text(ui, close_x - metrics->cell_width, text_y, string_literal("\xE2\x97\x8F"), mark_color, FontStyle::Regular,
                1);
    }
    UiItemState close_state = {};
    if (close_x >= inside_x) {
        Rectangle close_rectangle = {close_x, rectangle.y + metrics->border, close_width,
                                     rectangle.height - 2.0f * metrics->border};
        close_state = ui_item(ui, close_id, close_rectangle, false);
        if (close_state.is_hovered) {
            ThemeColor close_background =
                close_state.is_pressed ? ThemeColor::ControlBackgroundPressed : ThemeColor::ControlBackgroundHovered;
            ui_box(ui, close_rectangle, close_background, ThemeColor::ControlBorder);
        }
        ThemeColor close_color = ui_control_text_color(ThemeColor::TextDim, options.is_active,
                                                       state.is_hovered || close_state.is_hovered, state.is_pressed);
        ui_text(ui, close_x + floorf(metrics->cell_width / 2.0f), text_y, string_literal("\xC3\x97"), close_color,
                FontStyle::Regular, 1);
    }
    draw_list_pop_clip(ui->draw_list);
    result.was_close_requested =
        close_state.was_activated || strip_button_has_middle_press(ui, id) || strip_button_has_middle_press(ui, close_id);
    return result;
}
