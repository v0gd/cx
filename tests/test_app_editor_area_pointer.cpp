#include "test_app_editor_area_fixture.h"

// The pointer against a model of the rows on screen: a press places the caret at the cluster
// boundary nearest to the pointer in the row that is drawn there, and what it selects is what
// view_press_pointer and view_move_pointer select for that row and cell. A drag held outside the
// viewport scrolls by the time between frames, sideways too.

static PlatformEvent pointer_event(PlatformEventKind kind, float x, float y, uint8_t modifiers, uint8_t press_count) {
    PlatformEvent event = {};
    event.kind = kind;
    event.button = PointerButton::Left;
    event.x = x;
    event.y = y;
    event.modifiers = modifiers;
    event.press_count = press_count;
    return event;
}

static void append_text(StringBuilder *builder, const char *text) {
    string_builder_append(builder, {(const uint8_t *)text, strlen(text)});
}

// Lines with clusters of every width, with the lines from `first_removed_line` to
// `last_removed_line` left out and `tail_line_count` numbered lines at the end.
static String mixed_text(Arena *arena, uint32_t first_removed_line, uint32_t last_removed_line, uint32_t tail_line_count) {
    const char *lines[] = {
        "plain words in a row, and a number 12345",
        "\tindented\twith\ttab characters\tof several widths",
        "",
        "wide \xE6\xBC\xA2\xE5\xAD\x97 and \xF0\x9F\x98\x80 and e\xCC\x81 combined",
        "control \x01\x02 and invalid \xFF\xFE bytes \xC3",
        ("a long line that reaches far beyond the right edge of the viewport, with words, words, words, words, "
         "words, words, words, words, words, words, words, words, words, words and an end"),
        "x",
        "between the hunks",
        "second to last of the head\r",
        "last of the head",
    };
    StringBuilder builder = string_builder_create(4096 + (uint64_t)tail_line_count * 32, arena);
    for (uint32_t line = 0; line < 10; line += 1) {
        if (line >= first_removed_line && line <= last_removed_line) continue;
        append_text(&builder, lines[line]);
        string_builder_append(&builder, string_literal("\n"));
    }
    for (uint32_t line = 0; line < tail_line_count; line += 1) {
        append_text(&builder, "tail line ");
        string_builder_append_uint64(&builder, line);
        append_text(&builder, line % 7 == 3 ? "\r\n" : "\n");
    }
    ASSERT(!builder.is_truncated);
    return string_builder_string(&builder);
}

// What the model expects of the pixel (x, y): the row drawn there and the horizontal position in
// cells from the start of that row.
struct PointerPlace {
    RowPosition position;
    float cell;
    Row target_row;         // the document row a press there acts on
    float row_y;            // the top of the row drawn there
};

static PointerPlace model_place_at_pixel(Fixture *fixture, const Layout *layout, float x, float y) {
    const UiMetrics *metrics = &fixture->ui.metrics;
    Rectangle viewport = fixture->geometry.viewport;
    const ScrollPosition *scroll = &fixture->view.scroll;
    float top_y = viewport.y - floorf(scroll->top_row_fraction * metrics->cell_height + 0.5f);
    RowIterator iterator;
    row_iterator_set(&iterator, layout, view_top_row(&fixture->view, layout));
    float row_y = top_y;
    // The rows that are drawn end with the viewport or with the document.
    while (y >= row_y + metrics->cell_height && row_y + metrics->cell_height < viewport.y + viewport.height) {
        if (!row_iterator_next(&iterator)) break;
        row_y += metrics->cell_height;
    }
    PointerPlace place = {};
    place.position = iterator.row.position;
    place.row_y = row_y;
    double scroll_x =
        layout->wrap_cell_count == 0 ? floor((double)scroll->first_cell * (double)metrics->cell_width + 0.5) : 0.0;
    place.cell = (float)(((double)x - (double)viewport.x + scroll_x) / (double)metrics->cell_width);
    // A ghost row stands for the first document row below it, or the last one of the document.
    bool has_row = true;
    while (iterator.row.position.is_ghost && has_row) has_row = row_iterator_next(&iterator);
    while (iterator.row.position.is_ghost) row_iterator_previous(&iterator);
    place.target_row = iterator.row;
    return place;
}

// The offset of the cluster boundary of `row` nearest to `cell`, the later one of two equally near,
// and the cell of that boundary.
static uint64_t model_offset_at_cell(const Layout *layout, const Row *row, float cell, uint32_t *boundary_cell) {
    uint8_t buffer[SEGMENT_SIZE_LIMIT];
    String text = layout_row_text(layout, row, buffer);
    uint32_t offset = 0;
    uint32_t cluster_cell = 0;
    uint32_t best_offset = 0;
    uint32_t best_cell = 0;
    while (offset < text.size) {
        Cluster cluster = cluster_next(text.data + offset, text.size - offset);
        cluster_cell += layout_cluster_cell_count(layout, cluster, cluster_cell);
        offset += cluster.size;
        if (fabsf(cell - (float)cluster_cell) <= fabsf(cell - (float)best_cell)) {
            best_offset = offset;
            best_cell = cluster_cell;
        }
    }
    *boundary_cell = best_cell;
    return row->start_offset + best_offset;
}

static bool views_have_equal_selections(const View *a, const View *b) {
    if (a->selections.count != b->selections.count || a->main_selection_index != b->main_selection_index) return false;
    for (uint64_t index = 0; index < a->selections.count; index += 1) {
        const Selection *left = &a->selections.items[index];
        const Selection *right = &b->selections.items[index];
        if (left->anchor_offset != right->anchor_offset || left->caret_offset != right->caret_offset) return false;
        if (left->is_caret_at_row_end != right->is_caret_at_row_end) return false;
    }
    return true;
}

static void create_mixed_fixture(Fixture *fixture, Arena *arena, uint32_t tail_line_count) {
    fixture_create(fixture, 1.0f, mixed_text(arena, 3, 4, tail_line_count), Language::PlainText);
    // Lines removed in the middle; with a tail of other lines, lines removed at the end too.
    fixture_set_base(fixture, mixed_text(arena, 7, 7, tail_line_count + 5));
    UiMetrics metrics = ui_metrics(&fixture->atlas);
    fixture->rectangle = {40.0f, 30.0f, 61.5f * metrics.cell_width, 18.0f * metrics.cell_height};
    fixture->settings.tab_width = 4;
}

// A single press without modifiers at (x, y), and its release; the frame before it showed the
// view as it is. The caret is at the boundary the model expects and is drawn there in the next frame.
static void check_press(Fixture *fixture, float x, float y) {
    Layout layout = fixture_layout(fixture);
    PointerPlace place = model_place_at_pixel(fixture, &layout, x, y);
    uint32_t boundary_cell = 0;
    uint64_t expected_offset = model_offset_at_cell(&layout, &place.target_row, place.cell, &boundary_cell);
    PlatformEvent press = pointer_event(PlatformEventKind::PointerPress, x, y, 0, 1);
    EditorAreaResult result = fixture_frame_with_events(fixture, &press, 1);
    CHECK(result.was_pressed && !result.did_scroll && !result.needs_another_frame);
    PlatformEvent release = pointer_event(PlatformEventKind::PointerRelease, x, y, 0, 0);
    result = fixture_frame_with_events(fixture, &release, 1);
    CHECK(fixture->view.selections.count == 1);
    const Selection *selection = &fixture->view.selections.items[0];
    CHECK(selection->anchor_offset == expected_offset && selection->caret_offset == expected_offset);
    if (place.position.is_ghost) return;

    // The caret is drawn in the row that was pressed, at the boundary.
    const UiMetrics *metrics = &fixture->ui.metrics;
    Rectangle viewport = fixture->geometry.viewport;
    double scroll_x = layout.wrap_cell_count == 0
                          ? floor((double)fixture->view.scroll.first_cell * (double)metrics->cell_width + 0.5)
                          : 0.0;
    float caret_x = viewport.x + (float)((double)boundary_cell * (double)metrics->cell_width - scroll_x);
    Rectangle caret = result.main_caret_rectangle;
    bool is_in_viewport = caret_x >= viewport.x && caret_x < viewport.x + viewport.width &&
                          place.row_y + metrics->cell_height > viewport.y && place.row_y < viewport.y + viewport.height;
    if (is_in_viewport) {
        // Cut to the viewport like everything that is drawn.
        float caret_y = maximum(place.row_y, viewport.y);
        float caret_bottom = minimum(place.row_y + metrics->cell_height, viewport.y + viewport.height);
        CHECK(fabsf(caret.x - caret_x) <= 1.0f && caret.y == caret_y && caret.height == caret_bottom - caret_y);
    } else {
        CHECK(caret.width == 0.0f && caret.height == 0.0f);
    }
}

static void test_presses_at_every_cell() {
    Arena arena = arena_create(1 << 20);
    for (uint32_t configuration = 0; configuration < 6; configuration += 1) {
        Fixture fixture = {};
        create_mixed_fixture(&fixture, &arena, configuration == 5 ? 0 : 30);
        fixture.settings.should_wrap_lines = configuration == 1 || configuration == 4;
        fixture.settings.should_show_ghost_rows = configuration != 2;
        fixture_frame(&fixture);
        Layout layout = fixture_layout(&fixture);
        uint32_t row_count = fixture.geometry.viewport_row_count;
        uint32_t cell_count = fixture.geometry.viewport_cell_count;
        if (configuration == 3) view_scroll_by(&fixture.view, &layout, 2.4f, 7.3f, row_count, cell_count);
        if (configuration == 4) view_scroll_by(&fixture.view, &layout, 5.7f, 0.0f, row_count, cell_count);
        fixture_frame(&fixture);
        UiMetrics metrics = fixture.ui.metrics;
        Rectangle viewport = fixture.geometry.viewport;
        // Every half cell of every row, at another part of the cell in each configuration and at
        // the upper edge, the middle and the lower edge of the row in turn.
        float first_x = viewport.x + 0.25f + (float)configuration * 0.19f * metrics.cell_width;
        uint32_t press_index = 0;
        for (float row_y = viewport.y; row_y < viewport.y + viewport.height; row_y += metrics.cell_height) {
            for (float x = first_x; x < viewport.x + viewport.width; x += metrics.cell_width / 2.0f) {
                float y = row_y + 0.5f + (float)(press_index % 3) * 0.45f * metrics.cell_height;
                if (y < viewport.y + viewport.height) check_press(&fixture, x, y);
                press_index += 1;
            }
        }
        fixture_destroy(&fixture);
    }
    arena_destroy(&arena);
}

// Random presses with every press count and modifier, in the viewport and in the gutter, each
// followed by moves with the button held: the selections are those of a second view that gets
// view_press_pointer and view_move_pointer with the row and cell the model expects.
static void test_presses_and_drags_against_view(uint64_t seed) {
    Arena arena = arena_create(1 << 20);
    Fixture fixture = {};
    create_mixed_fixture(&fixture, &arena, 30);
    View twin = {};
    view_create(&twin);
    view_follow_document(&twin, &fixture.document);
    fixture_frame(&fixture);
    Rectangle viewport = fixture.geometry.viewport;
    Rectangle gutter = fixture.geometry.gutter;
    for (uint32_t step = 0; step < 1500; step += 1) {
        if (step % 100 == 0) {
            fixture.settings.should_wrap_lines = (step / 100) % 3 == 1;
            fixture.settings.should_show_ghost_rows = (step / 100) % 4 != 3;
        }
        Layout layout = fixture_layout(&fixture);
        if (random_next(&seed) % 4 == 0) {
            float row_delta = (float)(int32_t)(random_next(&seed) % 2001 - 1000) / 100.0f;
            float cell_delta = (float)(int32_t)(random_next(&seed) % 2001 - 1000) / 50.0f;
            view_scroll_by(&fixture.view, &layout, row_delta, cell_delta, fixture.geometry.viewport_row_count,
                           fixture.geometry.viewport_cell_count);
        }
        fixture_frame(&fixture);

        bool is_in_gutter = random_next(&seed) % 6 == 0;
        float x = is_in_gutter ? gutter.x + (float)(random_next(&seed) % 1000) / 1000.0f * gutter.width
                               : viewport.x + (float)(random_next(&seed) % 1000) / 1000.0f * viewport.width;
        float y = viewport.y + (float)(random_next(&seed) % 1000) / 1000.0f * viewport.height;
        uint8_t press_count = (uint8_t)(1 + random_next(&seed) % 3);
        uint32_t modifier_choice = (uint32_t)(random_next(&seed) % 5);
        uint8_t modifiers = modifier_choice == 3 ? MODIFIER_SHIFT : modifier_choice == 4 ? MODIFIER_OPTION : 0;
        PointerPlace place = model_place_at_pixel(&fixture, &layout, x, y);
        view_press_pointer(&twin, &fixture.document, &layout, place.position, is_in_gutter ? 0.0f : place.cell,
                           is_in_gutter ? 3 : press_count, modifiers == MODIFIER_SHIFT, modifiers == MODIFIER_OPTION);
        PlatformEvent press = pointer_event(PlatformEventKind::PointerPress, x, y, modifiers, press_count);
        EditorAreaResult result = fixture_frame_with_events(&fixture, &press, 1);
        CHECK(result.was_pressed && views_have_equal_selections(&fixture.view, &twin));

        // Moves inside the viewport, where nothing scrolls.
        uint32_t move_count = (uint32_t)(random_next(&seed) % 3);
        for (uint32_t move_index = 0; move_index < move_count; move_index += 1) {
            x = viewport.x + (float)(random_next(&seed) % 1000) / 1000.0f * viewport.width;
            y = viewport.y + (float)(random_next(&seed) % 1000) / 1000.0f * viewport.height;
            place = model_place_at_pixel(&fixture, &layout, x, y);
            view_move_pointer(&twin, &fixture.document, &layout, place.position, place.cell);
            PlatformEvent move = pointer_event(PlatformEventKind::PointerMove, x, y, modifiers, 0);
            result = fixture_frame_with_events(&fixture, &move, 1);
            CHECK(!result.did_scroll && !result.needs_another_frame);
            CHECK(views_have_equal_selections(&fixture.view, &twin));
        }
        PlatformEvent release = pointer_event(PlatformEventKind::PointerRelease, x, y, modifiers, 0);
        fixture_frame_with_events(&fixture, &release, 1);
        CHECK(views_have_equal_selections(&fixture.view, &twin));
        // Without the button a move selects nothing.
        PlatformEvent move = pointer_event(PlatformEventKind::PointerMove, viewport.x + 3.0f, viewport.y + 3.0f, 0, 0);
        fixture_frame_with_events(&fixture, &move, 1);
        CHECK(views_have_equal_selections(&fixture.view, &twin));
    }
    view_destroy(&twin);
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

// The rows a view is scrolled down from its first row, for a layout of one row per line.
static double scrolled_row_count(Fixture *fixture) {
    Layout layout = fixture_layout(fixture);
    return (double)view_top_row(&fixture->view, &layout).line + (double)fixture->view.scroll.top_row_fraction;
}

// Presses in the viewport and holds the pointer at (x, y) for `frame_count` frames that come
// `frame_nanoseconds` apart; returns how many of them asked for another frame.
static uint32_t hold_drag(Fixture *fixture, float x, float y, uint64_t frame_nanoseconds, uint32_t frame_count) {
    Rectangle viewport = fixture->geometry.viewport;
    PlatformEvent press = pointer_event(PlatformEventKind::PointerPress, viewport.x + 30.0f, viewport.y + 30.0f, 0, 1);
    fixture->area.nanoseconds_since_previous_frame = frame_nanoseconds;
    fixture_frame_with_events(fixture, &press, 1);
    uint32_t asking_frame_count = 0;
    for (uint32_t frame = 0; frame < frame_count; frame += 1) {
        PlatformEvent move = pointer_event(PlatformEventKind::PointerMove, x, y, 0, 0);
        EditorAreaResult result = fixture_frame_with_events(fixture, &move, frame == 0 ? 1 : 0);
        if (result.needs_another_frame) asking_frame_count += 1;
        CHECK(result.needs_another_frame == result.did_scroll);
    }
    return asking_frame_count;
}

static void release_drag(Fixture *fixture) {
    PlatformEvent release =
        pointer_event(PlatformEventKind::PointerRelease, fixture->ui.pointer_x, fixture->ui.pointer_y, 0, 0);
    fixture_frame_with_events(fixture, &release, 1);
}

static void test_drag_scrolls_by_time() {
    Arena arena = arena_create(4 << 20);
    Fixture fixture = {};
    create_mixed_fixture(&fixture, &arena, 2000);
    fixture.settings.should_show_ghost_rows = false;
    fixture_frame(&fixture);
    UiMetrics metrics = fixture.ui.metrics;
    Rectangle viewport = fixture.geometry.viewport;
    float x = viewport.x + 30.0f;
    // Two row heights below the viewport: 30 rows per second, whatever the time between frames.
    float y = viewport.y + viewport.height - 1.0f + 2.0f * metrics.cell_height;
    const uint32_t frame_rates[] = {240, 144, 120, 60, 30};
    for (uint32_t frame_rate : frame_rates) {
        fixture.view.scroll = {};
        CHECK(hold_drag(&fixture, x, y, 1000000000 / frame_rate, frame_rate) == frame_rate);
        CHECK(fabs(scrolled_row_count(&fixture) - 30.0) < 0.01);
        release_drag(&fixture);
    }
    // A time that is not known counts as 1/120 s.
    fixture.view.scroll = {};
    hold_drag(&fixture, x, y, 0, 120);
    CHECK(fabs(scrolled_row_count(&fixture) - 30.0) < 0.01);
    release_drag(&fixture);
    // A frame that comes late scrolls as one that comes after 1/30 s: one row here.
    const uint64_t late_frames[] = {1000000000 / 30, 1000000000 / 29, 1000000000, UINT64_MAX};
    for (uint64_t nanoseconds : late_frames) {
        fixture.view.scroll = {};
        hold_drag(&fixture, x, y, nanoseconds, 1);
        CHECK(fabs(scrolled_row_count(&fixture) - 1.0) < 0.001);
        release_drag(&fixture);
    }
    // Far away: one viewport per frame at most, also above the viewport.
    fixture.view.scroll = {};
    hold_drag(&fixture, x, viewport.y + 1.0e6f, 1000000000 / 60, 3);
    CHECK(scrolled_row_count(&fixture) == 3.0 * (double)fixture.geometry.viewport_row_count);
    release_drag(&fixture);
    hold_drag(&fixture, x, viewport.y - 1.0e6f, 1000000000 / 60, 2);
    CHECK(scrolled_row_count(&fixture) == (double)fixture.geometry.viewport_row_count);
    // At the first row nothing scrolls and no frame is asked for.
    CHECK(hold_drag(&fixture, x, viewport.y - 1.0e6f, 1000000000 / 60, 3) == 1);
    CHECK(scrolled_row_count(&fixture) == 0.0);
    release_drag(&fixture);

    // The drag ends with a release outside the viewport and when the window loses the focus.
    hold_drag(&fixture, x, y, 1000000000 / 60, 4);
    release_drag(&fixture);
    ScrollPosition scroll = fixture.view.scroll;
    fixture.area.nanoseconds_since_previous_frame = 1000000000 / 60;
    EditorAreaResult result = fixture_frame(&fixture);
    CHECK(!result.needs_another_frame && !result.did_scroll && fixture.view.scroll.top_offset == scroll.top_offset);
    hold_drag(&fixture, x, y, 1000000000 / 60, 4);
    PlatformEvent focus = {};
    focus.kind = PlatformEventKind::WindowFocus;
    focus.is_focused = false;
    fixture_frame_with_events(&fixture, &focus, 1);
    scroll = fixture.view.scroll;
    for (uint32_t frame = 0; frame < 3; frame += 1) {
        result = fixture_frame(&fixture);
        CHECK(!result.needs_another_frame && !result.did_scroll && fixture.view.scroll.top_offset == scroll.top_offset);
    }
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

static void test_drag_scrolls_cells() {
    Arena arena = arena_create(1 << 20);
    Fixture fixture = {};
    create_mixed_fixture(&fixture, &arena, 30);
    fixture.settings.should_show_ghost_rows = false;
    fixture_frame(&fixture);
    UiMetrics metrics = fixture.ui.metrics;
    Rectangle viewport = fixture.geometry.viewport;
    Layout layout = fixture_layout(&fixture);
    uint32_t viewport_cell_count = fixture.geometry.viewport_cell_count;
    // The long line is row 3 without the two lines that are left out; the others end in view.
    RowIterator iterator;
    row_iterator_set(&iterator, &layout, {3, 0, 0, false});
    uint8_t buffer[SEGMENT_SIZE_LIMIT];
    uint32_t long_row_cell_count = (uint32_t)layout_row_text(&layout, &iterator.row, buffer).size;
    CHECK(long_row_cell_count > viewport_cell_count + 40);
    float long_row_y = viewport.y + 3.5f * metrics.cell_height;
    float right = viewport.x + viewport.width - 1.0f;

    // Three cell widths right of the viewport, in the long row: 45 cells per second.
    float x = right + 3.0f * metrics.cell_width;
    CHECK(hold_drag(&fixture, x, long_row_y, 1000000000 / 60, 40) == 40);
    CHECK(fabsf(fixture.view.scroll.first_cell - 30.0f) < 0.01f && fixture.view.scroll.top_offset == 0);
    // The selection reaches to the cluster under the pointer.
    const Selection *selection = &fixture.view.selections.items[0];
    PointerPlace place = model_place_at_pixel(&fixture, &layout, x, long_row_y);
    uint32_t boundary_cell = 0;
    CHECK(selection->caret_offset == model_offset_at_cell(&layout, &place.target_row, place.cell, &boundary_cell));
    CHECK(selection->anchor_offset < selection->caret_offset);
    // It stops where the end of the row, with the cell behind it, is the last cell in view.
    uint32_t asking_frame_count = hold_drag(&fixture, x, long_row_y, 1000000000 / 60, 400);
    float first_cell_limit = (float)(long_row_cell_count + 1 - viewport_cell_count);
    CHECK(fixture.view.scroll.first_cell == first_cell_limit && asking_frame_count < 400);
    CHECK(fixture.view.selections.items[0].caret_offset == iterator.row.end_offset);
    EditorAreaResult result = fixture_frame(&fixture);
    CHECK(!result.needs_another_frame && !result.did_scroll);
    float caret_x = viewport.x + (float)(viewport_cell_count - 1) * metrics.cell_width;
    CHECK(fabsf(result.main_caret_rectangle.x - caret_x) <= 1.0f);
    // In a row that ends in view nothing scrolls right, from wherever the view stands.
    float short_row_y = viewport.y + 0.5f * metrics.cell_height;
    CHECK(hold_drag(&fixture, x, short_row_y, 1000000000 / 60, 3) == 0);
    CHECK(fixture.view.scroll.first_cell == first_cell_limit);
    release_drag(&fixture);

    // Left of the viewport, over the gutter: back, at most one viewport per frame, to the first cell.
    hold_drag(&fixture, viewport.x - 2.0f * metrics.cell_width, long_row_y, 1000000000 / 60, 10);
    CHECK(fabsf(fixture.view.scroll.first_cell - (first_cell_limit - 5.0f)) < 0.01f);
    release_drag(&fixture);
    asking_frame_count = hold_drag(&fixture, -1.0e6f, long_row_y, 1000000000 / 60, 5);
    CHECK(fixture.view.scroll.first_cell == 0.0f && asking_frame_count < 5);
    release_drag(&fixture);
    // Beyond a corner: rows and cells.
    hold_drag(&fixture, x, viewport.y + viewport.height + metrics.cell_height, 1000000000 / 60, 4);
    CHECK(fixture.view.scroll.top_offset > 0);
    release_drag(&fixture);
    fixture.view.scroll = {};

    // A press that selects lines does not scroll sideways, in the viewport or in the gutter.
    fixture_frame(&fixture);
    PlatformEvent press = pointer_event(PlatformEventKind::PointerPress, viewport.x + 30.0f, long_row_y, 0, 3);
    fixture_frame_with_events(&fixture, &press, 1);
    PlatformEvent move = pointer_event(PlatformEventKind::PointerMove, x, long_row_y, 0, 0);
    result = fixture_frame_with_events(&fixture, &move, 1);
    CHECK(!result.needs_another_frame && !result.did_scroll && fixture.view.scroll.first_cell == 0.0f);
    release_drag(&fixture);
    press = pointer_event(PlatformEventKind::PointerPress, fixture.geometry.gutter.x + 2.0f, long_row_y, 0, 1);
    fixture_frame_with_events(&fixture, &press, 1);
    result = fixture_frame_with_events(&fixture, &move, 1);
    CHECK(!result.needs_another_frame && !result.did_scroll && fixture.view.scroll.first_cell == 0.0f);
    release_drag(&fixture);

    // With soft wrap there is nothing to scroll to.
    fixture.settings.should_wrap_lines = true;
    fixture_frame(&fixture);
    CHECK(hold_drag(&fixture, x, long_row_y, 1000000000 / 60, 3) == 0);
    CHECK(fixture.view.scroll.first_cell == 0.0f);
    release_drag(&fixture);
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

// Scroll events of parts of a pixel add up to what one event of their sum scrolls. Every line is
// wider than the events scroll sideways, so that none of them ends at the end of the rows.
static void test_scroll_events_without_drift() {
    Arena arena = arena_create(4 << 20);
    const uint32_t line_count = 400;
    const uint32_t line_cell_count = 400;
    StringBuilder text = string_builder_create((uint64_t)line_count * (line_cell_count + 1), &arena);
    for (uint32_t line = 0; line < line_count; line += 1) {
        for (uint32_t cell = 0; cell < line_cell_count; cell += 1) {
            string_builder_append_byte(&text, (uint8_t)('a' + (line + cell) % 26));
        }
        string_builder_append_byte(&text, '\n');
    }
    ASSERT(!text.is_truncated);
    Fixture fixture = {};
    fixture_create(&fixture, 1.0f, string_builder_string(&text), Language::PlainText);
    UiMetrics metrics = ui_metrics(&fixture.atlas);
    fixture.rectangle = {40.0f, 30.0f, 61.5f * metrics.cell_width, 18.0f * metrics.cell_height};
    fixture_frame(&fixture);
    Rectangle viewport = fixture.geometry.viewport;
    PlatformEvent scroll = {};
    scroll.kind = PlatformEventKind::Scroll;
    scroll.x = viewport.x + 20.0f;
    scroll.y = viewport.y + 20.0f;
    scroll.scroll_phase = ScrollPhase::Single;
    const float deltas[] = {0.3f, 0.7f, 1.0f / 3.0f, 0.01f};
    for (float delta : deltas) {
        fixture.view.scroll = {};
        for (uint32_t frame = 0; frame < 3000; frame += 1) {
            scroll.delta_x = -delta;
            scroll.delta_y = -delta;
            fixture_frame_with_events(&fixture, &scroll, 1);
        }
        double pixel_count = 3000.0 * (double)delta;
        CHECK(fabs(scrolled_row_count(&fixture) - pixel_count / (double)metrics.cell_height) < 0.002);
        // ScrollPosition.first_cell is a float: each event is added to the last bits of it.
        CHECK(fabs((double)fixture.view.scroll.first_cell - pixel_count / (double)metrics.cell_width) < 0.01);
        for (uint32_t frame = 0; frame < 3000; frame += 1) {
            scroll.delta_x = delta;
            scroll.delta_y = delta;
            fixture_frame_with_events(&fixture, &scroll, 1);
        }
        CHECK(scrolled_row_count(&fixture) < 0.002 && fixture.view.scroll.first_cell < 0.01f);
    }
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

int32_t main() {
    Arena arena = arena_create(1 << 16);
    String user_directory = test_user_directory_create(&arena);

    test_presses_at_every_cell();
    test_presses_and_drags_against_view(0x9017E401);
    test_presses_and_drags_against_view(0x9017E402);
    test_drag_scrolls_by_time();
    test_drag_scrolls_cells();
    test_scroll_events_without_drift();

    test_directory_remove(user_directory);
    arena_destroy(&arena);
    return test_finish("app_editor_area_pointer");
}
