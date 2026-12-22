#include <cstdio>
#include <cstdlib>

#include "app/app.h"
#include "app/script.h"
#include "app_test_helpers.h"

// The horizontal scrollbar of the editor area in the application, driven by a script as a user
// drives it: it is there for a file with a wide line, its thumb is dragged with the pointer, the
// keys that move the caret move the thumb, and soft wrap takes it away.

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

// The thumb of the frame drawn last: the rectangle in a thumb color inside `track`.
static bool thumb_rectangle(Rectangle track, Rectangle *thumb) {
    Color colors[2] = {app.theme.colors[(uint32_t)ThemeColor::ScrollbarThumb],
                       app.theme.colors[(uint32_t)ThemeColor::ScrollbarThumbHovered]};
    for (uint64_t index = 0; index < app.draw_list.instances.count; index += 1) {
        const DrawInstance *instance = &app.draw_list.instances.items[index];
        // Beside the edge of the track, which has the color of the thumb in the light theme.
        if (instance->kind != DrawKind::Rectangle || instance->y != track.y + app.ui.metrics.border) continue;
        if (instance->x < track.x || instance->x + instance->width > track.x + track.width) continue;
        for (uint32_t color = 0; color < 2; color += 1) {
            if (instance->color.red != colors[color].red || instance->color.green != colors[color].green ||
                instance->color.blue != colors[color].blue) {
                continue;
            }
            *thumb = {instance->x, instance->y, instance->width, instance->height};
            return true;
        }
    }
    return false;
}

static void test_drag_in_a_script(const char *theme, float scale_factor, const char *frame_name) {
    constexpr uint32_t WIDE_CELL_COUNT = 400;
    String path = test_path(&files, theme);
    StringBuilder text = string_builder_create(4096, &files.arena);
    for (uint32_t line = 0; line < 40; line += 1) {
        if (line == 3) {
            for (uint32_t cell = 0; cell < WIDE_CELL_COUNT; cell += 1) {
                string_builder_append_byte(&text, (uint8_t)('a' + cell % 26));
            }
        } else {
            string_builder_append(&text, string_literal("a short line"));
        }
        string_builder_append_byte(&text, '\n');
    }
    CHECK(test_file_write(path, string_builder_string(&text)));
    app_begin((uint32_t)(900.0f * scale_factor), (uint32_t)(500.0f * scale_factor), scale_factor, &path, 1);
    CHECK(theme_set_built_in(&app.theme, string_from_c_string(theme)));
    CHECK(run("wait"));
    draw();
    uint32_t tab_index = app_active_tab(&app);
    const View *view = &app.tabs[tab_index].view;
    uint64_t scrollbar_id =
        ui_id(string_literal("editor area horizontal scrollbar"), ui_id(string_literal("editor area"), tab_index));
    Rectangle track = {};
    Rectangle thumb = {};
    CHECK(item_rectangle(scrollbar_id, &track) && thumb_rectangle(track, &thumb));
    // Along the bottom edge of the editor area, above the status line, and the thumb at its start.
    CHECK(track.y + track.height == app.layout.editor_area.y + app.layout.editor_area.height);
    CHECK(track.y + track.height <= app.layout.status_line.y && thumb.x == track.x && view->scroll.first_cell == 0.0f);
    float cell_width = app.ui.metrics.cell_width;
    uint32_t viewport_cell_count = (uint32_t)(track.width / cell_width);
    double scroll_limit = (double)(WIDE_CELL_COUNT + 1 - viewport_cell_count);
    double travel = (double)(track.width - thumb.width);

    // Dragged by a third of its way, held, and released there.
    uint32_t grip_x = (uint32_t)(thumb.x + thumb.width / 2.0f);
    uint32_t y = (uint32_t)(track.y + track.height / 2.0f);
    uint32_t delta = (uint32_t)(travel / 3.0);
    char script[256];
    snprintf(script, sizeof(script), "move %u %u\npress %u %u\nmove %u %u\nwait", grip_x, y, grip_x, y, grip_x + delta,
             y + 40);
    CHECK(run(script));
    Rectangle dragged = {};
    CHECK(item_rectangle(scrollbar_id, &track) && thumb_rectangle(track, &dragged));
    CHECK(dragged.x == thumb.x + (float)delta && dragged.width == thumb.width);
    CHECK(fabs((double)view->scroll.first_cell - (double)delta / travel * scroll_limit) < 0.01);
    CHECK(view->selections.count == 1 && view->selections.items[0].caret_offset == 0);
    save_frame(frame_name);
    snprintf(script, sizeof(script), "release %u %u\nwait", grip_x + delta, y + 40);
    float first_cell = view->scroll.first_cell;
    CHECK(run(script) && view->scroll.first_cell == first_cell);
    draw();
    CHECK(thumb_rectangle(track, &dragged) && dragged.x == thumb.x + (float)delta);

    // The caret at the end of the wide line: the thumb is at the end of the track.
    CHECK(run("key Down\nkey Down\nkey Down\nkey Command+Right\nwait"));
    draw();
    CHECK(thumb_rectangle(track, &dragged) && dragged.x + dragged.width == track.x + track.width);
    // The view keeps a few cells between the caret and the edge, which is further than the line reaches.
    CHECK(view->scroll.first_cell >= (float)scroll_limit &&
          view->scroll.first_cell <= (float)scroll_limit + (float)VIEW_CARET_MARGIN_CELL_COUNT);
    // Back at the start of a short line it is at the start again, and still shown: the wide line is in view.
    CHECK(run("key Down\nkey Command+Left\nwait"));
    draw();
    CHECK(item_rectangle(scrollbar_id, &track) && thumb_rectangle(track, &dragged) && dragged.x == track.x);
    // With the wide line scrolled out of view there is no scrollbar, and with soft wrap neither.
    CHECK(run("key Command+Down\nwait"));
    draw();
    CHECK(!item_rectangle(scrollbar_id, &track));
    CHECK(run("key Command+Up\nwait"));
    draw();
    CHECK(item_rectangle(scrollbar_id, &track));
    CHECK(run("key Option+Command+Z\nwait"));
    draw();
    CHECK(!item_rectangle(scrollbar_id, &track));
    app_end();
}

int main() {
    app_tests_begin();
    test_drag_in_a_script("dark", 1.0f, "horizontal_scrollbar_dragged_dark_1x");
    test_drag_in_a_script("light", 2.0f, "horizontal_scrollbar_dragged_light_2x");
    test_files_end(&files);
    return test_finish("app_horizontal_scrollbar");
}
