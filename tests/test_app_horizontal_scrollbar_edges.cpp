#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "app/app.h"
#include "app_test_helpers.h"

// The horizontal scrollbar of the editor area at its edges, in the application as a whole: a line
// of megabytes, rows of wide clusters and of combining marks, soft wrap switched while the view
// is scrolled sideways, the smallest and the largest font, windows so small that the viewport has
// one row, one cell or none, drags beyond both ends of the track and out of the window, presses
// beside the thumb and in the corner where the two scrollbars meet. Every frame on the way is
// held against what the contract in app/editor_area.h promises, from the draw list: the strip of
// the scrollbar never has a glyph in it, the scrollbar is there exactly while the view is
// scrolled sideways or a row of the frame is wider than the viewport, and its thumb stands for
// the cells that are known. Scroll events and scroll gestures end where those cells end, and a
// gesture down the document moves nothing sideways.

static void draw() {
    app.is_draw_needed = true;
    app_run_until_idle(&app);
}

static bool colors_equal(Color a, Color b) {
    return a.red == b.red && a.green == b.green && a.blue == b.blue;
}

static bool rectangles_overlap(Rectangle a, Rectangle b) {
    return a.x < b.x + b.width && b.x < a.x + a.width && a.y < b.y + b.height && b.y < a.y + a.height;
}

// Cells of line `line` of the document under test; 0 for a document whose lines the test does not know.
static uint32_t known_line_count;
static uint32_t known_line_cells[512];

struct AreaLook {
    EditorAreaGeometry geometry;
    const View *view;
    bool has_item;       // the scrollbar takes presses
    bool has_thumb;
    Rectangle thumb;
    float first_cell;
    uint64_t top_line;
    // Of a document whose lines the test knows: the cells of the widest of the rows that are
    // certainly in the frame, and of those that may be, which are the row that is cut by the
    // bottom of the viewport and one more while the top row is partly scrolled out.
    uint32_t certain_widest_cell_count;
    uint32_t possible_widest_cell_count;
};

static uint64_t frame_count;
static uint64_t shown_frame_count;
static uint64_t hidden_frame_count;
static uint64_t thumb_checked_count;
static uint64_t ended_scroll_count;

static uint64_t scrollbar_id() {
    return ui_id(string_literal("editor area horizontal scrollbar"),
                 ui_id(string_literal("editor area"), app_active_tab(&app)));
}

// Reads the last frame and checks what holds in every frame. `is_dragged` while the left button
// is held on the scrollbar: its track then keeps the extent of the press.
static AreaLook area_look(bool is_dragged) {
    AreaLook look = {};
    uint32_t tab_index = app_active_tab(&app);
    CHECK(tab_index != INVALID_INDEX);
    const Document *document = &app.documents[app.tabs[tab_index].document_index].document;
    look.view = &app.tabs[tab_index].view;
    look.geometry =
        editor_area_geometry(&app.ui.metrics, app.layout.editor_area, document_line_count(document), &app.settings);
    look.first_cell = look.view->scroll.first_cell;
    look.top_line = document_line_at_offset(document, minimum(look.view->scroll.top_offset, document->size));
    const EditorAreaGeometry *geometry = &look.geometry;
    uint32_t widest[3] = {};
    for (uint64_t line = look.top_line; line < look.top_line + geometry->viewport_row_count + 2 && line < known_line_count;
         line += 1) {
        for (uint32_t extra = 0; extra < 3; extra += 1) {
            if (line < look.top_line + geometry->viewport_row_count + extra) {
                widest[extra] = maximum(widest[extra], known_line_cells[line]);
            }
        }
    }
    look.certain_widest_cell_count = widest[0];
    look.possible_widest_cell_count = widest[2];
    Rectangle strip = geometry->horizontal_scrollbar;
    Rectangle area = app.layout.editor_area;
    frame_count += 1;
    CHECK(look.first_cell >= 0.0f);

    Rectangle item = {};
    for (uint64_t index = 0; index < app.ui.items.count; index += 1) {
        if (app.ui.items.items[index].id != scrollbar_id()) continue;
        look.has_item = true;
        item = app.ui.items.items[index].rectangle;
    }
    bool has_strip = strip.width > 0.0f && strip.height > 0.0f;
    if (app.settings.should_wrap_lines) {
        // With soft wrap there is no strip and nothing takes presses, and the rows begin at the
        // left edge of the viewport whatever the view was scrolled to before.
        CHECK(!has_strip && !look.has_item);
        float leftmost_x = 1.0e9f;
        for (uint64_t index = 0; index < app.draw_list.instances.count; index += 1) {
            const DrawInstance *instance = &app.draw_list.instances.items[index];
            if (instance->kind != DrawKind::Glyph) continue;
            if (!rectangle_contains(geometry->viewport, instance->x + instance->width / 2.0f,
                                    instance->y + instance->height / 2.0f)) {
                continue;
            }
            leftmost_x = minimum(leftmost_x, instance->x);
        }
        CHECK(leftmost_x >= geometry->viewport.x && leftmost_x < geometry->viewport.x + 2.0f * app.ui.metrics.cell_width);
        return look;
    }
    if (!has_strip) {
        CHECK(!look.has_item);
        return look;
    }
    // The strip lies below the viewport, inside the area, beside the scrollbar.
    CHECK(strip.y >= geometry->viewport.y + geometry->viewport.height);
    CHECK(strip.x >= area.x && strip.x + strip.width <= area.x + area.width);
    CHECK(strip.y >= area.y && strip.y + strip.height <= area.y + area.height);
    CHECK(!rectangles_overlap(strip, geometry->scrollbar));
    CHECK(!rectangles_overlap(strip, geometry->gutter));
    if (look.has_item) CHECK(memcmp(&item, &strip, sizeof(Rectangle)) == 0);

    // No glyph shows in the strip, and what is drawn there is the scrollbar or the editor background.
    const DrawList *list = &app.draw_list;
    Color thumb_colors[2] = {app.theme.colors[(uint32_t)ThemeColor::ScrollbarThumb],
                             app.theme.colors[(uint32_t)ThemeColor::ScrollbarThumbHovered]};
    for (uint64_t batch_index = 0; batch_index < list->batches.count; batch_index += 1) {
        const DrawBatch *batch = &list->batches.items[batch_index];
        for (uint32_t index = batch->first_instance; index < batch->first_instance + batch->instance_count; index += 1) {
            const DrawInstance *instance = &list->instances.items[index];
            Rectangle bounds = {instance->x, instance->y, instance->width, instance->height};
            if (instance->kind != DrawKind::Rectangle) {
                bool is_in_strip = rectangles_overlap(bounds, strip) && rectangles_overlap(batch->clip, strip) &&
                                   maximum(bounds.y, batch->clip.y) <
                                       minimum(bounds.y + bounds.height, batch->clip.y + batch->clip.height) &&
                                   minimum(bounds.y + bounds.height, batch->clip.y + batch->clip.height) > strip.y &&
                                   maximum(bounds.x, batch->clip.x) < strip.x + strip.width &&
                                   minimum(bounds.x + bounds.width, batch->clip.x + batch->clip.width) > strip.x;
                CHECK(!is_in_strip);
                continue;
            }
            if (bounds.x < strip.x || bounds.x + bounds.width > strip.x + strip.width) continue;
            if (bounds.y < strip.y || bounds.y + bounds.height > strip.y + strip.height) continue;
            if (!(bounds.height > app.ui.metrics.border)) continue;
            if (!colors_equal(instance->color, thumb_colors[0]) && !colors_equal(instance->color, thumb_colors[1])) continue;
            // The track itself has another color than the thumb, and so has the editor background.
            CHECK(!look.has_thumb);
            look.has_thumb = true;
            look.thumb = bounds;
        }
    }
    if (!look.has_item) CHECK(!look.has_thumb);

    if (known_line_count == 0) return look;
    uint32_t certain_widest = look.certain_widest_cell_count;
    uint32_t possible_widest = look.possible_widest_cell_count;
    uint32_t viewport_cells = geometry->viewport_cell_count;
    if (!is_dragged) {
        if (look.first_cell > 0.0f || certain_widest > viewport_cells) {
            CHECK(look.has_item && look.has_thumb);
            shown_frame_count += 1;
        }
        if (look.first_cell == 0.0f && possible_widest <= viewport_cells) {
            CHECK(!look.has_item && !look.has_thumb);
            hidden_frame_count += 1;
        }
    }
    if (!look.has_thumb || is_dragged) return look;
    // The thumb: as much of the track as the viewport is of the known cells, where the viewport
    // is in them. The known cells end one cell behind the widest row of the frame, or at the
    // right edge of the viewport where the view is scrolled further.
    bool is_as_expected = false;
    float found_left = look.thumb.x - strip.x;
    for (uint32_t candidate = 0; candidate < 3 && !is_as_expected; candidate += 1) {
        double extent =
            maximum((double)widest[candidate] + 1.0, (double)look.first_cell + (double)maximum<uint32_t>(viewport_cells, 1));
        double visible = (double)maximum<uint32_t>(viewport_cells, 1) / extent;
        double thumb_width =
            minimum(maximum((double)strip.width * visible, (double)app.ui.metrics.row_height), (double)strip.width);
        double scroll_limit = maximum(extent - (double)maximum<uint32_t>(viewport_cells, 1), 1.0);
        double fraction = minimum((double)look.first_cell / scroll_limit, 1.0);
        double left = ((double)strip.width - thumb_width) * fraction;
        is_as_expected = fabs((double)look.thumb.width - thumb_width) <= 1.5 && fabs((double)found_left - left) <= 1.5;
    }
    CHECK(is_as_expected);
    CHECK(look.thumb.x >= strip.x && look.thumb.x + look.thumb.width <= strip.x + strip.width + 0.5f);
    thumb_checked_count += 1;
    return look;
}

static void write_settings(const char *text) {
    CHECK(file_write_all(test_user_path(&files, "settings/settings"), string_from_c_string(text)) == FileResult::Ok);
}

// A file of `line_count` lines whose cell counts the test knows: letters, ideographs of two
// cells, and letters with a combining mark each, in runs of several lengths.
static String known_file_create(const char *name, uint32_t line_count) {
    static const uint32_t lengths[] = {10, 40, 70, 100, 130, 200, 300, 55, 12, 90};
    StringBuilder text = string_builder_create(1 << 20, &files.arena);
    known_line_count = 0;
    for (uint32_t line = 0; line < line_count; line += 1) {
        // Runs of twenty lines of one length, so that scrolling down changes the widest row.
        uint32_t cells = lengths[(line / 20) % (sizeof(lengths) / sizeof(lengths[0]))] + line % 7;
        uint32_t kind = line % 3;
        uint32_t line_cells = 0;
        while (line_cells < cells) {
            if (kind == 0) {
                string_builder_append_byte(&text, (uint8_t)('a' + line_cells % 26));
                line_cells += 1;
            } else if (kind == 1) {
                string_builder_append(&text, string_literal("\xE6\x97\xA5"));
                line_cells += 2;
            } else {
                string_builder_append(&text, string_literal("e\xCC\x81"));
                line_cells += 1;
            }
        }
        string_builder_append_byte(&text, '\n');
        known_line_cells[known_line_count++] = line_cells;
    }
    // The line behind the last newline.
    known_line_cells[known_line_count++] = 0;
    CHECK(!text.is_truncated);
    String path = test_path(&files, name);
    CHECK(test_file_write(path, string_builder_string(&text)));
    return path;
}

static void script(const char *format, double a = 0.0, double b = 0.0) {
    char text[256];
    snprintf(text, sizeof(text), format, a, b);
    CHECK(run(text));
    draw();
}

static void pointer(PlatformEventKind kind, float x, float y) {
    send(kind, x, y, PointerButton::Left);
    draw();
}

// What scroll input of `cell_delta` cells to the right did to the view that `before` shows
// ("Scrolling" at editor_area_update): it went that far, but not beyond the cell that has the cell
// behind the end of the widest row of the frame as the last one in view, and from further right
// than that not at all.
static void check_scroll_to_the_right(const AreaLook *before, const AreaLook *after, float cell_delta) {
    float viewport_cells = (float)maximum<uint32_t>(before->geometry.viewport_cell_count, 1);
    float lowest_end = maximum((float)(before->certain_widest_cell_count + 1) - viewport_cells, before->first_cell);
    float highest_end = maximum((float)(before->possible_widest_cell_count + 1) - viewport_cells, before->first_cell);
    float wanted = before->first_cell + cell_delta;
    CHECK(after->first_cell >= minimum(wanted, lowest_end) - 0.01f);
    CHECK(after->first_cell <= minimum(wanted, highest_end) + 0.01f);
    CHECK(after->top_line == before->top_line);
    if (wanted > highest_end + 0.01f) ended_scroll_count += 1;
}

// Scrolls down the document and sideways with scroll events and checks every frame: the
// scrollbar comes and goes with the rows in view, and no event scrolls past their ends.
static void test_shown_while_a_row_is_wider(float scale_factor, float font_size) {
    char settings[128];
    snprintf(settings, sizeof(settings), "restore_session = false\nwrap_lines = false\nfont_size = %g\n", (double)font_size);
    write_settings(settings);
    char name[64];
    snprintf(name, sizeof(name), "known_%u_%u.txt", (uint32_t)scale_factor, (uint32_t)font_size);
    String path = known_file_create(name, 260);
    app_begin((uint32_t)(900.0f * scale_factor), (uint32_t)(420.0f * scale_factor), scale_factor, &path, 1);
    if (app.is_side_panel_visible) CHECK(run("key Command+B\nwait\n"));
    draw();
    AreaLook look = area_look(false);
    CHECK(look.geometry.viewport_cell_count > 0 && look.geometry.viewport_row_count > 0);
    float x = look.geometry.viewport.x + look.geometry.viewport.width / 2.0f;
    float y = look.geometry.viewport.y + look.geometry.viewport.height / 2.0f;
    float row_height = app.ui.metrics.row_height;
    uint64_t seed = 0x5C011 + (uint64_t)font_size;
    for (uint32_t step = 0; step < 400; step += 1) {
        uint32_t choice = (uint32_t)(random_next(&seed) % 8);
        char text[128];
        double rows = (double)(random_next(&seed) % 12) + 0.25 * (double)(random_next(&seed) % 4);
        double cells = (double)(random_next(&seed) % 60) * (double)app.ui.metrics.cell_width;
        if (choice < 3) {
            snprintf(text, sizeof(text), "move %u %u\nscroll 0 %g\nwait\n", (uint32_t)x, (uint32_t)y,
                     -rows * (double)row_height);
        } else if (choice == 3) {
            snprintf(text, sizeof(text), "move %u %u\nscroll 0 %g\nwait\n", (uint32_t)x, (uint32_t)y,
                     rows * (double)row_height);
        } else if (choice < 6) {
            snprintf(text, sizeof(text), "move %u %u\nscroll %g 0\nwait\n", (uint32_t)x, (uint32_t)y, -cells);
        } else if (choice == 6) {
            snprintf(text, sizeof(text), "move %u %u\nscroll %g 0\nwait\n", (uint32_t)x, (uint32_t)y, cells);
        } else {
            // Back to the left edge, so that the scrollbar can go away.
            snprintf(text, sizeof(text), "move %u %u\nscroll 1000000 0\nwait\n", (uint32_t)x, (uint32_t)y);
        }
        AreaLook before = look;
        CHECK(run(text));
        draw();
        look = area_look(false);
        if (choice == 4 || choice == 5) {
            check_scroll_to_the_right(&before, &look, (float)(cells / (double)app.ui.metrics.cell_width));
        }
        if (look.top_line + look.geometry.viewport_row_count + 2 >= known_line_count) {
            CHECK(run("key Command+Up\nwait\n"));
            draw();
            look = area_look(false);
        }
    }
    app_end();
}

// The events of one scroll gesture over the middle of the viewport, a frame each: `step_count`
// events of (delta_x, delta_y) pixels, the End, and `momentum_count` events of the same deltas.
static void gesture(const AreaLook *look, double delta_x, double delta_y, uint32_t step_count, uint32_t momentum_count) {
    char text[160];
    snprintf(text, sizeof(text), "move %g %g\n", (double)(look->geometry.viewport.x + look->geometry.viewport.width / 2.0f),
             (double)(look->geometry.viewport.y + look->geometry.viewport.height / 2.0f));
    CHECK(run(text));
    for (uint32_t step = 0; step < step_count + 1 + momentum_count; step += 1) {
        const char *phase = step == 0 ? "begin" : step < step_count ? "continue" : step == step_count ? "end" : "momentum";
        bool is_end = step == step_count;
        snprintf(text, sizeof(text), "scroll %g %g %s\nwait\n", is_end ? 0.0 : delta_x, is_end ? 0.0 : delta_y, phase);
        CHECK(run(text));
        draw();
        area_look(false);
    }
}

// Scroll gestures as fingers on a trackpad make them, with movement along both axes in every
// event: down the document nothing moves sideways, whether the rows fit or not, and sideways
// the view goes to the ends of the rows in view and not up or down.
static void test_gestures(float scale_factor) {
    write_settings("restore_session = false\nwrap_lines = false\n");
    char name[64];
    snprintf(name, sizeof(name), "gestures_%u.txt", (uint32_t)scale_factor);
    String path = known_file_create(name, 260);
    app_begin((uint32_t)(900.0f * scale_factor), (uint32_t)(420.0f * scale_factor), scale_factor, &path, 1);
    if (app.is_side_panel_visible) CHECK(run("key Command+B\nwait\n"));
    draw();
    AreaLook look = area_look(false);
    float cell_width = app.ui.metrics.cell_width;
    float cell_height = app.ui.metrics.cell_height;
    uint32_t viewport_cells = look.geometry.viewport_cell_count;
    // The first twenty lines fit: a gesture down them with a third as much movement sideways,
    // one way and the other, scrolls down and nowhere else.
    CHECK(look.possible_widest_cell_count <= viewport_cells && look.top_line == 0 && !look.has_thumb);
    gesture(&look, -(double)cell_height / 3.0, -(double)cell_height, 2, 1);
    look = area_look(false);
    CHECK(look.first_cell == 0.0f && look.top_line == 3 && !look.has_thumb);
    gesture(&look, (double)cell_height / 3.0, (double)cell_height, 2, 1);
    look = area_look(false);
    CHECK(look.first_cell == 0.0f && look.top_line == 0 && !look.has_thumb);
    // And one that goes sideways there has nothing to go to.
    gesture(&look, -40.0 * (double)cell_width, -(double)cell_height / 3.0, 3, 2);
    look = area_look(false);
    CHECK(look.first_cell == 0.0f && look.top_line == 0 && !look.has_thumb);

    // Down to lines of 130 cells and more, where the same gestures down leave the view at the
    // cell it is at: at cell 0, and at the cell a gesture sideways has taken it to.
    char text[64];
    snprintf(text, sizeof(text), "scroll 0 %g\nwait\n", -84.0 * (double)cell_height);
    CHECK(run(text));
    draw();
    look = area_look(false);
    CHECK(look.top_line == 84 && look.certain_widest_cell_count > viewport_cells + 60 && look.has_thumb);
    gesture(&look, -(double)cell_height / 3.0, -(double)cell_height, 2, 1);
    look = area_look(false);
    CHECK(look.first_cell == 0.0f && look.top_line == 87);
    AreaLook before = look;
    gesture(&look, -10.0 * (double)cell_width, (double)cell_height / 3.0, 2, 1);
    look = area_look(false);
    // The vertical deltas in front of the decision scroll, the later ones do not: here the first
    // event decides.
    CHECK(look.first_cell == 30.0f && look.top_line == before.top_line);
    gesture(&look, (double)cell_height / 3.0, -(double)cell_height, 2, 1);
    look = area_look(false);
    CHECK(look.first_cell == 30.0f && look.top_line == 90);
    gesture(&look, -(double)cell_height / 3.0, (double)cell_height, 2, 1);
    look = area_look(false);
    CHECK(look.first_cell == 30.0f && look.top_line == 87);
    // Sideways further than the rows reach: to their end.
    before = look;
    gesture(&look, -100.0 * (double)cell_width, 0.0, 4, 0);
    look = area_look(false);
    check_scroll_to_the_right(&before, &look, 400.0f);
    float end_cell = look.first_cell;
    CHECK(end_cell > 60.0f);
    // Back by twenty cells, and to the right again by a gesture of one pixel with a momentum of
    // thirty more: once it has moved the distance it scrolls by all of them.
    gesture(&look, 20.0 * (double)cell_width, 0.0, 1, 0);
    look = area_look(false);
    CHECK(fabsf(look.first_cell - (end_cell - 20.0f)) < 0.01f);
    gesture(&look, -1.0, 0.0, 1, 30);
    look = area_look(false);
    CHECK(fabsf(look.first_cell - (end_cell - 20.0f + 31.0f / cell_width)) < 0.01f);
    // The momentum of a longer one ends where the rows end.
    gesture(&look, -5.0 * (double)cell_width, 0.0, 1, 30);
    look = area_look(false);
    CHECK(fabsf(look.first_cell - end_cell) < 0.01f && look.top_line == before.top_line);
    CHECK(!app_document_is_unsaved(&app, active_document()));
    app_end();
}

// The thumb under the pointer: dragged to and beyond both ends of the track and out of the
// window, pressed beside, and the corner where the two scrollbars meet.
static void test_drags_and_presses(const char *theme_name, float scale_factor, const char *frame_name) {
    char settings[128];
    snprintf(settings, sizeof(settings), "restore_session = false\nwrap_lines = false\ntheme = %s\n", theme_name);
    write_settings(settings);
    char name[64];
    snprintf(name, sizeof(name), "drag_%s_%u.txt", theme_name, (uint32_t)scale_factor);
    String path = known_file_create(name, 400);
    app_begin((uint32_t)(800.0f * scale_factor), (uint32_t)(400.0f * scale_factor), scale_factor, &path, 1);
    CHECK(string_equals(app.theme.name, string_from_c_string(theme_name)));
    // To lines of 300 cells and more.
    CHECK(run("key Control+G\ntext 125\nkey Return\nwait\n"));
    draw();
    AreaLook look = area_look(false);
    Rectangle strip = look.geometry.horizontal_scrollbar;
    CHECK(look.has_thumb && look.first_cell == 0.0f);
    float y = strip.y + strip.height / 2.0f;
    ScrollPosition scroll_before = look.view->scroll;

    // A press on the thumb alone changes nothing.
    float grab_x = look.thumb.x + look.thumb.width / 2.0f;
    pointer(PlatformEventKind::PointerMove, grab_x, y);
    pointer(PlatformEventKind::PointerPress, grab_x, y);
    look = area_look(true);
    CHECK(look.first_cell == 0.0f && app.ui.pressed_item_id == scrollbar_id());
    // Dragged to the right: the thumb keeps to the pointer and the view follows it.
    Rectangle thumb_at_press = look.thumb;
    float previous_first_cell = 0.0f;
    for (float distance = 5.0f; distance < strip.width; distance += 37.0f) {
        pointer(PlatformEventKind::PointerMove, grab_x + distance, y);
        look = area_look(true);
        CHECK(look.has_thumb && look.first_cell >= previous_first_cell);
        float expected_x = minimum(thumb_at_press.x + distance, strip.x + strip.width - thumb_at_press.width);
        CHECK(fabsf(look.thumb.x - expected_x) <= 1.0f);
        CHECK(look.thumb.width == thumb_at_press.width);
        previous_first_cell = look.first_cell;
    }
    if (frame_name != nullptr) save_frame(frame_name);
    // Beyond the right end, and far outside the window: the end of the track is the end of the scrolling.
    pointer(PlatformEventKind::PointerMove, strip.x + strip.width + 5000.0f, y);
    look = area_look(true);
    float end_first_cell = look.first_cell;
    CHECK(end_first_cell > 100.0f && fabsf(look.thumb.x + look.thumb.width - (strip.x + strip.width)) <= 1.0f);
    pointer(PlatformEventKind::PointerMove, strip.x + strip.width + 90000.0f, y - 20000.0f);
    look = area_look(true);
    CHECK(look.first_cell == end_first_cell);
    // The widest row of the frame ends at the right edge of the viewport now, with one cell to spare.
    uint32_t widest = 0;
    for (uint64_t line = look.top_line; line < look.top_line + look.geometry.viewport_row_count; line += 1) {
        widest = maximum(widest, known_line_cells[line]);
    }
    CHECK(fabsf(end_first_cell + (float)look.geometry.viewport_cell_count - (float)(widest + 1)) <= 1.0f);
    // The pointer leaves the window with the button held, and comes back: the drag goes on.
    send(PlatformEventKind::PointerLeave, 0.0f, 0.0f, PointerButton::Left);
    draw();
    look = area_look(true);
    CHECK(look.first_cell == end_first_cell && app.ui.pressed_item_id == scrollbar_id());
    pointer(PlatformEventKind::PointerMove, -4000.0f, -300.0f);
    look = area_look(true);
    CHECK(look.first_cell == 0.0f && look.thumb.x == strip.x);
    pointer(PlatformEventKind::PointerMove, grab_x + 60.0f, y + 500.0f);
    look = area_look(true);
    CHECK(look.first_cell > 0.0f && fabsf(look.thumb.x - (thumb_at_press.x + 60.0f)) <= 1.0f);
    // Released outside the window: the drag is over, and the pointer moves nothing any more.
    pointer(PlatformEventKind::PointerMove, -50.0f, -50.0f);
    look = area_look(true);
    CHECK(look.first_cell == 0.0f);
    pointer(PlatformEventKind::PointerRelease, -50.0f, -50.0f);
    CHECK(app.ui.pressed_item_id == 0);
    pointer(PlatformEventKind::PointerMove, grab_x + 200.0f, y);
    look = area_look(false);
    CHECK(look.first_cell == 0.0f && look.has_thumb);
    // Nothing of this moved the view up or down.
    CHECK(look.view->scroll.top_offset == scroll_before.top_offset &&
          look.view->scroll.top_row_fraction == scroll_before.top_row_fraction);

    // A press beside the thumb puts the middle of the thumb there, and the drag goes on from that.
    float beside_x = strip.x + strip.width * 0.7f;
    pointer(PlatformEventKind::PointerMove, beside_x, y);
    pointer(PlatformEventKind::PointerPress, beside_x, y);
    look = area_look(true);
    CHECK(look.first_cell > 0.0f && fabsf(look.thumb.x + look.thumb.width / 2.0f - beside_x) <= 1.0f);
    float jumped_first_cell = look.first_cell;
    pointer(PlatformEventKind::PointerMove, beside_x - 40.0f, y);
    look = area_look(true);
    CHECK(look.first_cell < jumped_first_cell && fabsf(look.thumb.x + look.thumb.width / 2.0f - (beside_x - 40.0f)) <= 1.0f);
    pointer(PlatformEventKind::PointerRelease, beside_x - 40.0f, y);
    look = area_look(false);
    float kept_first_cell = look.first_cell;
    CHECK(kept_first_cell > 0.0f && kept_first_cell < jumped_first_cell);

    // The corner below the scrollbar and right of the strip belongs to neither track's thumb: a
    // press there does not scroll sideways, and a press in the last pixels of the strip beside it
    // does not scroll up or down.
    Rectangle scrollbar = look.geometry.scrollbar;
    CHECK(scrollbar.x >= strip.x + strip.width);
    float corner_x = scrollbar.x + scrollbar.width / 2.0f;
    uint64_t top_offset_before = look.view->scroll.top_offset;
    pointer(PlatformEventKind::PointerMove, corner_x, y);
    pointer(PlatformEventKind::PointerPress, corner_x, y);
    pointer(PlatformEventKind::PointerRelease, corner_x, y);
    look = area_look(false);
    CHECK(look.first_cell == kept_first_cell);
    CHECK(run("key Control+G\ntext 125\nkey Return\nwait\n"));
    draw();
    look = area_look(false);
    top_offset_before = look.view->scroll.top_offset;
    float last_x = strip.x + strip.width - 1.0f;
    pointer(PlatformEventKind::PointerMove, last_x, y);
    pointer(PlatformEventKind::PointerPress, last_x, y);
    pointer(PlatformEventKind::PointerRelease, last_x, y);
    look = area_look(false);
    CHECK(look.view->scroll.top_offset == top_offset_before);
    CHECK(fabsf(look.thumb.x + look.thumb.width - (strip.x + strip.width)) <= 1.0f);
    // The caret did not move with any of it, and the document is as it was.
    CHECK(!app_document_is_unsaved(&app, active_document()));
    app_end();
}

// Soft wrap switched on while the view is scrolled sideways, and off again.
static void test_soft_wrap_while_scrolled() {
    write_settings("restore_session = false\nwrap_lines = false\n");
    String path = known_file_create("wrap.txt", 300);
    app_begin(800, 400, 1.0f, &path, 1);
    CHECK(run("key Control+G\ntext 125\nkey Return\nwait\n"));
    draw();
    AreaLook look = area_look(false);
    Rectangle strip = look.geometry.horizontal_scrollbar;
    float viewport_bottom = look.geometry.viewport.y + look.geometry.viewport.height;
    script("move %g %g\nscroll -900 0\nwait\n", (double)(look.geometry.viewport.x + 50.0f),
           (double)(look.geometry.viewport.y + 50.0f));
    look = area_look(false);
    CHECK(look.first_cell > 50.0f && look.has_thumb);
    float scrolled_first_cell = look.first_cell;
    // While the thumb is held, even.
    float grab_x = look.thumb.x + look.thumb.width / 2.0f;
    float y = strip.y + strip.height / 2.0f;
    pointer(PlatformEventKind::PointerMove, grab_x, y);
    pointer(PlatformEventKind::PointerPress, grab_x, y);
    CHECK(run("key Option+Command+Z\nwait\n"));
    draw();
    CHECK(app.settings.should_wrap_lines);
    look = area_look(false);
    CHECK(!look.has_item);
    // The rows have the room of the strip again.
    CHECK(look.geometry.viewport.y + look.geometry.viewport.height > viewport_bottom);
    // The held button drags nothing while there is no scrollbar.
    pointer(PlatformEventKind::PointerMove, grab_x + 100.0f, y);
    look = area_look(false);
    CHECK(look.first_cell == scrolled_first_cell);
    pointer(PlatformEventKind::PointerRelease, grab_x + 100.0f, y);
    area_look(false);
    CHECK(run("key Option+Command+Z\nwait\n"));
    draw();
    CHECK(!app.settings.should_wrap_lines);
    // Without soft wrap the view is where it was, and the scrollbar says so (area_look).
    look = area_look(false);
    CHECK(look.first_cell == scrolled_first_cell && look.has_thumb);
    CHECK(memcmp(&look.geometry.horizontal_scrollbar, &strip, sizeof(Rectangle)) == 0);
    // And a move of the pointer after it all drags nothing.
    pointer(PlatformEventKind::PointerMove, grab_x + 200.0f, y);
    look = area_look(false);
    CHECK(look.first_cell == scrolled_first_cell && app.ui.pressed_item_id == 0);
    CHECK(!app_document_is_unsaved(&app, active_document()));
    app_end();
}

// A line of megabytes: its rows are segments, each as wide as a segment has bytes. The scrollbar
// knows the rows of the frame, and scroll events end where those rows end.
static void test_line_of_megabytes() {
    write_settings("restore_session = false\nwrap_lines = false\n");
    known_line_count = 0;
    uint64_t size = 3ull << 20;
    uint8_t *bytes = (uint8_t *)arena_allocate(&files.arena, size, 1);
    CHECK(bytes != nullptr);
    if (bytes == nullptr) return;
    for (uint64_t index = 0; index < size; index += 1) bytes[index] = (uint8_t)('a' + index % 26);
    bytes[size - 1] = '\n';
    String path = test_path(&files, "megabytes.txt");
    CHECK(test_file_write(path, {bytes, size}));
    app_begin(900, 500, 1.0f, &path, 1);
    draw();
    AreaLook look = area_look(false);
    Rectangle strip = look.geometry.horizontal_scrollbar;
    CHECK(look.has_thumb && look.first_cell == 0.0f);
    // The rows are SEGMENT_STRIDE cells wide: the thumb is as small as it gets, at the left end.
    CHECK(look.thumb.x == strip.x && look.thumb.width == app.ui.metrics.row_height);
    // To the end of the document and to the end of its long line, which is the end of a row
    // wider than the viewport: the view scrolls to the caret and the thumb goes with it.
    CHECK(run("key Command+Down\nkey Left\nwait\n"));
    draw();
    look = area_look(false);
    CHECK(look.has_thumb && look.first_cell > 0.0f);
    // Scrolled as far to the right as scroll events go: the cell behind the end of the rows, which
    // are segments of SEGMENT_STRIDE letters, is the last one in view, and the thumb is at the end
    // of the track.
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        script("move %g %g\nscroll -9000000 0\nwait\n", (double)(look.geometry.viewport.x + 50.0f),
               (double)(look.geometry.viewport.y + 50.0f));
        look = area_look(false);
        float first_cell_limit = (float)(SEGMENT_STRIDE + 1 - look.geometry.viewport_cell_count);
        CHECK(fabsf(look.first_cell - first_cell_limit) < 0.01f && look.has_thumb);
        CHECK(fabsf(look.thumb.x + look.thumb.width - (strip.x + strip.width)) <= 1.0f);
    }
    // Dragged back to the left end.
    float grab_x = look.thumb.x + look.thumb.width / 2.0f;
    float y = strip.y + strip.height / 2.0f;
    pointer(PlatformEventKind::PointerMove, grab_x, y);
    pointer(PlatformEventKind::PointerPress, grab_x, y);
    pointer(PlatformEventKind::PointerMove, strip.x - 300.0f, y);
    look = area_look(true);
    CHECK(look.first_cell == 0.0f);
    pointer(PlatformEventKind::PointerRelease, strip.x - 300.0f, y);
    look = area_look(false);
    CHECK(look.first_cell == 0.0f && look.has_thumb && look.thumb.x == strip.x);
    CHECK(!app_document_is_unsaved(&app, active_document()));
    app_end();
}

// Windows from too small for anything up to a few rows and cells, at three font sizes: whatever
// room the area has, the frame holds what every frame holds, and the scrollbar can be dragged
// wherever it is shown.
static void test_small_viewports(float font_size) {
    char settings[128];
    snprintf(settings, sizeof(settings), "restore_session = false\nwrap_lines = false\nfont_size = %g\n", (double)font_size);
    write_settings(settings);
    char name[64];
    snprintf(name, sizeof(name), "small_%u.txt", (uint32_t)font_size);
    String path = known_file_create(name, 200);
    app_begin(640, 400, 1.0f, &path, 1);
    if (app.is_side_panel_visible) CHECK(run("key Command+B\nwait\n"));
    CHECK(run("key Control+G\ntext 125\nkey Return\nwait\n"));
    draw();
    uint32_t one_row_count = 0;
    uint32_t one_cell_count = 0;
    uint32_t no_strip_count = 0;
    float row_height = app.ui.metrics.row_height;
    float cell_width = app.ui.metrics.cell_width;
    // Heights around the one at which the viewport gets its first row, then widths around the
    // one at which it gets its first cell.
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        for (uint32_t step = 0; step < 60; step += 1) {
            float width = pass == 0 ? 640.0f : 8.0f + (float)step * cell_width * 0.5f;
            float height = pass == 0 ? 2.0f * row_height + (float)step * row_height * 0.2f : 12.0f * row_height;
            script("resize %g %g\nwait\n", (double)(uint32_t)width, (double)(uint32_t)height);
            AreaLook look = area_look(false);
            Rectangle strip = look.geometry.horizontal_scrollbar;
            if (!(strip.height > 0.0f)) no_strip_count += 1;
            if (look.geometry.viewport_row_count == 1) one_row_count += 1;
            if (look.geometry.viewport_cell_count == 1) one_cell_count += 1;
            if (!look.has_thumb) continue;
            float grab_x = look.thumb.x + look.thumb.width / 2.0f;
            float y = strip.y + strip.height / 2.0f;
            pointer(PlatformEventKind::PointerMove, grab_x, y);
            pointer(PlatformEventKind::PointerPress, grab_x, y);
            pointer(PlatformEventKind::PointerMove, grab_x + 10000.0f, y);
            AreaLook dragged = area_look(true);
            if (strip.width > look.thumb.width) CHECK(dragged.first_cell > look.first_cell);
            pointer(PlatformEventKind::PointerMove, grab_x - 10000.0f, y);
            dragged = area_look(true);
            CHECK(dragged.first_cell == 0.0f);
            pointer(PlatformEventKind::PointerRelease, grab_x - 10000.0f, y);
            area_look(false);
        }
    }
    CHECK(one_row_count > 0 && one_cell_count > 0 && no_strip_count > 0);
    CHECK(!app_document_is_unsaved(&app, active_document()));
    app_end();
}

int main() {
    app_tests_begin();
    test_shown_while_a_row_is_wider(1.0f, 13.0f);
    test_shown_while_a_row_is_wider(2.0f, 13.0f);
    test_shown_while_a_row_is_wider(1.0f, FONT_SIZE_MINIMUM);
    test_shown_while_a_row_is_wider(1.0f, 40.0f);
    test_gestures(1.0f);
    test_gestures(2.0f);
    test_drags_and_presses("dark", 1.0f, "horizontal_scrollbar_edges_dark");
    test_drags_and_presses("light", 2.0f, "horizontal_scrollbar_edges_light_2x");
    test_soft_wrap_while_scrolled();
    test_line_of_megabytes();
    test_small_viewports(13.0f);
    test_small_viewports(FONT_SIZE_MINIMUM);
    test_small_viewports(FONT_SIZE_MAXIMUM);
    printf("%llu frames: the scrollbar had to be there in %llu and had to be away in %llu; %llu thumbs measured\n",
           (unsigned long long)frame_count, (unsigned long long)shown_frame_count, (unsigned long long)hidden_frame_count,
           (unsigned long long)thumb_checked_count);
    printf("%llu scroll events to the right asked for more than the rows had\n", (unsigned long long)ended_scroll_count);
    CHECK(shown_frame_count > 500 && hidden_frame_count > 50 && thumb_checked_count > 500 && ended_scroll_count > 50);
    CHECK(unlink(test_c_string(test_user_path(&files, "settings/settings"))) == 0);
    test_files_end(&files);
    return test_finish("app_horizontal_scrollbar_edges");
}
