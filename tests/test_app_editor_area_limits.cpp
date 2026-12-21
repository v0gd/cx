#include "test_app_editor_area_fixture.h"

// Pathological input, one test each. Every frame is timed and printed; the numbers of the
// optimized build are the ones that count. What the tests check is that a frame draws a bounded
// number of instances whatever the document holds, and that no frame takes anywhere near the time
// a walk over the document would take in the slowest configuration.

constexpr uint64_t FRAME_NANOSECONDS_LIMIT = 500ull * 1000 * 1000;

// `unit` repeated to exactly `size` bytes.
static String repeated_text(Arena *arena, String unit, uint64_t size) {
    uint8_t *bytes = arena_allocate(arena, size, 1);
    ASSERT(bytes != nullptr && unit.size > 0);
    uint64_t filled_size = minimum(unit.size, size);
    memcpy(bytes, unit.data, filled_size);
    while (filled_size < size) {
        uint64_t copy_size = minimum(filled_size, size - filled_size);
        memcpy(bytes + filled_size, bytes, copy_size);
        filled_size += copy_size;
    }
    return {bytes, size};
}

// Draws `frame_count` frames and returns the median time of editor_area_update in microseconds.
static uint64_t fixture_measure(Fixture *fixture, uint32_t frame_count) {
    uint64_t times[64];
    ASSERT(frame_count > 0 && frame_count <= 64);
    for (uint32_t frame = 0; frame < frame_count; frame += 1) {
        fixture_frame(fixture);
        uint64_t time = fixture->update_nanoseconds;
        uint32_t index = frame;
        while (index > 0 && times[index - 1] > time) {
            times[index] = times[index - 1];
            index -= 1;
        }
        times[index] = time;
    }
    return times[frame_count / 2] / 1000;
}

// Times the frame as the view stands and checks what holds for every frame of every document.
static void check_frame(Fixture *fixture, const char *name) {
    EditorAreaResult result = fixture_frame(fixture);
    uint64_t first_microseconds = fixture->update_nanoseconds / 1000;
    for (uint32_t frame = 0; frame < 8 && result.needs_another_frame; frame += 1) result = fixture_frame(fixture);
    uint64_t microseconds = fixture_measure(fixture, 9);
    printf("  %-58s %6llu us (first frame %llu us), %llu instances\n", name, microseconds, first_microseconds,
           fixture->list.instances.count);
    CHECK(fixture->update_nanoseconds < FRAME_NANOSECONDS_LIMIT && first_microseconds * 1000 < FRAME_NANOSECONDS_LIMIT);
    // Per cell at most a glyph and a few rectangles, per row a few more, whatever the document.
    uint64_t row_count = fixture->geometry.viewport_row_count + 2;
    uint64_t cell_count = fixture->geometry.viewport_cell_count + 2;
    CHECK(fixture->list.instances.count <= row_count * (4 * cell_count + 32) + EDITOR_AREA_SCROLLBAR_MARK_LIMIT + 16);
    CHECK(fixture->list.batches.count <= 4);
}

static void fixture_scroll_to_fraction(Fixture *fixture, double fraction) {
    fixture_frame(fixture);
    Layout layout = fixture_layout(fixture);
    view_scroll_to_fraction(&fixture->view, &layout, fraction, fixture->geometry.viewport_row_count);
}

static const char CODE_UNIT[] =
    "int value_0123 = compute(alpha, \"beta\") + 42; /* note */ if (value_0123 > 7) { return; } ";

static void test_one_huge_line() {
    printf("one line of 256 MB\n");
    uint64_t size = 256ull << 20;
    Arena arena = arena_create(size + (1 << 20));
    String text = repeated_text(&arena, string_literal(CODE_UNIT), size);
    Fixture fixture = {};
    fixture_create_unlexed(&fixture, 1.0f, text, Language::Cpp);
    CHECK(document_line_count(&fixture.document) == 1);
    check_frame(&fixture, "not wrapped, at the start");
    CHECK(fixture_count_glyphs(&fixture) > 100);
    fixture.view.scroll.first_cell = 8000.0f;
    check_frame(&fixture, "not wrapped, 8000 cells to the right");
    fixture.view.scroll.first_cell = 0.0f;
    fixture_scroll_to_fraction(&fixture, 0.5);
    check_frame(&fixture, "not wrapped, at the middle");
    Layout layout = fixture_layout(&fixture);
    CHECK(view_top_row(&fixture.view, &layout).segment > 10000);
    view_select_range(&fixture.view, &fixture.document, size, size);
    view_scroll_to_caret(&fixture.view, &layout, fixture.geometry.viewport_row_count, fixture.geometry.viewport_cell_count);
    check_frame(&fixture, "not wrapped, caret at the end");
    CHECK(fixture_count_color(&fixture, fixture_color(&fixture, ThemeColor::Caret)) == 1);

    fixture.settings.should_wrap_lines = true;
    view_select_range(&fixture.view, &fixture.document, 0, 0);
    fixture_scroll_to_fraction(&fixture, 0.0);
    check_frame(&fixture, "wrapped, at the start");
    CHECK(fixture_count_glyphs(&fixture) > 3000);
    fixture_scroll_to_fraction(&fixture, 0.5);
    check_frame(&fixture, "wrapped, at the middle");
    CHECK(fixture_count_glyphs(&fixture) > 3000);
    layout = fixture_layout(&fixture);
    view_select_range(&fixture.view, &fixture.document, size, size);
    view_scroll_to_caret(&fixture.view, &layout, fixture.geometry.viewport_row_count, fixture.geometry.viewport_cell_count);
    check_frame(&fixture, "wrapped, caret at the end");
    CHECK(fixture_count_color(&fixture, fixture_color(&fixture, ThemeColor::Caret)) == 1);
    // A selection over all of it and a search in it cost what is visible of them.
    view_select_range(&fixture.view, &fixture.document, 0, size);
    fixture.area.search_pattern = string_literal("compute");
    check_frame(&fixture, "wrapped, at the end, all selected, with a search");
    CHECK(fixture_count_color(&fixture, fixture_color(&fixture, ThemeColor::SearchMatchBackground)) > 20);
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

static void test_ten_million_lines() {
    printf("ten million short lines\n");
    uint64_t line_count = 10ull * 1000 * 1000;
    Arena arena = arena_create(line_count * 4 + (1 << 20));
    String text = repeated_text(&arena, string_literal("ab;\n"), line_count * 4);
    Fixture fixture = {};
    fixture_create_unlexed(&fixture, 1.0f, text, Language::Cpp);
    check_frame(&fixture, "at the start");
    CHECK(fixture.geometry.line_number_cell_count == 8);
    Color number_color = fixture_color(&fixture, ThemeColor::LineNumber);
    float cell_width = fixture.ui.metrics.cell_width;
    double fractions[] = {0.5, 1.0};
    for (double fraction : fractions) {
        fixture_scroll_to_fraction(&fixture, fraction);
        check_frame(&fixture, fraction == 0.5 ? "at the middle" : "at the end");
        Layout layout = fixture_layout(&fixture);
        uint64_t top_line = view_top_row(&fixture.view, &layout).line;
        CHECK(fraction == 0.5 ? (top_line > 4900000 && top_line < 5100000) : top_line > line_count - 100);
        // The number of the first row, digit by digit, right-aligned in front of the empty cell.
        uint8_t digits[20];
        uint32_t digit_count = 0;
        for (uint64_t number = top_line + 1; number > 0; number /= 10) {
            digits[digit_count] = (uint8_t)('0' + number % 10);
            digit_count += 1;
        }
        float y = fixture.geometry.viewport.y -
                  floorf(fixture.view.scroll.top_row_fraction * fixture.ui.metrics.cell_height + 0.5f);
        for (uint32_t digit = 0; digit < digit_count; digit += 1) {
            float x = fixture.geometry.gutter.x + (float)(1 + 8 - 1 - digit) * cell_width;
            CHECK(fixture_has_glyph(&fixture, x, y, {&digits[digit], 1}, 1, FontStyle::Regular, number_color));
        }
        CHECK(fixture_has_glyph(&fixture, fixture_cell_x(&fixture, 0), y, string_literal("a"), 1, FontStyle::Regular,
                                fixture_color(&fixture, ThemeColor::Text)));
    }
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

// Hunks installed as a compute job would install them, without running one.
static void fixture_set_hunks(Fixture *fixture, String base_text, const DiffHunk *hunks, uint64_t hunk_count) {
    CHECK(diff_base_create(&fixture->diff_base, base_text, nullptr) == DiffBaseResult::Ok);
    document_diff_create(&fixture->diff);
    hunk_details_create(&fixture->hunk_details);
    document_diff_set_base(&fixture->diff, &fixture->document, DiffBaseKind::Present);
    CHECK(document_diff_set_hunks(&fixture->diff, &fixture->document, hunks, hunk_count, fixture->document.change_sequence));
    fixture->has_diff = true;
    fixture->area.diff_base = &fixture->diff_base;
    fixture->area.diff = &fixture->diff;
    fixture->area.hunk_details = &fixture->hunk_details;
}

static void test_million_hunks() {
    printf("a million hunks\n");
    uint64_t hunk_count = DOCUMENT_DIFF_HUNK_LIMIT;
    Arena arena = arena_create(128 << 20);
    // Every second line is modified.
    String text = repeated_text(&arena, string_literal("value = 2;\nsame\n"), hunk_count * 16);
    String base_text = repeated_text(&arena, string_literal("value = 1;\nsame\n"), hunk_count * 16);
    DiffHunk *hunks = arena_allocate_array<DiffHunk>(&arena, hunk_count);
    for (uint64_t index = 0; index < hunk_count; index += 1) hunks[index] = {2 * index, 1, 2 * index, 1};
    Fixture fixture = {};
    fixture_create_unlexed(&fixture, 1.0f, text, Language::Cpp);
    fixture_set_hunks(&fixture, base_text, hunks, hunk_count);
    CHECK(fixture.diff.hunks.count == hunk_count);
    double fractions[] = {0.0, 0.5, 1.0};
    const char *names[] = {"at the start", "at the middle", "at the end"};
    Rectangle track = {};
    for (uint32_t index = 0; index < 3; index += 1) {
        fixture_scroll_to_fraction(&fixture, fractions[index]);
        check_frame(&fixture, names[index]);
        track = fixture.geometry.scrollbar;
        uint32_t mark_count = 0;
        for (uint64_t instance_index = 0; instance_index < fixture.list.instances.count; instance_index += 1) {
            const DrawInstance *instance = &fixture.list.instances.items[instance_index];
            if (instance->kind == DrawKind::Rectangle && instance->x == track.x + floorf(track.width / 2.0f))
                mark_count += 1;
        }
        // One mark per pixel row of the track at most.
        CHECK(mark_count > 100 && mark_count <= (uint32_t)track.height && mark_count <= EDITOR_AREA_SCROLLBAR_MARK_LIMIT);
        uint32_t row_count = fixture.geometry.viewport_row_count;
        if (index < 2) {
            CHECK(fixture_count_color(&fixture, fixture_color(&fixture, ThemeColor::DiffAddedBackground)) >= row_count / 3);
            CHECK(fixture_count_color(&fixture, fixture_color(&fixture, ThemeColor::DiffAddedEmphasis)) >= row_count / 3);
        }
        CHECK(fixture.hunk_details.details.count <= row_count);
    }
    fixture.settings.should_show_ghost_rows = false;
    fixture_scroll_to_fraction(&fixture, 0.7);
    check_frame(&fixture, "without ghost rows, at 70 %");
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

static void test_ten_thousand_carets() {
    printf("10000 carets in view\n");
    Arena arena = arena_create(4 << 20);
    StringBuilder text = string_builder_create(1 << 17, &arena);
    for (uint32_t line = 0; line < 200; line += 1) {
        for (uint32_t index = 0; index < 18; index += 1) string_builder_append(&text, string_literal("abcdefghi "));
        string_builder_append_byte(&text, '\n');
    }
    Fixture fixture = {};
    fixture_create(&fixture, 1.0f, string_builder_string(&text), Language::Cpp);
    UiMetrics metrics = ui_metrics(&fixture.atlas);
    fixture.frame_width = 200.0f * metrics.cell_width;
    fixture.frame_height = 60.0f * metrics.cell_height;
    fixture.rectangle = {0.0f, 0.0f, fixture.frame_width, fixture.frame_height};
    view_select_range(&fixture.view, &fixture.document, 0, 0);
    for (uint32_t index = 1; index < VIEW_SELECTION_LIMIT; index += 1) {
        CHECK(view_add_selection(&fixture.view, &fixture.document, index, index) == ViewResult::Ok);
    }
    CHECK(fixture.view.selections.count == VIEW_SELECTION_LIMIT);
    check_frame(&fixture, "10000 carets");
    CHECK(fixture_count_color(&fixture, fixture_color(&fixture, ThemeColor::Caret)) == VIEW_SELECTION_LIMIT);
    // As 5000 selections of one cell with a caret each.
    view_select_range(&fixture.view, &fixture.document, 0, 1);
    for (uint32_t index = 1; index < VIEW_SELECTION_LIMIT / 2; index += 1) {
        CHECK(view_add_selection(&fixture.view, &fixture.document, 2 * index, 2 * index + 1) == ViewResult::Ok);
    }
    check_frame(&fixture, "5000 selections of one cell");
    CHECK(fixture_count_color(&fixture, fixture_color(&fixture, ThemeColor::SelectionBackground)) ==
          VIEW_SELECTION_LIMIT / 2);
    // Scrolled so that none of them is in view.
    Layout layout = fixture_layout(&fixture);
    view_scroll_by(&fixture.view, &layout, 60.0f, 0.0f, fixture.geometry.viewport_row_count,
                   fixture.geometry.viewport_cell_count);
    check_frame(&fixture, "10000 carets above the viewport");
    CHECK(fixture_count_color(&fixture, fixture_color(&fixture, ThemeColor::Caret)) == 0);
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

static void test_row_of_wide_clusters() {
    printf("a row of two-cell clusters as long as a segment, scrolled far right\n");
    Arena arena = arena_create(4 << 20);
    // A control code is one byte and two cells: a row cannot hold more cells than that. Of 8192
    // of them the first row has SEGMENT_STRIDE, which is where the second segment starts.
    String text = repeated_text(&arena, string_literal("\x01"), SEGMENT_SIZE_LIMIT);
    Fixture fixture = {};
    fixture_create(&fixture, 1.0f, text, Language::Cpp);
    fixture_frame(&fixture);
    Layout layout = fixture_layout(&fixture);
    RowIterator iterator;
    row_iterator_set(&iterator, &layout, {});
    CHECK(iterator.row.end_offset == SEGMENT_STRIDE);
    fixture.view.scroll.first_cell = 16000.0f;
    check_frame(&fixture, "8192 escapes, first cell 16000");
    Color escape_color = fixture_color(&fixture, ThemeColor::EscapeText);
    CHECK(fixture_has_text(&fixture, 0, 0, "0101", FontStyle::Regular, escape_color));
    CHECK(fixture_count_glyphs(&fixture) == 2 * minimum<uint32_t>((fixture.geometry.viewport_cell_count + 2) / 2, 192) + 1);
    fixture.view.scroll.first_cell = (float)(2 * SEGMENT_STRIDE - 1);
    check_frame(&fixture, "8192 escapes, the last cell of the row");
    CHECK(fixture_has_text(&fixture, 0, 0, "1", FontStyle::Regular, escape_color) && fixture_count_glyphs(&fixture) == 2);
    fixture.view.scroll.first_cell = (float)VIEW_FIRST_CELL_LIMIT;
    check_frame(&fixture, "8192 escapes, first cell at the limit");
    CHECK(fixture_count_glyphs(&fixture) == 1);
    fixture_destroy(&fixture);

    // 2730 clusters of three bytes: the widest row that text can make.
    text = repeated_text(&arena, string_literal("\xE6\xBC\xA2"), 3 * (SEGMENT_SIZE_LIMIT / 3));
    fixture_create(&fixture, 1.0f, text, Language::Cpp);
    fixture.view.scroll.first_cell = 5001.0f;
    check_frame(&fixture, "2730 wide clusters, first cell 5001");
    // The cluster at cells 5000 and 5001 is cut by the left edge.
    CHECK(fixture_has_glyph(&fixture, fixture_cell_x(&fixture, 0) - fixture.ui.metrics.cell_width,
                            fixture_row_y(&fixture, 0), string_literal("\xE6\xBC\xA2"), 2, FontStyle::Regular,
                            fixture_color(&fixture, ThemeColor::Text)));
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

static void test_long_visible_lines() {
    printf("every visible line 64 KB long\n");
    Arena arena = arena_create(16 << 20);
    uint64_t line_size = SYNTAX_LINE_SIZE_LIMIT;
    uint8_t *bytes = arena_allocate(&arena, 100 * line_size, 1);
    String line = repeated_text(&arena, string_literal(CODE_UNIT), line_size - 1);
    for (uint32_t index = 0; index < 100; index += 1) {
        memcpy(bytes + index * line_size, line.data, line_size - 1);
        bytes[index * line_size + line_size - 1] = '\n';
    }
    Fixture fixture = {};
    fixture_create(&fixture, 1.0f, {bytes, 100 * line_size}, Language::Cpp);
    check_frame(&fixture, "not wrapped, at the start");
    fixture.view.scroll.first_cell = 8100.0f;
    check_frame(&fixture, "not wrapped, 8100 cells to the right");
    CHECK(fixture_count_glyphs(&fixture) > 500);
    fixture_scroll_to_fraction(&fixture, 0.5);
    check_frame(&fixture, "not wrapped, at the middle, 8100 cells to the right");
    fixture.settings.should_wrap_lines = true;
    fixture.view.scroll.first_cell = 0.0f;
    fixture_scroll_to_fraction(&fixture, 0.505);
    check_frame(&fixture, "wrapped, inside a line");
    // Token colors reach to the end of such a line.
    CHECK(fixture_count_color(&fixture, fixture.theme.token_colors[(uint32_t)TokenKind::Keyword]) == 0);
    uint32_t keyword_glyph_count = 0;
    for (uint64_t index = 0; index < fixture.list.instances.count; index += 1) {
        const DrawInstance *instance = &fixture.list.instances.items[index];
        if (instance->kind != DrawKind::Rectangle &&
            color_equals(instance->color, fixture.theme.token_colors[(uint32_t)TokenKind::Keyword])) {
            keyword_glyph_count += 1;
        }
    }
    CHECK(keyword_glyph_count > 100);
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

// 256 lines on both sides, every line of `line_size` bytes and every pair alike but for two words.
static void check_hunk_at_limits(uint32_t line_size, const char *name) {
    Arena arena = arena_create(32 << 20);
    uint32_t line_count = DIFF_PAIRING_LINE_LIMIT;
    uint8_t *document_bytes = arena_allocate(&arena, (uint64_t)line_count * line_size, 1);
    uint8_t *base_bytes = arena_allocate(&arena, (uint64_t)line_count * line_size, 1);
    String filler = repeated_text(&arena, string_literal("word other more "), line_size);
    for (uint32_t line = 0; line < line_count; line += 1) {
        uint8_t *document_line = document_bytes + (uint64_t)line * line_size;
        uint8_t *base_line = base_bytes + (uint64_t)line * line_size;
        memcpy(document_line, filler.data, line_size);
        // Each line has its own start, so that the pairing has something to tell lines apart by.
        document_line[0] = (uint8_t)('a' + line % 26);
        document_line[1] = (uint8_t)('a' + line / 26);
        document_line[line_size - 1] = '\n';
        memcpy(base_line, document_line, line_size);
        memcpy(base_line + 64, "CHANGED", 7);
        memcpy(base_line + line_size - 100, "CHANGED", 7);
    }
    Fixture fixture = {};
    fixture_create(&fixture, 1.0f, {document_bytes, (uint64_t)line_count * line_size}, Language::PlainText);
    fixture_set_base(&fixture, {base_bytes, (uint64_t)line_count * line_size});
    CHECK(fixture.diff.hunks.count == 1 && fixture.diff.hunks.items[0].document_line_count == line_count);
    fixture.settings.should_wrap_lines = true;

    // Without any budget a frame makes one step: the first one is the pairing.
    fixture.area.detail_budget_nanoseconds = 0;
    EditorAreaResult first_result = fixture_frame(&fixture);
    CHECK(first_result.needs_another_frame && fixture.hunk_details.details.count == 1);
    CHECK(fixture.hunk_details.details.items[0].compared_pair_count == 0);
    uint64_t pairing_microseconds = fixture.update_nanoseconds / 1000;
    fixture_frame(&fixture);
    CHECK(fixture.hunk_details.details.items[0].compared_pair_count == 1);
    printf("  %s: the frame that pairs %llu us, the frame that compares one pair %llu us\n", name, pairing_microseconds,
           fixture.update_nanoseconds / 1000);

    // With a budget of a millisecond: frames until nothing is outstanding.
    fixture.area.detail_budget_nanoseconds = 1000 * 1000;
    uint32_t frame_count = 0;
    uint64_t longest_nanoseconds = 0;
    while (frame_count < 100000) {
        EditorAreaResult result = fixture_frame(&fixture);
        frame_count += 1;
        longest_nanoseconds = maximum(longest_nanoseconds, fixture.update_nanoseconds);
        if (!result.needs_another_frame) break;
    }
    const HunkDetail *detail = &fixture.hunk_details.details.items[0];
    CHECK(fixture.hunk_details.details.count == 1 && detail->pair_count == line_count);
    CHECK(detail->compared_pair_count == line_count);
    CHECK(longest_nanoseconds < FRAME_NANOSECONDS_LIMIT);
    printf("  %s: budget 1 ms: %u frames, the longest %llu us\n", name, frame_count, longest_nanoseconds / 1000);

    hunk_details_destroy(&fixture.hunk_details);
    hunk_details_create(&fixture.hunk_details);
    fixture.area.detail_budget_nanoseconds = UINT64_MAX;
    EditorAreaResult result = fixture_frame(&fixture);
    CHECK(!result.needs_another_frame);
    printf("  %s: no budget: all details in one frame of %llu us\n", name, fixture.update_nanoseconds / 1000);
    check_frame(&fixture, name);
    if (line_size <= DIFF_INTRALINE_SIZE_LIMIT) {
        CHECK(fixture_count_color(&fixture, fixture_color(&fixture, ThemeColor::DiffAddedEmphasis)) > 0);
    }
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

static void test_hunk_at_pairing_limits() {
    printf("a hunk at the pairing limits in view\n");
    check_hunk_at_limits(DIFF_PAIRING_LINE_SIZE_LIMIT, "256 x 256 lines of 512 bytes");
    check_hunk_at_limits(DIFF_INTRALINE_SIZE_LIMIT, "256 x 256 lines of 16 KB");
}

static void test_ordinary_frames() {
    printf("ordinary source code, 60 rows of 120 cells\n");
    Arena arena = arena_create(16 << 20);
    String sample = string_literal(CPP_SAMPLE);
    String text = repeated_text(&arena, sample, sample.size * 200);
    // The base lacks a line of every copy of the sample and has another one changed.
    StringBuilder base_text = string_builder_create(text.size + 200 * 64, &arena);
    for (uint32_t copy = 0; copy < 200; copy += 1) {
        uint64_t line_start = 0;
        uint32_t line = 0;
        for (uint64_t offset = 0; offset < sample.size; offset += 1) {
            if (sample.data[offset] != '\n') continue;
            String content = {sample.data + line_start, offset + 1 - line_start};
            if (line == 11) {
                string_builder_append(&base_text, string_literal("    uint64_t total = 0;\n    // removed line\n"));
            } else if (line != 5) {
                string_builder_append(&base_text, content);
            }
            line_start = offset + 1;
            line += 1;
        }
    }
    Fixture fixture = {};
    fixture_create(&fixture, 2.0f, text, Language::Cpp);
    UiMetrics metrics = ui_metrics(&fixture.atlas);
    fixture.frame_width = 130.0f * metrics.cell_width;
    fixture.frame_height = 60.0f * metrics.cell_height;
    fixture.rectangle = {0.0f, 0.0f, fixture.frame_width, fixture.frame_height};
    fixture_scroll_to_fraction(&fixture, 0.4);
    fixture_frame(&fixture);
    CHECK(fixture.geometry.viewport_row_count == 60 && fixture.geometry.viewport_cell_count >= 120);
    check_frame(&fixture, "plain");
    view_select_range(&fixture.view, &fixture.document, text.size * 2 / 5, text.size * 2 / 5 + 300);
    fixture.area.search_pattern = string_literal("count");
    check_frame(&fixture, "with a selection and a search");
    fixture.area.search_pattern = {};
    fixture_set_base(&fixture, string_builder_string(&base_text));
    CHECK(fixture.diff.hunks.count == 400);
    fixture_scroll_to_fraction(&fixture, 0.4);
    check_frame(&fixture, "with a diff in view");
    CHECK(fixture_count_color(&fixture, fixture_color(&fixture, ThemeColor::DiffRemovedBackground)) >= 4);
    fixture.area.diff = nullptr;
    fixture.area.diff_base = nullptr;
    fixture.area.hunk_details = nullptr;
    fixture.settings.should_wrap_lines = true;
    fixture.rectangle.width = 50.0f * metrics.cell_width;
    fixture_scroll_to_fraction(&fixture, 0.4);
    check_frame(&fixture, "with soft wrap at 44 cells");
    fixture.area.diff = &fixture.diff;
    fixture.area.diff_base = &fixture.diff_base;
    fixture.area.hunk_details = &fixture.hunk_details;
    check_frame(&fixture, "with soft wrap and the diff");
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

int32_t main() {
    Arena arena = arena_create(1 << 16);
    String user_directory = test_user_directory_create(&arena);

    test_ordinary_frames();
    test_one_huge_line();
    test_ten_million_lines();
    test_million_hunks();
    test_ten_thousand_carets();
    test_row_of_wide_clusters();
    test_long_visible_lines();
    test_hunk_at_pairing_limits();

    test_directory_remove(user_directory);
    arena_destroy(&arena);
    return test_finish("app_editor_area_limits");
}
