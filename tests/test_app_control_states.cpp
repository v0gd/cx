#include <cstdio>
#include <cstdlib>

#include "app/app.h"
#include "test_app_project_git_fixture.h"

// Every kind of control in the states it has (at rest, under the pointer, pressed; on or off;
// with and without the keyboard focus), in both built-in themes at scale 1 and 2: what the pixel
// inside the control shows, read from the draw list as the color of the rectangle that was drawn
// last at that pixel. A control that is on, shown, selected or the default says so in every state,
// and one that is not never looks as if it were.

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

// The item that a press at (x, y) would reach: the one registered last there.
static bool item_at(float x, float y, Rectangle *rectangle) {
    bool is_found = false;
    for (uint64_t index = 0; index < app.ui.items.count; index += 1) {
        if (!rectangle_contains(app.ui.items.items[index].rectangle, x, y)) continue;
        *rectangle = app.ui.items.items[index].rectangle;
        is_found = true;
    }
    return is_found;
}

// What the pixel at (x, y) shows of the rectangles of the last frame. A rectangle instance is
// already cut to its clip (render/draw.h).
static Color shown_color(float x, float y) {
    Color color = app.theme.colors[(uint32_t)ThemeColor::EditorBackground];
    for (uint64_t index = 0; index < app.draw_list.instances.count; index += 1) {
        const DrawInstance *instance = &app.draw_list.instances.items[index];
        if (instance->kind != DrawKind::Rectangle || instance->color.alpha != 255) continue;
        if (rectangle_contains({instance->x, instance->y, instance->width, instance->height}, x, y)) color = instance->color;
    }
    return color;
}

static uint64_t failed_look_count;

static bool shows(float x, float y, ThemeColor expected, const char *control, const char *state) {
    Color color = shown_color(x, y);
    Color wanted = app.theme.colors[(uint32_t)expected];
    bool is_expected = color.red == wanted.red && color.green == wanted.green && color.blue == wanted.blue;
    if (!is_expected) {
        failed_look_count += 1;
        String key = theme_color_key(expected);
        printf("%.*s: %s %s shows #%02X%02X%02X, expected %.*s\n", (int)app.theme.name.size,
               (const char *)app.theme.name.data, control, state, color.red, color.green, color.blue, (int)key.size,
               (const char *)key.data);
    }
    return is_expected;
}

static void move_pointer(float x, float y) {
    send(PlatformEventKind::PointerMove, x, y, PointerButton::Left);
    draw();
}

// Where the pointer rests between two controls: in the room of the title strip that moves the window.
static void park_pointer() {
    move_pointer(app.layout.title_strip.x + app.layout.title_strip.width - 3.0f, app.layout.title_strip.y + 3.0f);
}

enum struct ControlKind : uint8_t {
    Button,        // ui_button and the buttons of the strips and the status line
    ListRow,
};

struct ControlLooks {
    ThemeColor at_rest;
    ThemeColor under_pointer;
    ThemeColor pressed;
};

static ControlLooks expected_looks(ControlKind kind, bool is_on, ThemeColor behind) {
    if (kind == ControlKind::ListRow) {
        if (is_on) return {ThemeColor::ListRowBackgroundSelected, ThemeColor::ListRowBackgroundSelected, ThemeColor::Count};
        return {behind, ThemeColor::ListRowBackgroundHovered, ThemeColor::Count};
    }
    if (is_on) {
        return {ThemeColor::ControlBackgroundActive, ThemeColor::ControlBackgroundActiveHovered,
                ThemeColor::ControlBackgroundActivePressed};
    }
    return {ThemeColor::ControlBackground, ThemeColor::ControlBackgroundHovered, ThemeColor::ControlBackgroundPressed};
}

// Looks at the control in `rectangle` at rest and under the pointer, and pressed when `is_held`:
// the press is released beside the control, so that it activates nothing. The pointer stands at
// `pointer_share` of the width, and the pixel that is read is inside the lower left corner, where
// no control has a mark of its own.
static void check_control(const char *control, Rectangle rectangle, ControlKind kind, bool is_on, bool is_held,
                          ThemeColor behind, float pointer_share) {
    float border = app.ui.metrics.border;
    float probe_x = rectangle.x + 2.0f * border + 0.5f;
    float probe_y = rectangle.y + rectangle.height - 2.0f * border - 0.5f;
    if (kind == ControlKind::ListRow) probe_x = rectangle.x + rectangle.width * 0.6f;
    float pointer_x = rectangle.x + rectangle.width * pointer_share;
    float pointer_y = rectangle.y + rectangle.height / 2.0f;
    ControlLooks looks = expected_looks(kind, is_on, behind);
    park_pointer();
    CHECK(shows(probe_x, probe_y, looks.at_rest, control, is_on ? "on, at rest" : "at rest"));
    move_pointer(pointer_x, pointer_y);
    CHECK(shows(probe_x, probe_y, looks.under_pointer, control, is_on ? "on, under the pointer" : "under the pointer"));
    if (is_held) {
        send(PlatformEventKind::PointerPress, pointer_x, pointer_y, PointerButton::Left);
        draw();
        CHECK(shows(probe_x, probe_y, looks.pressed, control, is_on ? "on, pressed" : "pressed"));
        send(PlatformEventKind::PointerMove, app.layout.title_strip.x + app.layout.title_strip.width - 3.0f,
             app.layout.title_strip.y + 3.0f, PointerButton::Left);
        send(PlatformEventKind::PointerRelease, app.layout.title_strip.x + app.layout.title_strip.width - 3.0f,
             app.layout.title_strip.y + 3.0f, PointerButton::Left);
        draw();
        CHECK(shows(probe_x, probe_y, looks.at_rest, control, "after the press"));
    }
    park_pointer();
}

static void check_button(const char *control, uint64_t id, bool is_on, bool is_held = true, float pointer_share = 0.5f) {
    Rectangle rectangle = {};
    draw();
    bool is_drawn = item_rectangle(id, &rectangle);
    CHECK(is_drawn);
    if (!is_drawn) {
        printf("%s is not drawn\n", control);
        return;
    }
    check_control(control, rectangle, ControlKind::Button, is_on, is_held, ThemeColor::PanelBackground, pointer_share);
}

static void check_row(const char *control, uint64_t id, bool is_on) {
    Rectangle rectangle = {};
    draw();
    bool is_drawn = item_rectangle(id, &rectangle);
    CHECK(is_drawn);
    if (is_drawn) check_control(control, rectangle, ControlKind::ListRow, is_on, false, ThemeColor::PanelBackground, 0.5f);
}

// The border of a text field: the accent color exactly while the field has the keyboard focus.
static void check_field(const char *control, uint64_t id, bool is_focused) {
    Rectangle rectangle = {};
    draw();
    bool is_drawn = item_rectangle(id, &rectangle);
    CHECK(is_drawn);
    if (!is_drawn) return;
    float x = rectangle.x + 0.5f;
    float y = rectangle.y + rectangle.height / 2.0f;
    ThemeColor expected = is_focused ? ThemeColor::Accent : ThemeColor::ControlBorder;
    park_pointer();
    CHECK(shows(x, y, expected, control, is_focused ? "focused" : "not focused"));
    CHECK(shows(x + 2.0f * app.ui.metrics.border, y, ThemeColor::InputBackground, control, "inside"));
    move_pointer(rectangle.x + rectangle.width / 2.0f, y);
    CHECK(shows(x, y, expected, control, is_focused ? "focused, under the pointer" : "not focused, under the pointer"));
    park_pointer();
}

static void save_named_frame(const char *theme_name, float scale_factor, const char *what) {
    char name[128];
    snprintf(name, sizeof(name), "control_states_%s%u_%s", theme_name, (uint32_t)scale_factor, what);
    save_frame(name);
}

static uint32_t status_item_index(const char *prefix) {
    for (uint32_t index = 0; index < app.status_line.item_count; index += 1) {
        const StatusItem *item = &app.status_line.items[index];
        if (string_starts_with({item->text, item->text_size}, string_from_c_string(prefix))) return index;
    }
    return INVALID_INDEX;
}

static void test_controls(const char *theme_name, float scale_factor, String repository, String other_directory) {
    String settings_path = test_user_path(&files, "settings/settings");
    StringBuilder settings = string_builder_create(256, &files.arena);
    string_builder_append(&settings, string_literal("theme = "));
    string_builder_append(&settings, string_from_c_string(theme_name));
    string_builder_append(&settings, string_literal("\n"));
    CHECK(file_write_all(settings_path, string_builder_string(&settings)) == FileResult::Ok);
    String paths[5] = {other_directory, repository, path_in(repository, "one.txt"), path_in(repository, "two.txt"),
                       path_in(repository, "three.txt")};
    app_begin((uint32_t)(1300.0f * scale_factor), (uint32_t)(560.0f * scale_factor), scale_factor, paths, 5);
    CHECK(string_equals(app.theme.name, string_from_c_string(theme_name)));
    CHECK(app.project_count == 2);
    uint32_t active_project = app.active_project_index;
    CHECK(active_project != INVALID_INDEX && string_equals(project_path(&app, active_project), repository));
    uint32_t other_project = project_of(other_directory);
    draw();

    // Title strip: the project that is shown, another one, their close buttons, the "+".
    check_button("project button", ui_id(string_literal("project"), active_project), true, true, 0.3f);
    check_button("project button", ui_id(string_literal("project"), other_project), false, false, 0.3f);
    check_button("add project", ui_id(string_literal("add project"), 0), false);
    // Tab strip: the tab that is shown and one that is not. A press on a tab shows it at once, so
    // the tab that is not shown is only looked at under the pointer.
    const Project *project = &app.projects[active_project];
    CHECK(project->tab_count == 3);
    uint32_t shown_tab = project->tab_indices[project->active_tab_position];
    uint32_t other_tab = project->tab_indices[project->active_tab_position == 0 ? 1 : 0];
    check_button("tab", ui_id(string_literal("tab"), shown_tab), true, true, 0.3f);
    check_button("tab", ui_id(string_literal("tab"), other_tab), false, false, 0.3f);
    CHECK(app.projects[active_project].tab_indices[app.projects[active_project].active_tab_position] == shown_tab);

    // Side panel: the two toggles in both positions, the rows of both trees, the base button.
    CHECK(run("key Shift+Command+E\nkey Escape\nwait\n"));
    check_button("Files toggle", ui_id(string_literal("side panel files"), 0), true);
    check_button("Changes toggle", ui_id(string_literal("side panel changes"), 0), false);
    Rectangle row = {};
    Rectangle panel = app.layout.side_panel;
    float row_height = app.ui.metrics.row_height;
    draw();
    // The row of the file that is shown is the selected one; the row below the last file is another.
    uint32_t selected_row_count = 0;
    uint32_t other_row_count = 0;
    for (uint32_t index = 0; index < 6; index += 1) {
        float y = panel.y + row_height * (1.5f + (float)index);
        if (!item_at(panel.x + panel.width / 2.0f, y, &row) || row.height > row_height) continue;
        Color color = shown_color(row.x + row.width * 0.6f, row.y + row.height / 2.0f);
        Color selected = app.theme.colors[(uint32_t)ThemeColor::ListRowBackgroundSelected];
        bool is_selected = color.red == selected.red && color.green == selected.green && color.blue == selected.blue;
        check_control("row of the Files tree", row, ControlKind::ListRow, is_selected, false, ThemeColor::PanelBackground,
                      0.5f);
        if (is_selected) selected_row_count += 1;
        if (!is_selected) other_row_count += 1;
    }
    CHECK(selected_row_count == 1 && other_row_count >= 2);
    CHECK(run("key Shift+Command+K\nkey Escape\nwait\n"));
    check_button("Files toggle", ui_id(string_literal("side panel files"), 0), false);
    check_button("Changes toggle", ui_id(string_literal("side panel changes"), 0), true);
    check_button("base button of the Changes tree", ui_id(string_literal("side panel base"), 0), false);
    CHECK(app.focus == Focus::EditorArea);

    // Status line: the one item that can be pressed, and the button of the key list.
    draw();
    uint32_t base_item = status_item_index("base: ");
    CHECK(base_item != INVALID_INDEX);
    check_button("base item of the status line", ui_id(string_literal("status item"), base_item), false);
    check_button("key list button of the status line", ui_id(string_literal("status key list"), 0), false);
    CHECK(app.focus == Focus::EditorArea && !app.key_list.is_open && !app.git_tables.base_picker.is_open);

    // Find strip: the two toggles off and on, the buttons, and the field that has the focus.
    CHECK(run("key Option+Command+F\nwait\n"));
    CHECK(app.focus == Focus::FindStrip);
    check_button("match case, off", ui_id(string_literal("find match case"), 0), false);
    check_button("whole word, off", ui_id(string_literal("find whole word"), 0), false);
    check_button("find previous", ui_id(string_literal("find previous"), 0), false);
    check_button("find next", ui_id(string_literal("find next"), 0), false);
    check_button("find close", ui_id(string_literal("find close"), 0), false);
    check_button("replace", ui_id(string_literal("find replace"), 0), false);
    check_button("replace all", ui_id(string_literal("find replace all"), 0), false);
    check_field("find pattern", ui_id(string_literal("find pattern"), 0), true);
    check_field("find replacement", ui_id(string_literal("find replacement"), 0), false);
    CHECK(run("key Tab\nkey Option+Command+C\nwait\n"));
    CHECK(app.find_strip.options.is_case_sensitive && !app.find_strip.options.is_whole_word);
    check_button("match case, on", ui_id(string_literal("find match case"), 0), true);
    check_button("whole word, off beside one that is on", ui_id(string_literal("find whole word"), 0), false);
    check_field("find pattern", ui_id(string_literal("find pattern"), 0), false);
    check_field("find replacement", ui_id(string_literal("find replacement"), 0), true);
    CHECK(run("key Option+Command+C\nkey Option+Command+W\nwait\n"));
    check_button("match case, off beside one that is on", ui_id(string_literal("find match case"), 0), false);
    check_button("whole word, on", ui_id(string_literal("find whole word"), 0), true);
    Rectangle toggle = {};
    CHECK(item_rectangle(ui_id(string_literal("find whole word"), 0), &toggle));
    move_pointer(toggle.x + toggle.width / 2.0f, toggle.y + toggle.height / 2.0f);
    save_named_frame(theme_name, scale_factor, "toggle_on_under_pointer");
    park_pointer();
    CHECK(run("key Option+Command+W\nkey Escape\nwait\n"));
    CHECK(app.focus == Focus::EditorArea);

    // Quick open: its field, the selected row and another one.
    CHECK(run("key Command+P\nwait\n"));
    CHECK(app.focus == Focus::QuickOpen);
    check_field("quick open field", ui_id(string_literal("quick open field"), 0), true);
    check_row("selected row of quick open", ui_id(string_literal("quick open row"), 0), true);
    check_row("row of quick open", ui_id(string_literal("quick open row"), 1), false);
    CHECK(run("key Down\nwait\n"));
    check_row("row of quick open that was selected", ui_id(string_literal("quick open row"), 0), false);
    check_row("selected row of quick open", ui_id(string_literal("quick open row"), 1), true);
    CHECK(app.focus == Focus::QuickOpen);
    CHECK(run("key Escape\nwait\n"));

    // Base picker: its field, its rows, and the two buttons of which one is on.
    CHECK(run("key Shift+Command+B\nwait\n"));
    CHECK(app.focus == Focus::BasePicker);
    check_field("base picker field", ui_id(string_literal("base picker field"), 0), true);
    // The row of HEAD is the selected one: the first row behind the refs that stand in front of it.
    uint32_t head_row = app.git_tables.base_picker.leading_ref_count;
    check_row("selected row of the base picker", ui_id(string_literal("base picker row"), head_row), true);
    check_row("row of the base picker", ui_id(string_literal("base picker row"), head_row == 0 ? 1 : 0), false);
    bool is_merge_base = app.git_tables.base_picker.ref_base_kind == ProjectGitBaseKind::MergeBase;
    check_button("merge base", ui_id(string_literal("base picker kind"), 0), is_merge_base);
    check_button("tip", ui_id(string_literal("base picker kind"), 1), !is_merge_base);
    CHECK(run("key Tab\nwait\n"));
    CHECK((app.git_tables.base_picker.ref_base_kind == ProjectGitBaseKind::MergeBase) != is_merge_base);
    check_button("merge base", ui_id(string_literal("base picker kind"), 0), !is_merge_base);
    check_button("tip", ui_id(string_literal("base picker kind"), 1), is_merge_base);
    CHECK(app.focus == Focus::BasePicker);
    CHECK(run("key Escape\nwait\n"));

    // Key list: its field, the selected row and another one.
    CHECK(run("key F1\nwait\n"));
    CHECK(app.focus == Focus::KeyList);
    check_field("key list field", ui_id(string_literal("key list field"), 0), true);
    check_row("selected row of the key list", ui_id(string_literal("key list row"), 0), true);
    check_row("row of the key list", ui_id(string_literal("key list row"), 1), false);
    CHECK(run("key Down\nwait\n"));
    check_row("row of the key list that was selected", ui_id(string_literal("key list row"), 0), false);
    check_row("selected row of the key list", ui_id(string_literal("key list row"), 1), true);
    CHECK(app.focus == Focus::KeyList);
    CHECK(run("key Escape\nwait\n"));
    CHECK(app.focus == Focus::EditorArea);

    // Go to line: its field.
    CHECK(run("key Control+G\nwait\n"));
    check_field("go to line field", ui_id(string_literal("go to line field"), 0), true);
    CHECK(run("key Escape\nwait\n"));

    // A question: the default button and the others.
    CHECK(run("text x\nkey Command+W\nwait\n"));
    CHECK(app.focus == Focus::Question);
    uint32_t default_button = app.question.default_button_index;
    CHECK(app.question.button_count == 3 && default_button < 3);
    for (uint32_t index = 0; index < app.question.button_count; index += 1) {
        check_button(index == default_button ? "default button of a question" : "button of a question",
                     ui_id(string_literal("question button"), index), index == default_button);
    }
    CHECK(app.focus == Focus::Question);
    Rectangle button = {};
    CHECK(item_rectangle(ui_id(string_literal("question button"), default_button), &button));
    move_pointer(button.x + button.width / 2.0f, button.y + button.height / 2.0f);
    save_named_frame(theme_name, scale_factor, "default_button_under_pointer");
    park_pointer();
    CHECK(run("answer Discard\nwait\n"));
    app_end();
}

static int32_t channel_distance(Color a, Color b) {
    int32_t red = abs((int32_t)a.red - (int32_t)b.red);
    int32_t green = abs((int32_t)a.green - (int32_t)b.green);
    int32_t blue = abs((int32_t)a.blue - (int32_t)b.blue);
    return red > green ? (red > blue ? red : blue) : (green > blue ? green : blue);
}

// The colors behind those looks in the built-in themes: a control that is on is tinted in each of
// its three states and one that is off is gray in each of its three, so that no state of the one
// can be taken for a state of the other, and the three states of each differ among themselves.
static void test_colors_tell_on_from_off() {
    const ThemeColor on[3] = {ThemeColor::ControlBackgroundActive, ThemeColor::ControlBackgroundActiveHovered,
                              ThemeColor::ControlBackgroundActivePressed};
    const ThemeColor off[3] = {ThemeColor::ControlBackground, ThemeColor::ControlBackgroundHovered,
                               ThemeColor::ControlBackgroundPressed};
    for (uint32_t built_in = 0; built_in < THEME_BUILT_IN_COUNT; built_in += 1) {
        Theme theme = {};
        CHECK(theme_set_built_in(&theme, theme_built_in_name(built_in)));
        for (uint32_t a = 0; a < 3; a += 1) {
            Color on_color = theme.colors[(uint32_t)on[a]];
            Color off_color = theme.colors[(uint32_t)off[a]];
            CHECK((int32_t)on_color.blue - (int32_t)on_color.red >= 40);
            CHECK(abs((int32_t)off_color.blue - (int32_t)off_color.red) <= 16);
            for (uint32_t b = 0; b < 3; b += 1) {
                CHECK(channel_distance(on_color, theme.colors[(uint32_t)off[b]]) >= 24);
                if (a != b) CHECK(channel_distance(on_color, theme.colors[(uint32_t)on[b]]) >= 10);
                if (a != b) CHECK(channel_distance(off_color, theme.colors[(uint32_t)off[b]]) >= 10);
            }
        }
        // A selected row is tinted like a control that is on; a row under the pointer is gray.
        Color selected = theme.colors[(uint32_t)ThemeColor::ListRowBackgroundSelected];
        Color hovered = theme.colors[(uint32_t)ThemeColor::ListRowBackgroundHovered];
        CHECK((int32_t)selected.blue - (int32_t)selected.red >= 40);
        CHECK(abs((int32_t)hovered.blue - (int32_t)hovered.red) <= 16);
        CHECK(channel_distance(hovered, theme.colors[(uint32_t)ThemeColor::PanelBackground]) >= 10);
    }
}

static bool colors_differ(Color a, Color b) {
    return a.red != b.red || a.green != b.green || a.blue != b.blue;
}

// The thumb of the scrollbar whose track is the item `id`: the rectangle in the color of a thumb
// that was drawn last inside the track.
static bool thumb_rectangle(uint64_t id, Rectangle *thumb) {
    Rectangle track = {};
    if (!item_rectangle(id, &track)) return false;
    Color color = app.theme.colors[(uint32_t)ThemeColor::ScrollbarThumb];
    bool is_found = false;
    for (uint64_t index = 0; index < app.draw_list.instances.count; index += 1) {
        const DrawInstance *instance = &app.draw_list.instances.items[index];
        if (instance->kind != DrawKind::Rectangle || colors_differ(instance->color, color)) continue;
        if (instance->x < track.x || instance->y < track.y || instance->x + instance->width > track.x + track.width ||
            instance->y + instance->height > track.y + track.height) {
            continue;
        }
        *thumb = {instance->x, instance->y, instance->width, instance->height};
        is_found = true;
    }
    return is_found;
}

// A scrollbar: its track has an edge towards what it scrolls that is neither the track nor what
// lies beside it, its thumb differs from the track, is another color under the pointer and while
// it is held, and a press and release on the thumb scrolls nothing.
static void check_scrollbar(const char *control, uint64_t id, bool is_horizontal) {
    park_pointer();
    Rectangle track = {};
    Rectangle thumb = {};
    CHECK(item_rectangle(id, &track));
    CHECK(thumb_rectangle(id, &thumb));
    if (thumb.width == 0.0f) {
        printf("%s has no thumb\n", control);
        return;
    }
    float border = app.ui.metrics.border;
    float x = thumb.x + thumb.width / 2.0f;
    float y = thumb.y + thumb.height / 2.0f;
    // Beside the thumb, in the track.
    float beside_x = is_horizontal ? (thumb.x > track.x + 4.0f ? track.x + 2.0f : track.x + track.width - 2.0f) : x;
    float beside_y = is_horizontal ? y : (thumb.y > track.y + 4.0f ? track.y + 2.0f : track.y + track.height - 2.0f);
    Color track_color = shown_color(beside_x, beside_y);
    Color at_rest = shown_color(x, y);
    CHECK(colors_differ(at_rest, track_color));
    Color edge =
        is_horizontal ? shown_color(beside_x, track.y + border / 2.0f) : shown_color(track.x + border / 2.0f, beside_y);
    Color outside = is_horizontal ? shown_color(beside_x, track.y - 1.5f) : shown_color(track.x - 1.5f, beside_y);
    CHECK(colors_differ(edge, track_color) && colors_differ(edge, outside));
    move_pointer(x, y);
    Color under_pointer = shown_color(x, y);
    CHECK(colors_differ(under_pointer, at_rest) && colors_differ(under_pointer, track_color));
    send(PlatformEventKind::PointerPress, x, y, PointerButton::Left);
    draw();
    Color held = shown_color(x, y);
    CHECK(colors_differ(held, at_rest) && colors_differ(held, track_color));
    send(PlatformEventKind::PointerRelease, x, y, PointerButton::Left);
    draw();
    park_pointer();
    Rectangle thumb_after = {};
    CHECK(thumb_rectangle(id, &thumb_after));
    CHECK(thumb_after.x == thumb.x && thumb_after.y == thumb.y);
    CHECK(!colors_differ(shown_color(x, y), at_rest));
    if (!colors_differ(under_pointer, at_rest) || !colors_differ(at_rest, track_color)) {
        failed_look_count += 1;
        printf("%s: the thumb does not change under the pointer or does not differ from its track\n", control);
    }
}

// The "x" of a strip button: no box at rest, a box of its own under the pointer, while the button
// it belongs to still says whether it is the active one.
static void check_close(const char *control, uint64_t button_id, bool is_on) {
    park_pointer();
    Rectangle button = {};
    Rectangle close = {};
    CHECK(item_rectangle(button_id, &button));
    CHECK(item_rectangle(ui_id(string_literal("strip button close"), button_id), &close));
    float border = app.ui.metrics.border;
    float button_x = button.x + 2.0f * border + 0.5f;
    float button_y = button.y + button.height - 2.0f * border - 0.5f;
    float close_x = close.x + 2.0f * border + 0.5f;
    float close_y = close.y + close.height - 2.0f * border - 0.5f;
    Color fill = shown_color(button_x, button_y);
    CHECK(!colors_differ(shown_color(close_x, close_y), fill));
    move_pointer(close.x + close.width / 2.0f, close.y + close.height / 2.0f);
    Color fill_under_pointer = shown_color(button_x, button_y);
    Color close_under_pointer = shown_color(close_x, close_y);
    CHECK(colors_differ(close_under_pointer, fill_under_pointer));
    // The box has an edge: the pixel on its border is neither its fill nor the button's.
    Color close_edge = shown_color(close.x + border / 2.0f, close.y + close.height / 2.0f);
    CHECK(colors_differ(close_edge, close_under_pointer) && colors_differ(close_edge, fill_under_pointer));
    Color active = app.theme.colors[(uint32_t)ThemeColor::ControlBackgroundActive];
    Color active_hovered = app.theme.colors[(uint32_t)ThemeColor::ControlBackgroundActiveHovered];
    bool looks_on = !colors_differ(fill_under_pointer, active) || !colors_differ(fill_under_pointer, active_hovered);
    if (looks_on != is_on) {
        failed_look_count += 1;
        printf("%s: with the pointer over its x the button %s\n", control,
               looks_on ? "looks active" : "does not look active");
    }
    CHECK(looks_on == is_on);
    park_pointer();
    CHECK(!colors_differ(shown_color(close_x, close_y), fill));
}

// The controls of the list that are not boxes with a fill and a label: the "x" of a tab and of a
// project, the divider of the side panel, and the three scrollbars.
static void test_other_controls(const char *theme_name, float scale_factor, String directory) {
    StringBuilder settings = string_builder_create(256, &git_arena);
    string_builder_append(&settings, string_literal("theme = "));
    string_builder_append(&settings, string_from_c_string(theme_name));
    string_builder_append(&settings, string_literal("\nrestore_session = false\nwrap_lines = false\n"));
    CHECK(file_write_all(test_user_path(&files, "settings/settings"), string_builder_string(&settings)) == FileResult::Ok);
    String paths[3] = {directory, join(directory, "long.txt"), join(directory, "file_000.txt")};
    app_begin((uint32_t)(900.0f * scale_factor), (uint32_t)(500.0f * scale_factor), scale_factor, paths, 3);
    CHECK(string_equals(app.theme.name, string_from_c_string(theme_name)));
    CHECK(run("key Control+Tab\nwait\n"));
    draw();
    const Project *project = &app.projects[app.active_project_index];
    CHECK(project->tab_count == 2);
    uint32_t shown_tab = project->tab_indices[project->active_tab_position];
    uint32_t other_tab = project->tab_indices[1 - project->active_tab_position];
    check_close("x of the active tab", ui_id(string_literal("tab"), shown_tab), true);
    check_close("x of another tab", ui_id(string_literal("tab"), other_tab), false);
    check_close("x of the active project", ui_id(string_literal("project"), app.active_project_index), true);

    // The divider: a bar that is lighter under the pointer and another color while it is dragged.
    Rectangle divider = app.layout.side_panel_divider;
    float divider_x = divider.x + divider.width / 2.0f;
    float divider_y = divider.y + divider.height / 2.0f;
    park_pointer();
    Color at_rest = shown_color(divider_x, divider_y);
    CHECK(colors_differ(at_rest, shown_color(divider.x - 2.0f, divider_y)));
    CHECK(colors_differ(at_rest, shown_color(divider.x + divider.width + 2.0f, divider.y + divider.height - 3.0f)));
    move_pointer(divider_x, divider_y);
    Color under_pointer = shown_color(divider_x, divider_y);
    CHECK(colors_differ(under_pointer, at_rest));
    send(PlatformEventKind::PointerPress, divider_x, divider_y, PointerButton::Left);
    draw();
    Color held = shown_color(divider_x, divider_y);
    CHECK(colors_differ(held, at_rest) && colors_differ(held, under_pointer));
    send(PlatformEventKind::PointerRelease, divider_x, divider_y, PointerButton::Left);
    draw();
    CHECK(app.layout.side_panel_divider.x == divider.x);
    park_pointer();
    CHECK(!colors_differ(shown_color(divider_x, divider_y), at_rest));

    // The file of 400 long lines is shown: both scrollbars of the editor area, and the one of the
    // Files tree with its 121 rows.
    CHECK(active_file_is("long.txt") || run("key Control+Tab\nwait\n"));
    draw();
    CHECK(active_file_is("long.txt"));
    uint64_t area_id = ui_id(string_literal("editor area"), project->tab_indices[project->active_tab_position]);
    check_scrollbar("scrollbar of the editor area", ui_id(string_literal("editor area scrollbar"), area_id), false);
    check_scrollbar("horizontal scrollbar of the editor area",
                    ui_id(string_literal("editor area horizontal scrollbar"), area_id), true);
    uint64_t panel_scrollbar_id = 0;
    Rectangle panel = app.layout.side_panel;
    for (uint64_t index = 0; index < app.ui.items.count; index += 1) {
        Rectangle rectangle = app.ui.items.items[index].rectangle;
        bool is_at_right_edge = rectangle.x + rectangle.width == app.layout.side_panel_divider.x && rectangle.x > panel.x;
        if (is_at_right_edge && rectangle.width < 3.0f * app.ui.metrics.cell_width &&
            rectangle.height > panel.height / 2.0f) {
            panel_scrollbar_id = app.ui.items.items[index].id;
        }
    }
    CHECK(panel_scrollbar_id != 0);
    if (panel_scrollbar_id != 0) check_scrollbar("scrollbar of the side panel", panel_scrollbar_id, false);
    char frame_name[96];
    snprintf(frame_name, sizeof(frame_name), "control_states_%s%u_scrollbars", theme_name, (uint32_t)scale_factor);
    move_pointer(divider_x, divider_y);
    save_frame(frame_name);
    app_end();
}

int main() {
    project_git_tests_begin();
    test_colors_tell_on_from_off();
    String repository = repository_create("controls", "");
    write_file(repository, "one.txt", "one\n");
    write_file(repository, "two.txt", "two\n");
    write_file(repository, "three.txt", "three\n");
    commit_all(repository, "base");
    git(repository, "git branch other && git tag marked");
    write_file(repository, "two.txt", "two\nmore\n");
    String other_directory = test_path(&files, "other");
    CHECK(mkdir(test_c_string(other_directory), 0755) == 0);
    CHECK(test_file_write(join(other_directory, "file.txt"), string_literal("file\n")));
    String resolved_other = {};
    CHECK(file_path_resolve(other_directory, &git_arena, &resolved_other) == FileResult::Ok);
    test_controls("dark", 1.0f, repository, resolved_other);
    test_controls("light", 1.0f, repository, resolved_other);
    test_controls("dark", 2.0f, repository, resolved_other);
    test_controls("light", 2.0f, repository, resolved_other);
    String more_directory = test_path(&files, "more");
    CHECK(mkdir(test_c_string(more_directory), 0755) == 0);
    static char long_text[64 * 1024];
    uint32_t long_size = 0;
    for (uint32_t line = 0; line < 400; line += 1) {
        long_size += (uint32_t)snprintf(long_text + long_size, sizeof(long_text) - long_size,
                                        "line %u is longer than the viewport is wide, whatever the scale: it goes on and on "
                                        "and on, past the right edge of a window of nine hundred points\n",
                                        line);
    }
    CHECK(test_file_write(join(more_directory, "long.txt"), {(const uint8_t *)long_text, long_size}));
    for (uint32_t index = 0; index < 120; index += 1) {
        char name[32];
        snprintf(name, sizeof(name), "file_%03u.txt", index);
        CHECK(test_file_write(join(more_directory, name), string_literal("file\n")));
    }
    String resolved_more = {};
    CHECK(file_path_resolve(more_directory, &git_arena, &resolved_more) == FileResult::Ok);
    test_other_controls("dark", 1.0f, resolved_more);
    test_other_controls("light", 1.0f, resolved_more);
    test_other_controls("dark", 2.0f, resolved_more);
    test_other_controls("light", 2.0f, resolved_more);
    CHECK(failed_look_count == 0);
    CHECK(unlink(test_c_string(test_user_path(&files, "settings/settings"))) == 0);
    project_git_tests_end();
    return test_finish("app_control_states");
}
