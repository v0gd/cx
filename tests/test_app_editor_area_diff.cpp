#include "test_app_editor_area_fixture.h"

// Hunks in the editor area: whole-line backgrounds, ghost rows, gutter markers, scrollbar marks,
// and the emphasis that the hunk details provide.

static Rectangle row_rectangle(const Fixture *fixture, uint32_t row) {
    return {fixture->geometry.viewport.x, fixture_row_y(fixture, row), fixture->geometry.viewport.width,
            fixture->ui.metrics.cell_height};
}

static Rectangle marker_rectangle(const Fixture *fixture, uint32_t row) {
    return {fixture->geometry.gutter.x, fixture_row_y(fixture, row), floorf(fixture->ui.metrics.cell_width / 2.0f),
            fixture->ui.metrics.cell_height};
}

static const char HAND_BASE[] = "keep 1\nold a\nold b\nkeep 2\nvalue = compute(alpha, beta);\nkeep 3\nkeep 4\n";
static const char HAND_DOCUMENT[] = "keep 1\nkeep 2\nvalue = compute(alpha, gamma);\nkeep 3\nnew x\nnew y\nkeep 4\n";

static void test_hunks_by_hand() {
    Fixture fixture = {};
    Arena arena = arena_create(1 << 20);
    fixture_create(&fixture, 1.0f, string_literal(HAND_DOCUMENT), Language::PlainText);
    fixture_set_base(&fixture, string_literal(HAND_BASE));
    CHECK(fixture.diff.hunks.count == 3);
    view_select_range(&fixture.view, &fixture.document, 0, 0);
    EditorAreaResult result = fixture_frame(&fixture);
    CHECK(!result.needs_another_frame);
    Color added_color = fixture_color(&fixture, ThemeColor::DiffAddedBackground);
    Color removed_color = fixture_color(&fixture, ThemeColor::DiffRemovedBackground);
    Color added_emphasis = fixture_color(&fixture, ThemeColor::DiffAddedEmphasis);
    Color removed_emphasis = fixture_color(&fixture, ThemeColor::DiffRemovedEmphasis);
    Color added_marker = fixture_color(&fixture, ThemeColor::DiffAddedMarker);
    Color modified_marker = fixture_color(&fixture, ThemeColor::DiffModifiedMarker);
    Color removed_marker = fixture_color(&fixture, ThemeColor::DiffRemovedMarker);
    Color text_color = fixture_color(&fixture, ThemeColor::Text);
    Color number_color = fixture_color(&fixture, ThemeColor::LineNumber);
    UiMetrics metrics = fixture.ui.metrics;

    // Rows: keep 1 | old a | old b | keep 2 | value..beta | value..gamma | keep 3 | new x | new y | keep 4 | (empty)
    const char *row_texts[] = {
        "keep 1", "old a", "old b", "keep 2", "value = compute(alpha, beta);", "value = compute(alpha, gamma);",
        "keep 3", "new x", "new y", "keep 4"};
    for (uint32_t row = 0; row < 10; row += 1) {
        CHECK(fixture_has_text(&fixture, row, 0, row_texts[row], FontStyle::Regular, text_color));
        bool is_ghost = row == 1 || row == 2 || row == 4;
        bool is_added = row == 5 || row == 7 || row == 8;
        CHECK(fixture_count_rectangles(&fixture, row_rectangle(&fixture, row), removed_color) == (is_ghost ? 1u : 0u));
        CHECK(fixture_count_rectangles(&fixture, row_rectangle(&fixture, row), added_color) == (is_added ? 1u : 0u));
        CHECK(fixture_count_rectangles(&fixture, marker_rectangle(&fixture, row), removed_marker) == (is_ghost ? 1u : 0u));
        CHECK(fixture_count_rectangles(&fixture, marker_rectangle(&fixture, row), modified_marker) == (row == 5 ? 1u : 0u));
        CHECK(fixture_count_rectangles(&fixture, marker_rectangle(&fixture, row), added_marker) ==
              (row == 7 || row == 8 ? 1u : 0u));
    }
    CHECK(fixture_count_color(&fixture, removed_color) == 3 && fixture_count_color(&fixture, added_color) == 3);
    // Line numbers count document lines: ghost rows have none.
    float number_x = fixture.geometry.gutter.x + 3.0f * metrics.cell_width;
    CHECK(fixture_has_glyph(&fixture, number_x, fixture_row_y(&fixture, 3), string_literal("2"), 1, FontStyle::Regular,
                            number_color));
    CHECK(fixture_has_glyph(&fixture, number_x, fixture_row_y(&fixture, 5), string_literal("3"), 1, FontStyle::Regular,
                            number_color));
    CHECK(fixture_has_glyph(&fixture, number_x, fixture_row_y(&fixture, 9), string_literal("7"), 1, FontStyle::Regular,
                            number_color));
    for (uint32_t row = 0; row < 11; row += 1) {
        bool is_ghost = row == 1 || row == 2 || row == 4;
        uint32_t number_glyph_count = 0;
        for (uint64_t index = 0; index < fixture.list.instances.count; index += 1) {
            const DrawInstance *instance = &fixture.list.instances.items[index];
            if (instance->kind != DrawKind::Rectangle && instance->x < fixture.geometry.viewport.x &&
                instance->y >= fixture_row_y(&fixture, row) && instance->y < fixture_row_y(&fixture, row + 1)) {
                number_glyph_count += 1;
            }
        }
        CHECK(number_glyph_count == (is_ghost ? 0u : 1u));
    }

    // The pair of the modified line: "beta" became "gamma", cells 23 to 26 and 23 to 27.
    CHECK(string_equals(fixture_row_mask(&fixture, 4, removed_emphasis, &arena),
                        mask_expect(".......................####", &arena)));
    CHECK(string_equals(fixture_row_mask(&fixture, 5, added_emphasis, &arena),
                        mask_expect(".......................#####", &arena)));
    CHECK(fixture_count_color(&fixture, removed_emphasis) == 1 && fixture_count_color(&fixture, added_emphasis) == 1);

    // The scrollbar: one mark per hunk in the color of its marker, on the right half of the track.
    Rectangle track = fixture.geometry.scrollbar;
    float mark_x = track.x + floorf(track.width / 2.0f);
    uint32_t mark_count = 0;
    Color mark_colors[3] = {};
    float mark_tops[3] = {};
    for (uint64_t index = 0; index < fixture.list.instances.count; index += 1) {
        const DrawInstance *instance = &fixture.list.instances.items[index];
        if (instance->kind != DrawKind::Rectangle || instance->x != mark_x) continue;
        CHECK(instance->x + instance->width == track.x + track.width);
        CHECK(instance->y >= track.y && instance->y + instance->height <= track.y + track.height);
        CHECK(instance->height >= 2.0f * metrics.border);
        if (mark_count < 3) {
            mark_colors[mark_count] = instance->color;
            mark_tops[mark_count] = instance->y;
        }
        mark_count += 1;
    }
    CHECK(mark_count == 3);
    CHECK(color_equals(mark_colors[0], removed_marker) && color_equals(mark_colors[1], modified_marker) &&
          color_equals(mark_colors[2], added_marker));
    // 8 document lines: the hunks stand at lines 1, 2 and 4. Nothing scrolls, so the track stands
    // for one viewport, of which the lines take the part in front of its middle row.
    uint32_t row_count = fixture.geometry.viewport_row_count;
    double line_height = (double)track.height * (double)(row_count / 2 + 1) / (double)row_count / 8.0;
    CHECK(mark_tops[0] == track.y + (float)floor(line_height * 1.0 + 0.5));
    CHECK(mark_tops[1] == track.y + (float)floor(line_height * 2.0 + 0.5));
    CHECK(mark_tops[2] == track.y + (float)floor(line_height * 4.0 + 0.5));

    // The main caret in the modified line: the hunk background stays, there is no current line.
    view_select_range(&fixture.view, &fixture.document, 20, 20);
    fixture_frame(&fixture);
    CHECK(fixture_count_color(&fixture, fixture_color(&fixture, ThemeColor::CurrentLineBackground)) == 0);
    CHECK(fixture_count_rectangles(&fixture, row_rectangle(&fixture, 5), added_color) == 1);
    view_select_range(&fixture.view, &fixture.document, 0, 0);

    // Without ghost rows: the document lines only. The removed lines are a short bar between the
    // rows they were between; the modified line keeps marker, background and emphasis.
    fixture.settings.should_show_ghost_rows = false;
    fixture_frame(&fixture);
    const char *document_texts[] = {"keep 1", "keep 2", "value = compute(alpha, gamma);", "keep 3", "new x",
                                    "new y",  "keep 4"};
    for (uint32_t row = 0; row < 7; row += 1) {
        CHECK(fixture_has_text(&fixture, row, 0, document_texts[row], FontStyle::Regular, text_color));
        bool is_added = row == 2 || row == 4 || row == 5;
        CHECK(fixture_count_rectangles(&fixture, row_rectangle(&fixture, row), added_color) == (is_added ? 1u : 0u));
        CHECK(fixture_count_rectangles(&fixture, marker_rectangle(&fixture, row), modified_marker) == (row == 2 ? 1u : 0u));
        CHECK(fixture_count_rectangles(&fixture, marker_rectangle(&fixture, row), added_marker) ==
              (row == 4 || row == 5 ? 1u : 0u));
    }
    CHECK(fixture_count_color(&fixture, removed_color) == 0 && fixture_count_color(&fixture, removed_emphasis) == 0);
    Rectangle bar = {fixture.geometry.gutter.x, fixture_row_y(&fixture, 1) - metrics.border, metrics.cell_width,
                     2.0f * metrics.border};
    CHECK(fixture_count_rectangles(&fixture, bar, removed_marker) == 1);
    // The bar and the mark on the scrollbar.
    CHECK(fixture_count_color(&fixture, removed_marker) == 2);
    CHECK(string_equals(fixture_row_mask(&fixture, 2, added_emphasis, &arena),
                        mask_expect(".......................#####", &arena)));
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

// Lines removed at the end of the document: ghost rows above the empty last line, or a bar above it.
static void test_lines_removed_at_the_end() {
    Fixture fixture = {};
    fixture_create(&fixture, 1.0f, string_literal("a\nb\n"), Language::PlainText);
    fixture_set_base(&fixture, string_literal("a\nb\nc\nd\n"));
    CHECK(fixture.diff.hunks.count == 1 && fixture.diff.hunks.items[0].document_first_line == 2);
    fixture_frame(&fixture);
    Color removed_color = fixture_color(&fixture, ThemeColor::DiffRemovedBackground);
    Color removed_marker = fixture_color(&fixture, ThemeColor::DiffRemovedMarker);
    Color text_color = fixture_color(&fixture, ThemeColor::Text);
    CHECK(fixture_has_text(&fixture, 1, 0, "b", FontStyle::Regular, text_color));
    CHECK(fixture_has_text(&fixture, 2, 0, "c", FontStyle::Regular, text_color));
    CHECK(fixture_has_text(&fixture, 3, 0, "d", FontStyle::Regular, text_color));
    CHECK(fixture_count_rectangles(&fixture, row_rectangle(&fixture, 2), removed_color) == 1);
    CHECK(fixture_count_rectangles(&fixture, row_rectangle(&fixture, 3), removed_color) == 1);
    CHECK(fixture_count_rectangles(&fixture, marker_rectangle(&fixture, 3), removed_marker) == 1);
    CHECK(fixture_count_color(&fixture, removed_color) == 2);

    fixture.settings.should_show_ghost_rows = false;
    fixture_frame(&fixture);
    CHECK(fixture_count_color(&fixture, removed_color) == 0);
    CHECK(!fixture_has_text(&fixture, 2, 0, "c", FontStyle::Regular, text_color));
    UiMetrics metrics = fixture.ui.metrics;
    Rectangle bar = {fixture.geometry.gutter.x, fixture_row_y(&fixture, 2) - metrics.border, metrics.cell_width,
                     2.0f * metrics.border};
    CHECK(fixture_count_rectangles(&fixture, bar, removed_marker) == 1);
    fixture_destroy(&fixture);
}

// One row of the picture at the end of a file: 'd' a document line outside the hunks, 'a' one of a
// hunk without base lines, 'm' one of a hunk with both, 'g' a ghost row.
struct EndRow {
    char kind;
    const char *text;
    bool has_no_newline_words;
};

constexpr uint32_t END_ROW_CAPACITY = 6;

struct EndCase {
    const char *base_text;
    const char *document_text;
    uint32_t hunk_count;
    DiffHunk hunks[2];
    uint32_t row_count;
    EndRow rows[END_ROW_CAPACITY];
};

// Every pair of ends, written out by hand from the lines git counts.
static const EndCase END_CASES[] = {
    // Both end with a newline, or both without: the empty last line and an equal last line are unmarked.
    {"one\ntwo\n", "one\ntwo\n", 0, {}, 3, {{'d', "one", false}, {'d', "two", false}, {'d', "", false}}},
    {"one\ntwo", "one\ntwo", 0, {}, 2, {{'d', "one", false}, {'d', "two", false}}},
    // Text typed behind the final newline.
    {"one\ntwo\n",
     "one\ntwo\nthree",
     1,
     {{2, 0, 2, 1}},
     3,
     {{'d', "one", false}, {'d', "two", false}, {'a', "three", true}}},
    {"one\ntwo\n",
     "one\ntwo\nthree\n",
     1,
     {{2, 0, 2, 1}},
     4,
     {{'d', "one", false}, {'d', "two", false}, {'a', "three", false}, {'d', "", false}}},
    // The final newline removed, and added.
    {"one\ntwo\n", "one\ntwo", 1, {{1, 1, 1, 1}}, 3, {{'d', "one", false}, {'g', "two", false}, {'m', "two", true}}},
    {"one\ntwo",
     "one\ntwo\n",
     1,
     {{1, 1, 1, 1}},
     4,
     {{'d', "one", false}, {'g', "two", true}, {'m', "two", false}, {'d', "", false}}},
    // The last line modified, with every pair of ends.
    {"one\ntwo\n",
     "one\nTWO\n",
     1,
     {{1, 1, 1, 1}},
     4,
     {{'d', "one", false}, {'g', "two", false}, {'m', "TWO", false}, {'d', "", false}}},
    {"one\ntwo", "one\nTWO", 1, {{1, 1, 1, 1}}, 3, {{'d', "one", false}, {'g', "two", true}, {'m', "TWO", true}}},
    {"one\ntwo\n", "one\nTWO", 1, {{1, 1, 1, 1}}, 3, {{'d', "one", false}, {'g', "two", false}, {'m', "TWO", true}}},
    {"one\ntwo",
     "one\nTWO\n",
     1,
     {{1, 1, 1, 1}},
     4,
     {{'d', "one", false}, {'g', "two", true}, {'m', "TWO", false}, {'d', "", false}}},
    // The last line removed.
    {"one\ntwo\n", "one\n", 1, {{1, 1, 1, 0}}, 3, {{'d', "one", false}, {'g', "two", false}, {'d', "", false}}},
    {"one\ntwo", "one\n", 1, {{1, 1, 1, 0}}, 3, {{'d', "one", false}, {'g', "two", true}, {'d', "", false}}},
    {"one\ntwo\n", "one", 1, {{0, 2, 0, 1}}, 3, {{'g', "one", false}, {'g', "two", false}, {'m', "one", true}}},
    {"one\ntwo", "one", 1, {{0, 2, 0, 1}}, 3, {{'g', "one", false}, {'g', "two", true}, {'m', "one", true}}},
    // The last line added behind a line without a newline.
    {"one", "one\ntwo", 1, {{0, 1, 0, 2}}, 3, {{'g', "one", true}, {'m', "one", false}, {'m', "two", true}}},
    {"one",
     "one\ntwo\n",
     1,
     {{0, 1, 0, 2}},
     4,
     {{'g', "one", true}, {'m', "one", false}, {'m', "two", false}, {'d', "", false}}},
    // An empty file on either side.
    {"", "", 0, {}, 1, {{'d', "", false}}},
    {"", "one", 1, {{0, 0, 0, 1}}, 1, {{'a', "one", true}}},
    {"", "one\n", 1, {{0, 0, 0, 1}}, 2, {{'a', "one", false}, {'d', "", false}}},
    {"one", "", 1, {{0, 1, 0, 0}}, 2, {{'g', "one", true}, {'d', "", false}}},
    {"one\n", "", 1, {{0, 1, 0, 0}}, 2, {{'g', "one", false}, {'d', "", false}}},
    // Newlines only: a newline more is an added empty line, a newline less a removed one.
    {"\n\n", "\n\n\n", 1, {{2, 0, 2, 1}}, 4, {{'d', "", false}, {'d', "", false}, {'a', "", false}, {'d', "", false}}},
    {"\n\n", "\n", 1, {{1, 1, 1, 0}}, 3, {{'d', "", false}, {'g', "", false}, {'d', "", false}}},
    {"", "\n", 1, {{0, 0, 0, 1}}, 2, {{'a', "", false}, {'d', "", false}}},
    // "\r\n" ends a line as "\n" does; without the final one the line lacks its newline.
    {"one\r\ntwo\r\n", "one\r\ntwo", 1, {{1, 1, 1, 1}}, 3, {{'d', "one", false}, {'g', "two", false}, {'m', "two", true}}},
    {"one\r\ntwo",
     "one\r\ntwo\r\n",
     1,
     {{1, 1, 1, 1}},
     4,
     {{'d', "one", false}, {'g', "two", true}, {'m', "two", false}, {'d', "", false}}},
    {"one\r\ntwo\r\n",
     "one\r\ntwo\r\nthree",
     1,
     {{2, 0, 2, 1}},
     3,
     {{'d', "one", false}, {'d', "two", false}, {'a', "three", true}}},
    {"one\r\ntwo\r\n", "one\r\n", 1, {{1, 1, 1, 0}}, 3, {{'d', "one", false}, {'g', "two", false}, {'d', "", false}}},
};

static uint32_t count_rectangles_at_x(const Fixture *fixture, float x, Color color) {
    uint32_t count = 0;
    for (uint64_t index = 0; index < fixture->list.instances.count; index += 1) {
        const DrawInstance *instance = &fixture->list.instances.items[index];
        if (instance->kind == DrawKind::Rectangle && instance->x == x && color_equals(instance->color, color)) count += 1;
    }
    return count;
}

// What the editor area draws for one case: backgrounds, markers in the gutter and on the scrollbar,
// the words behind a last line without a newline, and nothing of all that anywhere else.
static void check_end_case(const EndCase *end_case, float scale, bool should_show_ghost_rows) {
    Fixture fixture = {};
    Arena arena = arena_create(1 << 20);
    fixture_create(&fixture, scale, string_from_c_string(end_case->document_text), Language::PlainText);
    fixture_set_base(&fixture, string_from_c_string(end_case->base_text));
    fixture.settings.should_show_ghost_rows = should_show_ghost_rows;
    bool are_hunks_expected = fixture.diff.hunks.count == end_case->hunk_count;
    for (uint32_t index = 0; are_hunks_expected && index < end_case->hunk_count; index += 1) {
        are_hunks_expected = memcmp(&fixture.diff.hunks.items[index], &end_case->hunks[index], sizeof(DiffHunk)) == 0;
    }
    CHECK(are_hunks_expected);
    // Ghost rows of a hunk at the first line stand above the row a view starts at.
    Layout layout = fixture_layout(&fixture);
    view_scroll_by(&fixture.view, &layout, -(float)END_ROW_CAPACITY, 0.0f, fixture.geometry.viewport_row_count,
                   fixture.geometry.viewport_cell_count);
    fixture_frame(&fixture);
    Color added_color = fixture_color(&fixture, ThemeColor::DiffAddedBackground);
    Color removed_color = fixture_color(&fixture, ThemeColor::DiffRemovedBackground);
    Color marker_colors[3] = {fixture_color(&fixture, ThemeColor::DiffAddedMarker),
                              fixture_color(&fixture, ThemeColor::DiffModifiedMarker),
                              fixture_color(&fixture, ThemeColor::DiffRemovedMarker)};
    Color text_color = fixture_color(&fixture, ThemeColor::Text);
    Color escape_color = fixture_color(&fixture, ThemeColor::EscapeText);
    Color escape_background = fixture_color(&fixture, ThemeColor::EscapeBackground);
    float gutter_x = fixture.geometry.gutter.x;
    UiMetrics metrics = fixture.ui.metrics;

    uint32_t row = 0;
    uint32_t marker_counts[3] = {};
    uint32_t added_row_count = 0;
    uint32_t removed_row_count = 0;
    uint32_t words_row_count = 0;
    bool is_picture_expected = true;
    for (uint32_t index = 0; index < end_case->row_count; index += 1) {
        const EndRow *expected = &end_case->rows[index];
        bool is_ghost = expected->kind == 'g';
        if (is_ghost && !should_show_ghost_rows) continue;
        bool is_added = expected->kind == 'a' || expected->kind == 'm';
        uint32_t marker = expected->kind == 'a' ? 0 : expected->kind == 'm' ? 1 : is_ghost ? 2 : 3;
        uint32_t text_cell_count = (uint32_t)strlen(expected->text);
        is_picture_expected &= fixture_has_text(&fixture, row, 0, expected->text, FontStyle::Regular, text_color);
        is_picture_expected &=
            fixture_count_rectangles(&fixture, row_rectangle(&fixture, row), added_color) == (is_added ? 1u : 0u);
        is_picture_expected &=
            fixture_count_rectangles(&fixture, row_rectangle(&fixture, row), removed_color) == (is_ghost ? 1u : 0u);
        for (uint32_t color = 0; color < 3; color += 1) {
            is_picture_expected &= fixture_count_rectangles(&fixture, marker_rectangle(&fixture, row),
                                                            marker_colors[color]) == (color == marker ? 1u : 0u);
        }
        // The words stand one cell behind the text, so the cell of a caret at the end stays free.
        char mask[MASK_CELL_COUNT + 1] = {};
        for (uint32_t cell = 0; cell < text_cell_count + 11; cell += 1) {
            mask[cell] = expected->has_no_newline_words && cell > text_cell_count ? '#' : '.';
        }
        is_picture_expected &=
            string_equals(fixture_row_mask(&fixture, row, escape_background, &arena), mask_expect(mask, &arena));
        if (expected->has_no_newline_words) {
            is_picture_expected &=
                fixture_has_text(&fixture, row, text_cell_count + 1, "no newline", FontStyle::Regular, escape_color);
            words_row_count += 1;
        }
        if (marker < 3) marker_counts[marker] += 1;
        added_row_count += is_added ? 1 : 0;
        removed_row_count += is_ghost ? 1 : 0;
        row += 1;
    }
    // Nothing besides: no background, marker or word on a row the case does not name.
    is_picture_expected &= fixture_count_color(&fixture, added_color) == added_row_count;
    is_picture_expected &= fixture_count_color(&fixture, removed_color) == removed_row_count;
    is_picture_expected &= fixture_count_color(&fixture, escape_background) == words_row_count;
    uint32_t escape_glyph_count = 0;
    for (uint64_t index = 0; index < fixture.list.instances.count; index += 1) {
        const DrawInstance *instance = &fixture.list.instances.items[index];
        if (instance->kind != DrawKind::Rectangle && color_equals(instance->color, escape_color)) escape_glyph_count += 1;
    }
    is_picture_expected &= escape_glyph_count == words_row_count * 9;

    // Lines removed while ghost rows are hidden: a bar above the line the hunk stands at.
    uint32_t mark_counts[3] = {};
    for (uint32_t index = 0; index < end_case->hunk_count; index += 1) {
        const DiffHunk *hunk = &end_case->hunks[index];
        mark_counts[hunk->base_line_count == 0 ? 0 : hunk->document_line_count == 0 ? 2 : 1] += 1;
        if (hunk->document_line_count > 0 || should_show_ghost_rows) continue;
        // Above the first row the gutter cuts the upper half of the bar off.
        bool is_first_row = hunk->document_first_line == 0;
        Rectangle bar = {
            gutter_x, fixture_row_y(&fixture, (uint32_t)hunk->document_first_line) - (is_first_row ? 0.0f : metrics.border),
            metrics.cell_width, (is_first_row ? 1.0f : 2.0f) * metrics.border};
        is_picture_expected &= fixture_count_rectangles(&fixture, bar, marker_colors[2]) == 1;
        marker_counts[2] += 1;
    }
    // One mark per hunk on the right half of the scrollbar track.
    Rectangle track = fixture.geometry.scrollbar;
    float mark_x = track.x + floorf(track.width / 2.0f);
    for (uint32_t color = 0; color < 3; color += 1) {
        is_picture_expected &= count_rectangles_at_x(&fixture, gutter_x, marker_colors[color]) == marker_counts[color];
        is_picture_expected &= count_rectangles_at_x(&fixture, mark_x, marker_colors[color]) == mark_counts[color];
        is_picture_expected &=
            fixture_count_color(&fixture, marker_colors[color]) == marker_counts[color] + mark_counts[color];
    }
    CHECK(is_picture_expected);
    if (!is_picture_expected || !are_hunks_expected) {
        printf("  end case %u (scale %.0f, ghost rows %s)\n", (uint32_t)(end_case - END_CASES), (double)scale,
               should_show_ghost_rows ? "shown" : "hidden");
    }
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

static void test_file_ends() {
    for (uint32_t index = 0; index < sizeof(END_CASES) / sizeof(END_CASES[0]); index += 1) {
        check_end_case(&END_CASES[index], 1.0f, true);
        check_end_case(&END_CASES[index], 1.0f, false);
        check_end_case(&END_CASES[index], 2.0f, true);
    }
}

// The words behind a last line without a newline scroll with the line and are cut off by the
// viewport; no caret goes to them, and a selection does not cover them.
static void test_no_newline_words_are_no_text() {
    Fixture fixture = {};
    Arena arena = arena_create(1 << 20);
    fixture_create(&fixture, 1.0f, string_literal("one\ntwo\nthree"), Language::PlainText);
    fixture_set_base(&fixture, string_literal("one\ntwo\n"));
    Color escape_background = fixture_color(&fixture, ThemeColor::EscapeBackground);
    Color selection_color = fixture_color(&fixture, ThemeColor::SelectionBackground);
    view_select_range(&fixture.view, &fixture.document, 0, fixture.document.size);
    fixture_frame(&fixture);
    CHECK(string_equals(fixture_row_mask(&fixture, 2, selection_color, &arena), mask_expect("#####", &arena)));
    CHECK(string_equals(fixture_row_mask(&fixture, 2, escape_background, &arena), mask_expect("......##########", &arena)));
    ViewOptions options = {};
    view_select_range(&fixture.view, &fixture.document, fixture.document.size, fixture.document.size);
    Layout layout = fixture_layout(&fixture);
    view_execute_command(&fixture.view, &fixture.document, &layout, &options, ViewCommand::MoveRight, false, 10);
    view_execute_command(&fixture.view, &fixture.document, &layout, &options, ViewCommand::MoveLineEnd, false, 10);
    CHECK(fixture.view.selections.count == 1 && fixture.view.selections.items[0].caret_offset == fixture.document.size);
    EditorAreaResult result = fixture_frame(&fixture);
    CHECK(result.main_caret_rectangle.x == fixture_cell_x(&fixture, 5));

    // In a viewport of eight cells the words begin in sight and end outside: every instance is
    // inside the clip of the viewport (fixture_frame checks that), and wrapped rows keep them.
    fixture.rectangle.width = fixture.geometry.viewport.x + 8.0f * fixture.ui.metrics.cell_width +
                              (fixture.rectangle.width - fixture.geometry.viewport.x - fixture.geometry.viewport.width);
    fixture_frame(&fixture);
    CHECK(fixture.geometry.viewport_cell_count == 8);
    CHECK(fixture_count_color(&fixture, escape_background) == 1);
    fixture.settings.should_wrap_lines = true;
    fixture_frame(&fixture);
    CHECK(fixture_count_color(&fixture, escape_background) == 1);
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

// A file that is not in the base: every line is added, there is no base document.
static void test_absent_base() {
    Fixture fixture = {};
    fixture_create(&fixture, 1.0f, string_literal("one\ntwo\nthree"), Language::PlainText);
    document_diff_create(&fixture.diff);
    hunk_details_create(&fixture.hunk_details);
    document_diff_set_base(&fixture.diff, &fixture.document, DiffBaseKind::Absent, 0);
    fixture.area.diff = &fixture.diff;
    fixture.area.hunk_details = &fixture.hunk_details;
    EditorAreaResult result = fixture_frame(&fixture);
    CHECK(!result.needs_another_frame);
    Color added_color = fixture_color(&fixture, ThemeColor::DiffAddedBackground);
    Color added_marker = fixture_color(&fixture, ThemeColor::DiffAddedMarker);
    for (uint32_t row = 0; row < 3; row += 1) {
        CHECK(fixture_count_rectangles(&fixture, row_rectangle(&fixture, row), added_color) == 1);
        CHECK(fixture_count_rectangles(&fixture, marker_rectangle(&fixture, row), added_marker) == 1);
    }
    CHECK(fixture_count_color(&fixture, added_color) == 3);
    CHECK(fixture.hunk_details.details.count == 0);
    hunk_details_destroy(&fixture.hunk_details);
    document_diff_destroy(&fixture.diff);
    fixture.area.diff = nullptr;
    fixture.area.hunk_details = nullptr;
    fixture_destroy(&fixture);
}

// An edit below a hunk with ghost rows removes the last lines of the document. In the frame before
// follow has run the hunk reaches behind the last line: the area draws without hunks, and with
// them again once the diff has followed.
static void test_frame_before_follow() {
    Fixture fixture = {};
    fixture_create(&fixture, 1.0f, string_literal("one\ntwo\nthree\nfour\nfive\nsix"), Language::PlainText);
    fixture_set_base(&fixture, string_literal("one\ntwo\nthree\nfour\nfive\nremoved a\nremoved b\nsix"));
    Color removed_color = fixture_color(&fixture, ThemeColor::DiffRemovedBackground);
    fixture_frame(&fixture);
    CHECK(fixture_count_color(&fixture, removed_color) == 2);
    CHECK(fixture.hunk_details.details.count == 0);

    DocumentEdit edit = {document_line_range(&fixture.document, 2).start_offset, 0, {}};
    edit.removed_size = fixture.document.size - edit.offset;
    CHECK(document_apply_edits(&fixture.document, &edit, 1, 1));
    view_follow_document(&fixture.view, &fixture.document);
    EditorAreaResult result = fixture_frame(&fixture);
    CHECK(!result.needs_another_frame);
    CHECK(fixture_count_color(&fixture, removed_color) == 0);
    CHECK(fixture_count_color(&fixture, fixture_color(&fixture, ThemeColor::DiffRemovedMarker)) == 0);
    CHECK(fixture_has_text(&fixture, 1, 0, "two", FontStyle::Regular, fixture_color(&fixture, ThemeColor::Text)));

    document_diff_follow(&fixture.diff, &fixture.document);
    fixture_frame(&fixture);
    CHECK(fixture_count_color(&fixture, removed_color) > 0);
    fixture_destroy(&fixture);
}

// A range that covers part of a cluster emphasizes the whole cluster, over all of its cells.
static void test_emphasis_of_wide_clusters() {
    Fixture fixture = {};
    Arena arena = arena_create(1 << 20);
    // Changed: the second wide cluster, and the combining mark of the last cluster but one.
    fixture_create(&fixture, 1.0f,
                   string_literal("keep\nx\t\xE6\xBC\xA2\xE8\xAA\x9E = e\xCC\x80; // the same tail on both sides\nkeep"),
                   Language::PlainText);
    fixture_set_base(&fixture,
                     string_literal("keep\nx\t\xE6\xBC\xA2\xE5\xAD\x97 = e\xCC\x81; // the same tail on both sides\nkeep"));
    fixture.settings.tab_width = 4;
    CHECK(fixture.diff.hunks.count == 1);
    fixture_frame(&fixture);
    // x at cell 0, the tab character up to cell 4, the wide clusters at 4 and 6, the letter at 11.
    Color added_emphasis = fixture_color(&fixture, ThemeColor::DiffAddedEmphasis);
    Color removed_emphasis = fixture_color(&fixture, ThemeColor::DiffRemovedEmphasis);
    CHECK(string_equals(fixture_row_mask(&fixture, 1, removed_emphasis, &arena), mask_expect("......##...#", &arena)));
    CHECK(string_equals(fixture_row_mask(&fixture, 2, added_emphasis, &arena), mask_expect("......##...#", &arena)));
    // Scrolled by seven cells the second wide cluster is cut by the left edge: its second cell
    // is the first of the viewport.
    fixture.view.scroll.first_cell = 7.0f;
    fixture_frame(&fixture);
    CHECK(string_equals(fixture_row_mask(&fixture, 2, added_emphasis, &arena), mask_expect("#...#", &arena)));
    CHECK(string_equals(fixture_row_mask(&fixture, 1, removed_emphasis, &arena), mask_expect("#...#", &arena)));
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

int32_t main() {
    Arena arena = arena_create(1 << 16);
    String user_directory = test_user_directory_create(&arena);

    test_hunks_by_hand();
    test_lines_removed_at_the_end();
    test_file_ends();
    test_no_newline_words_are_no_text();
    test_absent_base();
    test_frame_before_follow();
    test_emphasis_of_wide_clusters();

    test_directory_remove(user_directory);
    arena_destroy(&arena);
    return test_finish("app_editor_area_diff");
}
