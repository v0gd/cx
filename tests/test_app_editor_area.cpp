#include "test_app_editor_area_fixture.h"

static void test_geometry() {
    Fixture fixture = {};
    fixture_create(&fixture, 1.0f, string_literal("one\ntwo\n"), Language::PlainText);
    UiMetrics metrics = ui_metrics(&fixture.atlas);
    float cell_width = metrics.cell_width;
    float cell_height = metrics.cell_height;
    Rectangle rectangle = {40.0f, 30.0f, 100.0f * cell_width, 20.5f * cell_height};

    EditorAreaGeometry geometry = editor_area_geometry(&metrics, rectangle, 3, &fixture.settings);
    CHECK(geometry.line_number_cell_count == 3);
    CHECK(geometry.gutter.x == 40.0f && geometry.gutter.y == 30.0f && geometry.gutter.width == 5.0f * cell_width);
    // The horizontal scrollbar has its strip below the viewport, between the gutter and the scrollbar.
    float strip_height = floorf(1.5f * cell_width);
    CHECK(geometry.viewport.x == 40.0f + 5.0f * cell_width && geometry.viewport.height == rectangle.height - strip_height);
    CHECK(geometry.scrollbar.width == floorf(1.5f * cell_width) && geometry.scrollbar.height == rectangle.height);
    CHECK(geometry.scrollbar.x + geometry.scrollbar.width == rectangle.x + rectangle.width);
    CHECK(geometry.viewport.x + geometry.viewport.width == geometry.scrollbar.x);
    CHECK(geometry.horizontal_scrollbar.x == geometry.viewport.x &&
          geometry.horizontal_scrollbar.width == geometry.viewport.width);
    CHECK(geometry.horizontal_scrollbar.y == geometry.viewport.y + geometry.viewport.height &&
          geometry.horizontal_scrollbar.height == strip_height && geometry.gutter.height == rectangle.height);
    CHECK(geometry.viewport_row_count == (uint32_t)((rectangle.height - strip_height) / cell_height));
    CHECK(geometry.viewport_row_count == 19 || geometry.viewport_row_count == 20);
    CHECK(geometry.viewport_cell_count == 93);
    // With soft wrap, and in a rectangle too low for a row above it, there is no strip.
    fixture.settings.should_wrap_lines = true;
    geometry = editor_area_geometry(&metrics, rectangle, 3, &fixture.settings);
    CHECK(geometry.viewport.height == rectangle.height && geometry.horizontal_scrollbar.height == 0.0f &&
          geometry.viewport_row_count == 20);
    fixture.settings.should_wrap_lines = false;
    geometry = editor_area_geometry(&metrics, {40.0f, 30.0f, 100.0f * cell_width, cell_height + strip_height - 1.0f}, 3,
                                    &fixture.settings);
    CHECK(geometry.viewport.height == cell_height + strip_height - 1.0f && geometry.horizontal_scrollbar.height == 0.0f &&
          geometry.viewport_row_count == 1);
    geometry = editor_area_geometry(&metrics, {40.0f, 30.0f, 100.0f * cell_width, cell_height + strip_height}, 3,
                                    &fixture.settings);
    CHECK(geometry.viewport.height == cell_height && geometry.horizontal_scrollbar.height == strip_height &&
          geometry.viewport_row_count == 1);
    geometry = editor_area_geometry(&metrics, rectangle, 3, &fixture.settings);

    CHECK(editor_area_geometry(&metrics, rectangle, 999, &fixture.settings).line_number_cell_count == 3);
    CHECK(editor_area_geometry(&metrics, rectangle, 1000, &fixture.settings).line_number_cell_count == 4);
    CHECK(editor_area_geometry(&metrics, rectangle, 10000000, &fixture.settings).line_number_cell_count == 8);
    CHECK(editor_area_geometry(&metrics, rectangle, UINT64_MAX, &fixture.settings).line_number_cell_count == 20);
    CHECK(editor_area_geometry(&metrics, rectangle, 0, &fixture.settings).line_number_cell_count == 3);

    fixture.settings.should_show_line_numbers = false;
    geometry = editor_area_geometry(&metrics, rectangle, 1000, &fixture.settings);
    CHECK(geometry.line_number_cell_count == 0 && geometry.gutter.width == 2.0f * cell_width);
    fixture.settings.should_show_line_numbers = true;

    // Too narrow, empty, absurd: every part stays inside the rectangle and nothing is negative.
    Rectangle rectangles[] = {
        {0.0f, 0.0f, 3.0f * cell_width, 100.0f},
        {0.0f, 0.0f, 5.5f * cell_width, 100.0f},
        {5.0f, 5.0f, 0.0f, 0.0f},
        {5.0f, 5.0f, -10.0f, -10.0f},
        {0.0f, 0.0f, (float)NAN, (float)NAN},
        {0.0f, 0.0f, 1.0e30f, 1.0e30f},
    };
    for (Rectangle narrow : rectangles) {
        geometry = editor_area_geometry(&metrics, narrow, 100, &fixture.settings);
        CHECK(geometry.rectangle.width >= 0.0f && geometry.rectangle.height >= 0.0f);
        CHECK(geometry.gutter.width >= 0.0f && geometry.viewport.width >= 0.0f && geometry.scrollbar.width >= 0.0f);
        CHECK(geometry.gutter.width + geometry.viewport.width + geometry.scrollbar.width <=
              geometry.rectangle.width * 1.0001f);
        CHECK(geometry.viewport.height >= 0.0f && geometry.horizontal_scrollbar.height >= 0.0f &&
              geometry.viewport.height + geometry.horizontal_scrollbar.height <= geometry.rectangle.height * 1.0001f);
        CHECK(geometry.viewport_row_count <= EDITOR_AREA_ROW_LIMIT &&
              geometry.viewport_cell_count <= EDITOR_AREA_CELL_LIMIT);
    }
    geometry = editor_area_geometry(&metrics, {0.0f, 0.0f, 1.0e30f, 1.0e30f}, 100, &fixture.settings);
    CHECK(geometry.viewport_row_count == EDITOR_AREA_ROW_LIMIT && geometry.viewport_cell_count == EDITOR_AREA_CELL_LIMIT);
    fixture_destroy(&fixture);
}

static uint64_t layout_row_count(const Layout *layout) {
    RowIterator iterator;
    row_iterator_set(&iterator, layout, {0, 0, 0, layout->hunk_count > 0 && layout->hunks[0].document_first_line == 0});
    while (row_iterator_previous(&iterator)) {}
    uint64_t row_count = 1;
    while (row_iterator_next(&iterator)) row_count += 1;
    return row_count;
}

static void test_layout() {
    Fixture fixture = {};
    fixture_create(&fixture, 1.0f, string_literal("one\ntwo\nthree\nfour\nfive\nsix"), Language::PlainText);
    Layout layout = fixture_layout(&fixture);
    CHECK(layout.document == &fixture.document && layout.base_document == nullptr && layout.hunk_count == 0);
    CHECK(layout.wrap_cell_count == 0 && layout.tab_width == fixture.settings.tab_width);
    fixture.settings.should_wrap_lines = true;
    layout = fixture_layout(&fixture);
    CHECK(layout.wrap_cell_count == fixture.geometry.viewport_cell_count - 1 && layout.wrap_cell_count > 0);
    // A viewport without a whole cell still wraps.
    fixture.rectangle.width = 10.0f;
    layout = fixture_layout(&fixture);
    CHECK(fixture.geometry.viewport_cell_count == 0 && layout.wrap_cell_count == 1);
    fixture.rectangle.width = fixture.frame_width;
    fixture.settings.should_wrap_lines = false;

    // The base has two lines more between "five" and "six": ghost rows above the last line.
    fixture_set_base(&fixture, string_literal("one\ntwo\nthree\nfour\nfive\nremoved a\nremoved b\nsix"));
    layout = fixture_layout(&fixture);
    CHECK(layout.hunk_count == 1 && layout.hunks == fixture.diff.hunks.items);
    CHECK(layout.base_document == &fixture.diff_base.document && layout.should_show_ghost_rows);
    CHECK(layout.hunks[0].document_first_line == 5 && layout.hunks[0].base_line_count == 2);
    CHECK(layout_row_count(&layout) == 8);
    fixture.settings.should_show_ghost_rows = false;
    layout = fixture_layout(&fixture);
    CHECK(layout.hunk_count == 1 && !layout.should_show_ghost_rows && layout_row_count(&layout) == 6);
    fixture.settings.should_show_ghost_rows = true;

    // An edit removes the last lines of the document below the hunk. Until follow has run the hunk
    // reaches behind the last line, and a layout that carried it would stop in an ASSERT.
    DocumentEdit edit = {document_line_range(&fixture.document, 2).start_offset, 0, {}};
    edit.removed_size = fixture.document.size - edit.offset;
    CHECK(document_apply_edits(&fixture.document, &edit, 1, 1));
    CHECK(document_line_count(&fixture.document) == 3);
    CHECK(fixture.diff.hunks.items[0].document_first_line == 5);
    layout = fixture_layout(&fixture);
    CHECK(layout.hunk_count == 0 && layout.hunks == nullptr && layout.base_document == nullptr);
    CHECK(layout_row_count(&layout) == 3);
    view_follow_document(&fixture.view, &fixture.document);
    RowPosition top_row = view_top_row(&fixture.view, &layout);
    CHECK(!top_row.is_ghost && top_row.line == 0);

    document_diff_follow(&fixture.diff, &fixture.document);
    layout = fixture_layout(&fixture);
    CHECK(layout.hunk_count == 1 && layout.base_document == &fixture.diff_base.document);
    CHECK(layout.hunks[0].document_first_line + layout.hunks[0].document_line_count <= 3);
    CHECK(layout_row_count(&layout) == 3 + layout.hunks[0].base_line_count);

    // Hunks that follow lost are not handed out, and neither are hunks that do not fit the documents
    // the area was given, whatever the sequence says.
    fixture.diff.has_hunks = false;
    CHECK(fixture_layout(&fixture).hunk_count == 0);
    fixture.diff.has_hunks = true;
    DiffHunk saved_hunk = fixture.diff.hunks.items[0];
    fixture.diff.hunks.items[0].document_line_count = 4;
    CHECK(fixture_layout(&fixture).hunk_count == 0);
    fixture.diff.hunks.items[0] = saved_hunk;
    fixture.diff.hunks.items[0].base_line_count = 100;
    CHECK(fixture_layout(&fixture).hunk_count == 0);
    fixture.diff.hunks.items[0] = saved_hunk;
    fixture.diff.hunks.items[0].document_first_line = UINT64_MAX;
    CHECK(fixture_layout(&fixture).hunk_count == 0);
    fixture.diff.hunks.items[0] = saved_hunk;
    CHECK(fixture_layout(&fixture).hunk_count == 1);
    fixture.area.diff = nullptr;
    CHECK(fixture_layout(&fixture).hunk_count == 0);
    fixture.area.diff = &fixture.diff;
    fixture_destroy(&fixture);
}

static void test_rows_and_line_numbers() {
    Fixture fixture = {};
    Arena arena = arena_create(1 << 20);
    // 200 lines "line 1" .. "line 200"; the third is empty.
    StringBuilder text = string_builder_create(8192, &arena);
    for (uint32_t line = 1; line <= 200; line += 1) {
        if (line != 3) {
            string_builder_append(&text, string_literal("line "));
            string_builder_append_uint64(&text, line);
        }
        if (line < 200) string_builder_append_byte(&text, '\n');
    }
    fixture_create(&fixture, 1.0f, string_builder_string(&text), Language::PlainText);
    // A viewport of fourteen and a half rows above the strip of the horizontal scrollbar.
    UiMetrics metrics = ui_metrics(&fixture.atlas);
    fixture.rectangle = {50.0f, 40.0f, 600.0f, floorf(14.5f * metrics.cell_height) + floorf(1.5f * metrics.cell_width)};
    EditorAreaResult result = fixture_frame(&fixture);
    CHECK(!result.was_pressed && !result.did_scroll && !result.needs_another_frame);
    Color text_color = fixture_color(&fixture, ThemeColor::Text);
    Color number_color = fixture_color(&fixture, ThemeColor::LineNumber);
    Color current_number_color = fixture_color(&fixture, ThemeColor::LineNumberCurrent);
    CHECK(fixture.geometry.line_number_cell_count == 3);
    CHECK(fixture_count_rectangles(&fixture, fixture.rectangle, fixture_color(&fixture, ThemeColor::EditorBackground)) == 1);

    // Rows on the cell grid from the top of the viewport; the gutter has the number right-aligned
    // behind the marker cell.
    CHECK(fixture_has_text(&fixture, 0, 0, "line 1", FontStyle::Regular, text_color));
    CHECK(fixture_has_text(&fixture, 1, 0, "line 2", FontStyle::Regular, text_color));
    CHECK(fixture_has_text(&fixture, 3, 0, "line 4", FontStyle::Regular, text_color));
    CHECK(!fixture_has_text(&fixture, 2, 0, "l", FontStyle::Regular, text_color));
    float gutter_x = fixture.geometry.gutter.x;
    CHECK(fixture_has_glyph(&fixture, gutter_x + 3.0f * metrics.cell_width, fixture_row_y(&fixture, 0), string_literal("1"),
                            1, FontStyle::Regular, current_number_color));
    CHECK(fixture_has_glyph(&fixture, gutter_x + 3.0f * metrics.cell_width, fixture_row_y(&fixture, 2), string_literal("3"),
                            1, FontStyle::Regular, number_color));
    CHECK(fixture_has_glyph(&fixture, gutter_x + 2.0f * metrics.cell_width, fixture_row_y(&fixture, 9), string_literal("1"),
                            1, FontStyle::Regular, number_color));
    CHECK(fixture_has_glyph(&fixture, gutter_x + 3.0f * metrics.cell_width, fixture_row_y(&fixture, 9), string_literal("0"),
                            1, FontStyle::Regular, number_color));
    // The row that is cut by the bottom edge is drawn, the one below it is not.
    uint32_t whole_row_count = fixture.geometry.viewport_row_count;
    CHECK(whole_row_count == 14 && (float)whole_row_count * metrics.cell_height < fixture.geometry.viewport.height);
    CHECK(fixture_has_glyph(&fixture, fixture_cell_x(&fixture, 0), fixture_row_y(&fixture, whole_row_count),
                            string_literal("l"), 1, FontStyle::Regular, text_color));
    CHECK(!fixture_has_glyph(&fixture, fixture_cell_x(&fixture, 0), fixture_row_y(&fixture, whole_row_count + 1),
                             string_literal("l"), 1, FontStyle::Regular, text_color));
    // "line N" and its number for every row, nothing else.
    uint32_t glyph_count = 0;
    for (uint32_t row = 0; row <= whole_row_count; row += 1) {
        uint32_t line = row + 1;
        uint32_t digit_count = line >= 100 ? 3 : line >= 10 ? 2 : 1;
        glyph_count += line == 3 ? 1 : 4 + 2 * digit_count;
    }
    CHECK(fixture_count_glyphs(&fixture) == glyph_count);

    // Scrolled by two and a half rows: every row moves up by that, the top one is cut by the clip.
    Layout layout = fixture_layout(&fixture);
    view_scroll_by(&fixture.view, &layout, 2.5f, 0.0f, fixture.geometry.viewport_row_count,
                   fixture.geometry.viewport_cell_count);
    fixture_frame(&fixture);
    float shift = floorf(0.5f * metrics.cell_height + 0.5f);
    CHECK(fixture_has_glyph(&fixture, fixture_cell_x(&fixture, 0), fixture.geometry.viewport.y - shift + metrics.cell_height,
                            string_literal("l"), 1, FontStyle::Regular, text_color));
    CHECK(fixture_has_glyph(&fixture, fixture_cell_x(&fixture, 5), fixture.geometry.viewport.y - shift + metrics.cell_height,
                            string_literal("4"), 1, FontStyle::Regular, text_color));
    CHECK(fixture_has_glyph(&fixture, gutter_x + 3.0f * metrics.cell_width, fixture.geometry.viewport.y - shift,
                            string_literal("3"), 1, FontStyle::Regular, number_color));

    // Without line numbers the gutter keeps the marker cell and the empty cell.
    fixture.settings.should_show_line_numbers = false;
    view_scroll_by(&fixture.view, &layout, -2.5f, 0.0f, fixture.geometry.viewport_row_count,
                   fixture.geometry.viewport_cell_count);
    fixture_frame(&fixture);
    CHECK(fixture.geometry.gutter.width == 2.0f * metrics.cell_width);
    CHECK(fixture_has_text(&fixture, 0, 0, "line 1", FontStyle::Regular, text_color));
    glyph_count = 0;
    for (uint32_t row = 0; row <= whole_row_count; row += 1) {
        uint32_t line = row + 1;
        glyph_count += line == 3 ? 0 : 4 + (line >= 100 ? 3 : line >= 10 ? 2 : 1);
    }
    CHECK(fixture_count_glyphs(&fixture) == glyph_count);
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

// Rectangles no window has: nothing is drawn outside them, and no frame fails.
// With soft wrap the rows are as wide as the viewport shows them, down to the widest cluster: no
// row reaches out of a viewport of 7 cells or more, where nothing scrolls sideways, and what the
// layout says a row holds is what the frame draws from its first cell on.
static void test_soft_wrap_in_a_narrow_viewport() {
    Fixture fixture = {};
    fixture_create(&fixture, 1.0f,
                   string_literal("alpha beta gamma delta epsilon zeta eta theta iota kappa lambda\n"
                                  "a_word_that_is_longer_than_every_narrow_row\n\xF3\xA0\x80\x81 six digits\nend"),
                   Language::PlainText);
    fixture.settings.should_wrap_lines = true;
    fixture.settings.should_show_line_numbers = false;
    UiMetrics metrics = ui_metrics(&fixture.atlas);
    Color text_color = fixture_color(&fixture, ThemeColor::Text);
    static RowIterator iterator;
    for (uint32_t cell_count = 1; cell_count <= 20; cell_count += 1) {
        fixture.rectangle.width =
            2.0f * metrics.cell_width + floorf(metrics.cell_width * 1.5f) + (float)cell_count * metrics.cell_width + 1.0f;
        Layout layout = fixture_layout(&fixture);
        CHECK(fixture.geometry.viewport_cell_count == cell_count);
        uint32_t row_cell_limit = maximum(maximum(cell_count, 2u) - 1, WRAP_CELL_COUNT_MINIMUM);
        CHECK(cell_count < 7 || row_cell_limit == cell_count - 1);
        fixture_frame(&fixture);
        row_iterator_set(&iterator, &layout, {0, 0, 0, false});
        uint32_t row = 0;
        do {
            uint8_t scratch[SEGMENT_SIZE_LIMIT];
            String text = layout_row_text(&layout, &iterator.row, scratch);
            CHECK(layout_cell_at_offset(&layout, text, (uint32_t)text.size) <= row_cell_limit);
            // A narrower viewport cuts its rows off: they are as wide as the widest cluster.
            char row_text[64] = {};
            bool is_row_shown = cell_count >= 7 && row < fixture.geometry.viewport_row_count;
            if (is_row_shown && text.size < sizeof(row_text) && text.size > 0 && text.data[0] < 0x80) {
                memcpy(row_text, text.data, text.size);
                CHECK(fixture_has_text(&fixture, row, 0, row_text, FontStyle::Regular, text_color));
            }
            row += 1;
        } while (row_iterator_next(&iterator));
        // 104 letters and spaces and an escape of 6 cells take at least this many rows.
        CHECK(row >= 110 / row_cell_limit);
    }
    fixture_destroy(&fixture);
}

static void test_degenerate_rectangles() {
    Fixture fixture = {};
    fixture_create(&fixture, 1.0f, string_literal(CPP_SAMPLE), Language::Cpp);
    fixture.area.search_pattern = string_literal("count");
    view_select_range(&fixture.view, &fixture.document, 10, 200);
    fixture_frame(&fixture);
    uint64_t full_instance_count = fixture.list.instances.count;
    Rectangle rectangles[] = {
        {0.0f, 0.0f, 0.0f, 0.0f},           {10.0f, 10.0f, 1.0f, 1.0f},         {10.0f, 10.0f, 5.0f, 400.0f},
        {10.0f, 10.0f, 400.0f, 5.0f},       {10.0f, 10.0f, -50.0f, 100.0f},     {10.0f, 10.0f, 100.0f, -50.0f},
        {-500.0f, -500.0f, 300.0f, 300.0f}, {5000.0f, 5000.0f, 300.0f, 300.0f}, {10.0f, 10.0f, NAN, 100.0f},
        {10.0f, 10.0f, 100.0f, NAN},        {0.0f, 0.0f, 1.0e9f, 1.0e9f},       {0.0f, 0.0f, INFINITY, INFINITY},
    };
    for (Rectangle rectangle : rectangles) {
        fixture.rectangle = rectangle;
        EditorAreaResult result = fixture_frame(&fixture);
        CHECK(!result.was_pressed && !result.needs_another_frame);
        CHECK(fixture.list.instances.count <= full_instance_count + 64);
        Layout layout = fixture_layout(&fixture);
        CHECK(layout.wrap_cell_count == 0);
        fixture.settings.should_wrap_lines = true;
        fixture_frame(&fixture);
        fixture.settings.should_wrap_lines = false;
    }
    fixture_destroy(&fixture);
}

int32_t main() {
    Arena arena = arena_create(1 << 16);
    String user_directory = test_user_directory_create(&arena);

    test_geometry();
    test_layout();
    test_rows_and_line_numbers();
    test_soft_wrap_in_a_narrow_viewport();
    test_degenerate_rectangles();

    test_directory_remove(user_directory);
    arena_destroy(&arena);
    return test_finish("app_editor_area");
}
