#include "test_app_editor_area_fixture.h"

// Hunk details: the budget, the limits, and what the area shows while they are outstanding.

static bool instance_equals(const DrawInstance *a, const DrawInstance *b) {
    return a->x == b->x && a->y == b->y && a->width == b->width && a->height == b->height && a->atlas_x == b->atlas_x &&
           a->atlas_y == b->atlas_y && color_equals(a->color, b->color) && a->kind == b->kind;
}

static uint32_t fixture_count_emphasis(const Fixture *fixture) {
    return fixture_count_color(fixture, fixture_color(fixture, ThemeColor::DiffAddedEmphasis)) +
           fixture_count_color(fixture, fixture_color(fixture, ThemeColor::DiffRemovedEmphasis));
}

// "<prefix> <line> <word>" for lines [0, line_count); every `period`-th line has `changed_word`.
static String numbered_lines(Arena *arena, uint32_t line_count, uint32_t period, uint32_t hunk_line_count, const char *word,
                             const char *changed_word) {
    StringBuilder text = string_builder_create((uint64_t)line_count * 40 + 1, arena);
    for (uint32_t line = 0; line < line_count; line += 1) {
        string_builder_append(&text, string_literal("value "));
        string_builder_append_uint64(&text, line);
        string_builder_append(&text, string_literal(" = "));
        string_builder_append(&text, string_from_c_string(line % period < hunk_line_count ? changed_word : word));
        string_builder_append(&text, string_literal(";\n"));
    }
    ASSERT(!text.is_truncated);
    return string_builder_string(&text);
}

// With no budget every frame makes one step: a pairing or one comparison. The frames ask for
// another one while something is outstanding, and the last shows exactly what one frame with all
// the budget shows.
static void test_budget() {
    Arena arena = arena_create(8 << 20);
    Fixture fixture = {};
    // Hunks of three modified lines every ten lines: four of them in a viewport of 40 rows.
    fixture_create(&fixture, 1.0f, numbered_lines(&arena, 200, 10, 3, "alpha", "gamma"), Language::PlainText);
    fixture_set_base(&fixture, numbered_lines(&arena, 200, 10, 3, "alpha", "beta"));
    UiMetrics metrics = ui_metrics(&fixture.atlas);
    fixture.rectangle = {0.0f, 0.0f, 800.0f, 40.0f * metrics.cell_height};
    fixture.area.detail_budget_nanoseconds = 0;
    CHECK(fixture.diff.hunks.count == 20);

    uint32_t frame_count = 0;
    uint32_t previous_emphasis_count = 0;
    uint32_t previous_step_count = 0;
    while (true) {
        EditorAreaResult result = fixture_frame(&fixture);
        frame_count += 1;
        uint32_t step_count = 0;
        for (uint64_t index = 0; index < fixture.hunk_details.details.count; index += 1) {
            step_count += 1 + fixture.hunk_details.details.items[index].compared_pair_count;
        }
        uint32_t emphasis_count = fixture_count_emphasis(&fixture);
        CHECK(emphasis_count >= previous_emphasis_count);
        previous_emphasis_count = emphasis_count;
        // Whole-line backgrounds are there from the first frame on.
        CHECK(fixture_count_color(&fixture, fixture_color(&fixture, ThemeColor::DiffAddedBackground)) >= 9);
        CHECK(step_count == previous_step_count + 1);
        if (!result.needs_another_frame) break;
        previous_step_count = step_count;
        if (frame_count > 100) break;
    }
    // Four hunks in view: one pairing and three pairs each, the last step in the last frame.
    CHECK(fixture.hunk_details.details.count == 4);
    CHECK(frame_count == 4 * 4);
    // Of the fourth hunk only the first ghost row is in view.
    CHECK(previous_emphasis_count == 3 * 3 * 2 + 1);

    uint64_t instance_count = fixture.list.instances.count;
    DrawInstance *instances = arena_allocate_array<DrawInstance>(&arena, instance_count);
    memcpy(instances, fixture.list.instances.items, instance_count * sizeof(DrawInstance));
    hunk_details_destroy(&fixture.hunk_details);
    hunk_details_create(&fixture.hunk_details);
    fixture.area.detail_budget_nanoseconds = UINT64_MAX;
    EditorAreaResult result = fixture_frame(&fixture);
    CHECK(!result.needs_another_frame);
    CHECK(fixture.list.instances.count == instance_count);
    bool are_equal = fixture.list.instances.count == instance_count;
    for (uint64_t index = 0; index < instance_count && are_equal; index += 1) {
        are_equal = instance_equals(&instances[index], &fixture.list.instances.items[index]);
    }
    CHECK(are_equal);

    // New hunks: the details of the old generation are dropped.
    DocumentEdit edit = {0, 0, string_literal("first\n")};
    CHECK(document_apply_edits(&fixture.document, &edit, 1, 1));
    view_follow_document(&fixture.view, &fixture.document);
    document_diff_follow(&fixture.diff, &fixture.document);
    uint64_t generation = fixture.hunk_details.hunks_generation;
    CHECK(fixture.diff.hunks_generation != generation);
    fixture_frame(&fixture);
    CHECK(fixture.hunk_details.hunks_generation == fixture.diff.hunks_generation);
    CHECK(fixture.hunk_details.details.count == 4);
    CHECK(fixture.hunk_details.details.items[0].hunk.document_line_count == 4);
    CHECK(fixture_count_emphasis(&fixture) > 0);
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

// Past HUNK_DETAIL_LIMIT hunks and with a full arena the details start over; the hunks in view
// always have theirs.
static void test_detail_limit_and_full_arena() {
    Arena arena = arena_create(8 << 20);
    Fixture fixture = {};
    uint32_t line_count = 2 * (HUNK_DETAIL_LIMIT + 500);
    fixture_create(&fixture, 1.0f, numbered_lines(&arena, line_count, 2, 1, "alpha", "gamma"), Language::PlainText);
    fixture_set_base(&fixture, numbered_lines(&arena, line_count, 2, 1, "alpha", "beta"));
    CHECK(fixture.diff.hunks.count == HUNK_DETAIL_LIMIT + 500);
    UiMetrics metrics = ui_metrics(&fixture.atlas);
    fixture.rectangle = {0.0f, 0.0f, 800.0f, 60.0f * metrics.cell_height};
    fixture.frame_height = fixture.rectangle.height;
    Layout layout = fixture_layout(&fixture);
    bool has_dropped = false;
    uint64_t previous_count = 0;
    for (uint32_t frame = 0; frame < 300; frame += 1) {
        EditorAreaResult result = fixture_frame(&fixture);
        CHECK(!result.needs_another_frame);
        // 60 rows: 20 hunks, each a ghost row and a document row with one emphasis range.
        CHECK(fixture_count_emphasis(&fixture) == 40);
        CHECK(fixture.hunk_details.details.count <= HUNK_DETAIL_LIMIT);
        if (fixture.hunk_details.details.count < previous_count) has_dropped = true;
        previous_count = fixture.hunk_details.details.count;
        view_scroll_by(&fixture.view, &layout, 45.0f, 0.0f, fixture.geometry.viewport_row_count,
                       fixture.geometry.viewport_cell_count);
    }
    CHECK(has_dropped);
    CHECK(view_top_row(&fixture.view, &layout).line > 2 * HUNK_DETAIL_LIMIT);

    // An arena without room for one more comparison.
    uint64_t free_size = fixture.hunk_details.arena.reserved_size - fixture.hunk_details.arena.used_size;
    CHECK(arena_allocate(&fixture.hunk_details.arena, free_size - 64, 1) != nullptr);
    view_scroll_by(&fixture.view, &layout, 45.0f, 0.0f, fixture.geometry.viewport_row_count,
                   fixture.geometry.viewport_cell_count);
    EditorAreaResult result = fixture_frame(&fixture);
    CHECK(!result.needs_another_frame);
    CHECK(fixture_count_emphasis(&fixture) == 40);
    CHECK(fixture.hunk_details.details.count == 20 || fixture.hunk_details.details.count == 21);
    CHECK(fixture.hunk_details.arena.used_size < (1 << 20));
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

static String repeated_line(Arena *arena, const char *fragment, uint32_t count, const char *tail) {
    String part = string_from_c_string(fragment);
    StringBuilder text = string_builder_create(part.size * count + 64, arena);
    for (uint32_t index = 0; index < count; index += 1) string_builder_append(&text, part);
    string_builder_append(&text, string_from_c_string(tail));
    ASSERT(!text.is_truncated);
    return string_builder_string(&text);
}

// What is above a limit shows whole-line backgrounds only and asks for no further frame.
static void test_limits() {
    Arena arena = arena_create(8 << 20);
    // A hunk with one line more than is paired on the document side.
    Fixture fixture = {};
    fixture_create(&fixture, 1.0f, numbered_lines(&arena, DIFF_PAIRING_LINE_LIMIT + 1, 1, 1, "", "gamma"),
                   Language::PlainText);
    fixture_set_base(&fixture, numbered_lines(&arena, DIFF_PAIRING_LINE_LIMIT + 1, 1, 1, "", "beta"));
    CHECK(fixture.diff.hunks.count == 1 && fixture.diff.hunks.items[0].document_line_count == DIFF_PAIRING_LINE_LIMIT + 1);
    EditorAreaResult result = fixture_frame(&fixture);
    CHECK(!result.needs_another_frame);
    CHECK(fixture_count_emphasis(&fixture) == 0 && fixture.hunk_details.details.count == 0);
    // The view starts at the first row of the document, below the ghost rows of the hunk.
    CHECK(fixture_count_color(&fixture, fixture_color(&fixture, ThemeColor::DiffAddedBackground)) > 10);
    Layout hunk_layout = fixture_layout(&fixture);
    view_scroll_by(&fixture.view, &hunk_layout, -10.0f, 0.0f, fixture.geometry.viewport_row_count,
                   fixture.geometry.viewport_cell_count);
    result = fixture_frame(&fixture);
    CHECK(!result.needs_another_frame && fixture_count_emphasis(&fixture) == 0);
    CHECK(fixture_count_color(&fixture, fixture_color(&fixture, ThemeColor::DiffRemovedBackground)) == 10);
    fixture_destroy(&fixture);

    // Exactly at the limit it is paired, line by line.
    fixture_create(&fixture, 1.0f, numbered_lines(&arena, DIFF_PAIRING_LINE_LIMIT, 1, 1, "", "gamma"), Language::PlainText);
    fixture_set_base(&fixture, numbered_lines(&arena, DIFF_PAIRING_LINE_LIMIT, 1, 1, "", "beta"));
    fixture.settings.should_show_ghost_rows = false;
    result = fixture_frame(&fixture);
    CHECK(!result.needs_another_frame);
    CHECK(fixture.hunk_details.details.count == 1);
    CHECK(fixture.hunk_details.details.items[0].pair_count == DIFF_PAIRING_LINE_LIMIT);
    CHECK(fixture.hunk_details.details.items[0].compared_pair_count == DIFF_PAIRING_LINE_LIMIT);
    CHECK(fixture_count_emphasis(&fixture) == fixture.geometry.viewport_row_count + 1);
    fixture_destroy(&fixture);

    // A line at DIFF_INTRALINE_SIZE_LIMIT is compared, one a byte longer is not.
    for (uint32_t extra_size = 0; extra_size < 2; extra_size += 1) {
        uint32_t fill_count = (DIFF_INTRALINE_SIZE_LIMIT - 8) / 8 + extra_size;
        String document_text = repeated_line(&arena, "abcdefg ", fill_count, extra_size == 0 ? "gamma..." : "gamma..");
        String base_text = repeated_line(&arena, "abcdefg ", fill_count, extra_size == 0 ? "beta...." : "beta...");
        CHECK(document_text.size == DIFF_INTRALINE_SIZE_LIMIT + extra_size * 7);
        fixture_create(&fixture, 1.0f, document_text, Language::PlainText);
        fixture_set_base(&fixture, base_text);
        view_select_range(&fixture.view, &fixture.document, fixture.document.size, fixture.document.size);
        Layout layout = fixture_layout(&fixture);
        fixture_frame(&fixture);
        view_scroll_to_caret(&fixture.view, &layout, fixture.geometry.viewport_row_count,
                             fixture.geometry.viewport_cell_count);
        result = fixture_frame(&fixture);
        CHECK(!result.needs_another_frame);
        CHECK(fixture.hunk_details.details.count == 1 && fixture.hunk_details.details.items[0].pair_count == 1);
        // The line has three segments; the change is in the last one, of the ghost line too.
        CHECK(fixture_count_emphasis(&fixture) == (extra_size == 0 ? 2u : 0u));
        CHECK(fixture_count_color(&fixture, fixture_color(&fixture, ThemeColor::DiffAddedBackground)) == 3);
        fixture_destroy(&fixture);
    }

    // A pair with more ranges than HUNK_DETAIL_RANGE_LIMIT has none; one at the limit has them.
    // Only insertions get that far: diff_intraline gives up on fewer replacements.
    for (uint32_t extra_count = 0; extra_count < 2; extra_count += 1) {
        uint32_t count = HUNK_DETAIL_RANGE_LIMIT + extra_count;
        fixture_create(&fixture, 1.0f, repeated_line(&arena, "a.b.c.d+ ", count, ""), Language::PlainText);
        fixture_set_base(&fixture, repeated_line(&arena, "a.b.c.d ", count, ""));
        fixture.settings.should_wrap_lines = true;
        fixture_frame(&fixture);
        const HunkDetail *detail = &fixture.hunk_details.details.items[0];
        CHECK(fixture.hunk_details.details.count == 1 && detail->pair_count == 1 && detail->compared_pair_count == 1);
        if (detail->pair_count != 1) {
            fixture_destroy(&fixture);
            continue;
        }
        CHECK(detail->pair_diffs[0].document_range_count == (extra_count == 0 ? HUNK_DETAIL_RANGE_LIMIT : 0u));
        // The rows of the document line; its ghost rows are above the first row of the view.
        uint32_t emphasis_count = fixture_count_emphasis(&fixture);
        if (extra_count == 0) CHECK(emphasis_count == HUNK_DETAIL_RANGE_LIMIT);
        if (extra_count == 1) CHECK(emphasis_count == 0);
        fixture_destroy(&fixture);
    }
    arena_destroy(&arena);
}

// Parts the application may not have: a zero-filled HunkDetails, no HunkDetails, no base, hunks
// without a base document, and a scratch arena of any size. Nothing fails; the frame shows less.
static void test_missing_parts() {
    Arena arena = arena_create(8 << 20);
    Fixture fixture = {};
    fixture_create(&fixture, 1.0f, numbered_lines(&arena, 200, 10, 3, "alpha", "gamma"), Language::Cpp);
    fixture_set_base(&fixture, numbered_lines(&arena, 200, 10, 3, "alpha", "beta"));
    fixture.area.search_pattern = string_literal("value");
    view_select_range(&fixture.view, &fixture.document, 3, 40);
    EditorAreaResult result = fixture_frame(&fixture);
    uint32_t emphasis_count = fixture_count_emphasis(&fixture);
    uint64_t full_instance_count = fixture.list.instances.count;
    CHECK(emphasis_count > 0);

    HunkDetails zero_details = {};
    fixture.area.hunk_details = &zero_details;
    result = fixture_frame(&fixture);
    CHECK(!result.needs_another_frame && fixture_count_emphasis(&fixture) == 0);
    CHECK(fixture.list.instances.count == full_instance_count - emphasis_count);
    fixture.area.hunk_details = nullptr;
    result = fixture_frame(&fixture);
    CHECK(!result.needs_another_frame && fixture.list.instances.count == full_instance_count - emphasis_count);
    fixture.area.hunk_details = &fixture.hunk_details;

    Color removed_color = fixture_color(&fixture, ThemeColor::DiffRemovedBackground);
    fixture.area.diff_base = nullptr;
    fixture_frame(&fixture);
    CHECK(fixture_count_color(&fixture, removed_color) == 0);
    CHECK(fixture_count_color(&fixture, fixture_color(&fixture, ThemeColor::DiffAddedBackground)) > 0);
    fixture.area.diff_base = &fixture.diff_base;
    fixture.area.diff = nullptr;
    fixture_frame(&fixture);
    CHECK(fixture_count_color(&fixture, fixture_color(&fixture, ThemeColor::DiffAddedBackground)) == 0);
    fixture.area.diff = &fixture.diff;
    fixture.area.syntax_states = nullptr;
    fixture_frame(&fixture);
    CHECK(fixture.list.instances.count == full_instance_count);
    fixture.area.syntax_states = &fixture.syntax_states;

    // Scratch of every size from none to enough: the frame never fails, and from some size on it
    // is the full frame.
    Arena *full_scratch = fixture.area.scratch;
    uint64_t sizes[] = {0, 1, 100, 4096, 20000, 65536, 300000, 1 << 20, 2 << 20, 4 << 20, EDITOR_AREA_SCRATCH_SIZE};
    uint64_t previous_instance_count = 0;
    for (uint64_t size : sizes) {
        Arena small_scratch = arena_create(EDITOR_AREA_SCRATCH_SIZE);
        if (size < EDITOR_AREA_SCRATCH_SIZE) {
            CHECK(arena_allocate(&small_scratch, EDITOR_AREA_SCRATCH_SIZE - size, 1) != nullptr);
        }
        hunk_details_destroy(&fixture.hunk_details);
        hunk_details_create(&fixture.hunk_details);
        fixture.area.scratch = &small_scratch;
        result = fixture_frame(&fixture);
        CHECK(!result.needs_another_frame);
        CHECK(fixture.list.instances.count >= previous_instance_count);
        previous_instance_count = fixture.list.instances.count;
        if (size == 0) CHECK(fixture_count_glyphs(&fixture) == 0);
        if (size == EDITOR_AREA_SCRATCH_SIZE) CHECK(fixture.list.instances.count == full_instance_count);
        arena_destroy(&small_scratch);
    }
    fixture.area.scratch = full_scratch;
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

// A hunk of one base line and one document line is a pair whatever the two have in common: the
// changed word stands out when a word is shared, and nothing does when the lines share nothing.
static void test_one_line_hunks() {
    Fixture fixture = {};
    // Half of the trigrams differ, so diff_pair_lines alone pairs nothing here.
    fixture_create(&fixture, 1.0f, string_literal("first\n    amount = 0.0\nlast\n"), Language::PlainText);
    fixture_set_base(&fixture, string_literal("first\n    total = 0.0\nlast\n"));
    EditorAreaResult result = fixture_frame(&fixture);
    CHECK(!result.needs_another_frame && fixture.diff.hunks.count == 1);
    CHECK(fixture.hunk_details.details.count == 1);
    const HunkDetail *detail = &fixture.hunk_details.details.items[0];
    bool is_compared = detail->pair_count == 1 && detail->compared_pair_count == 1;
    CHECK(is_compared);
    bool has_ranges =
        is_compared && detail->pair_diffs[0].base_range_count == 1 && detail->pair_diffs[0].document_range_count == 1;
    CHECK(has_ranges);
    if (has_ranges) {
        ByteRange base_range = detail->pair_diffs[0].base_ranges[0];
        ByteRange document_range = detail->pair_diffs[0].document_ranges[0];
        CHECK(base_range.start_offset == 4 && base_range.end_offset == 9);
        CHECK(document_range.start_offset == 4 && document_range.end_offset == 10);
    }
    CHECK(fixture_count_emphasis(&fixture) == 2);
    fixture_destroy(&fixture);

    // Nothing in common: the whole-line backgrounds say it all.
    fixture_create(&fixture, 1.0f, string_literal("first\nreturn nothing\nlast\n"), Language::PlainText);
    fixture_set_base(&fixture, string_literal("first\n    x += 12;\nlast\n"));
    result = fixture_frame(&fixture);
    CHECK(!result.needs_another_frame && fixture.diff.hunks.count == 1);
    CHECK(fixture.hunk_details.details.count == 1 && fixture.hunk_details.details.items[0].compared_pair_count == 1);
    CHECK(fixture_count_emphasis(&fixture) == 0);
    CHECK(fixture_count_color(&fixture, fixture_color(&fixture, ThemeColor::DiffAddedBackground)) == 1);
    fixture_destroy(&fixture);

    // Two lines against two: only lines that resemble each other are paired, as before.
    fixture_create(&fixture, 1.0f, string_literal("first\n    amount = 0.0\nreturn nothing\nlast\n"), Language::PlainText);
    fixture_set_base(&fixture, string_literal("first\n    total = 0.0\n    x += 12;\nlast\n"));
    result = fixture_frame(&fixture);
    CHECK(!result.needs_another_frame && fixture.diff.hunks.count == 1);
    CHECK(fixture.hunk_details.details.count == 1 && fixture.hunk_details.details.items[0].pair_count == 0);
    CHECK(fixture_count_emphasis(&fixture) == 0);
    fixture_destroy(&fixture);
}

int32_t main() {
    Arena arena = arena_create(1 << 16);
    String user_directory = test_user_directory_create(&arena);

    test_budget();
    test_detail_limit_and_full_arena();
    test_limits();
    test_missing_parts();
    test_one_line_hunks();

    test_directory_remove(user_directory);
    arena_destroy(&arena);
    return test_finish("app_editor_area_details");
}
