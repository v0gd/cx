#include <cstdio>
#include <cstdlib>

#include "app/app.h"
#include "app/script.h"
#include "app/strip_button.h"
#include "app_test_helpers.h"

// The title strip with more projects than fit: every project button can be brought into view and
// pressed, and the "+" button stays inside the window.

static String directories[APP_PROJECT_LIMIT];

static bool item_rectangle(uint64_t id, Rectangle *rectangle) {
    for (uint64_t index = 0; index < app.ui.items.count; index += 1) {
        if (app.ui.items.items[index].id != id) continue;
        *rectangle = app.ui.items.items[index].rectangle;
        return true;
    }
    return false;
}

static uint64_t project_id(uint32_t project_index) {
    return ui_id(string_literal("project"), project_index);
}

static void draw() {
    app.is_draw_needed = true;
    app_run_until_idle(&app);
}

// The "+" button is whole and inside the window, with the room to move the window behind it.
static bool add_button_is_shown() {
    Rectangle button = {};
    if (!item_rectangle(ui_id(string_literal("add project"), 0), &button)) return false;
    return button.width == ui_button_width(&app.ui, string_literal("+")) &&
           button.x + button.width + app.ui.metrics.cell_width <= (float)app.window.width;
}

// The whole button of the project is in view, left of the "+" button.
static bool project_button_is_shown(uint32_t project_index) {
    Rectangle button = {};
    Rectangle add_button = {};
    if (!item_rectangle(project_id(project_index), &button)) return false;
    if (!item_rectangle(ui_id(string_literal("add project"), 0), &add_button)) return false;
    float minimum_width = strip_button_width(&app, {}) + 3.0f * app.ui.metrics.cell_width;
    return button.width >= minimum_width && button.x + button.width <= add_button.x;
}

static void move_to_title_strip() {
    Rectangle buttons = {};
    CHECK(item_rectangle(ui_id(string_literal("project buttons"), 0), &buttons));
    char step[64];
    snprintf(step, sizeof(step), "move %u %u", (uint32_t)(buttons.x + buttons.width / 2.0f),
             (uint32_t)(buttons.y + buttons.height / 2.0f));
    CHECK(run(step));
}

static void test_many_projects(uint32_t width, float scale_factor, const char *frame_name) {
    app_begin(width, 300, scale_factor, nullptr, 0);
    for (uint32_t index = 0; index < APP_PROJECT_LIMIT; index += 1) {
        CHECK(app_open_path(&app, directories[index]));
        draw();
        // The project that was added last is the active one, and its button is in view.
        CHECK(add_button_is_shown() && project_button_is_shown(app.active_project_index));
    }
    CHECK(app.project_count == APP_PROJECT_LIMIT && app.title_strip_scroll_x > 0.0f);
    save_frame(frame_name);
    uint32_t first = app.project_order[0];
    uint32_t last = app.project_order[APP_PROJECT_LIMIT - 1];
    Rectangle hidden = {};
    CHECK(!item_rectangle(project_id(first), &hidden) && project_button_is_shown(last));

    // Every project that becomes the active one comes into view, by the function and by the keys.
    for (uint32_t position = 0; position < APP_PROJECT_LIMIT; position += 1) {
        project_select(&app, app.project_order[(position * 7) % APP_PROJECT_LIMIT]);
        draw();
        CHECK(project_button_is_shown(app.active_project_index) && add_button_is_shown());
    }
    CHECK(run("key Command+1\nwait") && app.active_project_index == first && project_button_is_shown(first));
    CHECK(app.title_strip_scroll_x == 0.0f && !project_button_is_shown(last));

    // Scrolling over the buttons moves them, to both ends and no further; the pointer then reaches
    // each one.
    move_to_title_strip();
    CHECK(run("scroll -100000 0\nwait") && project_button_is_shown(last) && app.active_project_index == first);
    float scroll_end = app.title_strip_scroll_x;
    CHECK(scroll_end > 0.0f && run("scroll 0 40\nwait") && app.title_strip_scroll_x == scroll_end - 40.0f);
    CHECK(run("scroll -100000 0\nwait") && app.title_strip_scroll_x == scroll_end);
    press_item(project_id(last), PointerButton::Left);
    CHECK(app.active_project_index == last && add_button_is_shown());
    move_to_title_strip();
    CHECK(run("scroll 100000 0\nwait") && app.title_strip_scroll_x == 0.0f && project_button_is_shown(first));
    press_item(project_id(first), PointerButton::Left);
    CHECK(app.active_project_index == first);
    uint32_t pressed_count = 1;
    for (uint32_t round = 0; round < 4 * APP_PROJECT_LIMIT && pressed_count < APP_PROJECT_LIMIT; round += 1) {
        // The next project in the order whose button is whole is pressed; when there is none, the
        // buttons are scrolled on by a little.
        uint32_t next = app.project_order[pressed_count];
        if (project_button_is_shown(next)) {
            press_item(project_id(next), PointerButton::Left);
            CHECK(app.active_project_index == next);
            pressed_count += 1;
        } else {
            move_to_title_strip();
            CHECK(run("scroll -30 0\nwait"));
        }
    }
    CHECK(pressed_count == APP_PROJECT_LIMIT);

    // A project is closed by its button; the others move up and the scrolling stays inside its limits.
    press_item(ui_id(string_literal("strip button close"), project_id(last)), PointerButton::Left);
    CHECK(app.project_count == APP_PROJECT_LIMIT - 1 && !app.projects[last].is_used && add_button_is_shown());
    CHECK(project_button_is_shown(app.active_project_index));
    while (app.project_count > 2) {
        CHECK(project_close(&app, app.project_order[app.project_count - 1]));
        draw();
        CHECK(add_button_is_shown() && project_button_is_shown(app.active_project_index));
    }
    // Two projects fit: nothing is scrolled, and the "+" button follows the last project.
    Rectangle second_button = {};
    Rectangle add_button = {};
    CHECK(app.title_strip_scroll_x == 0.0f && item_rectangle(project_id(app.project_order[1]), &second_button));
    CHECK(item_rectangle(ui_id(string_literal("add project"), 0), &add_button));
    CHECK(add_button.x == second_button.x + second_button.width + app.ui.metrics.padding_x);
    app_end();
}

// Windows too narrow for anything: nothing is drawn outside of them, and nothing fails.
static void test_narrow_windows() {
    static const uint32_t WIDTHS[] = {400, 250, 160, 90, 40, 8, 1};
    for (uint32_t width : WIDTHS) {
        app_begin(width, 200, 1.0f, nullptr, 0);
        for (uint32_t index = 0; index < APP_PROJECT_LIMIT; index += 1) CHECK(app_open_path(&app, directories[index]));
        draw();
        CHECK(app.project_count == APP_PROJECT_LIMIT);
        for (uint64_t index = 0; index < app.ui.items.count; index += 1) {
            Rectangle item = app.ui.items.items[index].rectangle;
            CHECK(item.x >= 0.0f && item.x + item.width <= (float)width);
        }
        // From the width at which the window buttons, three cells of a name and the "+" button
        // fit, the "+" button is whole.
        if (width >= 250) CHECK(add_button_is_shown() && project_button_is_shown(app.active_project_index));
        CHECK(run("key Command+1\nkey Command+2\nwait"));
        app_end();
    }
}

int main() {
    app_tests_begin();
    for (uint32_t index = 0; index < APP_PROJECT_LIMIT; index += 1) {
        StringBuilder name = string_builder_create(64, &files.arena);
        string_builder_append(&name,
                              index % 3 == 0 ? string_literal("website ") : string_literal("a project with a long name "));
        string_builder_append_uint64(&name, index + 1);
        directories[index] = path_join(files.directory, string_builder_string(&name), &files.arena);
        CHECK(mkdir(test_c_string(directories[index]), 0755) == 0);
    }

    test_many_projects(900, 1.0f, "title_strip_16_projects_1x");
    test_many_projects(1400, 2.0f, "title_strip_16_projects_2x");
    test_many_projects(420, 1.0f, "title_strip_16_projects_narrow_1x");
    test_narrow_windows();

    test_files_end(&files);
    return test_finish("app_core_title_strip");
}
