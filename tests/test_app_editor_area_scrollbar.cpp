#include "test_app_editor_area_fixture.h"

// The scrollbar: the thumb and the marks of the hunks stand on the track by one mapping, a thumb
// that is dragged follows the pointer pixel by pixel and stands still when the pointer does, and
// both ends of the track are the ends of the scrolling.

static PlatformEvent pointer_event(PlatformEventKind kind, float x, float y) {
    PlatformEvent event = {};
    event.kind = kind;
    event.button = PointerButton::Left;
    event.x = x;
    event.y = y;
    event.press_count = kind == PlatformEventKind::PointerPress ? 1 : 0;
    return event;
}

// Lines of the form "line <number> ...", each with a line terminator; the lines whose numbers are
// in `left_out_lines` are left out.
static String numbered_text(Arena *arena, uint32_t line_count, const uint32_t *left_out_lines, uint32_t left_out_count) {
    StringBuilder text = string_builder_create((uint64_t)line_count * 40 + 1, arena);
    for (uint32_t line = 0; line < line_count; line += 1) {
        bool is_left_out = false;
        for (uint32_t index = 0; index < left_out_count; index += 1)
            is_left_out = is_left_out || left_out_lines[index] == line;
        if (is_left_out) continue;
        string_builder_append(&text, string_literal("line "));
        string_builder_append_uint64(&text, line);
        string_builder_append(&text, string_literal(" of the text\n"));
    }
    ASSERT(!text.is_truncated);
    return string_builder_string(&text);
}

// What the horizontal scrollbar takes from the bottom of an area whose lines are not wrapped.
static float strip_height(const UiMetrics *metrics) {
    return floorf(1.5f * metrics->cell_width);
}

static bool fixture_find_thumb(const Fixture *fixture, Rectangle *thumb) {
    Rectangle track = fixture->geometry.scrollbar;
    for (uint64_t index = 0; index < fixture->list.instances.count; index += 1) {
        const DrawInstance *instance = &fixture->list.instances.items[index];
        // The thumb fills the track beside its edge.
        float edge = fixture->ui.metrics.border;
        if (instance->kind != DrawKind::Rectangle || instance->x != track.x + edge) continue;
        if (instance->width != track.width - edge) continue;
        if (!color_equals(instance->color, fixture_color(fixture, ThemeColor::ScrollbarThumb)) &&
            !color_equals(instance->color, fixture_color(fixture, ThemeColor::ScrollbarThumbHovered))) {
            continue;
        }
        *thumb = {instance->x, instance->y, instance->width, instance->height};
        return true;
    }
    return false;
}

// The marks of the hunks from top to bottom; returns their number.
static uint32_t fixture_find_marks(const Fixture *fixture, Rectangle *marks, uint32_t mark_capacity) {
    Rectangle track = fixture->geometry.scrollbar;
    float mark_x = track.x + floorf(track.width / 2.0f);
    uint32_t mark_count = 0;
    for (uint64_t index = 0; index < fixture->list.instances.count; index += 1) {
        const DrawInstance *instance = &fixture->list.instances.items[index];
        if (instance->kind != DrawKind::Rectangle || instance->x != mark_x) continue;
        if (instance->x + instance->width != track.x + track.width) continue;
        if (mark_count < mark_capacity) marks[mark_count] = {instance->x, instance->y, instance->width, instance->height};
        mark_count += 1;
    }
    return mark_count;
}

static bool scroll_positions_are_equal(const ScrollPosition *a, const ScrollPosition *b) {
    return a->top_offset == b->top_offset && a->top_ghost_offset == b->top_ghost_offset &&
           a->is_top_ghost == b->is_top_ghost && a->top_row_fraction == b->top_row_fraction &&
           a->first_cell == b->first_cell;
}

// Puts the first row of document line `line` at the top of the viewport and draws a frame.
static void frame_at_line(Fixture *fixture, uint64_t line) {
    fixture->view.scroll = {};
    fixture->view.scroll.top_offset = document_line_range(&fixture->document, line).start_offset;
    fixture_frame(fixture);
}

// The mark of a hunk stands where the top of the thumb is when the hunk is at the top of the
// viewport, and the thumb covers the marks of the hunks in view.
static void check_marks_against_thumb(uint32_t line_count, const uint32_t *hunk_lines, uint32_t hunk_count,
                                      bool is_thumb_smallest) {
    Arena arena = arena_create(64 << 20);
    Fixture fixture = {};
    fixture_create(&fixture, 1.0f, numbered_text(&arena, line_count, nullptr, 0), Language::PlainText);
    fixture_set_base(&fixture, numbered_text(&arena, line_count, hunk_lines, hunk_count));
    UiMetrics metrics = ui_metrics(&fixture.atlas);
    fixture.rectangle = {40.0f, 30.0f, 500.0f, 40.0f * metrics.cell_height + strip_height(&metrics)};
    fixture_frame(&fixture);
    CHECK(fixture.diff.hunks.count == hunk_count && fixture.geometry.viewport_row_count == 40);
    Rectangle track = fixture.geometry.scrollbar;
    Rectangle marks[16];
    Rectangle thumb = {};
    uint64_t last_top_line = line_count - 20;
    for (uint32_t index = 0; index < hunk_count; index += 1) {
        uint64_t line = hunk_lines[index];
        frame_at_line(&fixture, minimum(line, last_top_line));
        CHECK(fixture_find_marks(&fixture, marks, 16) == hunk_count);
        CHECK(fixture_find_thumb(&fixture, &thumb));
        CHECK((thumb.height == ceilf(metrics.row_height)) == is_thumb_smallest);
        if (line <= last_top_line) {
            CHECK(marks[index].y == thumb.y);
        } else {
            // A line that cannot come to the top: with the view at its end the mark is inside the thumb.
            CHECK(thumb.y + thumb.height == track.y + track.height);
            CHECK(marks[index].y >= thumb.y && marks[index].y + marks[index].height <= track.y + track.height);
        }
        if (is_thumb_smallest || line < 40 || line > last_top_line) continue;
        // The line as the last row of the viewport, and as the first row below it.
        frame_at_line(&fixture, line - 39);
        CHECK(fixture_find_marks(&fixture, marks, 16) == hunk_count && fixture_find_thumb(&fixture, &thumb));
        CHECK(marks[index].y < thumb.y + thumb.height);
        frame_at_line(&fixture, line - 40);
        CHECK(fixture_find_marks(&fixture, marks, 16) == hunk_count && fixture_find_thumb(&fixture, &thumb));
        CHECK(marks[index].y >= thumb.y + thumb.height - 1.0f);
    }
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

static void test_marks_and_thumb_share_a_mapping() {
    const uint32_t hunk_lines[] = {0, 50, 123, 200, 301, 380, 383, 395};
    check_marks_against_thumb(400, hunk_lines, 8, false);
    const uint32_t far_hunk_lines[] = {3, 1000, 33333, 50000, 99000, 99985};
    check_marks_against_thumb(100000, far_hunk_lines, 6, true);

    // Nothing scrolls: no thumb, and the lines take the part of the track that a thumb of a
    // document one row longer would leave them.
    Arena arena = arena_create(1 << 20);
    Fixture fixture = {};
    const uint32_t left_out_lines[] = {2, 5};
    fixture_create(&fixture, 1.0f, numbered_text(&arena, 7, nullptr, 0), Language::PlainText);
    fixture_set_base(&fixture, numbered_text(&arena, 7, left_out_lines, 2));
    UiMetrics metrics = ui_metrics(&fixture.atlas);
    fixture.rectangle = {40.0f, 30.0f, 500.0f, 40.0f * metrics.cell_height + strip_height(&metrics)};
    fixture_frame(&fixture);
    Rectangle track = fixture.geometry.scrollbar;
    Rectangle marks[4];
    Rectangle thumb = {};
    CHECK(!fixture_find_thumb(&fixture, &thumb));
    CHECK(fixture_find_marks(&fixture, marks, 4) == 2);
    // 8 lines; a viewport of 40 rows shows 40 / 21 of the places behind the limit, which is 0.
    CHECK(marks[0].y == track.y + floorf(track.height * (2.0f / 8.0f) * 21.0f / 40.0f + 0.5f));
    CHECK(marks[1].y == track.y + floorf(track.height * (5.0f / 8.0f) * 21.0f / 40.0f + 0.5f));
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

struct DragCounts {
    uint32_t frame_count;
    uint32_t moved_thumb_count;   // frames in which the thumb stood at another pixel than in the frame before
};

// Presses the thumb where it stands and drags it over the track and beyond both ends, by
// `pixel_step` pixels per frame. In every frame the thumb is where the pointer took it, and it
// stays there in the frames without events that follow, as does the view.
static DragCounts check_drag_over_track(Fixture *fixture, float pixel_step) {
    DragCounts counts = {};
    fixture_frame(fixture);
    Layout layout = fixture_layout(fixture);
    Rectangle track = fixture->geometry.scrollbar;
    Rectangle thumb = {};
    CHECK(fixture_find_thumb(fixture, &thumb));
    float track_x = track.x + track.width / 2.0f;
    float travel = track.height - thumb.height;
    float press_y = thumb.y + floorf(thumb.height / 2.0f);
    float thumb_at_press = thumb.y;
    ScrollPosition scroll_at_press = fixture->view.scroll;
    PlatformEvent press = pointer_event(PlatformEventKind::PointerPress, track_x, press_y);
    EditorAreaResult result = fixture_frame_with_events(fixture, &press, 1);
    CHECK(!result.did_scroll && scroll_positions_are_equal(&scroll_at_press, &fixture->view.scroll));

    float first_delta = track.y - thumb_at_press - 3.0f * pixel_step;
    float last_delta = track.y + travel - thumb_at_press + 3.0f * pixel_step;
    float previous_thumb_y = thumb_at_press;
    double previous_place = -1.0;
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        // Down to the end first, then up to the start.
        float delta = pass == 0 ? pixel_step : last_delta;
        float step = pass == 0 ? pixel_step : -pixel_step;
        for (; pass == 0 ? delta <= last_delta : delta >= first_delta; delta += step) {
            PlatformEvent move = pointer_event(PlatformEventKind::PointerMove, track_x, press_y + delta);
            fixture_frame_with_events(fixture, &move, 1);
            Rectangle dragged_thumb = {};
            CHECK(fixture_find_thumb(fixture, &dragged_thumb));
            CHECK(dragged_thumb.y == clamp(thumb_at_press + delta, track.y, track.y + travel));
            CHECK(dragged_thumb.height == thumb.height);
            if (dragged_thumb.y != previous_thumb_y) counts.moved_thumb_count += 1;
            previous_thumb_y = dragged_thumb.y;
            ScrollPosition dragged_scroll = fixture->view.scroll;

            // Frames without events, and one with a move that keeps the height of the pointer.
            for (uint32_t frame = 0; frame < 3; frame += 1) {
                PlatformEvent aside = pointer_event(PlatformEventKind::PointerMove, track_x + 40.0f, press_y + delta);
                result = fixture_frame_with_events(fixture, &aside, frame == 2 ? 1 : 0);
                Rectangle held_thumb = {};
                CHECK(fixture_find_thumb(fixture, &held_thumb));
                CHECK(held_thumb.y == dragged_thumb.y && held_thumb.height == dragged_thumb.height);
                CHECK(!result.did_scroll && scroll_positions_are_equal(&dragged_scroll, &fixture->view.scroll));
            }

            // The view moves the way the thumb moves.
            RowIterator iterator;
            row_iterator_set(&iterator, &layout, view_top_row(&fixture->view, &layout));
            double place = layout_scroll_fraction_of_row(&layout, &iterator.row);
            CHECK(pass == 0 ? place >= previous_place : place <= previous_place);
            previous_place = place;
            counts.frame_count += 1;
        }
        // The end of the track is the end of the scrolling.
        ScrollPosition scroll_at_end = fixture->view.scroll;
        view_scroll_by(&fixture->view, &layout, pass == 0 ? 3.0f : -3.0f, 0.0f, fixture->geometry.viewport_row_count,
                       fixture->geometry.viewport_cell_count);
        CHECK(scroll_positions_are_equal(&scroll_at_end, &fixture->view.scroll));
        CHECK(fixture->view.scroll.top_row_fraction == 0.0f);
    }
    RowPosition first_row = view_top_row(&fixture->view, &layout);
    RowIterator iterator;
    row_iterator_set(&iterator, &layout, first_row);
    CHECK(!row_iterator_previous(&iterator));

    // Back where it was pressed: the view is where it was, to a thousandth of a pixel of the thumb.
    PlatformEvent move = pointer_event(PlatformEventKind::PointerMove, track_x, press_y);
    fixture_frame_with_events(fixture, &move, 1);
    CHECK(fixture_find_thumb(fixture, &thumb) && thumb.y == thumb_at_press);
    row_iterator_set(&iterator, &layout, view_top_row(&fixture->view, &layout));
    RowIterator pressed_iterator;
    View view_at_press = fixture->view;
    view_at_press.scroll = scroll_at_press;
    row_iterator_set(&pressed_iterator, &layout, view_top_row(&view_at_press, &layout));
    double place = layout_scroll_fraction_of_row(&layout, &iterator.row);
    double place_at_press = layout_scroll_fraction_of_row(&layout, &pressed_iterator.row);
    RowIterator next_iterator = pressed_iterator;
    double row_extent = row_iterator_next(&next_iterator)
                            ? layout_scroll_fraction_of_row(&layout, &next_iterator.row) - place_at_press
                            : 0.0;
    double tolerance = 2.0 * row_extent + 1.0 / (1000.0 * (double)travel);
    CHECK(place >= place_at_press - tolerance && place <= place_at_press + tolerance);

    PlatformEvent release = pointer_event(PlatformEventKind::PointerRelease, track_x, press_y);
    fixture_frame_with_events(fixture, &release, 1);
    return counts;
}

static void test_dragged_thumb() {
    Arena arena = arena_create(80 << 20);
    Fixture fixture = {};
    // Few rows: each one is several pixels of the track, which a thumb that followed whole rows
    // would jump by.
    fixture_create(&fixture, 1.0f, numbered_text(&arena, 60, nullptr, 0), Language::PlainText);
    UiMetrics metrics = ui_metrics(&fixture.atlas);
    fixture.rectangle = {40.0f, 30.0f, 500.0f, 40.0f * metrics.cell_height + strip_height(&metrics)};
    Layout layout = fixture_layout(&fixture);
    view_scroll_by(&fixture.view, &layout, 13.37f, 0.0f, 40, 40);
    DragCounts counts = check_drag_over_track(&fixture, 1.0f);
    CHECK(counts.moved_thumb_count > 200);
    // The pointer back at the place of the press brought the view back there.
    CHECK(view_top_row(&fixture.view, &layout).line == 13);
    CHECK(fabsf(fixture.view.scroll.top_row_fraction - 0.37f) < 0.01f);
    fixture_destroy(&fixture);

    // Ghost rows in the middle and behind the last line, more of them than half a viewport.
    const uint32_t removed_lines[] = {30,  31,  32,  33,  34,  35,  36,  37,  38,  39,  40,  41,  42,  43,  44,
                                      170, 171, 172, 173, 174, 175, 176, 177, 178, 179, 180, 181, 182, 183, 184,
                                      185, 186, 187, 188, 189, 190, 191, 192, 193, 194, 195, 196, 197, 198, 199};
    fixture_create(&fixture, 1.0f, numbered_text(&arena, 200, removed_lines, 45), Language::PlainText);
    fixture_set_base(&fixture, numbered_text(&arena, 200, nullptr, 0));
    fixture.rectangle = {40.0f, 30.0f, 500.0f, 40.0f * metrics.cell_height};
    counts = check_drag_over_track(&fixture, 1.0f);
    CHECK(counts.moved_thumb_count > 200);
    fixture.settings.should_wrap_lines = true;
    fixture.rectangle.width = 300.0f;
    check_drag_over_track(&fixture, 3.0f);
    // In ten rows the ghost rows above the empty last line are more than the viewport has rows,
    // and all of them share the last place: the end of the track is still the end of the scrolling.
    fixture.rectangle.height = 10.0f * metrics.cell_height;
    check_drag_over_track(&fixture, 1.0f);
    fixture.settings.should_wrap_lines = false;
    check_drag_over_track(&fixture, 1.0f);
    fixture_destroy(&fixture);

    // One line of 64 MB, as one row per segment and wrapped.
    uint64_t size = 64ull << 20;
    uint8_t *bytes = arena_allocate(&arena, size, 1);
    memset(bytes, 'x', size);
    for (uint64_t offset = 7; offset < size; offset += 8) bytes[offset] = ' ';
    fixture_create_unlexed(&fixture, 1.0f, {bytes, size}, Language::PlainText);
    fixture.rectangle = {40.0f, 30.0f, 500.0f, 40.0f * metrics.cell_height};
    counts = check_drag_over_track(&fixture, 5.0f);
    CHECK(counts.moved_thumb_count > 200);
    fixture.settings.should_wrap_lines = true;
    check_drag_over_track(&fixture, 11.0f);
    fixture_destroy(&fixture);

    // Four million lines.
    memset(bytes, '\n', 4 << 20);
    fixture_create_unlexed(&fixture, 1.0f, {bytes, 4 << 20}, Language::PlainText);
    fixture.rectangle = {40.0f, 30.0f, 500.0f, 40.0f * metrics.cell_height + strip_height(&metrics)};
    counts = check_drag_over_track(&fixture, 3.0f);
    CHECK(counts.moved_thumb_count > 200);
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

// With the view scrolled as far as it goes, the thumb stands at the end of the track, also in a
// viewport of one row or a few, where the last row comes to the top or near it.
static void test_thumb_at_the_ends_in_small_viewports() {
    Arena arena = arena_create(4 << 20);
    const uint32_t line_counts[] = {3, 10, 40, 75, 110, 150, 230, 500, 2000};
    uint32_t checked_count = 0;
    for (uint32_t line_count : line_counts) {
        Fixture fixture = {};
        arena_rewind(&arena, 0);
        fixture_create(&fixture, 1.0f, numbered_text(&arena, line_count, nullptr, 0), Language::PlainText);
        UiMetrics metrics = ui_metrics(&fixture.atlas);
        for (float row_count = 1.0f; row_count < 7.0f; row_count += 0.45f) {
            fixture.rectangle = {40.0f, 30.0f, 500.0f, floorf(row_count * metrics.cell_height)};
            fixture.view.scroll = {};
            fixture_frame(&fixture);
            Rectangle track = fixture.geometry.scrollbar;
            Rectangle thumb = {};
            if (!fixture_find_thumb(&fixture, &thumb)) continue;
            CHECK(thumb.y == track.y);
            Layout layout = fixture_layout(&fixture);
            view_scroll_by(&fixture.view, &layout, (float)VIEW_ROW_COUNT_LIMIT, 0.0f, fixture.geometry.viewport_row_count,
                           fixture.geometry.viewport_cell_count);
            fixture_frame(&fixture);
            CHECK(fixture_find_thumb(&fixture, &thumb));
            bool is_at_end = thumb.y + thumb.height == track.y + track.height;
            CHECK(is_at_end);
            if (!is_at_end) {
                printf("  %u lines in a viewport of %u rows: the thumb ends %.0f pixels above the end of the track\n",
                       line_count, fixture.geometry.viewport_row_count,
                       (double)(track.y + track.height - thumb.y - thumb.height));
            }
            checked_count += 1;
            // Dragged from end to end, the thumb follows the pointer here too.
            fixture.view.scroll = {};
            check_drag_over_track(&fixture, 1.0f);
        }
        fixture_destroy(&fixture);
    }
    CHECK(checked_count > 40);
    arena_destroy(&arena);
}

int32_t main() {
    Arena arena = arena_create(1 << 16);
    String user_directory = test_user_directory_create(&arena);

    test_marks_and_thumb_share_a_mapping();
    test_dragged_thumb();
    test_thumb_at_the_ends_in_small_viewports();

    test_directory_remove(user_directory);
    arena_destroy(&arena);
    return test_finish("app_editor_area_scrollbar");
}
