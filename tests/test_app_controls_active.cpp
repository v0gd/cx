#include <cstdio>
#include <cstdlib>

#include "app/app.h"
#include "app/script.h"
#include "app_test_helpers.h"

// A control that is on (the toggle of the side panel, a toggle of the find strip, the tab that is
// shown, the active project) or that is the default button of a question keeps a background of
// the active kind while the pointer is over it and while it is pressed, and a control beside it
// that is not on never has one.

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

// The color of the box the control `id` was drawn with in the last frame.
static bool item_background(uint64_t id, Color *color) {
    Rectangle rectangle = {};
    if (!item_rectangle(id, &rectangle)) return false;
    for (uint64_t index = 0; index < app.draw_list.instances.count; index += 1) {
        const DrawInstance *instance = &app.draw_list.instances.items[index];
        if (instance->kind != DrawKind::Rectangle) continue;
        if (instance->x != rectangle.x || instance->y != rectangle.y) continue;
        if (instance->width != rectangle.width || instance->height != rectangle.height) continue;
        *color = instance->color;
        return true;
    }
    return false;
}

static bool background_is(uint64_t id, ThemeColor expected) {
    Color color = {};
    if (!item_background(id, &color)) return false;
    Color wanted = app.theme.colors[(uint32_t)expected];
    bool is_expected = color.red == wanted.red && color.green == wanted.green && color.blue == wanted.blue;
    if (!is_expected) {
        fprintf(stderr, "background #%02X%02X%02X, expected %.*s\n", color.red, color.green, color.blue,
                (int)theme_color_key(expected).size, (const char *)theme_color_key(expected).data);
    }
    return is_expected;
}

// Rest, under the pointer, pressed, and released again with the pointer moved away first, so
// that the press activates nothing. A tab or a project button is chosen by the press itself: one
// that is not active is only looked at under the pointer.
static void check_states(uint64_t id, bool is_active, bool is_chosen_by_press = false) {
    float x = 0.0f;
    float y = 0.0f;
    send(PlatformEventKind::PointerMove, 1.0f, (float)app.window.height - 2.0f, PointerButton::Left);
    draw();
    CHECK(item_center(id, &x, &y));
    CHECK(background_is(id, is_active ? ThemeColor::ControlBackgroundActive : ThemeColor::ControlBackground));
    send(PlatformEventKind::PointerMove, x, y, PointerButton::Left);
    draw();
    CHECK(background_is(id, is_active ? ThemeColor::ControlBackgroundActiveHovered : ThemeColor::ControlBackgroundHovered));
    if (is_chosen_by_press && !is_active) return;
    send(PlatformEventKind::PointerPress, x, y, PointerButton::Left);
    CHECK(background_is(id, is_active ? ThemeColor::ControlBackgroundActivePressed : ThemeColor::ControlBackgroundPressed));
    send(PlatformEventKind::PointerMove, 1.0f, (float)app.window.height - 2.0f, PointerButton::Left);
    send(PlatformEventKind::PointerRelease, 1.0f, (float)app.window.height - 2.0f, PointerButton::Left);
    draw();
    CHECK(background_is(id, is_active ? ThemeColor::ControlBackgroundActive : ThemeColor::ControlBackground));
}

static void test_active_controls(const char *theme_name, float scale_factor) {
    String settings_path = test_user_path(&files, "settings/settings");
    StringBuilder settings = string_builder_create(256, &files.arena);
    string_builder_append(&settings, string_literal("theme = "));
    string_builder_append(&settings, string_from_c_string(theme_name));
    string_builder_append(&settings, string_literal("\n"));
    CHECK(file_write_all(settings_path, string_builder_string(&settings)) == FileResult::Ok);

    String directories[2] = {test_path(&files, "first"), test_path(&files, "second")};
    for (uint32_t index = 0; index < 2; index += 1) {
        mkdir(test_c_string(directories[index]), 0755);
        CHECK(test_file_write(join(directories[index], "one.txt"), string_literal("one word\n")));
        CHECK(test_file_write(join(directories[index], "two.txt"), string_literal("two words\n")));
    }
    String paths[4] = {directories[0], join(directories[1], "one.txt"), join(directories[1], "two.txt")};
    app_begin((uint32_t)(1200.0f * scale_factor), (uint32_t)(500.0f * scale_factor), scale_factor, paths, 3);
    CHECK(string_equals(app.theme.name, string_from_c_string(theme_name)));
    CHECK(app.project_count == 2 && app.active_project_index != INVALID_INDEX);
    draw();

    const Project *project = &app.projects[app.active_project_index];
    CHECK(project->tab_count == 2);
    uint32_t active_tab_index = project->tab_indices[project->active_tab_position];
    uint32_t other_tab_index = project->tab_indices[1 - project->active_tab_position];
    check_states(ui_id(string_literal("tab"), active_tab_index), true, true);
    check_states(ui_id(string_literal("tab"), other_tab_index), false, true);
    uint32_t other_project_index =
        app.project_order[0] == app.active_project_index ? app.project_order[1] : app.project_order[0];
    check_states(ui_id(string_literal("project"), app.active_project_index), true, true);
    check_states(ui_id(string_literal("project"), other_project_index), false, true);

    check_states(ui_id(string_literal("side panel files"), 0), true);
    check_states(ui_id(string_literal("side panel changes"), 0), false);

    CHECK(run("key Command+F\ntext o\nwait\nkey Option+Command+C\nwait"));
    CHECK(app.find_strip.options.is_case_sensitive && !app.find_strip.options.is_whole_word);
    check_states(ui_id(string_literal("find match case"), 0), true);
    check_states(ui_id(string_literal("find whole word"), 0), false);
    CHECK(app.find_strip.options.is_case_sensitive && !app.find_strip.options.is_whole_word);
    CHECK(run("key Escape\nwait"));

    // The default button of a question, which is the one that Return presses.
    CHECK(run("text x\nkey Command+W\nwait") && app.question.is_open);
    check_states(ui_id(string_literal("question button"), app.question.default_button_index), true);
    check_states(ui_id(string_literal("question button"), app.question.default_button_index + 1), false);
    CHECK(app.question.is_open && run("answer Discard\nwait"));
    app_end();
}

int main() {
    app_tests_begin();
    test_active_controls("dark", 1.0f);
    test_active_controls("light", 2.0f);
    test_files_end(&files);
    return test_finish("app_controls_active");
}
