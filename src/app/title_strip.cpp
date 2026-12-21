#include "app/title_strip.h"

#include <math.h>

#include "app/app.h"
#include "app/strip_button.h"

// Cells of the strip that are kept free at its right end to move the window by.
constexpr float TITLE_STRIP_DRAG_CELL_COUNT = 6.0f;
// Cells of a project's name that stay when the buttons have to share too little room.
constexpr float TITLE_STRIP_LABEL_CELL_MINIMUM = 3.0f;

static String project_label(const App *app, uint32_t project_index) {
    String name = path_file_name(project_path(app, project_index));
    return name.size > 0 ? name : string_literal("/");
}

void title_strip_draw(App *app, Rectangle rectangle) {
    Ui *ui = &app->ui;
    const UiMetrics *metrics = &ui->metrics;
    draw_list_push_clip(ui->draw_list, rectangle);
    draw_list_add_rectangle(ui->draw_list, rectangle, app->theme.colors[(uint32_t)ThemeColor::PanelBackground]);
    float bottom = rectangle.y + rectangle.height;
    draw_list_add_rectangle(ui->draw_list, {rectangle.x, bottom - metrics->border, rectangle.width, metrics->border},
                            app->theme.colors[(uint32_t)ThemeColor::Border]);

    float button_height = minimum(metrics->row_height, rectangle.height - metrics->border);
    float button_y = floorf(rectangle.y + (rectangle.height - metrics->border - button_height) / 2.0f);
    float first_button_x = rectangle.x + ceilf(app->window.window_buttons_width) + metrics->padding_x;
    float plus_width = ui_button_width(ui, string_literal("+"));
    float right = rectangle.x + rectangle.width;
    float available_width = maximum(
        right - first_button_x - plus_width - metrics->padding_x - TITLE_STRIP_DRAG_CELL_COUNT * metrics->cell_width, 0.0f);

    float natural_width = 0.0f;
    for (uint32_t position = 0; position < app->project_count; position += 1) {
        natural_width += strip_button_width(app, project_label(app, app->project_order[position])) - metrics->border;
    }
    // When the names do not fit, every button gets the same share and cuts its name.
    float width_limit = 1.0e9f;
    if (natural_width > available_width && app->project_count > 0) {
        float minimum_width = strip_button_width(app, {}) + TITLE_STRIP_LABEL_CELL_MINIMUM * metrics->cell_width;
        width_limit = maximum(floorf(available_width / (float)app->project_count) + metrics->border, minimum_width);
    }

    // Neighbours share a border, so a button advances by its width less one border.
    float total_width = app->project_count > 0 ? metrics->border : 0.0f;
    float active_start_x = 0.0f;
    float active_end_x = 0.0f;
    for (uint32_t position = 0; position < app->project_count; position += 1) {
        uint32_t project_index = app->project_order[position];
        float width = minimum(strip_button_width(app, project_label(app, project_index)), width_limit);
        if (project_index == app->active_project_index) {
            active_start_x = total_width - metrics->border;
            active_end_x = active_start_x + width;
        }
        total_width += width - metrics->border;
    }
    // Buttons that do not fit at their smallest width either scroll, like tabs.
    Rectangle buttons = {first_button_x, rectangle.y, minimum(total_width, available_width), rectangle.height};
    uint64_t buttons_id = ui_id(string_literal("project buttons"), 0);
    ui_item(ui, buttons_id, buttons, true);
    float delta_x = 0.0f;
    float delta_y = 0.0f;
    if (ui_item_scroll(ui, buttons_id, &delta_x, &delta_y)) app->title_strip_scroll_x -= delta_x + delta_y;
    if (app->should_show_active_project && app->active_project_index != INVALID_INDEX) {
        if (active_end_x > app->title_strip_scroll_x + buttons.width)
            app->title_strip_scroll_x = active_end_x - buttons.width;
        if (active_start_x < app->title_strip_scroll_x) app->title_strip_scroll_x = active_start_x;
    }
    app->should_show_active_project = false;
    float scroll_limit = maximum(total_width - buttons.width, 0.0f);
    if (!(app->title_strip_scroll_x >= 0.0f)) app->title_strip_scroll_x = 0.0f;
    app->title_strip_scroll_x = floorf(minimum(app->title_strip_scroll_x, scroll_limit));

    uint32_t pressed_project_index = INVALID_INDEX;
    uint32_t pressed_event_index = 0;
    uint32_t closed_project_index = INVALID_INDEX;
    draw_list_push_clip(ui->draw_list, buttons);
    float x = first_button_x - app->title_strip_scroll_x;
    for (uint32_t position = 0; position < app->project_count; position += 1) {
        uint32_t project_index = app->project_order[position];
        String label = project_label(app, project_index);
        float width = minimum(strip_button_width(app, label), width_limit);
        Rectangle button = {x, button_y, width, button_height};
        x += width - metrics->border;
        if (button.x + button.width <= buttons.x || button.x >= buttons.x + buttons.width) continue;
        StripButtonOptions options = {};
        options.is_active = project_index == app->active_project_index;
        StripButtonResult result =
            strip_button_draw(app, ui_id(string_literal("project"), project_index), button, label, options);
        if (result.was_pressed && result.press_event_index >= pressed_event_index) {
            pressed_project_index = project_index;
            pressed_event_index = result.press_event_index;
        }
        if (result.was_close_requested) closed_project_index = project_index;
    }
    draw_list_pop_clip(ui->draw_list);
    x = buttons.x + buttons.width;
    if (app->project_count > 0) x += metrics->padding_x;
    if (ui_button(ui, ui_id(string_literal("add project"), 0), {x, button_y, plus_width, button_height}, string_literal("+"),
                  {})) {
        app_defer_command(app, Command::AddProject);
    }
    x += plus_width;
    draw_list_pop_clip(ui->draw_list);

    Rectangle drag_rectangles[2] = {{rectangle.x, rectangle.y, first_button_x - rectangle.x, rectangle.height},
                                    {x, rectangle.y, maximum(right - x, 0.0f), rectangle.height}};
    if (memcmp(drag_rectangles, app->title_drag_rectangles, sizeof(drag_rectangles)) != 0) {
        memcpy(app->title_drag_rectangles, drag_rectangles, sizeof(drag_rectangles));
        platform_set_window_drag_rectangles(drag_rectangles, 2);
    }

    if (closed_project_index != INVALID_INDEX) {
        project_close(app, closed_project_index);
    } else if (pressed_project_index != INVALID_INDEX) {
        project_select(app, pressed_project_index);
    }
}
