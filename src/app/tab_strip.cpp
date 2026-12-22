#include "app/tab_strip.h"

#include <math.h>

#include "app/app.h"
#include "app/strip_button.h"

constexpr uint32_t TAB_LABEL_SIZE_LIMIT = 512;

// What the button of a tab says: the name of its document, and "(removed)" behind the name of a
// file that is removed from disk.
static String tab_strip_label(const App *app, uint32_t document_index, uint8_t *bytes) {
    String name = app_document_name(app, document_index);
    if (!app->documents[document_index].is_removed_file) return name;
    StringBuilder label = {bytes, 0, TAB_LABEL_SIZE_LIMIT, false};
    string_builder_append(&label, name);
    string_builder_append(&label, string_literal(" (removed)"));
    return string_builder_string(&label);
}

void tab_strip_draw(App *app, Rectangle rectangle) {
    Ui *ui = &app->ui;
    const UiMetrics *metrics = &ui->metrics;
    draw_list_push_clip(ui->draw_list, rectangle);
    draw_list_add_rectangle(ui->draw_list, rectangle, app->theme.colors[(uint32_t)ThemeColor::PanelBackground]);
    float bottom = rectangle.y + rectangle.height;
    draw_list_add_rectangle(ui->draw_list, {rectangle.x, bottom - metrics->border, rectangle.width, metrics->border},
                            app->theme.colors[(uint32_t)ThemeColor::Border]);
    if (app->active_project_index == INVALID_INDEX) {
        draw_list_pop_clip(ui->draw_list);
        return;
    }
    Project *project = &app->projects[app->active_project_index];
    uint64_t strip_id = ui_id(string_literal("tab strip"), app->active_project_index);
    ui_item(ui, strip_id, rectangle, true);
    float delta_x = 0.0f;
    float delta_y = 0.0f;
    if (ui_item_scroll(ui, strip_id, &delta_x, &delta_y)) project->tab_strip_scroll_x -= delta_x + delta_y;

    // Neighbours share a border, so a button advances by its width less one border.
    float total_width = metrics->border;
    float active_start_x = 0.0f;
    float active_end_x = 0.0f;
    for (uint32_t position = 0; position < project->tab_count; position += 1) {
        const Tab *tab = &app->tabs[project->tab_indices[position]];
        uint8_t label_bytes[TAB_LABEL_SIZE_LIMIT];
        float width = strip_button_width(app, tab_strip_label(app, tab->document_index, label_bytes));
        if (position == project->active_tab_position) {
            active_start_x = total_width - metrics->border;
            active_end_x = active_start_x + width;
        }
        total_width += width - metrics->border;
    }
    if (project->should_show_active_tab && project->tab_count > 0) {
        if (active_end_x > project->tab_strip_scroll_x + rectangle.width) {
            project->tab_strip_scroll_x = active_end_x - rectangle.width;
        }
        if (active_start_x < project->tab_strip_scroll_x) project->tab_strip_scroll_x = active_start_x;
    }
    project->should_show_active_tab = false;
    float scroll_limit = maximum(total_width - rectangle.width, 0.0f);
    if (!(project->tab_strip_scroll_x >= 0.0f)) project->tab_strip_scroll_x = 0.0f;
    project->tab_strip_scroll_x = floorf(minimum(project->tab_strip_scroll_x, scroll_limit));

    uint32_t pressed_tab_index = INVALID_INDEX;
    uint32_t pressed_event_index = 0;
    uint32_t closed_tab_index = INVALID_INDEX;
    float x = rectangle.x - project->tab_strip_scroll_x;
    for (uint32_t position = 0; position < project->tab_count; position += 1) {
        uint32_t tab_index = project->tab_indices[position];
        const Tab *tab = &app->tabs[tab_index];
        uint8_t label_bytes[TAB_LABEL_SIZE_LIMIT];
        String label = tab_strip_label(app, tab->document_index, label_bytes);
        float width = strip_button_width(app, label);
        Rectangle button = {x, rectangle.y, width, rectangle.height - metrics->border};
        x += width - metrics->border;
        if (button.x + button.width <= rectangle.x || button.x >= rectangle.x + rectangle.width) continue;
        StripButtonOptions options = {};
        options.is_active = position == project->active_tab_position;
        options.is_dim = !app->documents[tab->document_index].is_loaded;
        options.has_mark = app_document_is_unsaved(app, tab->document_index);
        StripButtonResult result = strip_button_draw(app, ui_id(string_literal("tab"), tab_index), button, label, options);
        if (result.was_pressed && result.press_event_index >= pressed_event_index) {
            pressed_tab_index = tab_index;
            pressed_event_index = result.press_event_index;
        }
        if (result.was_close_requested) closed_tab_index = tab_index;
    }
    draw_list_pop_clip(ui->draw_list);

    // Applied after the loop: both change the list of tabs the loop walks.
    if (closed_tab_index != INVALID_INDEX) {
        tab_close(app, closed_tab_index);
    } else if (pressed_tab_index != INVALID_INDEX) {
        tab_select(app, pressed_tab_index);
        app->focus = Focus::EditorArea;
    }
}
