#include <cstdio>
#include <cstdlib>

#include "app/app.h"
#include "app/strip_button.h"
#include "app_test_helpers.h"

// The tab strip and the project buttons of the title strip with more buttons than fit, in narrow
// and in wide windows and at several font sizes. What is checked is what the user needs, not how
// the row is built: every button can be brought into view with the scroll buttons alone and
// pressed there, and with the keys; a scroll button is lit exactly while something is hidden at
// its end; and no glyph of the row is cut by the clip of its batch or reaches out of its button.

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

static bool colors_equal(Color a, Color b) {
    return a.red == b.red && a.green == b.green && a.blue == b.blue;
}

enum struct ScrollButtonLook : uint8_t {
    Absent,
    Dim,
    Lit,
};

// How a scroll button looks: by the color of the glyph inside its rectangle.
static ScrollButtonLook scroll_button_look(uint64_t id) {
    Rectangle rectangle = {};
    if (!item_rectangle(id, &rectangle)) return ScrollButtonLook::Absent;
    for (uint64_t index = 0; index < app.draw_list.instances.count; index += 1) {
        const DrawInstance *instance = &app.draw_list.instances.items[index];
        if (instance->kind != DrawKind::Glyph) continue;
        if (!rectangle_contains(rectangle, instance->x + instance->width / 2.0f, instance->y + instance->height / 2.0f))
            continue;
        if (colors_equal(instance->color, app.theme.colors[(uint32_t)ThemeColor::TextDisabled]))
            return ScrollButtonLook::Dim;
        if (colors_equal(instance->color, app.theme.colors[(uint32_t)ThemeColor::ControlText])) return ScrollButtonLook::Lit;
    }
    CHECK(false);
    return ScrollButtonLook::Absent;
}

// One row of buttons: the tabs of the active project, or the projects.
struct ButtonRow {
    const char *name;
    Rectangle strip;            // where the row may draw
    uint64_t button_ids[PROJECT_TAB_LIMIT];
    float button_widths[PROJECT_TAB_LIMIT];   // of the whole button, as it is drawn where there is room
    uint32_t button_count;
    uint32_t active_position;
    uint64_t scroll_left_id;
    uint64_t scroll_right_id;
};

static uint32_t minimum_label_width_failures;

static ButtonRow tab_row() {
    ButtonRow row = {};
    row.name = "tab strip";
    row.strip = app.layout.tab_strip;
    const Project *project = &app.projects[app.active_project_index];
    uint64_t strip_id = ui_id(string_literal("tab strip"), app.active_project_index);
    row.scroll_left_id = ui_id(string_literal("strip row scroll left"), strip_id);
    row.scroll_right_id = ui_id(string_literal("strip row scroll right"), strip_id);
    row.button_count = project->tab_count;
    row.active_position = project->active_tab_position;
    for (uint32_t position = 0; position < project->tab_count; position += 1) {
        uint32_t tab_index = project->tab_indices[position];
        row.button_ids[position] = ui_id(string_literal("tab"), tab_index);
        row.button_widths[position] = strip_button_width(&app, app_document_name(&app, app.tabs[tab_index].document_index));
    }
    return row;
}

static ButtonRow project_row() {
    ButtonRow row = {};
    row.name = "project buttons";
    row.strip = app.layout.title_strip;
    uint64_t buttons_id = ui_id(string_literal("project buttons"), 0);
    row.scroll_left_id = ui_id(string_literal("strip row scroll left"), buttons_id);
    row.scroll_right_id = ui_id(string_literal("strip row scroll right"), buttons_id);
    row.button_count = app.project_count;
    for (uint32_t position = 0; position < app.project_count; position += 1) {
        uint32_t project_index = app.project_order[position];
        row.button_ids[position] = ui_id(string_literal("project"), project_index);
        // Project buttons share the room, so their width is whatever they are drawn with.
        row.button_widths[position] = 0.0f;
        if (project_index == app.active_project_index) row.active_position = position;
    }
    return row;
}

struct RowFrame {
    bool is_drawn[PROJECT_TAB_LIMIT];
    Rectangle rectangles[PROJECT_TAB_LIMIT];
    uint32_t drawn_count;
    ScrollButtonLook left;
    ScrollButtonLook right;
    float buttons_left;     // the room between the scroll buttons, or the strip
    float buttons_right;
};

// Reads the last frame and checks what holds in every frame of a row.
static RowFrame row_frame_check(const ButtonRow *row) {
    RowFrame frame = {};
    const UiMetrics *metrics = &app.ui.metrics;
    frame.left = scroll_button_look(row->scroll_left_id);
    frame.right = scroll_button_look(row->scroll_right_id);
    CHECK((frame.left == ScrollButtonLook::Absent) == (frame.right == ScrollButtonLook::Absent));
    frame.buttons_left = row->strip.x;
    frame.buttons_right = row->strip.x + row->strip.width;
    Rectangle left = {};
    Rectangle right = {};
    if (item_rectangle(row->scroll_left_id, &left) && item_rectangle(row->scroll_right_id, &right)) {
        CHECK(left.x >= row->strip.x && right.x + right.width <= row->strip.x + row->strip.width);
        frame.buttons_left = left.x + left.width - metrics->border;
        frame.buttons_right = right.x + metrics->border;
        CHECK(frame.buttons_right > frame.buttons_left);
    }
    float smallest_width = strip_button_width(&app, {}) + (float)STRIP_BUTTON_LABEL_CELL_MINIMUM * metrics->cell_width;
    float previous_right = frame.buttons_left;
    for (uint32_t position = 0; position < row->button_count; position += 1) {
        Rectangle rectangle = {};
        if (!item_rectangle(row->button_ids[position], &rectangle)) continue;
        frame.is_drawn[position] = true;
        frame.rectangles[position] = rectangle;
        frame.drawn_count += 1;
        // Inside the room of the buttons, in the order of the row, sharing at most a border.
        CHECK(rectangle.x >= frame.buttons_left && rectangle.x + rectangle.width <= frame.buttons_right);
        CHECK(rectangle.x >= previous_right - metrics->border);
        previous_right = rectangle.x + rectangle.width;
        CHECK(rectangle.width > 0.0f);
        // A button that is not the active one has its whole width, or room for the smallest label.
        float whole_width = row->button_widths[position];
        bool has_room = rectangle.width >= smallest_width || (whole_width > 0.0f && rectangle.width >= whole_width);
        if (position != row->active_position && !has_room) minimum_label_width_failures += 1;
        if (whole_width > 0.0f) CHECK(rectangle.width <= whole_width);
    }
    // No glyph of the row is cut by its clip, and each lies in the rectangle of one control.
    const DrawList *list = &app.draw_list;
    for (uint64_t batch_index = 0; batch_index < list->batches.count; batch_index += 1) {
        const DrawBatch *batch = &list->batches.items[batch_index];
        for (uint32_t index = batch->first_instance; index < batch->first_instance + batch->instance_count; index += 1) {
            const DrawInstance *instance = &list->instances.items[index];
            if (instance->kind != DrawKind::Glyph) continue;
            float middle_y = instance->y + instance->height / 2.0f;
            float middle_x = instance->x + instance->width / 2.0f;
            if (middle_y < row->strip.y || middle_y >= row->strip.y + row->strip.height) continue;
            if (middle_x < frame.buttons_left || middle_x >= frame.buttons_right) continue;
            bool is_whole =
                instance->x >= batch->clip.x && instance->x + instance->width <= batch->clip.x + batch->clip.width;
            CHECK(is_whole);
            bool is_inside_button = false;
            for (uint32_t position = 0; position < row->button_count && !is_inside_button; position += 1) {
                if (!frame.is_drawn[position]) continue;
                Rectangle rectangle = frame.rectangles[position];
                is_inside_button =
                    instance->x >= rectangle.x && instance->x + instance->width <= rectangle.x + rectangle.width;
            }
            Rectangle other = {};
            if (!is_inside_button && item_rectangle(ui_id(string_literal("add project"), 0), &other)) {
                is_inside_button = instance->x >= other.x && instance->x + instance->width <= other.x + other.width;
            }
            CHECK(is_inside_button);
        }
    }
    return frame;
}

static void press_at(float x, float y) {
    send(PlatformEventKind::PointerMove, x, y, PointerButton::Left);
    send(PlatformEventKind::PointerPress, x, y, PointerButton::Left);
    send(PlatformEventKind::PointerRelease, x, y, PointerButton::Left);
    draw();
}

static void press_scroll_button(uint64_t id) {
    Rectangle rectangle = {};
    CHECK(item_rectangle(id, &rectangle));
    press_at(rectangle.x + rectangle.width / 2.0f, rectangle.y + rectangle.height / 2.0f);
}

static uint64_t unreachable_button_count;
static uint64_t scroll_press_count;
static uint64_t unchanged_press_count;
static uint64_t scroll_event_count;
static uint64_t narrow_row_count;

// Scrolls the row to `scroll_x` with scroll events over its active button.
static void scroll_row_to(const ButtonRow *row, float scroll_x) {
    float x = row->strip.x + row->strip.width / 2.0f;
    float y = row->strip.y + row->strip.height / 2.0f;
    Rectangle rectangle = {};
    if (row->active_position < row->button_count && item_rectangle(row->button_ids[row->active_position], &rectangle)) {
        x = rectangle.x + rectangle.width / 2.0f;
        y = rectangle.y + rectangle.height / 2.0f;
    }
    char script[128];
    snprintf(script, sizeof(script), "move %u %u\nscroll 1000000 0\nwait\nscroll %d 0\nwait\n", (uint32_t)x, (uint32_t)y,
             -(int32_t)scroll_x);
    CHECK(run(script));
    draw();
    scroll_event_count += 1;
}

// Says which buttons of the row can be brought into view: with the scroll buttons, from where the
// row stands to its right end and back to its left end; in a row without scroll buttons, of which
// the widths are known, with a scroll event that brings each button to the start of the row.
// `seen` has button_count entries.
static void row_walk(bool is_tab_row, bool *seen) {
    ButtonRow row = is_tab_row ? tab_row() : project_row();
    draw();
    RowFrame frame = row_frame_check(&row);
    for (uint32_t position = 0; position < row.button_count; position += 1) seen[position] = frame.is_drawn[position];
    if (frame.left == ScrollButtonLook::Absent) {
        if (frame.drawn_count == row.button_count || !is_tab_row) return;
        float start_x = 0.0f;
        for (uint32_t position = 0; position < row.button_count; position += 1) {
            scroll_row_to(&row, start_x);
            frame = row_frame_check(&row);
            seen[position] = seen[position] || frame.is_drawn[position];
            start_x += row.button_widths[position] - app.ui.metrics.border;
        }
        scroll_row_to(&row, 0.0f);
        return;
    }
    uint32_t press_limit = 4 * row.button_count + 64;
    for (uint32_t direction = 0; direction < 2; direction += 1) {
        uint64_t id = direction == 0 ? row.scroll_right_id : row.scroll_left_id;
        for (uint32_t press = 0; press < press_limit; press += 1) {
            ScrollButtonLook look = direction == 0 ? frame.right : frame.left;
            if (look != ScrollButtonLook::Lit) break;
            press_scroll_button(id);
            scroll_press_count += 1;
            RowFrame next = row_frame_check(&row);
            // A press on a lit scroll button changes what is shown.
            bool is_changed = false;
            for (uint32_t position = 0; position < row.button_count; position += 1) {
                if (next.is_drawn[position]) seen[position] = true;
                if (next.is_drawn[position] != frame.is_drawn[position]) is_changed = true;
                if (next.is_drawn[position] && frame.is_drawn[position] &&
                    memcmp(&next.rectangles[position], &frame.rectangles[position], sizeof(Rectangle)) != 0) {
                    is_changed = true;
                }
            }
            if (!is_changed) unchanged_press_count += 1;
            frame = next;
        }
        // At an end of the row: its button is dim, the other one is lit, and the button at that
        // end of the row is drawn.
        CHECK((direction == 0 ? frame.right : frame.left) == ScrollButtonLook::Dim);
        CHECK((direction == 0 ? frame.left : frame.right) == ScrollButtonLook::Lit);
        CHECK(frame.is_drawn[direction == 0 ? row.button_count - 1 : 0]);
    }
}

static void park_pointer() {
    send(PlatformEventKind::PointerMove, app.layout.status_line.x + 2.0f, app.layout.status_line.y + 2.0f,
         PointerButton::Left);
    draw();
}

static void check_row_is_reachable(bool is_tab_row, const char *what) {
    static bool seen[PROJECT_TAB_LIMIT];
    row_walk(is_tab_row, seen);
    ButtonRow row = is_tab_row ? tab_row() : project_row();
    RowFrame frame = row_frame_check(&row);
    float room = frame.buttons_right - frame.buttons_left;
    float smallest_width = strip_button_width(&app, {}) + (float)STRIP_BUTTON_LABEL_CELL_MINIMUM * app.ui.metrics.cell_width;
    bool has_scroll_buttons = frame.left != ScrollButtonLook::Absent;
    // A row has no scroll buttons where it is too narrow for them and the smallest button. Where
    // it is narrower than that button too, a button that is wider than the row and not the
    // active one is not drawn; nothing else is ever missing.
    if (!has_scroll_buttons && room < smallest_width) narrow_row_count += 1;
    uint32_t missing_count = 0;
    uint32_t first_missing = INVALID_INDEX;
    for (uint32_t position = 0; position < row.button_count; position += 1) {
        if (seen[position]) continue;
        if (!has_scroll_buttons && (!is_tab_row || minimum(row.button_widths[position], smallest_width) > room)) continue;
        missing_count += 1;
        if (first_missing == INVALID_INDEX) first_missing = position;
    }
    if (missing_count > 0) {
        unreachable_button_count += missing_count;
        printf("%s, %s: %u of %u buttons never drawn while scrolling, the first at position %u (strip %g wide, cell %g)\n",
               row.name, what, missing_count, row.button_count, first_missing, (double)row.strip.width,
               (double)app.ui.metrics.cell_width);
    }
    CHECK(missing_count == 0);
    park_pointer();
}

// The sign at each end: lit exactly while the button at that end of the row is not whole in view.
static void check_signs(bool is_tab_row) {
    ButtonRow row = is_tab_row ? tab_row() : project_row();
    RowFrame frame = row_frame_check(&row);
    if (frame.left == ScrollButtonLook::Absent) return;
    uint32_t last = row.button_count - 1;
    float border = app.ui.metrics.border;
    bool is_first_whole = frame.is_drawn[0] && frame.rectangles[0].x == frame.buttons_left &&
                          (!is_tab_row || frame.rectangles[0].width == row.button_widths[0] || row.active_position == 0);
    bool is_last_whole =
        frame.is_drawn[last] && frame.rectangles[last].x + frame.rectangles[last].width >= frame.buttons_right - border &&
        (!is_tab_row || frame.rectangles[last].width == row.button_widths[last] || row.active_position == last);
    if (frame.left == ScrollButtonLook::Dim) CHECK(is_first_whole);
    if (frame.right == ScrollButtonLook::Dim) CHECK(is_last_whole);
    if (frame.drawn_count < row.button_count)
        CHECK(frame.left == ScrollButtonLook::Lit || frame.right == ScrollButtonLook::Lit);
    if (!frame.is_drawn[0]) CHECK(frame.left == ScrollButtonLook::Lit);
    if (!frame.is_drawn[last]) CHECK(frame.right == ScrollButtonLook::Lit);
}

static void write_settings(float font_size) {
    char text[128];
    snprintf(text, sizeof(text), "restore_session = false\nfont_size = %g\n", (double)font_size);
    CHECK(file_write_all(test_user_path(&files, "settings/settings"), string_from_c_string(text)) == FileResult::Ok);
}

// A directory with `count` files whose names have between one and forty cells.
static void tab_directory_create(const char *name, uint32_t count, String *paths) {
    static const uint32_t lengths[] = {1, 2, 3, 4, 6, 9, 14, 22, 40, 3, 5, 3};
    String directory = test_path(&files, name);
    CHECK(mkdir(test_c_string(directory), 0755) == 0);
    uint64_t seed = 0x7AB5 + count;
    for (uint32_t index = 0; index < count; index += 1) {
        char file_name[64];
        uint32_t size = (uint32_t)snprintf(file_name, sizeof(file_name), "%u", index);
        uint32_t length = lengths[random_next(&seed) % (sizeof(lengths) / sizeof(lengths[0]))];
        while (size < length) file_name[size++] = (char)('a' + (size % 26));
        file_name[size] = 0;
        paths[index] = join(directory, file_name);
        CHECK(test_file_write(paths[index], string_literal("text\n")));
    }
}

static uint64_t pointer_reach_count;

// Brings the button at `position` into view with the scroll buttons alone, from wherever the row
// stands, and presses it. False for a row without scroll buttons.
static bool reach_with_pointer(bool is_tab_row, uint32_t position) {
    ButtonRow row = is_tab_row ? tab_row() : project_row();
    draw();
    RowFrame frame = row_frame_check(&row);
    if (frame.left == ScrollButtonLook::Absent && !frame.is_drawn[position]) return false;
    uint32_t press_limit = 4 * row.button_count + 64;
    // The nearer way first: a button left of what is shown is reached with "<".
    uint32_t first_drawn = 0;
    while (first_drawn < row.button_count && !frame.is_drawn[first_drawn]) first_drawn += 1;
    uint64_t first_id = position < first_drawn ? row.scroll_left_id : row.scroll_right_id;
    for (uint32_t press = 0; press < press_limit && !frame.is_drawn[position]; press += 1) {
        if ((position < first_drawn ? frame.left : frame.right) != ScrollButtonLook::Lit) break;
        press_scroll_button(first_id);
        frame = row_frame_check(&row);
    }
    CHECK(frame.is_drawn[position]);
    if (!frame.is_drawn[position]) return true;
    Rectangle rectangle = frame.rectangles[position];
    // Left of the close button, which has the last cells of the button.
    press_at(rectangle.x + app.ui.metrics.border + app.ui.metrics.padding_x + 1.0f, rectangle.y + rectangle.height / 2.0f);
    if (is_tab_row) CHECK(app.projects[app.active_project_index].active_tab_position == position);
    if (!is_tab_row) CHECK(app.active_project_index == app.project_order[position]);
    pointer_reach_count += 1;
    park_pointer();
    draw();
    check_signs(is_tab_row);
    return true;
}

static void test_tabs(uint32_t tab_count, float window_width, float scale_factor, float font_size,
                      bool is_side_panel_visible, bool is_every_tab_pressed, const char *frame_name) {
    static String paths[PROJECT_TAB_LIMIT];
    char name[64];
    snprintf(name, sizeof(name), "tabs_%u_%u_%u_%u_%u", tab_count, (uint32_t)window_width, (uint32_t)scale_factor,
             (uint32_t)font_size, (uint32_t)is_side_panel_visible);
    write_settings(font_size);
    tab_directory_create(name, tab_count, paths);
    app_begin((uint32_t)(window_width * scale_factor), (uint32_t)(400.0f * scale_factor), scale_factor, paths, tab_count);
    CHECK(app.project_count == 1);
    if (app.is_side_panel_visible != is_side_panel_visible) CHECK(run("key Command+B\nwait\n"));
    CHECK(app.is_side_panel_visible == is_side_panel_visible);
    const Project *project = &app.projects[app.active_project_index];
    // Of as many files as a project has tabs for, the start may refuse one with a message.
    CHECK(project->tab_count == tab_count || (tab_count == PROJECT_TAB_LIMIT && project->tab_count == tab_count - 1));
    tab_count = project->tab_count;
    char what[128];
    snprintf(what, sizeof(what), "%u tabs, window %g points, scale %g, font size %g, side panel %s", tab_count,
             (double)window_width, (double)scale_factor, (double)font_size, is_side_panel_visible ? "shown" : "hidden");
    draw();

    // The active tab at either end and in the middle: it is in view, and so is every other tab
    // after presses on the scroll buttons.
    const uint32_t positions[3] = {0, tab_count / 2, tab_count - 1};
    for (uint32_t index = 0; index < 3; index += 1) {
        tab_select(&app, project->tab_indices[positions[index]]);
        draw();
        ButtonRow row = tab_row();
        RowFrame frame = row_frame_check(&row);
        CHECK(frame.is_drawn[positions[index]]);
        CHECK(row.active_position == positions[index]);
        float room = frame.buttons_right - frame.buttons_left;
        // Whole when the room has its width.
        if (row.button_widths[positions[index]] <= room) {
            CHECK(frame.rectangles[positions[index]].width == row.button_widths[positions[index]]);
        }
        check_signs(true);
        if (index == 1 && frame_name != nullptr) save_frame(frame_name);
        check_row_is_reachable(true, what);
    }

    // Every tab with the keys, in both directions: the tab that becomes active is in view.
    tab_select(&app, project->tab_indices[0]);
    draw();
    for (uint32_t step = 1; step <= tab_count; step += 1) {
        CHECK(run("key Control+Tab\nwait\n"));
        uint32_t expected = step % tab_count;
        CHECK(project->active_tab_position == expected);
        ButtonRow row = tab_row();
        RowFrame frame = row_frame_check(&row);
        CHECK(frame.is_drawn[expected]);
        check_signs(true);
    }
    for (uint32_t step = 1; step <= minimum<uint32_t>(tab_count, 40); step += 1) {
        CHECK(run("key Control+Shift+Tab\nwait\n"));
        uint32_t expected = (tab_count - step % tab_count) % tab_count;
        CHECK(project->active_tab_position == expected);
        ButtonRow row = tab_row();
        RowFrame frame = row_frame_check(&row);
        CHECK(frame.is_drawn[expected]);
    }

    // Tabs with the pointer: all of them in a few rows, a sample in the others.
    uint64_t seed = 0xF00D + tab_count;
    uint32_t reach_count = is_every_tab_pressed ? tab_count : minimum<uint32_t>(tab_count, 8);
    for (uint32_t index = 0; index < reach_count; index += 1) {
        uint32_t position = is_every_tab_pressed ? (index * 7) % tab_count : (uint32_t)(random_next(&seed) % tab_count);
        reach_with_pointer(true, position);
    }
    app_end();
}

static void test_projects(uint32_t project_count, float window_width, float scale_factor, float font_size,
                          const char *frame_name) {
    static String paths[APP_PROJECT_LIMIT];
    static uint32_t project_test_count;
    project_test_count += 1;
    write_settings(font_size);
    for (uint32_t index = 0; index < project_count; index += 1) {
        char name[96];
        snprintf(name, sizeof(name), "p%u_%u_%s", project_test_count, index,
                 index % 3 == 0 ? "with_a_long_name_of_a_project" : "x");
        paths[index] = test_path(&files, name);
        CHECK(mkdir(test_c_string(paths[index]), 0755) == 0);
        CHECK(test_file_write(join(paths[index], "file.txt"), string_literal("text\n")));
    }
    app_begin((uint32_t)(window_width * scale_factor), (uint32_t)(400.0f * scale_factor), scale_factor, paths,
              project_count);
    CHECK(app.project_count == project_count);
    char what[128];
    snprintf(what, sizeof(what), "%u projects, window %g points, scale %g, font size %g", project_count,
             (double)window_width, (double)scale_factor, (double)font_size);
    draw();
    const uint32_t positions[3] = {0, project_count / 2, project_count - 1};
    for (uint32_t index = 0; index < 3; index += 1) {
        project_select(&app, app.project_order[positions[index]]);
        draw();
        ButtonRow row = project_row();
        RowFrame frame = row_frame_check(&row);
        CHECK(row.active_position == positions[index]);
        CHECK(frame.is_drawn[positions[index]]);
        check_signs(false);
        if (index == 1 && frame_name != nullptr) save_frame(frame_name);
        check_row_is_reachable(false, what);
    }
    // Every project with the pointer: brought into view with the scroll buttons and pressed.
    for (uint32_t index = 0; index < project_count; index += 1) reach_with_pointer(false, (index * 5) % project_count);
    // And with the keys: Command+1 to Command+9.
    for (uint32_t position = 0; position < minimum<uint32_t>(project_count, 9); position += 1) {
        char script[64];
        snprintf(script, sizeof(script), "key Command+%u\nwait\n", position + 1);
        CHECK(run(script));
        CHECK(app.active_project_index == app.project_order[position]);
        ButtonRow row = project_row();
        RowFrame frame = row_frame_check(&row);
        CHECK(frame.is_drawn[position]);
        check_signs(false);
    }
    app_end();
}

// Projects whose names do not fit share the room; while every share has room for the smallest
// label, nothing scrolls: at every width of the window all buttons are drawn, side by side in
// front of the "+" button, and there are no scroll buttons.
static void test_projects_share_the_room(uint32_t project_count) {
    static String paths[APP_PROJECT_LIMIT];
    write_settings(13.0f);
    for (uint32_t index = 0; index < project_count; index += 1) {
        char name[96];
        snprintf(name, sizeof(name), "shared_%u_%u_a_project_with_a_name_that_never_fits", project_count, index);
        paths[index] = test_path(&files, name);
        CHECK(mkdir(test_c_string(paths[index]), 0755) == 0);
    }
    app_begin(520, 300, 1.0f, paths, project_count);
    CHECK(app.project_count == project_count);
    for (uint32_t width = 520; width < 520 + 2 * project_count + 3; width += 1) {
        char script[64];
        snprintf(script, sizeof(script), "resize %u 300\nwait\n", width);
        CHECK(run(script));
        draw();
        CHECK(app.layout.window.width == (float)width);
        ButtonRow row = project_row();
        RowFrame frame = row_frame_check(&row);
        CHECK(frame.left == ScrollButtonLook::Absent && frame.right == ScrollButtonLook::Absent);
        CHECK(frame.drawn_count == project_count);
        CHECK(app.title_strip_scroll_x == 0.0f);
        Rectangle add_button = {};
        CHECK(item_rectangle(ui_id(string_literal("add project"), 0), &add_button));
        for (uint32_t position = 0; position < project_count; position += 1) {
            CHECK(frame.is_drawn[position]);
            CHECK(frame.rectangles[position].width == frame.rectangles[0].width);
            CHECK(frame.rectangles[position].x + frame.rectangles[position].width <= add_button.x);
        }
    }
    app_end();
}

// A single tab that is wider than the strip is drawn as wide as the strip, with no scroll
// buttons: there is nothing to scroll to.
static void test_one_wide_tab() {
    write_settings(13.0f);
    String directory = test_path(&files, "one_wide_tab");
    CHECK(mkdir(test_c_string(directory), 0755) == 0);
    String path = join(directory, "a_file_with_a_name_of_forty_cells_abcdef");
    CHECK(test_file_write(path, string_literal("text\n")));
    app_begin(320, 300, 1.0f, &path, 1);
    if (!app.is_side_panel_visible) CHECK(run("key Command+B\nwait\n"));
    draw();
    ButtonRow row = tab_row();
    RowFrame frame = row_frame_check(&row);
    CHECK(row.button_count == 1 && row.button_widths[0] > row.strip.width);
    CHECK(frame.left == ScrollButtonLook::Absent && frame.right == ScrollButtonLook::Absent);
    CHECK(frame.is_drawn[0] && frame.rectangles[0].x == row.strip.x && frame.rectangles[0].width == row.strip.width);
    CHECK(app.projects[app.active_project_index].tab_strip_scroll_x == 0.0f);
    // A scroll event over it moves nothing.
    scroll_row_to(&row, 40.0f);
    RowFrame scrolled = row_frame_check(&row);
    CHECK(app.projects[app.active_project_index].tab_strip_scroll_x == 0.0f);
    CHECK(memcmp(&scrolled.rectangles[0], &frame.rectangles[0], sizeof(Rectangle)) == 0);
    save_frame("strip_reach_one_wide_tab");
    app_end();
}

int main() {
    app_tests_begin();
    test_one_wide_tab();
    test_projects_share_the_room(1);
    test_projects_share_the_room(2);
    test_projects_share_the_room(3);
    test_projects_share_the_room(5);
    // One and two tabs fit: nothing scrolls and there are no scroll buttons.
    test_tabs(1, 640.0f, 1.0f, 13.0f, false, true, nullptr);
    test_tabs(2, 640.0f, 1.0f, 13.0f, true, true, nullptr);
    test_tabs(2, 320.0f, 1.0f, 13.0f, false, true, nullptr);
    // Thirty tabs in windows from the narrowest on, with and without the side panel, at both scales.
    test_tabs(30, 320.0f, 1.0f, 13.0f, false, true, "strip_reach_30_tabs_320");
    test_tabs(30, 320.0f, 1.0f, 13.0f, true, true, "strip_reach_30_tabs_320_side_panel");
    test_tabs(30, 320.0f, 2.0f, 13.0f, true, false, "strip_reach_30_tabs_320_side_panel_2x");
    test_tabs(30, 700.0f, 2.0f, 13.0f, false, false, nullptr);
    test_tabs(30, 1280.0f, 1.0f, 13.0f, true, false, nullptr);
    // Larger and smaller fonts in the narrowest window: the room between the scroll buttons is
    // then between one and two of the smallest buttons wide, or the row has no scroll buttons.
    const float font_sizes[] = {6.0f, 9.0f, 16.0f, 18.0f, 20.0f, 22.0f, 26.0f, 32.0f, 40.0f};
    for (uint32_t index = 0; index < sizeof(font_sizes) / sizeof(font_sizes[0]); index += 1) {
        test_tabs(30, 320.0f, 1.0f, font_sizes[index], index % 2 == 0, false,
                  index == 2 ? "strip_reach_30_tabs_320_font_16" : nullptr);
    }
    const float widths[] = {330.0f, 345.0f, 377.0f, 410.0f, 470.0f};
    for (uint32_t index = 0; index < sizeof(widths) / sizeof(widths[0]); index += 1) {
        test_tabs(30, widths[index], 1.0f, 13.0f, true, false, nullptr);
        test_tabs(30, widths[index], 1.0f, 24.0f, false, false, nullptr);
    }
    // As many tabs as a project holds.
    test_tabs(PROJECT_TAB_LIMIT, 320.0f, 1.0f, 13.0f, false, false, nullptr);
    test_tabs(PROJECT_TAB_LIMIT, 900.0f, 2.0f, 13.0f, true, false, "strip_reach_256_tabs");
    // As many projects as there can be.
    test_projects(1, 320.0f, 1.0f, 13.0f, nullptr);
    test_projects(2, 320.0f, 1.0f, 13.0f, nullptr);
    test_projects(APP_PROJECT_LIMIT, 320.0f, 1.0f, 13.0f, "strip_reach_16_projects_320");
    test_projects(APP_PROJECT_LIMIT, 320.0f, 2.0f, 13.0f, nullptr);
    test_projects(APP_PROJECT_LIMIT, 640.0f, 1.0f, 13.0f, nullptr);
    test_projects(APP_PROJECT_LIMIT, 1280.0f, 1.0f, 13.0f, nullptr);
    test_projects(APP_PROJECT_LIMIT, 2560.0f, 1.0f, 13.0f, nullptr);
    test_projects(APP_PROJECT_LIMIT, 320.0f, 1.0f, 24.0f, nullptr);
    test_projects(APP_PROJECT_LIMIT, 400.0f, 1.0f, 20.0f, nullptr);
    printf("%llu presses on scroll buttons, %llu of them changed nothing; %llu scroll events in rows without scroll "
           "buttons, %llu of those rows narrower than the smallest button; %llu buttons reached with the pointer; "
           "%llu buttons never drawn; %u buttons drawn narrower than the smallest label\n",
           (unsigned long long)scroll_press_count, (unsigned long long)unchanged_press_count,
           (unsigned long long)scroll_event_count, (unsigned long long)narrow_row_count,
           (unsigned long long)pointer_reach_count, (unsigned long long)unreachable_button_count,
           minimum_label_width_failures);
    CHECK(unreachable_button_count == 0);
    CHECK(unchanged_press_count == 0);
    CHECK(minimum_label_width_failures == 0);
    CHECK(scroll_press_count > 1000 && scroll_event_count > 100 && pointer_reach_count > 200);
    CHECK(unlink(test_c_string(test_user_path(&files, "settings/settings"))) == 0);
    test_files_end(&files);
    return test_finish("app_strip_reach");
}
