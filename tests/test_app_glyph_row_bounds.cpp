#include <cstdio>
#include <cstdlib>

#include "app/app.h"
#include "app_test_helpers.h"

// Clusters that stack marks above and below their base, in every place that shows text of the
// user: the editor area, the files tree, the tab strip, the title strip, the status line, the
// rows of quick open and the text of a question. Read from the draw list: the glyph of such a
// cluster is exactly one cell high (the atlas cut what reached further), no glyph is higher, and
// every glyph lies inside the row or the strip that holds it, so that it cannot reach a neighbour.

// A base letter with six tildes above and six cedillas below.
#define STACKED "z\xCC\x83\xCC\x83\xCC\x83\xCC\x83\xCC\x83\xCC\x83\xCC\xA7\xCC\xA7\xCC\xA7\xCC\xA7\xCC\xA7\xCC\xA7"
// Thai with tone marks over vowel signs, Devanagari with marks from a fallback font.
#define OTHER_SCRIPTS                                                                                                       \
    "\xE0\xB8\x97\xE0\xB8\xB5\xE0\xB9\x88\xE0\xB8\x99\xE0\xB8\xB5\xE0\xB9\x89 \xE0\xA4\x95\xE0\xA4\xBF\xE0\xA5\x8D"

static void draw() {
    app.is_draw_needed = true;
    app_run_until_idle(&app);
}

static bool is_glyph(const DrawInstance *instance) {
    return instance->kind == DrawKind::Glyph || instance->kind == DrawKind::ColorGlyph;
}

static uint64_t glyph_count;

// Every glyph of the last frame from instance `first_instance` on whose middle lies in `part`: it
// is at most one cell high and lies between the top and the bottom of the band it is in. The
// bands are the rectangles of `bands`; with none, `part` itself is the band. Returns the number of
// glyphs in `part` that are a whole cell high, which the glyph of a cluster with ink beyond its
// row is.
static uint32_t check_part(uint64_t first_instance, Rectangle part, const Rectangle *bands, uint32_t band_count) {
    uint32_t full_height_count = 0;
    float cell_height = app.ui.metrics.cell_height;
    for (uint64_t index = first_instance; index < app.draw_list.instances.count; index += 1) {
        const DrawInstance *instance = &app.draw_list.instances.items[index];
        if (!is_glyph(instance)) continue;
        float middle_x = instance->x + instance->width / 2.0f;
        float middle_y = instance->y + instance->height / 2.0f;
        if (!rectangle_contains(part, middle_x, middle_y)) continue;
        glyph_count += 1;
        CHECK(instance->height <= cell_height);
        if (instance->height == cell_height) full_height_count += 1;
        Rectangle band = part;
        bool has_band = band_count == 0;
        for (uint32_t band_index = 0; band_index < band_count && !has_band; band_index += 1) {
            if (!rectangle_contains(bands[band_index], middle_x, middle_y)) continue;
            band = bands[band_index];
            has_band = true;
        }
        CHECK(has_band);
        CHECK(instance->y >= band.y && instance->y + instance->height <= band.y + band.height);
    }
    return full_height_count;
}

// The instance that dims what lies behind an open popup: what follows it belongs to the popup.
static uint64_t veil_instance() {
    Color veil = app.theme.colors[(uint32_t)ThemeColor::PopupVeil];
    for (uint64_t index = 0; index < app.draw_list.instances.count; index += 1) {
        const DrawInstance *instance = &app.draw_list.instances.items[index];
        if (instance->kind != DrawKind::Rectangle || memcmp(&instance->color, &veil, sizeof(Color)) != 0) continue;
        if (instance->width == app.layout.window.width && instance->height == app.layout.window.height) return index;
    }
    CHECK(false);
    return 0;
}

constexpr uint32_t BAND_LIMIT = 256;

// The rectangles of the controls of the last frame that lie inside `part` and are one row high.
static uint32_t row_items(Rectangle part, Rectangle *bands) {
    uint32_t count = 0;
    for (uint64_t index = 0; index < app.ui.items.count && count < BAND_LIMIT; index += 1) {
        Rectangle rectangle = app.ui.items.items[index].rectangle;
        if (rectangle.height != app.ui.metrics.row_height) continue;
        if (rectangle.x < part.x || rectangle.x + rectangle.width > part.x + part.width) continue;
        if (rectangle.y < part.y || rectangle.y + rectangle.height > part.y + part.height) continue;
        bands[count++] = rectangle;
    }
    return count;
}

static bool item_rectangle(uint64_t id, Rectangle *rectangle) {
    for (uint64_t index = 0; index < app.ui.items.count; index += 1) {
        if (app.ui.items.items[index].id != id) continue;
        *rectangle = app.ui.items.items[index].rectangle;
        return true;
    }
    return false;
}

static void test_stacked_marks(const char *theme_name, float scale_factor, float font_size) {
    char settings[160];
    snprintf(settings, sizeof(settings), "restore_session = false\nwrap_lines = false\ntheme = %s\nfont_size = %g\n",
             theme_name, (double)font_size);
    CHECK(file_write_all(test_user_path(&files, "settings/settings"), string_from_c_string(settings)) == FileResult::Ok);
    char name[160];
    snprintf(name, sizeof(name), STACKED "%s%u" STACKED, theme_name, (uint32_t)font_size);
    String directory = test_path(&files, name);
    CHECK(mkdir(test_c_string(directory), 0755) == 0);
    String paths[4] = {directory, join(directory, "a.txt"), join(directory, STACKED "x" STACKED ".txt"),
                       join(directory, "b.txt")};
    StringBuilder text = string_builder_create(1 << 16, &files.arena);
    for (uint32_t line = 0; line < 40; line += 1) {
        string_builder_append(&text, string_literal("row " STACKED " and " STACKED STACKED " " OTHER_SCRIPTS " |\n"));
    }
    CHECK(test_file_write(paths[1], string_literal("plain\n")));
    CHECK(test_file_write(paths[2], string_builder_string(&text)));
    CHECK(test_file_write(paths[3], string_literal("plain\n")));
    app_begin((uint32_t)(1000.0f * scale_factor), (uint32_t)(500.0f * scale_factor), scale_factor, paths, 4);
    CHECK(app.project_count == 1);
    // The tab of the file with the marks, between two others.
    CHECK(run("key Control+Shift+Tab\nwait\n"));
    draw();
    CHECK(app.projects[app.active_project_index].active_tab_position == 1);
    const UiMetrics *metrics = &app.ui.metrics;
    Rectangle bands[BAND_LIMIT];

    // The strips: the name of the project and the name of the file.
    CHECK(check_part(0, app.layout.title_strip, nullptr, 0) >= 2);
    CHECK(check_part(0, app.layout.tab_strip, nullptr, 0) >= 2);
    // The files tree: each row of it.
    uint32_t band_count = row_items(app.layout.side_panel, bands);
    CHECK(band_count >= 3);
    CHECK(check_part(0, app.layout.side_panel, bands, band_count) >= 2);
    // The editor area: rows of one cell height from the top of the viewport.
    const Document *document = &app.documents[active_document()].document;
    EditorAreaGeometry geometry =
        editor_area_geometry(metrics, app.layout.editor_area, document_line_count(document), &app.settings);
    band_count = 0;
    for (float y = geometry.viewport.y; y < geometry.viewport.y + geometry.viewport.height && band_count < BAND_LIMIT;
         y += metrics->cell_height) {
        bands[band_count++] = {geometry.viewport.x, y, geometry.viewport.width, metrics->cell_height};
    }
    // Three clusters with stacked marks in each of the forty lines.
    CHECK(check_part(0, geometry.viewport, bands, band_count) >= 3 * minimum<uint32_t>(geometry.viewport_row_count, 40));

    // The status line: the path of the row under the pointer.
    band_count = row_items(app.layout.side_panel, bands);
    bool has_marks_in_status_line = false;
    for (uint32_t index = 0; index < band_count && !has_marks_in_status_line; index += 1) {
        send(PlatformEventKind::PointerMove, bands[index].x + bands[index].width / 2.0f,
             bands[index].y + bands[index].height / 2.0f, PointerButton::Left);
        draw();
        has_marks_in_status_line = check_part(0, app.layout.status_line, nullptr, 0) >= 2;
    }
    CHECK(has_marks_in_status_line);
    send(PlatformEventKind::PointerMove, 2.0f, 2.0f, PointerButton::Left);

    // Quick open: its rows.
    CHECK(run("key Command+P\ntext x\nwait\n"));
    draw();
    CHECK(app.focus == Focus::QuickOpen);
    Rectangle rows = {};
    for (uint32_t index = 0; index < 3; index += 1) {
        CHECK(item_rectangle(ui_id(string_literal("quick open row"), index), &bands[index]));
        if (index == 0) rows = bands[0];
        rows.height = bands[index].y + bands[index].height - rows.y;
    }
    CHECK(check_part(veil_instance(), rows, bands, 3) >= 2);
    char frame_name[96];
    snprintf(frame_name, sizeof(frame_name), "glyph_row_bounds_%s_%u_%u", theme_name, (uint32_t)scale_factor,
             (uint32_t)font_size);
    save_frame(frame_name);
    CHECK(run("key Escape\nwait\n"));

    // A question that names the file: its text lies above its buttons, inside its box.
    CHECK(run("text !\nkey Command+W\nwait\n"));
    draw();
    CHECK(app.focus == Focus::Question);
    Rectangle button = {};
    CHECK(item_rectangle(ui_id(string_literal("question button"), 0), &button));
    Rectangle text_part = {0.0f, 0.0f, app.layout.window.width, button.y};
    CHECK(check_part(veil_instance(), text_part, nullptr, 0) >= 2);
    CHECK(run("answer Discard\nwait\n"));
    app_end();
}

int main() {
    app_tests_begin();
    test_stacked_marks("dark", 1.0f, 13.0f);
    test_stacked_marks("light", 2.0f, 13.0f);
    test_stacked_marks("dark", 1.0f, FONT_SIZE_MINIMUM);
    test_stacked_marks("light", 1.0f, 30.0f);
    CHECK(glyph_count > 2000);
    CHECK(unlink(test_c_string(test_user_path(&files, "settings/settings"))) == 0);
    test_files_end(&files);
    return test_finish("app_glyph_row_bounds");
}
