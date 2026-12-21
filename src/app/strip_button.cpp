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

float strip_button_width(const App *app, String label) {
    const UiMetrics *metrics = &app->ui.metrics;
    uint32_t cell_count = minimum(text_cell_count(label), STRIP_BUTTON_LABEL_CELL_LIMIT);
    return strip_button_fixed_width(metrics) + (float)cell_count * metrics->cell_width;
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
        if (is_left_press && event->item_id == id) result.press_event_index = index;
    }
    uint64_t close_id = ui_id(string_literal("strip button close"), id);

    ThemeColor background = options.is_active ? ThemeColor::ControlBackgroundActive : ThemeColor::ControlBackground;
    if (state.is_hovered && !options.is_active) background = ThemeColor::ControlBackgroundHovered;
    if (state.is_pressed) background = ThemeColor::ControlBackgroundPressed;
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
        ThemeColor color = options.is_active ? ThemeColor::ControlText : ThemeColor::TextDim;
        if (options.is_dim) color = ThemeColor::TextDisabled;
        app_draw_text(app, label_x, text_y, label, color, FontStyle::Regular, cell_limit);
    }
    float close_x = rectangle.x + rectangle.width - metrics->border - close_width;
    if (options.has_mark) {
        ui_text(ui, close_x - metrics->cell_width, text_y, string_literal("\xE2\x97\x8F"), ThemeColor::Accent,
                FontStyle::Regular, 1);
    }
    Rectangle close_rectangle = {close_x, rectangle.y + metrics->border, close_width,
                                 rectangle.height - 2.0f * metrics->border};
    UiItemState close_state = ui_item(ui, close_id, close_rectangle, false);
    if (close_state.is_hovered) {
        ThemeColor close_background =
            close_state.is_pressed ? ThemeColor::ControlBackgroundPressed : ThemeColor::ControlBackgroundHovered;
        ui_box(ui, close_rectangle, close_background, ThemeColor::ControlBorder);
    }
    ThemeColor close_color = close_state.is_hovered ? ThemeColor::ControlText : ThemeColor::TextDim;
    ui_text(ui, close_x + floorf(metrics->cell_width / 2.0f), text_y, string_literal("\xC3\x97"), close_color,
            FontStyle::Regular, 1);
    draw_list_pop_clip(ui->draw_list);
    result.was_close_requested =
        close_state.was_activated || strip_button_has_middle_press(ui, id) || strip_button_has_middle_press(ui, close_id);
    return result;
}
