#include "test_app_editor_area_fixture.h"

// Selections, carets and the current line: first against cells written down by hand, then against a
// model that lays out every row of the viewport on its own.

static Rectangle caret_rectangle(const Fixture *fixture, uint32_t row, uint32_t cell) {
    return {fixture_cell_x(fixture, cell), fixture_row_y(fixture, row), fixture->ui.metrics.border,
            fixture->ui.metrics.cell_height};
}

static bool rectangle_equals(Rectangle a, Rectangle b) {
    return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
}

static void test_selections_by_hand() {
    Fixture fixture = {};
    Arena arena = arena_create(1 << 20);
    // Offsets: line 0 at 0, line 1 at 7, line 2 at 8, line 3 at 20, line 4 at 24.
    fixture_create(&fixture, 1.0f, string_literal("ab\tdef\n\n\xE6\xBC\xA2\xE5\xAD\x97 wide\nx\x01y\nlast"),
                   Language::PlainText);
    fixture.settings.tab_width = 4;
    Color selection_color = fixture_color(&fixture, ThemeColor::SelectionBackground);
    Color unfocused_color = fixture_color(&fixture, ThemeColor::SelectionBackgroundUnfocused);
    Color caret_color = fixture_color(&fixture, ThemeColor::Caret);
    Color current_line_color = fixture_color(&fixture, ThemeColor::CurrentLineBackground);

    // From "b" over the tab character, two line terminators and the empty line to behind the first
    // wide cluster: the tab character is two cells, each line terminator one cell behind its row.
    view_select_range(&fixture.view, &fixture.document, 1, 11);
    EditorAreaResult result = fixture_frame(&fixture);
    CHECK(string_equals(fixture_row_mask(&fixture, 0, selection_color, &arena), mask_expect(".#######", &arena)));
    CHECK(string_equals(fixture_row_mask(&fixture, 1, selection_color, &arena), mask_expect("#", &arena)));
    CHECK(string_equals(fixture_row_mask(&fixture, 2, selection_color, &arena), mask_expect("##", &arena)));
    CHECK(string_equals(fixture_row_mask(&fixture, 3, selection_color, &arena), mask_expect("", &arena)));
    CHECK(fixture_count_color(&fixture, selection_color) == 3);
    CHECK(fixture_count_rectangles(&fixture, caret_rectangle(&fixture, 2, 2), caret_color) == 1);
    CHECK(fixture_count_color(&fixture, caret_color) == 1);
    CHECK(rectangle_equals(result.main_caret_rectangle, caret_rectangle(&fixture, 2, 2)));
    // A main selection that is not empty has no current line.
    CHECK(fixture_count_color(&fixture, current_line_color) == 0);

    // A second selection over the escape, whose two digits are two cells, and a caret at the end.
    CHECK(view_add_selection(&fixture.view, &fixture.document, 21, 22) == ViewResult::Ok);
    CHECK(view_add_selection(&fixture.view, &fixture.document, 28, 28) == ViewResult::Ok);
    result = fixture_frame(&fixture);
    CHECK(string_equals(fixture_row_mask(&fixture, 0, selection_color, &arena), mask_expect(".#######", &arena)));
    CHECK(string_equals(fixture_row_mask(&fixture, 3, selection_color, &arena), mask_expect(".##", &arena)));
    CHECK(fixture_count_color(&fixture, selection_color) == 4);
    CHECK(fixture_count_rectangles(&fixture, caret_rectangle(&fixture, 2, 2), caret_color) == 1);
    CHECK(fixture_count_rectangles(&fixture, caret_rectangle(&fixture, 3, 3), caret_color) == 1);
    CHECK(fixture_count_rectangles(&fixture, caret_rectangle(&fixture, 4, 4), caret_color) == 1);
    CHECK(fixture_count_color(&fixture, caret_color) == 3);
    CHECK(rectangle_equals(result.main_caret_rectangle, caret_rectangle(&fixture, 4, 4)));
    // The main caret is the one at the end and has no selection: its line is the current line,
    // over the whole width of the viewport, and its number has the brighter color.
    Rectangle current_line = {fixture.geometry.viewport.x, fixture_row_y(&fixture, 4), fixture.geometry.viewport.width,
                              fixture.ui.metrics.cell_height};
    CHECK(fixture_count_rectangles(&fixture, current_line, current_line_color) == 1);
    CHECK(fixture_count_color(&fixture, current_line_color) == 1);
    float number_x = fixture.geometry.gutter.x + 3.0f * fixture.ui.metrics.cell_width;
    CHECK(fixture_has_glyph(&fixture, number_x, fixture_row_y(&fixture, 4), string_literal("5"), 1, FontStyle::Regular,
                            fixture_color(&fixture, ThemeColor::LineNumberCurrent)));
    CHECK(fixture_has_glyph(&fixture, number_x, fixture_row_y(&fixture, 3), string_literal("4"), 1, FontStyle::Regular,
                            fixture_color(&fixture, ThemeColor::LineNumber)));

    // Without the focus the selections have the other color and no caret is drawn; in the hidden
    // phase of the caret only the carets are missing. The place of the main caret is reported all
    // the same.
    fixture.area.is_focused = false;
    result = fixture_frame(&fixture);
    CHECK(fixture_count_color(&fixture, selection_color) == 0 && fixture_count_color(&fixture, unfocused_color) == 4);
    CHECK(string_equals(fixture_row_mask(&fixture, 0, unfocused_color, &arena), mask_expect(".#######", &arena)));
    CHECK(fixture_count_color(&fixture, caret_color) == 0);
    CHECK(rectangle_equals(result.main_caret_rectangle, caret_rectangle(&fixture, 4, 4)));
    fixture.area.is_focused = true;
    fixture.area.is_caret_visible = false;
    result = fixture_frame(&fixture);
    CHECK(fixture_count_color(&fixture, selection_color) == 4 && fixture_count_color(&fixture, caret_color) == 0);
    CHECK(rectangle_equals(result.main_caret_rectangle, caret_rectangle(&fixture, 4, 4)));
    fixture.area.is_caret_visible = true;

    // The tab character alone, and the second wide cluster alone.
    view_select_range(&fixture.view, &fixture.document, 2, 3);
    fixture_frame(&fixture);
    CHECK(string_equals(fixture_row_mask(&fixture, 0, selection_color, &arena), mask_expect("..##", &arena)));
    view_select_range(&fixture.view, &fixture.document, 11, 14);
    fixture_frame(&fixture);
    CHECK(string_equals(fixture_row_mask(&fixture, 2, selection_color, &arena), mask_expect("..##", &arena)));

    // Everything: the last line has no line terminator and no cell for one.
    view_select_range(&fixture.view, &fixture.document, 0, fixture.document.size);
    fixture_frame(&fixture);
    CHECK(string_equals(fixture_row_mask(&fixture, 0, selection_color, &arena), mask_expect("########", &arena)));
    CHECK(string_equals(fixture_row_mask(&fixture, 2, selection_color, &arena), mask_expect("##########", &arena)));
    CHECK(string_equals(fixture_row_mask(&fixture, 3, selection_color, &arena), mask_expect("#####", &arena)));
    CHECK(string_equals(fixture_row_mask(&fixture, 4, selection_color, &arena), mask_expect("####", &arena)));

    // Three cells scrolled out at the left: cells 3 to 7 of the first row are its first five, the
    // tab character is cut in half by the left edge and "d" stands in the second cell.
    view_select_range(&fixture.view, &fixture.document, 1, 11);
    fixture.view.scroll.first_cell = 3.0f;
    result = fixture_frame(&fixture);
    CHECK(string_equals(fixture_row_mask(&fixture, 0, selection_color, &arena), mask_expect("#####", &arena)));
    CHECK(string_equals(fixture_row_mask(&fixture, 1, selection_color, &arena), mask_expect("", &arena)));
    CHECK(fixture_has_text(&fixture, 0, 1, "def", FontStyle::Regular, fixture_color(&fixture, ThemeColor::Text)));
    CHECK(fixture_has_text(&fixture, 4, 0, "t", FontStyle::Regular, fixture_color(&fixture, ThemeColor::Text)));
    // The caret behind the wide cluster at cell 2 is scrolled out: no caret, no place.
    CHECK(fixture_count_color(&fixture, caret_color) == 0);
    CHECK(result.main_caret_rectangle.width == 0.0f && result.main_caret_rectangle.height == 0.0f);
    // Half a cell more: everything moves by whole pixels.
    fixture.view.scroll.first_cell = 3.5f;
    fixture_frame(&fixture);
    float shift = floorf(3.5f * fixture.ui.metrics.cell_width + 0.5f);
    CHECK(fixture_has_glyph(&fixture, fixture.geometry.viewport.x + 4.0f * fixture.ui.metrics.cell_width - shift,
                            fixture_row_y(&fixture, 0), string_literal("d"), 1, FontStyle::Regular,
                            fixture_color(&fixture, ThemeColor::Text)));
    fixture.view.scroll.first_cell = 0.0f;
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

// A caret where a wrapped row ends and the next begins is shown at one of the two places, as
// Selection.is_caret_at_row_end says.
// The main selection that is the selected match of a search has the color of the current match
// and its outline, whoever has the keyboard focus; the other selections keep theirs.
static void test_selected_match() {
    Fixture fixture = {};
    Arena arena = arena_create(1 << 20);
    fixture_create(&fixture, 1.0f, string_literal("one two one\none\n"), Language::PlainText);
    Color current_color = fixture_color(&fixture, ThemeColor::SearchMatchCurrentBackground);
    Color match_color = fixture_color(&fixture, ThemeColor::SearchMatchBackground);
    Color border_color = fixture_color(&fixture, ThemeColor::SearchMatchCurrentBorder);
    fixture.area.search_pattern = string_literal("one");
    view_select_range(&fixture.view, &fixture.document, 4, 7);
    CHECK(view_add_selection(&fixture.view, &fixture.document, 8, 11) == ViewResult::Ok);
    CHECK(fixture.view.selections.items[fixture.view.main_selection_index].anchor_offset == 8);
    for (uint32_t round = 0; round < 2; round += 1) {
        fixture.area.is_focused = round == 0;
        fixture.area.is_main_selection_match = true;
        Color selection_color =
            fixture_color(&fixture, round == 0 ? ThemeColor::SelectionBackground : ThemeColor::SelectionBackgroundUnfocused);
        fixture_frame(&fixture);
        CHECK(string_equals(fixture_row_mask(&fixture, 0, current_color, &arena), mask_expect("........###", &arena)));
        CHECK(string_equals(fixture_row_mask(&fixture, 0, selection_color, &arena), mask_expect("....###", &arena)));
        CHECK(string_equals(fixture_row_mask(&fixture, 0, match_color, &arena), mask_expect("###.....###", &arena)));
        CHECK(fixture_count_color(&fixture, current_color) == 1 && fixture_count_color(&fixture, selection_color) == 1);
        // Its outline: four strips of one border along the inside of its three cells.
        float border = fixture.ui.metrics.border;
        float cell_width = fixture.ui.metrics.cell_width;
        float cell_height = fixture.ui.metrics.cell_height;
        float left = fixture_cell_x(&fixture, 8);
        float top = fixture_row_y(&fixture, 0);
        CHECK(fixture_count_color(&fixture, border_color) == 4);
        CHECK(fixture_count_rectangles(&fixture, {left, top, 3.0f * cell_width, border}, border_color) == 1);
        CHECK(fixture_count_rectangles(&fixture, {left, top + cell_height - border, 3.0f * cell_width, border},
                                       border_color) == 1);
        CHECK(fixture_count_rectangles(&fixture, {left, top + border, border, cell_height - 2.0f * border}, border_color) == 1);
        CHECK(fixture_count_rectangles(&fixture,
                                       {left + 3.0f * cell_width - border, top + border, border, cell_height - 2.0f * border},
                                       border_color) == 1);
        fixture.area.is_main_selection_match = false;
        fixture_frame(&fixture);
        CHECK(fixture_count_color(&fixture, current_color) == 0 && fixture_count_color(&fixture, selection_color) == 2);
        CHECK(fixture_count_color(&fixture, border_color) == 0);
    }
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

static void test_caret_at_wrapped_row_end() {
    Fixture fixture = {};
    Arena arena = arena_create(1 << 20);
    StringBuilder text = string_builder_create(4096, &arena);
    for (uint32_t index = 0; index < 100; index += 1) string_builder_append(&text, string_literal("abcdefghi "));
    fixture_create(&fixture, 1.0f, string_builder_string(&text), Language::PlainText);
    fixture.settings.should_wrap_lines = true;
    fixture.rectangle.width = 46.0f * ui_metrics(&fixture.atlas).cell_width + ui_metrics(&fixture.atlas).cell_width * 1.5f;
    Layout layout = fixture_layout(&fixture);
    CHECK(layout.wrap_cell_count == 40);
    Color caret_color = fixture_color(&fixture, ThemeColor::Caret);
    Color selection_color = fixture_color(&fixture, ThemeColor::SelectionBackground);

    view_select_range(&fixture.view, &fixture.document, 40, 40);
    CHECK(!fixture.view.selections.items[0].is_caret_at_row_end);
    fixture_frame(&fixture);
    CHECK(fixture_count_rectangles(&fixture, caret_rectangle(&fixture, 1, 0), caret_color) == 1);
    CHECK(fixture_count_color(&fixture, caret_color) == 1);
    fixture.view.selections.items[0].is_caret_at_row_end = true;
    EditorAreaResult result = fixture_frame(&fixture);
    CHECK(fixture_count_rectangles(&fixture, caret_rectangle(&fixture, 0, 40), caret_color) == 1);
    CHECK(fixture_count_color(&fixture, caret_color) == 1);
    CHECK(rectangle_equals(result.main_caret_rectangle, caret_rectangle(&fixture, 0, 40)));

    // A selection over the place where the line wraps has no cell for a line terminator there.
    view_select_range(&fixture.view, &fixture.document, 35, 45);
    fixture_frame(&fixture);
    CHECK(string_equals(fixture_row_mask(&fixture, 0, selection_color, &arena),
                        mask_expect("...................................#####", &arena)));
    CHECK(string_equals(fixture_row_mask(&fixture, 1, selection_color, &arena), mask_expect("#####", &arena)));
    // Line numbers stand at the first row of the line only.
    CHECK(fixture_count_glyphs(&fixture) > 0);
    float number_x = fixture.geometry.gutter.x + 3.0f * fixture.ui.metrics.cell_width;
    Color number_color = fixture_color(&fixture, ThemeColor::LineNumberCurrent);
    CHECK(fixture_has_glyph(&fixture, number_x, fixture_row_y(&fixture, 0), string_literal("1"), 1, FontStyle::Regular,
                            number_color));
    CHECK(!fixture_has_glyph(&fixture, number_x, fixture_row_y(&fixture, 1), string_literal("1"), 1, FontStyle::Regular,
                             number_color));
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

// A row as the model lays it out: the cell at which the cluster of every byte starts, and the cell
// behind the last cluster.
struct ModelRow {
    Row row;
    uint32_t *cells;
};

static uint32_t model_collect_rows(Fixture *fixture, const Layout *layout, Arena *arena, ModelRow *rows, uint32_t capacity) {
    RowIterator iterator;
    row_iterator_set(&iterator, layout, view_top_row(&fixture->view, layout));
    uint32_t wrap_cell_count = layout->wrap_cell_count;
    uint32_t count = 0;
    while (count < capacity) {
        ModelRow *model = &rows[count];
        count += 1;
        model->row = iterator.row;
        uint8_t buffer[SEGMENT_SIZE_LIMIT];
        String text = layout_row_text(layout, &iterator.row, buffer);
        model->cells = arena_allocate_array<uint32_t>(arena, text.size + 1);
        uint32_t cell = 0;
        uint64_t offset = 0;
        while (offset < text.size) {
            Cluster cluster = cluster_next(text.data + offset, text.size - offset);
            uint32_t cell_count = cluster.cell_count;
            if (cluster.kind == ClusterKind::TabCharacter) {
                cell_count = layout->tab_width - cell % layout->tab_width;
                if (wrap_cell_count != 0)
                    cell_count = cell >= wrap_cell_count ? 1 : minimum(cell_count, wrap_cell_count - cell);
            }
            for (uint32_t index = 0; index < cluster.size; index += 1) model->cells[offset + index] = cell;
            cell += cell_count;
            offset += cluster.size;
        }
        model->cells[text.size] = cell;
        if (!row_iterator_next(&iterator)) break;
    }
    return count;
}

static const char *const MODEL_FRAGMENTS[] = {
    "word ",
    "\t",
    "x",
    "\xE6\xBC\xA2\xE5\xAD\x97",
    "\xF0\x9F\x98\x80",
    "e\xCC\x81",
    "\x01",
    "\xFF",
    "  ",
    "longer_identifier",
    "(",
    "\xE2\x80\x8B",
    "\xF0\x9F\x87\xA9\xF0\x9F\x87\xAA",
    "\tb",
    "0123456789",
};

static void test_selections_against_model() {
    Arena arena = arena_create(16 << 20);
    uint64_t seed = 0x5EED0001;
    StringBuilder text = string_builder_create(1 << 16, &arena);
    for (uint32_t line = 0; line < 60; line += 1) {
        uint32_t fragment_count = (uint32_t)(random_next(&seed) % 5) * (uint32_t)(random_next(&seed) % 8);
        for (uint32_t index = 0; index < fragment_count; index += 1) {
            string_builder_append(&text, string_from_c_string(MODEL_FRAGMENTS[random_next(&seed) % 15]));
        }
        string_builder_append(&text, line % 7 == 3 ? string_literal("\r\n") : string_literal("\n"));
    }
    CHECK(!text.is_truncated);
    Fixture fixture = {};
    fixture_create(&fixture, 1.0f, string_builder_string(&text), Language::PlainText);
    UiMetrics metrics = ui_metrics(&fixture.atlas);
    // 60 cells of viewport, all of them in a mask, and 30 rows above the strip of the horizontal scrollbar.
    fixture.rectangle = {30.0f, 20.0f, 65.0f * metrics.cell_width + floorf(1.5f * metrics.cell_width),
                         30.0f * metrics.cell_height + floorf(1.5f * metrics.cell_width)};
    Color selection_color = fixture_color(&fixture, ThemeColor::SelectionBackground);
    Color caret_color = fixture_color(&fixture, ThemeColor::Caret);
    ModelRow *rows = arena_allocate_array<ModelRow>(&arena, 64);
    uint64_t arena_used_size = arena.used_size;
    uint64_t checked_caret_count = 0;
    uint64_t checked_selected_cell_count = 0;

    for (uint32_t round = 0; round < 120; round += 1) {
        arena_rewind(&arena, arena_used_size);
        fixture.settings.should_wrap_lines = round % 2 == 1;
        fixture.settings.tab_width = 1 + (uint32_t)(random_next(&seed) % 8);
        uint32_t selection_count = 1 + (uint32_t)(random_next(&seed) % 24);
        for (uint32_t index = 0; index < selection_count; index += 1) {
            uint64_t start_offset = random_next(&seed) % (fixture.document.size + 1);
            uint64_t size = random_next(&seed) % 3 == 0 ? 0 : random_next(&seed) % 80;
            bool is_backward = random_next(&seed) % 2 == 0;
            if (index == 0) {
                view_select_range(&fixture.view, &fixture.document, start_offset, start_offset + size);
            } else {
                view_add_selection(&fixture.view, &fixture.document, start_offset, start_offset + size);
            }
            if (is_backward) {
                Selection *selection = &fixture.view.selections.items[fixture.view.main_selection_index];
                uint64_t anchor_offset = selection->anchor_offset;
                selection->anchor_offset = selection->caret_offset;
                selection->caret_offset = anchor_offset;
            }
        }
        Layout layout = fixture_layout(&fixture);
        view_scroll_to_fraction(&fixture.view, &layout, (double)(random_next(&seed) % 100) / 100.0,
                                fixture.geometry.viewport_row_count);
        fixture_frame(&fixture);
        layout = fixture_layout(&fixture);
        CHECK(fixture.geometry.viewport_cell_count == 60 && fixture.geometry.viewport_row_count == 30);
        uint32_t row_count = model_collect_rows(&fixture, &layout, &arena, rows, 30);

        uint32_t caret_count = 0;
        for (uint32_t row_index = 0; row_index < row_count; row_index += 1) {
            const ModelRow *model = &rows[row_index];
            const Row *row = &model->row;
            uint8_t expected[MASK_CELL_COUNT];
            memset(expected, '.', MASK_CELL_COUNT);
            for (uint64_t index = 0; index < fixture.view.selections.count; index += 1) {
                const Selection *selection = &fixture.view.selections.items[index];
                uint64_t start_offset = minimum(selection->anchor_offset, selection->caret_offset);
                uint64_t end_offset = maximum(selection->anchor_offset, selection->caret_offset);
                uint64_t caret_offset = selection->caret_offset;
                bool is_caret_here = caret_offset >= row->start_offset && caret_offset <= row->end_offset;
                if (caret_offset == row->end_offset && !row->is_line_end) is_caret_here = selection->is_caret_at_row_end;
                if (caret_offset == row->start_offset && !row->is_line_start)
                    is_caret_here = !selection->is_caret_at_row_end;
                if (is_caret_here) {
                    uint32_t cell = model->cells[caret_offset - row->start_offset];
                    if (cell < 60) {
                        CHECK(fixture_count_rectangles(&fixture, caret_rectangle(&fixture, row_index, cell), caret_color) ==
                              1);
                        caret_count += 1;
                    }
                }
                if (start_offset == end_offset || start_offset > row->end_offset || end_offset < row->start_offset) continue;
                uint32_t start_cell = model->cells[maximum(start_offset, row->start_offset) - row->start_offset];
                uint32_t end_cell = model->cells[minimum(end_offset, row->end_offset) - row->start_offset];
                if (row->is_line_end && end_offset > row->end_offset) end_cell += 1;
                for (uint32_t cell = start_cell; cell < end_cell && cell < 60; cell += 1) {
                    expected[cell] = '#';
                    checked_selected_cell_count += 1;
                }
            }
            String mask = fixture_row_mask(&fixture, row_index, selection_color, &arena);
            CHECK(string_equals({mask.data, 60}, {expected, 60}));
        }
        // Rows below the last one of the document show nothing.
        for (uint32_t row_index = row_count; row_index < 30; row_index += 1) {
            CHECK(string_equals(fixture_row_mask(&fixture, row_index, selection_color, &arena), mask_expect("", &arena)));
        }
        // A caret in the cell behind the 60th would be cut by the clip but is still an instance.
        CHECK(fixture_count_color(&fixture, caret_color) >= caret_count);
        CHECK(fixture_count_color(&fixture, caret_color) <= caret_count + fixture.view.selections.count);
        checked_caret_count += caret_count;
    }
    CHECK(checked_caret_count > 300 && checked_selected_cell_count > 5000);
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

int32_t main() {
    Arena arena = arena_create(1 << 16);
    String user_directory = test_user_directory_create(&arena);

    test_selections_by_hand();
    test_selected_match();
    test_caret_at_wrapped_row_end();
    test_selections_against_model();

    test_directory_remove(user_directory);
    arena_destroy(&arena);
    return test_finish("app_editor_area_selections");
}
