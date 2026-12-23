#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "app/app.h"
#include "test_app_project_git_fixture.h"

// Every popup (quick open, the base picker, go to line, a question, the key list) over a page that
// has what a page can have under it: text, a selection over all of it, added rows, ghost rows, the
// current line, the side panel, the strips. In both built-in themes, in a wide window and in the
// narrowest one, read from the draw list: the popup dims the whole frame, its box has all four
// edges inside the window, the edge stands out by numbers against every color of the dimmed page
// that touches it from outside and against the box inside, and nothing of the popup is drawn
// outside the box or cut inside a glyph.

static void draw() {
    app.is_draw_needed = true;
    app_run_until_idle(&app);
}

static double channel(uint8_t value) {
    double encoded = (double)value / 255.0;
    return encoded <= 0.03928 ? encoded / 12.92 : pow((encoded + 0.055) / 1.055, 2.4);
}

static double contrast(Color a, Color b) {
    double luminance_a = 0.2126 * channel(a.red) + 0.7152 * channel(a.green) + 0.0722 * channel(a.blue);
    double luminance_b = 0.2126 * channel(b.red) + 0.7152 * channel(b.green) + 0.0722 * channel(b.blue);
    double lighter = luminance_a > luminance_b ? luminance_a : luminance_b;
    double darker = luminance_a > luminance_b ? luminance_b : luminance_a;
    return (lighter + 0.05) / (darker + 0.05);
}

static Color blend(Color under, Color over) {
    double alpha = (double)over.alpha / 255.0;
    Color result = {};
    result.red = (uint8_t)((double)over.red * alpha + (double)under.red * (1.0 - alpha) + 0.5);
    result.green = (uint8_t)((double)over.green * alpha + (double)under.green * (1.0 - alpha) + 0.5);
    result.blue = (uint8_t)((double)over.blue * alpha + (double)under.blue * (1.0 - alpha) + 0.5);
    result.alpha = 255;
    return result;
}

// What the pixel at (x, y) shows of the rectangles in front of instance `end_instance`.
static Color page_color(uint64_t end_instance, float x, float y) {
    Color color = app.theme.colors[(uint32_t)ThemeColor::EditorBackground];
    for (uint64_t index = 0; index < end_instance; index += 1) {
        const DrawInstance *instance = &app.draw_list.instances.items[index];
        if (instance->kind != DrawKind::Rectangle) continue;
        if (!rectangle_contains({instance->x, instance->y, instance->width, instance->height}, x, y)) continue;
        color = instance->color.alpha == 255 ? instance->color : blend(color, instance->color);
    }
    return color;
}

static bool colors_equal(Color a, Color b) {
    return a.red == b.red && a.green == b.green && a.blue == b.blue;
}

// The colors that fill areas of a page, and so can lie along the edge of a popup for more than
// the width of a line.
static const ThemeColor area_colors[] = {
    ThemeColor::EditorBackground,
    ThemeColor::PanelBackground,
    ThemeColor::ControlBackground,
    ThemeColor::ControlBackgroundHovered,
    ThemeColor::ControlBackgroundActive,
    ThemeColor::ControlBackgroundActiveHovered,
    ThemeColor::InputBackground,
    ThemeColor::ListRowBackgroundHovered,
    ThemeColor::ListRowBackgroundSelected,
    ThemeColor::SelectionBackground,
    ThemeColor::SelectionBackgroundUnfocused,
    ThemeColor::CurrentLineBackground,
    ThemeColor::EscapeBackground,
    ThemeColor::SearchMatchBackground,
    ThemeColor::SearchMatchCurrentBackground,
    ThemeColor::DiffAddedBackground,
    ThemeColor::DiffAddedEmphasis,
    ThemeColor::DiffRemovedBackground,
    ThemeColor::DiffRemovedEmphasis,
    ThemeColor::ScrollbarTrack,
};
constexpr uint32_t AREA_COLOR_COUNT = sizeof(area_colors) / sizeof(area_colors[0]);

static bool is_area_color(Color color) {
    for (uint32_t index = 0; index < AREA_COLOR_COUNT; index += 1) {
        Color area = app.theme.colors[(uint32_t)area_colors[index]];
        if (color.red == area.red && color.green == area.green && color.blue == area.blue) return true;
    }
    return false;
}

static uint64_t cut_edge_count;
static uint64_t area_sample_count;
static uint64_t line_sample_count;

constexpr uint32_t PAGE_COLOR_LIMIT = 64;
static Color page_colors[PAGE_COLOR_LIMIT];
static uint32_t page_color_count;
static double lowest_edge_contrast = 21.0;
static double lowest_dimming = 21.0;
static uint64_t popup_count;

static void page_color_add(Color color) {
    for (uint32_t index = 0; index < page_color_count; index += 1) {
        if (colors_equal(page_colors[index], color)) return;
    }
    if (page_color_count < PAGE_COLOR_LIMIT) page_colors[page_color_count++] = color;
}

static bool page_has_color(ThemeColor color) {
    Color wanted = app.theme.colors[(uint32_t)color];
    for (uint32_t index = 0; index < page_color_count; index += 1) {
        if (colors_equal(page_colors[index], wanted)) return true;
    }
    return false;
}

// Checks the popup of the last frame. Returns its box.
static Rectangle check_popup(const char *what) {
    const DrawList *list = &app.draw_list;
    const UiMetrics *metrics = &app.ui.metrics;
    Rectangle window = app.layout.window;
    Color veil = app.theme.colors[(uint32_t)ThemeColor::PopupVeil];
    Color edge = app.theme.colors[(uint32_t)ThemeColor::PopupBorder];
    Color inside = app.theme.colors[(uint32_t)ThemeColor::PanelBackground];
    popup_count += 1;

    // One veil over the whole frame, and behind it in the list only the popup.
    uint64_t veil_index = list->instances.count;
    uint32_t veil_count = 0;
    for (uint64_t index = 0; index < list->instances.count; index += 1) {
        const DrawInstance *instance = &list->instances.items[index];
        if (instance->kind != DrawKind::Rectangle || memcmp(&instance->color, &veil, sizeof(Color)) != 0) continue;
        if (instance->x != 0.0f || instance->y != 0.0f || instance->width != window.width ||
            instance->height != window.height) {
            continue;
        }
        veil_index = index;
        veil_count += 1;
    }
    CHECK(veil_count == 1);
    if (veil_count != 1) return {};
    CHECK(veil.alpha > 0 && veil.alpha < 255);

    // The box, and its four edges, two borders wide, whole and inside the window.
    const DrawInstance *box_instance = &list->instances.items[veil_index + 1];
    Rectangle box = {box_instance->x, box_instance->y, box_instance->width, box_instance->height};
    CHECK(box_instance->kind == DrawKind::Rectangle && colors_equal(box_instance->color, inside));
    float border = metrics->border;
    Rectangle outer = {box.x - border, box.y - border, box.width + 2.0f * border, box.height + 2.0f * border};
    // The box lies inside the window. Its edge reaches one border further out; a box as large as
    // the window has that outer half of its edge outside the frame.
    CHECK(box.x >= 0.0f && box.y >= 0.0f && box.x + box.width <= window.width && box.y + box.height <= window.height);
    bool is_edge_inside = outer.x >= 0.0f && outer.y >= 0.0f && outer.x + outer.width <= window.width &&
                          outer.y + outer.height <= window.height;
    if (!is_edge_inside) cut_edge_count += 1;
    if (!is_edge_inside && window.width > 400.0f * app.window.scale_factor &&
        window.height > 400.0f * app.window.scale_factor) {
        printf("%s: the box %g, %g, %g x %g reaches the edge of the window of %g x %g\n", what, (double)box.x, (double)box.y,
               (double)box.width, (double)box.height, (double)window.width, (double)window.height);
        CHECK(is_edge_inside);
    }
    Rectangle edges[4] = {{outer.x, outer.y, outer.width, 2.0f * border},
                          {outer.x, outer.y + outer.height - 2.0f * border, outer.width, 2.0f * border},
                          {outer.x, outer.y, 2.0f * border, outer.height},
                          {outer.x + outer.width - 2.0f * border, outer.y, 2.0f * border, outer.height}};
    for (uint32_t side = 0; side < 4; side += 1) {
        // Each pixel of the edge is covered by a rectangle in the color of the edge.
        float step_x = side < 2 ? 3.0f : 1.0f;
        float step_y = side < 2 ? 1.0f : 3.0f;
        bool is_whole = true;
        for (float y = edges[side].y + 0.5f; y < edges[side].y + edges[side].height && is_whole; y += step_y) {
            for (float x = edges[side].x + 0.5f; x < edges[side].x + edges[side].width && is_whole; x += step_x) {
                if (!rectangle_contains(window, x, y)) continue;
                bool is_covered = false;
                for (uint64_t index = veil_index + 2; index < veil_index + 12 && index < list->instances.count; index += 1) {
                    const DrawInstance *instance = &list->instances.items[index];
                    if (instance->kind != DrawKind::Rectangle || !colors_equal(instance->color, edge)) continue;
                    if (rectangle_contains({instance->x, instance->y, instance->width, instance->height}, x, y))
                        is_covered = true;
                }
                is_whole = is_covered;
            }
        }
        CHECK(is_whole);
    }
    // The box has room for a field and a row, or for a line of text and a row of buttons.
    CHECK(box.width >= 16.0f * metrics->cell_width && box.height >= 2.0f * metrics->row_height);

    // The edge against the box inside, and against the dimmed page along its outside.
    CHECK(contrast(edge, inside) >= 3.0);
    for (uint32_t side = 0; side < 4; side += 1) {
        bool is_horizontal = side < 2;
        float along_start = is_horizontal ? outer.x : outer.y;
        float along_end = is_horizontal ? outer.x + outer.width : outer.y + outer.height;
        for (float along = along_start + 0.5f; along < along_end; along += 2.0f) {
            float x = is_horizontal ? along : (side == 2 ? outer.x - 0.5f : outer.x + outer.width + 0.5f);
            float y = is_horizontal ? (side == 0 ? outer.y - 0.5f : outer.y + outer.height + 0.5f) : along;
            if (!rectangle_contains(window, x, y)) continue;
            Color under = page_color(veil_index, x, y);
            page_color_add(under);
            Color dimmed = blend(under, veil);
            // The veil changes the page there.
            double dimming = contrast(under, dimmed);
            if (dimming < lowest_dimming) lowest_dimming = dimming;
            // A line of the page that runs along the edge for a pixel or two (the border of a
            // control, the bar of the active tab) may have its color; an area may not.
            if (!is_area_color(under)) {
                line_sample_count += 1;
                continue;
            }
            area_sample_count += 1;
            double edge_contrast = contrast(edge, dimmed);
            if (edge_contrast < lowest_edge_contrast) lowest_edge_contrast = edge_contrast;
            if (edge_contrast < 3.0) {
                printf("%.*s, %s: the edge has %.2f against #%02X%02X%02X (#%02X%02X%02X under the veil)\n",
                       (int)app.theme.name.size, (const char *)app.theme.name.data, what, edge_contrast, dimmed.red,
                       dimmed.green, dimmed.blue, under.red, under.green, under.blue);
            }
            CHECK(edge_contrast >= 3.0);
        }
    }

    // Everything behind the veil in the list is drawn inside the box, and no glyph is cut.
    for (uint64_t batch_index = 0; batch_index < list->batches.count; batch_index += 1) {
        const DrawBatch *batch = &list->batches.items[batch_index];
        for (uint32_t index = batch->first_instance; index < batch->first_instance + batch->instance_count; index += 1) {
            if (index <= veil_index + 1) continue;
            const DrawInstance *instance = &list->instances.items[index];
            float left = maximum(instance->x, batch->clip.x);
            float right = minimum(instance->x + instance->width, batch->clip.x + batch->clip.width);
            float top = maximum(instance->y, batch->clip.y);
            float bottom = minimum(instance->y + instance->height, batch->clip.y + batch->clip.height);
            if (!(right > left && bottom > top)) continue;
            CHECK(left >= outer.x && right <= outer.x + outer.width && top >= outer.y && bottom <= outer.y + outer.height);
            if (instance->kind == DrawKind::Rectangle) continue;
            CHECK(instance->x >= batch->clip.x && instance->x + instance->width <= batch->clip.x + batch->clip.width);
        }
    }
    return box;
}

// By numbers, for every area color a theme has: the edge of a popup has the contrast of 3 that
// WCAG asks of a line against the box and against each of them under the veil, and the veil
// changes each of them.
static void test_edge_against_every_area_color() {
    for (uint32_t built_in = 0; built_in < THEME_BUILT_IN_COUNT; built_in += 1) {
        Theme theme = {};
        CHECK(theme_set_built_in(&theme, theme_built_in_name(built_in)));
        Color veil = theme.colors[(uint32_t)ThemeColor::PopupVeil];
        Color edge = theme.colors[(uint32_t)ThemeColor::PopupBorder];
        CHECK(contrast(edge, theme.colors[(uint32_t)ThemeColor::PanelBackground]) >= 3.0);
        for (uint32_t index = 0; index < AREA_COLOR_COUNT; index += 1) {
            Color area = theme.colors[(uint32_t)area_colors[index]];
            Color dimmed = blend(area, veil);
            double edge_contrast = contrast(edge, dimmed);
            if (edge_contrast < 3.0) {
                String key = theme_color_key(area_colors[index]);
                printf("%.*s: the edge of a popup has %.2f against %.*s under the veil\n", (int)theme.name.size,
                       (const char *)theme.name.data, edge_contrast, (int)key.size, (const char *)key.data);
            }
            CHECK(edge_contrast >= 3.0);
            // Little of a page that is nearly black already, but something of every color.
            CHECK(contrast(area, dimmed) >= 1.1);
        }
    }
}

static void test_popups(const char *theme_name, float width, float height, float scale_factor, String repository,
                        bool is_frame_saved) {
    char settings[128];
    snprintf(settings, sizeof(settings), "restore_session = false\nwrap_lines = false\ntheme = %s\n", theme_name);
    CHECK(file_write_all(test_user_path(&files, "settings/settings"), string_from_c_string(settings)) == FileResult::Ok);
    String paths[2] = {repository, path_in(repository, "page.txt")};
    app_begin((uint32_t)(width * scale_factor), (uint32_t)(height * scale_factor), scale_factor, paths, 2);
    CHECK(string_equals(app.theme.name, string_from_c_string(theme_name)));
    char what[96];
    char frame_name[96];
    page_color_count = 0;
    constexpr uint32_t POPUP_COUNT = 5;
    static const char *const names[POPUP_COUNT] = {"quick open", "base picker", "go to line", "question", "key list"};
    static const char *const opening[POPUP_COUNT] = {"key Command+P\nwait\n", "key Shift+Command+B\nwait\n",
                                                     "key Control+G\nwait\n", "text !\nkey Command+W\nwait\n",
                                                     "key F1\nwait\n"};
    static const char *const closing[POPUP_COUNT] = {"key Escape\nwait\n", "key Escape\nwait\n", "key Escape\nwait\n",
                                                     "answer Cancel\nwait\n", "key Escape\nwait\n"};
    // The page: with one caret, which shows the current line, and with everything selected; in
    // each state with the top of the document in view and scrolled to the hunks further down.
    for (uint32_t state = 0; state < 4; state += 1) {
        CHECK(run(state % 2 == 0 ? "key Command+Up\nwait\n" : "key Command+A\nwait\n"));
        if (state >= 2) {
            char scroll[96];
            snprintf(scroll, sizeof(scroll), "move %u %u\nscroll 0 %d\nwait\n", (uint32_t)(app.layout.editor_area.x + 40.0f),
                     (uint32_t)(app.layout.editor_area.y + 30.0f), -(int32_t)(7.0f * app.ui.metrics.cell_height));
            CHECK(run(scroll));
        }
        for (uint32_t popup = 0; popup < POPUP_COUNT; popup += 1) {
            CHECK(run(opening[popup]));
            draw();
            CHECK(app.focus != Focus::EditorArea);
            snprintf(what, sizeof(what), "%s, %g points wide, state %u", names[popup], (double)width, state);
            Rectangle box = check_popup(what);
            CHECK(box.width > 0.0f);
            if (is_frame_saved && state == 3) {
                snprintf(frame_name, sizeof(frame_name), "popup_edges_%s_%u_%u_%u", theme_name, (uint32_t)width,
                         (uint32_t)scale_factor, popup);
                save_frame(frame_name);
            }
            CHECK(run(closing[popup]));
            draw();
            CHECK(app.focus == Focus::EditorArea);
        }
        // The "!" the question needed is taken back.
        CHECK(run("key Command+Z\nwait\n"));
    }
    // The popups stood over all of these.
    if (width >= 600.0f) {
        CHECK(page_has_color(ThemeColor::SelectionBackground) || page_has_color(ThemeColor::SelectionBackgroundUnfocused));
        CHECK(page_has_color(ThemeColor::DiffRemovedBackground));
        CHECK(page_has_color(ThemeColor::DiffAddedBackground));
        CHECK(page_has_color(ThemeColor::EditorBackground));
        CHECK(page_has_color(ThemeColor::PanelBackground));
    }
    app_end();
}

int main() {
    project_git_tests_begin();
    test_edge_against_every_area_color();
    String repository = repository_create("popups", "");
    static char base[4096];
    static char changed[4096];
    uint32_t base_size = 0;
    uint32_t changed_size = 0;
    for (uint32_t line = 0; line < 60; line += 1) {
        base_size += (uint32_t)snprintf(base + base_size, sizeof(base) - base_size,
                                        "line %u of the base version of the page\n", line);
        if (line % 6 == 1 || line % 6 == 2) continue;
        changed_size +=
            (uint32_t)snprintf(changed + changed_size, sizeof(changed) - changed_size,
                               "line %u of the %s version of the page\n", line, line % 6 == 4 ? "changed" : "base");
        if (line % 6 == 5) {
            changed_size +=
                (uint32_t)snprintf(changed + changed_size, sizeof(changed) - changed_size, "an added line\nand one more\n");
        }
    }
    write_file(repository, "page.txt", base);
    commit_all(repository, "base");
    git(repository, "git branch other && git tag marked");
    CHECK(test_file_write(path_in(repository, "page.txt"), string_from_c_string(changed)));
    test_popups("dark", 1000.0f, 500.0f, 1.0f, repository, true);
    test_popups("light", 1000.0f, 500.0f, 1.0f, repository, true);
    test_popups("dark", 320.0f, 240.0f, 1.0f, repository, true);
    test_popups("light", 320.0f, 240.0f, 2.0f, repository, true);
    test_popups("dark", 640.0f, 300.0f, 2.0f, repository, false);
    printf("%llu popups; the lowest contrast of an edge against an area of the dimmed page beside it is %.2f; the veil "
           "changes the page beside a popup by a contrast of at least %.2f; %llu samples beside an edge lie on an area, "
           "%llu on a line\n",
           (unsigned long long)popup_count, lowest_edge_contrast, lowest_dimming, (unsigned long long)area_sample_count,
           (unsigned long long)line_sample_count);
    CHECK(popup_count == 100);
    // The upper edge of a popup hangs from the lower edge of the tab strip, which is a line.
    CHECK(area_sample_count > 3 * line_sample_count);
    CHECK(lowest_dimming >= 1.1);
    // The base picker is as wide as the two windows of 320 by 240 points and reaches the bottom of
    // these and of the one of 640 by 300 points: 12 popups of the 100, and no other one.
    printf("%llu popups reach the edge of the window\n", (unsigned long long)cut_edge_count);
    CHECK(cut_edge_count == 12);
    CHECK(unlink(test_c_string(test_user_path(&files, "settings/settings"))) == 0);
    project_git_tests_end();
    return test_finish("app_popup_edges");
}
