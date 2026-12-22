#include <cstdio>
#include <cstdlib>

#include "app/app.h"
#include "app/script.h"
#include "app/strip_button.h"
#include "app_test_helpers.h"

// A row of strip buttons that does not fit (app/strip_button.h), as the tab strip and the title
// strip draw it: the scroll buttons say at which end buttons are hidden, a press on one brings
// them in, and at no scroll offset is a glyph cut by the edge of the row or of its button.

static void draw() {
    app.is_draw_needed = true;
    app_run_until_idle(&app);
}

static bool item_rectangle(uint64_t id, Rectangle *rectangle) {
    for (uint64_t index = 0; index < app.ui.items.count; index += 1) {
        if (app.ui.items.items[index].id != id) continue;
        *rectangle = app.ui.items.items[index].rectangle;
        return true;
    }
    return false;
}

static uint64_t scroll_left_id(uint64_t row_id) {
    return ui_id(string_literal("strip row scroll left"), row_id);
}

static uint64_t scroll_right_id(uint64_t row_id) {
    return ui_id(string_literal("strip row scroll right"), row_id);
}

static bool color_is(Color color, ThemeColor expected) {
    Color wanted = app.theme.colors[(uint32_t)expected];
    return color.red == wanted.red && color.green == wanted.green && color.blue == wanted.blue;
}

// The scroll button draws its one glyph in the color of a control's text; in the color of
// disabled text it says that nothing is hidden at its end.
static bool scroll_button_is(uint64_t id, ThemeColor expected) {
    Rectangle rectangle = {};
    if (!item_rectangle(id, &rectangle)) return false;
    uint32_t glyph_count = 0;
    bool has_color = true;
    for (uint64_t index = 0; index < app.draw_list.instances.count; index += 1) {
        const DrawInstance *instance = &app.draw_list.instances.items[index];
        if (instance->kind != DrawKind::Glyph) continue;
        if (!rectangle_contains(rectangle, instance->x, instance->y)) continue;
        if (!rectangle_contains(rectangle, instance->x + instance->width - 1.0f, instance->y + instance->height - 1.0f)) {
            continue;
        }
        glyph_count += 1;
        has_color = has_color && color_is(instance->color, expected);
    }
    return glyph_count == 1 && has_color;
}

// No glyph of the frame that lies in `strip` reaches over an edge of the clip it was drawn
// under, and every button of the row lies between the scroll buttons, whole or at least as wide
// as a button with a label of STRIP_BUTTON_LABEL_CELL_MINIMUM cells.
static bool row_cuts_nothing(Rectangle strip, uint64_t row_id, const uint64_t *button_ids, const float *button_widths,
                             uint32_t button_count, uint64_t active_id) {
    bool is_whole = true;
    for (uint64_t batch_index = 0; batch_index < app.draw_list.batches.count; batch_index += 1) {
        const DrawBatch *batch = &app.draw_list.batches.items[batch_index];
        for (uint32_t offset = 0; offset < batch->instance_count; offset += 1) {
            const DrawInstance *instance = &app.draw_list.instances.items[batch->first_instance + offset];
            if (instance->kind == DrawKind::Rectangle) continue;
            if (!rectangle_contains(strip, instance->x + instance->width / 2.0f, instance->y + instance->height / 2.0f)) {
                continue;
            }
            bool is_inside =
                instance->x >= batch->clip.x && instance->x + instance->width <= batch->clip.x + batch->clip.width;
            if (!is_inside) {
                fprintf(stderr, "a glyph at x %.0f, %.0f wide, is cut by the clip at x %.0f, %.0f wide\n",
                        (double)instance->x, (double)instance->width, (double)batch->clip.x, (double)batch->clip.width);
            }
            is_whole = is_whole && is_inside;
        }
    }
    Rectangle left = {};
    Rectangle right = {};
    if (!item_rectangle(scroll_left_id(row_id), &left) || !item_rectangle(scroll_right_id(row_id), &right)) return false;
    float minimum_width = strip_button_width(&app, {}) + (float)STRIP_BUTTON_LABEL_CELL_MINIMUM * app.ui.metrics.cell_width;
    for (uint32_t index = 0; index < button_count; index += 1) {
        Rectangle button = {};
        if (!item_rectangle(button_ids[index], &button)) continue;
        bool is_between = button.x >= left.x + left.width - app.ui.metrics.border &&
                          button.x + button.width <= right.x + app.ui.metrics.border;
        bool is_wide_enough = button.width == button_widths[index] || button.width >= minimum_width;
        if (!is_between || !(is_wide_enough || button_ids[index] == active_id)) {
            fprintf(stderr, "button %u at x %.0f, %.0f wide of %.0f\n", index, (double)button.x, (double)button.width,
                    (double)button_widths[index]);
            is_whole = false;
        }
    }
    return is_whole;
}

static bool button_is_whole(uint64_t id, float width) {
    Rectangle button = {};
    return item_rectangle(id, &button) && button.width == width;
}

// Walks a row that scrolls from its end to its start and back: with the scroll buttons, then
// pixel by pixel with scroll events. `scroll_x` is where the application keeps the offset.
static void check_row(Rectangle strip, uint64_t row_id, const uint64_t *button_ids, const float *button_widths,
                      uint32_t button_count, uint64_t active_id, const float *scroll_x, const char *frame_name) {
    uint32_t last = button_count - 1;
    // The active button is the last one: the row is at its end.
    CHECK(*scroll_x > 0.0f && button_is_whole(button_ids[last], button_widths[last]));
    CHECK(scroll_button_is(scroll_left_id(row_id), ThemeColor::ControlText));
    CHECK(scroll_button_is(scroll_right_id(row_id), ThemeColor::TextDisabled));
    CHECK(row_cuts_nothing(strip, row_id, button_ids, button_widths, button_count, active_id));
    Rectangle hidden = {};
    CHECK(!item_rectangle(button_ids[0], &hidden));
    float scroll_end = *scroll_x;
    press_item(scroll_right_id(row_id), PointerButton::Left);
    CHECK(*scroll_x == scroll_end);

    // Each press on "<" brings in buttons that were hidden, by less than what is visible, so
    // that none is skipped.
    Rectangle left = {};
    Rectangle right = {};
    CHECK(item_rectangle(scroll_left_id(row_id), &left) && item_rectangle(scroll_right_id(row_id), &right));
    float visible_width = right.x - (left.x + left.width);
    uint32_t press_count = 0;
    while (*scroll_x > 0.0f && press_count < 200) {
        float before = *scroll_x;
        press_item(scroll_left_id(row_id), PointerButton::Left);
        CHECK(*scroll_x < before && before - *scroll_x <= visible_width);
        CHECK(row_cuts_nothing(strip, row_id, button_ids, button_widths, button_count, active_id));
        CHECK(scroll_button_is(scroll_right_id(row_id), ThemeColor::ControlText));
        press_count += 1;
        if (press_count == 1) save_frame(frame_name);
    }
    CHECK(*scroll_x == 0.0f && press_count > 1 && button_is_whole(button_ids[0], button_widths[0]));
    CHECK(scroll_button_is(scroll_left_id(row_id), ThemeColor::TextDisabled));
    press_item(scroll_left_id(row_id), PointerButton::Left);
    CHECK(*scroll_x == 0.0f);
    press_count = 0;
    while (*scroll_x < scroll_end && press_count < 200) {
        float before = *scroll_x;
        press_item(scroll_right_id(row_id), PointerButton::Left);
        CHECK(*scroll_x > before && *scroll_x - before <= visible_width);
        CHECK(scroll_button_is(scroll_left_id(row_id), ThemeColor::ControlText));
        press_count += 1;
    }
    CHECK(*scroll_x == scroll_end && scroll_button_is(scroll_right_id(row_id), ThemeColor::TextDisabled));

    // Every offset on the way back: a button at an edge gets narrower by cells of its label and
    // then is not drawn, and each one is whole at some offset.
    char step[64];
    snprintf(step, sizeof(step), "move %u %u", (uint32_t)(strip.x + strip.width / 2.0f),
             (uint32_t)(strip.y + strip.height / 2.0f));
    CHECK(run(step));
    static bool was_whole[256];
    for (uint32_t index = 0; index < button_count; index += 1) {
        was_whole[index] = button_is_whole(button_ids[index], button_widths[index]);
    }
    for (uint32_t round = 0; round < 20000 && *scroll_x > 0.0f; round += 1) {
        CHECK(run("scroll 1 0\nwait"));
        CHECK(row_cuts_nothing(strip, row_id, button_ids, button_widths, button_count, active_id));
        for (uint32_t index = 0; index < button_count; index += 1) {
            was_whole[index] = was_whole[index] || button_is_whole(button_ids[index], button_widths[index]);
        }
    }
    CHECK(*scroll_x == 0.0f);
    for (uint32_t index = 0; index < button_count; index += 1) CHECK(was_whole[index]);
}

static void test_tab_strip(const char *theme, float scale_factor, const char *frame_name) {
    static String paths[24];
    const char *names[6] = {"a",
                            "notes.txt",
                            "a_file_with_a_long_name_that_is_cut.cpp",
                            "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E.txt",
                            "e\xCC\x81t\xC3\xA9.md",
                            "router.jsx"};
    String directory = test_path(&files, theme);
    CHECK(mkdir(test_c_string(directory), 0755) == 0);
    for (uint32_t index = 0; index < 24; index += 1) {
        char name[128];
        snprintf(name, sizeof(name), "%u-%s", index, names[index % 6]);
        paths[index] = join(directory, name);
        CHECK(test_file_write(paths[index], string_literal("x\n")));
    }
    app_begin((uint32_t)(700.0f * scale_factor), (uint32_t)(300.0f * scale_factor), scale_factor, paths, 24);
    CHECK(theme_set_built_in(&app.theme, string_from_c_string(theme)));
    draw();
    Project *project = &app.projects[app.active_project_index];
    CHECK(project->tab_count == 24 && project->active_tab_position == 23);
    uint64_t row_id = ui_id(string_literal("tab strip"), app.active_project_index);
    uint64_t button_ids[24];
    float button_widths[24];
    for (uint32_t index = 0; index < 24; index += 1) {
        uint32_t tab_index = project->tab_indices[index];
        button_ids[index] = ui_id(string_literal("tab"), tab_index);
        button_widths[index] =
            strip_button_width(&app, path_file_name(app_document_path(&app, app.tabs[tab_index].document_index)));
    }
    check_row(app.layout.tab_strip, row_id, button_ids, button_widths, 24, button_ids[23], &project->tab_strip_scroll_x,
              frame_name);

    // A tab that becomes the active one comes into view whole, between the scroll buttons.
    for (uint32_t step = 0; step < 24; step += 1) {
        CHECK(run("key Control+Tab\nwait"));
        uint32_t position = project->active_tab_position;
        CHECK(button_is_whole(button_ids[position], button_widths[position]));
        CHECK(row_cuts_nothing(app.layout.tab_strip, row_id, button_ids, button_widths, 24, button_ids[position]));
    }

    // Tabs that fit have no scroll buttons.
    while (project->tab_count > 2) CHECK(run("key Command+W\nwait"));
    draw();
    Rectangle rectangle = {};
    CHECK(project->tab_strip_scroll_x == 0.0f && !item_rectangle(scroll_left_id(row_id), &rectangle) &&
          !item_rectangle(scroll_right_id(row_id), &rectangle));
    CHECK(item_rectangle(ui_id(string_literal("tab"), project->tab_indices[0]), &rectangle) &&
          rectangle.x == app.layout.tab_strip.x);
    app_end();
}

static void test_title_strip(const char *theme, float scale_factor, const char *frame_name) {
    static String directories[APP_PROJECT_LIMIT];
    for (uint32_t index = 0; index < APP_PROJECT_LIMIT; index += 1) {
        char name[128];
        snprintf(name, sizeof(name), "%s project with a long name number %u", theme, index);
        directories[index] = test_path(&files, name);
        CHECK(mkdir(test_c_string(directories[index]), 0755) == 0);
    }
    app_begin((uint32_t)(560.0f * scale_factor), (uint32_t)(300.0f * scale_factor), scale_factor, directories,
              APP_PROJECT_LIMIT);
    CHECK(theme_set_built_in(&app.theme, string_from_c_string(theme)));
    draw();
    CHECK(app.project_count == APP_PROJECT_LIMIT && app.active_project_index == app.project_order[APP_PROJECT_LIMIT - 1]);
    uint64_t row_id = ui_id(string_literal("project buttons"), 0);
    uint64_t button_ids[APP_PROJECT_LIMIT];
    float button_widths[APP_PROJECT_LIMIT];
    Rectangle last = {};
    CHECK(item_rectangle(ui_id(string_literal("project"), app.project_order[APP_PROJECT_LIMIT - 1]), &last));
    for (uint32_t index = 0; index < APP_PROJECT_LIMIT; index += 1) {
        button_ids[index] = ui_id(string_literal("project"), app.project_order[index]);
        // Every button has the same share of the strip here: the names are equally long.
        button_widths[index] = last.width;
    }
    Rectangle strip = {0.0f, 0.0f, (float)app.window.width, app.layout.title_strip.height};
    check_row(strip, row_id, button_ids, button_widths, APP_PROJECT_LIMIT, button_ids[APP_PROJECT_LIMIT - 1],
              &app.title_strip_scroll_x, frame_name);
    app_end();
}

int main() {
    app_tests_begin();
    test_tab_strip("dark", 1.0f, "tab_strip_scroll_buttons_dark_1x");
    test_tab_strip("light", 2.0f, "tab_strip_scroll_buttons_light_2x");
    test_title_strip("dark", 2.0f, "title_strip_scroll_buttons_dark_2x");
    test_title_strip("light", 1.0f, "title_strip_scroll_buttons_light_1x");
    test_files_end(&files);
    return test_finish("app_strip_rows");
}
