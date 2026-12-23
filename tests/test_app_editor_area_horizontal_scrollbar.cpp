#include "test_app_editor_area_fixture.h"

// The horizontal scrollbar of the editor area ("Horizontal scrollbar" in app/editor_area.h): when
// it is shown, what its track and thumb stand for, that a drag of the thumb scrolls the view and
// keeps to the pointer, that nothing of the rows is drawn where it has its room, and that scroll
// input ends where its track ends.

constexpr uint32_t ROW_COUNT = 20;
constexpr uint32_t CELL_COUNT = 60;
constexpr uint32_t WIDE_LINE = 50;
constexpr uint32_t WIDE_CELL_COUNT = 300;

static PlatformEvent pointer_event(PlatformEventKind kind, float x, float y) {
    PlatformEvent event = {};
    event.kind = kind;
    event.button = PointerButton::Left;
    event.x = x;
    event.y = y;
    event.press_count = 1;
    return event;
}

// Lines of "line N"; the line WIDE_LINE has WIDE_CELL_COUNT cells.
static String text_with_a_wide_line(Arena *arena, uint32_t line_count) {
    StringBuilder text = string_builder_create((uint64_t)line_count * 16 + WIDE_CELL_COUNT, arena);
    for (uint32_t line = 0; line < line_count; line += 1) {
        if (line == WIDE_LINE) {
            for (uint32_t cell = 0; cell < WIDE_CELL_COUNT; cell += 1) {
                string_builder_append_byte(&text, (uint8_t)('a' + cell % 26));
            }
        } else {
            string_builder_append(&text, string_literal("line "));
            string_builder_append_uint64(&text, line);
        }
        string_builder_append_byte(&text, '\n');
    }
    ASSERT(!text.is_truncated);
    return string_builder_string(&text);
}

// A viewport of ROW_COUNT rows and CELL_COUNT cells with the strip of the scrollbar below it.
static void fixture_set_rectangle(Fixture *fixture) {
    UiMetrics metrics = ui_metrics(&fixture->atlas);
    float gutter_width = 5.0f * metrics.cell_width;
    float thickness = floorf(1.5f * metrics.cell_width);
    fixture->rectangle = {40.0f, 30.0f, gutter_width + (float)CELL_COUNT * metrics.cell_width + thickness,
                          (float)ROW_COUNT * metrics.cell_height + thickness};
}

static void frame_at_line(Fixture *fixture, uint64_t line, float first_cell) {
    fixture->view.scroll = {};
    fixture->view.scroll.top_offset = document_line_range(&fixture->document, line).start_offset;
    fixture->view.scroll.first_cell = first_cell;
    fixture_frame(fixture);
}

static uint64_t scrollbar_id(const Fixture *fixture) {
    return ui_id(string_literal("editor area horizontal scrollbar"), fixture->id);
}

static bool scrollbar_is_shown(const Fixture *fixture) {
    for (uint64_t index = 0; index < fixture->ui.items.count; index += 1) {
        if (fixture->ui.items.items[index].id == scrollbar_id(fixture)) return true;
    }
    return false;
}

// The instances of the frame that have pixels in the strip, by what they are. The background of
// the area, which is drawn first, is not counted.
struct StripLook {
    uint32_t track_count;
    uint32_t edge_count;
    uint32_t thumb_count;
    uint32_t other_count;
    Rectangle thumb;
    bool is_thumb_hovered;
};

static StripLook strip_look(const Fixture *fixture) {
    StripLook look = {};
    Rectangle strip = fixture->geometry.horizontal_scrollbar;
    float edge = fixture->ui.metrics.border;
    for (uint64_t batch_index = 0; batch_index < fixture->list.batches.count; batch_index += 1) {
        const DrawBatch *batch = &fixture->list.batches.items[batch_index];
        for (uint32_t offset = 0; offset < batch->instance_count; offset += 1) {
            uint32_t instance_index = batch->first_instance + offset;
            const DrawInstance *instance = &fixture->list.instances.items[instance_index];
            Rectangle rectangle = {instance->x, instance->y, instance->width, instance->height};
            Rectangle shown = rectangle_intersect(rectangle_intersect(rectangle, batch->clip), strip);
            if (instance_index == 0 || !(shown.width > 0.0f && shown.height > 0.0f)) continue;
            bool is_rectangle = instance->kind == DrawKind::Rectangle;
            bool is_hovered = color_equals(instance->color, fixture_color(fixture, ThemeColor::ScrollbarThumbHovered));
            if (is_rectangle && color_equals(instance->color, fixture_color(fixture, ThemeColor::ScrollbarTrack)) &&
                rectangle.x == strip.x && rectangle.y == strip.y && rectangle.width == strip.width &&
                rectangle.height == strip.height) {
                look.track_count += 1;
            } else if (is_rectangle && color_equals(instance->color, fixture_color(fixture, ThemeColor::Border)) &&
                       rectangle.x == strip.x && rectangle.y == strip.y && rectangle.width == strip.width &&
                       rectangle.height == edge) {
                look.edge_count += 1;
            } else if (is_rectangle && rectangle.y == strip.y + edge && rectangle.height == strip.height - edge &&
                       rectangle.x >= strip.x && rectangle.x + rectangle.width <= strip.x + strip.width &&
                       (is_hovered || color_equals(instance->color, fixture_color(fixture, ThemeColor::ScrollbarThumb)))) {
                look.thumb_count += 1;
                look.thumb = rectangle;
                look.is_thumb_hovered = is_hovered;
            } else {
                look.other_count += 1;
            }
        }
    }
    return look;
}

static bool strip_is_empty(const Fixture *fixture) {
    StripLook look = strip_look(fixture);
    return look.track_count == 0 && look.edge_count == 0 && look.thumb_count == 0 && look.other_count == 0;
}

// The scrollbar with its thumb where `first_cell` of `extent` cells is the first in view.
static bool strip_shows(const Fixture *fixture, double first_cell, double extent) {
    StripLook look = strip_look(fixture);
    Rectangle track = fixture->geometry.horizontal_scrollbar;
    double thumb_width = floor((double)track.width * (double)CELL_COUNT / extent + 0.5);
    thumb_width = maximum(thumb_width, (double)fixture->ui.metrics.row_height);
    double travel = (double)track.width - thumb_width;
    double thumb_x = (double)track.x + floor(travel * first_cell / (extent - (double)CELL_COUNT) + 0.5);
    bool is_shown = look.track_count == 1 && look.edge_count == 1 && look.thumb_count == 1 && look.other_count == 0 &&
                    (double)look.thumb.width == thumb_width && (double)look.thumb.x == thumb_x;
    if (!is_shown) {
        printf("  the strip has %u tracks, %u edges, %u thumbs and %u other instances; the thumb at x %.0f, %.0f wide, "
               "expected at %.0f, %.0f wide\n",
               look.track_count, look.edge_count, look.thumb_count, look.other_count, (double)look.thumb.x,
               (double)look.thumb.width, thumb_x, thumb_width);
    }
    return is_shown;
}

static void test_when_it_is_shown() {
    Arena arena = arena_create(4 << 20);
    Fixture fixture = {};
    fixture_create(&fixture, 1.0f, text_with_a_wide_line(&arena, 200), Language::PlainText);
    fixture_set_rectangle(&fixture);
    fixture_frame(&fixture);
    UiMetrics metrics = fixture.ui.metrics;
    const EditorAreaGeometry *geometry = &fixture.geometry;
    CHECK(geometry->viewport_row_count == ROW_COUNT && geometry->viewport_cell_count == CELL_COUNT);
    CHECK(geometry->horizontal_scrollbar.height == floorf(1.5f * metrics.cell_width));
    CHECK(geometry->viewport.y + geometry->viewport.height == geometry->horizontal_scrollbar.y);

    // Short rows, not scrolled: no scrollbar, and its room is background.
    CHECK(!scrollbar_is_shown(&fixture) && strip_is_empty(&fixture));
    // The wide line comes into view as the last row, is the first row, and leaves: the scrollbar
    // is there with it, and stands for the cells of the line and the one behind them.
    double extent = (double)WIDE_CELL_COUNT + 1.0;
    frame_at_line(&fixture, WIDE_LINE - ROW_COUNT, 0.0f);
    CHECK(!scrollbar_is_shown(&fixture) && strip_is_empty(&fixture));
    frame_at_line(&fixture, WIDE_LINE - ROW_COUNT + 1, 0.0f);
    CHECK(scrollbar_is_shown(&fixture) && strip_shows(&fixture, 0.0, extent));
    frame_at_line(&fixture, WIDE_LINE, 0.0f);
    CHECK(scrollbar_is_shown(&fixture) && strip_shows(&fixture, 0.0, extent));
    frame_at_line(&fixture, WIDE_LINE + 1, 0.0f);
    CHECK(!scrollbar_is_shown(&fixture) && strip_is_empty(&fixture));

    // Scrolled sideways: the thumb is at the cell, up to the end of the line with the cell
    // behind it at the right edge.
    frame_at_line(&fixture, WIDE_LINE - 3, 100.0f);
    CHECK(strip_shows(&fixture, 100.0, extent));
    frame_at_line(&fixture, WIDE_LINE - 3, (float)(WIDE_CELL_COUNT + 1 - CELL_COUNT));
    CHECK(strip_shows(&fixture, extent - (double)CELL_COUNT, extent));
    StripLook look = strip_look(&fixture);
    CHECK(look.thumb.x + look.thumb.width == geometry->horizontal_scrollbar.x + geometry->horizontal_scrollbar.width);
    // Further than any row reaches, and with short rows only: the track ends at the right edge
    // of the viewport, which is where the thumb ends.
    frame_at_line(&fixture, WIDE_LINE - 3, 400.0f);
    CHECK(strip_shows(&fixture, 400.0, 400.0 + (double)CELL_COUNT));
    frame_at_line(&fixture, 0, 7.0f);
    CHECK(scrollbar_is_shown(&fixture) && strip_shows(&fixture, 7.0, 7.0 + (double)CELL_COUNT));
    look = strip_look(&fixture);
    CHECK(look.thumb.x + look.thumb.width == geometry->horizontal_scrollbar.x + geometry->horizontal_scrollbar.width);

    // A row of exactly the cells of the viewport is not wider than it; one cell more is.
    fixture_destroy(&fixture);
    for (uint32_t cell_count = CELL_COUNT; cell_count <= CELL_COUNT + 1; cell_count += 1) {
        uint8_t line[CELL_COUNT + 2];
        memset(line, 'x', sizeof(line));
        line[cell_count] = '\n';
        fixture_create(&fixture, 1.0f, {line, cell_count + 1}, Language::PlainText);
        fixture_set_rectangle(&fixture);
        fixture_frame(&fixture);
        CHECK(scrollbar_is_shown(&fixture) == (cell_count > CELL_COUNT));
        fixture_destroy(&fixture);
    }

    // Ghost rows count as rows: a removed line that is wide shows the scrollbar.
    fixture_create(&fixture, 1.0f, string_literal("one\ntwo\nthree\n"), Language::PlainText);
    fixture_set_rectangle(&fixture);
    fixture_frame(&fixture);
    CHECK(!scrollbar_is_shown(&fixture));
    StringBuilder base = string_builder_create(1024, &arena);
    string_builder_append(&base, string_literal("one\n"));
    for (uint32_t cell = 0; cell < 200; cell += 1) string_builder_append_byte(&base, 'g');
    string_builder_append(&base, string_literal("\ntwo\nthree\n"));
    fixture_set_base(&fixture, string_builder_string(&base));
    fixture.settings.should_show_ghost_rows = true;
    fixture_frame(&fixture);
    CHECK(scrollbar_is_shown(&fixture) && strip_shows(&fixture, 0.0, 201.0));

    // With soft wrap there is no strip, whatever the view says about cells.
    fixture.settings.should_wrap_lines = true;
    fixture.view.scroll.first_cell = 30.0f;
    fixture_frame(&fixture);
    CHECK(fixture.geometry.horizontal_scrollbar.height == 0.0f && !scrollbar_is_shown(&fixture));
    CHECK(fixture.geometry.viewport.height == fixture.rectangle.height);
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

// With the scrollbar shown, in every scroll position: nothing but the scrollbar is drawn in its
// room, and the rows end where the viewport ends.
static void test_room() {
    Arena arena = arena_create(4 << 20);
    Fixture fixture = {};
    fixture_create(&fixture, 1.0f, text_with_a_wide_line(&arena, 200), Language::PlainText);
    fixture_set_rectangle(&fixture);
    fixture.area.search_pattern = string_literal("line");
    Layout layout = {};
    uint32_t shown_count = 0;
    for (uint32_t step = 0; step < 400; step += 1) {
        fixture.view.scroll = {};
        fixture.view.scroll.top_offset = document_line_range(&fixture.document, 30).start_offset;
        fixture_frame(&fixture);
        layout = fixture_layout(&fixture);
        view_select_range(&fixture.view, &fixture.document, 0, fixture.document.size);
        view_scroll_by(&fixture.view, &layout, (float)step * 0.13f, (float)(step % 7) * 3.5f, ROW_COUNT, CELL_COUNT);
        fixture_frame(&fixture);
        StripLook look = strip_look(&fixture);
        CHECK(look.other_count == 0);
        if (!scrollbar_is_shown(&fixture)) {
            CHECK(strip_is_empty(&fixture));
            continue;
        }
        shown_count += 1;
        CHECK(look.track_count == 1 && look.edge_count == 1 && look.thumb_count == 1);
        // The gutter ends with the viewport too.
        Rectangle below_gutter = {fixture.geometry.gutter.x, fixture.geometry.horizontal_scrollbar.y,
                                  fixture.geometry.gutter.width, fixture.geometry.horizontal_scrollbar.height};
        for (uint64_t batch_index = 0; batch_index < fixture.list.batches.count; batch_index += 1) {
            const DrawBatch *batch = &fixture.list.batches.items[batch_index];
            for (uint32_t offset = 0; offset < batch->instance_count; offset += 1) {
                uint32_t instance_index = batch->first_instance + offset;
                const DrawInstance *instance = &fixture.list.instances.items[instance_index];
                Rectangle rectangle = {instance->x, instance->y, instance->width, instance->height};
                Rectangle shown = rectangle_intersect(rectangle_intersect(rectangle, batch->clip), below_gutter);
                CHECK(instance_index == 0 || !(shown.width > 0.0f && shown.height > 0.0f));
            }
        }
    }
    CHECK(shown_count > 300);
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

static void test_dragging() {
    Arena arena = arena_create(4 << 20);
    Fixture fixture = {};
    fixture_create(&fixture, 1.0f, text_with_a_wide_line(&arena, 200), Language::PlainText);
    fixture_set_rectangle(&fixture);
    frame_at_line(&fixture, WIDE_LINE - 3, 0.0f);
    Rectangle track = fixture.geometry.horizontal_scrollbar;
    double extent = (double)WIDE_CELL_COUNT + 1.0;
    double scroll_limit = extent - (double)CELL_COUNT;
    StripLook look = strip_look(&fixture);
    double travel = (double)(track.width - look.thumb.width);
    float thumb_width = look.thumb.width;
    float grip_x = look.thumb.x + 5.0f;
    float y = track.y + track.height / 2.0f;
    ScrollPosition scroll_start = fixture.view.scroll;

    // The pointer over the thumb, a press on it: nothing scrolls, and no selection is made.
    PlatformEvent event = pointer_event(PlatformEventKind::PointerMove, grip_x, y);
    fixture_frame_with_events(&fixture, &event, 1);
    fixture_frame(&fixture);
    CHECK(strip_look(&fixture).is_thumb_hovered);
    event = pointer_event(PlatformEventKind::PointerPress, grip_x, y);
    EditorAreaResult result = fixture_frame_with_events(&fixture, &event, 1);
    CHECK(!result.did_scroll && !result.was_pressed && fixture.view.scroll.first_cell == 0.0f);
    CHECK(fixture.view.selections.count == 1 && fixture.view.selections.items[0].caret_offset == 0);

    // Dragged: the thumb moves by the pixels of the pointer and the view by the cells they stand for.
    for (float delta = 1.0f; delta <= (float)travel; delta += 7.0f) {
        event = pointer_event(PlatformEventKind::PointerMove, grip_x + delta, y - 300.0f);
        result = fixture_frame_with_events(&fixture, &event, 1);
        look = strip_look(&fixture);
        CHECK(result.did_scroll && look.thumb.x == track.x + delta && look.thumb.width == thumb_width);
        CHECK(fabs((double)fixture.view.scroll.first_cell - (double)delta / travel * scroll_limit) < 0.01);
        CHECK(fixture.view.scroll.top_offset == scroll_start.top_offset);
        // A frame without an event leaves it there.
        result = fixture_frame(&fixture);
        CHECK(!result.did_scroll && strip_look(&fixture).thumb.x == track.x + delta);
    }
    // Past the end of the track: the end of the wide line with the cell behind it at the right edge.
    event = pointer_event(PlatformEventKind::PointerMove, grip_x + 5000.0f, y);
    fixture_frame_with_events(&fixture, &event, 1);
    CHECK(fixture.view.scroll.first_cell == (float)scroll_limit);
    look = strip_look(&fixture);
    CHECK(look.thumb.x + look.thumb.width == track.x + track.width);
    // And back to where it was pressed.
    event = pointer_event(PlatformEventKind::PointerMove, grip_x, y);
    fixture_frame_with_events(&fixture, &event, 1);
    CHECK(fixture.view.scroll.first_cell == 0.0f && strip_look(&fixture).thumb.x == track.x);

    // The wide line leaves the view while the thumb is held: the track keeps its extent, so the
    // thumb stays under the pointer and is still shown; after the release the track is what the
    // rows in view say.
    event = pointer_event(PlatformEventKind::PointerMove, grip_x + 40.0f, y);
    fixture_frame_with_events(&fixture, &event, 1);
    float first_cell = fixture.view.scroll.first_cell;
    CHECK(fabs((double)first_cell - 40.0 / travel * scroll_limit) < 0.01);
    fixture.view.scroll.top_offset = document_line_range(&fixture.document, 120).start_offset;
    fixture_frame(&fixture);
    look = strip_look(&fixture);
    CHECK(scrollbar_is_shown(&fixture) && look.thumb.x == track.x + 40.0f && look.thumb.width == thumb_width);
    CHECK(fixture.view.scroll.first_cell == first_cell);
    event = pointer_event(PlatformEventKind::PointerMove, grip_x + 20.0f, y);
    fixture_frame_with_events(&fixture, &event, 1);
    CHECK(fabs((double)fixture.view.scroll.first_cell - 20.0 / travel * scroll_limit) < 0.01);
    CHECK(strip_look(&fixture).thumb.x == track.x + 20.0f);
    first_cell = fixture.view.scroll.first_cell;
    event = pointer_event(PlatformEventKind::PointerRelease, grip_x + 20.0f, y);
    fixture_frame_with_events(&fixture, &event, 1);
    fixture_frame(&fixture);
    CHECK(fixture.view.scroll.first_cell == first_cell);
    CHECK(strip_shows(&fixture, (double)first_cell, (double)first_cell + (double)CELL_COUNT));
    // Dragged all the way back, the scrollbar goes: no row is wider than the viewport.
    look = strip_look(&fixture);
    event = pointer_event(PlatformEventKind::PointerPress, look.thumb.x + 3.0f, y);
    fixture_frame_with_events(&fixture, &event, 1);
    event = pointer_event(PlatformEventKind::PointerMove, track.x - 500.0f, y);
    fixture_frame_with_events(&fixture, &event, 1);
    CHECK(fixture.view.scroll.first_cell == 0.0f && scrollbar_is_shown(&fixture));
    event = pointer_event(PlatformEventKind::PointerRelease, track.x - 500.0f, y);
    fixture_frame_with_events(&fixture, &event, 1);
    fixture_frame(&fixture);
    CHECK(!scrollbar_is_shown(&fixture) && strip_is_empty(&fixture));

    // A press on the track puts the middle of the thumb there.
    frame_at_line(&fixture, WIDE_LINE - 3, 0.0f);
    float press_x = track.x + track.width * 0.75f;
    event = pointer_event(PlatformEventKind::PointerPress, press_x, y);
    result = fixture_frame_with_events(&fixture, &event, 1);
    look = strip_look(&fixture);
    CHECK(result.did_scroll && fabsf(look.thumb.x + look.thumb.width / 2.0f - press_x) <= 1.0f);
    event = pointer_event(PlatformEventKind::PointerRelease, press_x, y);
    fixture_frame_with_events(&fixture, &event, 1);

    // A press in the strip while there is no scrollbar is a press on the area.
    frame_at_line(&fixture, 0, 0.0f);
    fixture_frame(&fixture);
    event = pointer_event(PlatformEventKind::PointerPress, press_x, y);
    result = fixture_frame_with_events(&fixture, &event, 1);
    CHECK(result.was_pressed && !scrollbar_is_shown(&fixture));
    event = pointer_event(PlatformEventKind::PointerRelease, press_x, y);
    fixture_frame_with_events(&fixture, &event, 1);
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

// A Scroll over the viewport that is no gesture: it scrolls by both of its deltas.
static PlatformEvent scroll_event(const Fixture *fixture, float delta_x, float delta_y) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::Scroll;
    event.scroll_phase = ScrollPhase::Single;
    event.x = fixture->geometry.viewport.x + 20.0f;
    event.y = fixture->geometry.viewport.y + 20.0f;
    event.delta_x = delta_x;
    event.delta_y = delta_y;
    return event;
}

static uint64_t top_line(const Fixture *fixture) {
    return document_line_at_offset(&fixture->document, fixture->view.scroll.top_offset);
}

static bool is_near(float value, float expected) {
    return fabsf(value - expected) < 0.001f;
}

// Scroll input goes to the right until the cell behind the end of the widest row of the frame is
// the last whole cell in view, which is where the track ends, and from further right it only
// goes back ("Scrolling" at editor_area_update).
static void test_scroll_input_ends_at_the_rows() {
    Arena arena = arena_create(4 << 20);
    Fixture fixture = {};
    fixture_create(&fixture, 1.0f, text_with_a_wide_line(&arena, 200), Language::PlainText);
    fixture_set_rectangle(&fixture);
    fixture_frame(&fixture);
    float cell_width = fixture.ui.metrics.cell_width;
    float cell_height = fixture.ui.metrics.cell_height;
    double extent = (double)WIDE_CELL_COUNT + 1.0;
    float first_cell_limit = (float)(WIDE_CELL_COUNT + 1 - CELL_COUNT);

    // Rows that fit: nothing moves sideways, by a part of a cell or by a million cells, alone or
    // on the way down, and the view scrolls down all the same.
    const float deltas[] = {-0.5f, -cell_width, -500.0f, -1.0e6f * cell_width, -INFINITY};
    for (float delta : deltas) {
        PlatformEvent scroll = scroll_event(&fixture, delta, 0.0f);
        EditorAreaResult result = fixture_frame_with_events(&fixture, &scroll, 1);
        CHECK(!result.did_scroll && fixture.view.scroll.first_cell == 0.0f && top_line(&fixture) == 0);
        CHECK(!scrollbar_is_shown(&fixture) && strip_is_empty(&fixture));
    }
    PlatformEvent scroll = scroll_event(&fixture, -500.0f, -3.0f * cell_height);
    EditorAreaResult result = fixture_frame_with_events(&fixture, &scroll, 1);
    CHECK(result.did_scroll && fixture.view.scroll.first_cell == 0.0f && top_line(&fixture) == 3);
    scroll = scroll_event(&fixture, 500.0f, 0.0f);
    result = fixture_frame_with_events(&fixture, &scroll, 1);
    CHECK(!result.did_scroll && fixture.view.scroll.first_cell == 0.0f);

    // The wide line in view: by cells and parts of them up to the cell behind its end, where the
    // thumb is at the end of the track, and no further.
    frame_at_line(&fixture, WIDE_LINE - 3, 0.0f);
    scroll = scroll_event(&fixture, -100.0f * cell_width, 0.0f);
    result = fixture_frame_with_events(&fixture, &scroll, 1);
    CHECK(result.did_scroll && is_near(fixture.view.scroll.first_cell, 100.0f));
    scroll = scroll_event(&fixture, -0.25f * cell_width, 0.0f);
    fixture_frame_with_events(&fixture, &scroll, 1);
    CHECK(is_near(fixture.view.scroll.first_cell, 100.25f));
    scroll = scroll_event(&fixture, -(first_cell_limit - 100.5f) * cell_width, 0.0f);
    fixture_frame_with_events(&fixture, &scroll, 1);
    CHECK(is_near(fixture.view.scroll.first_cell, first_cell_limit - 0.25f));
    scroll = scroll_event(&fixture, -cell_width, 0.0f);
    result = fixture_frame_with_events(&fixture, &scroll, 1);
    CHECK(result.did_scroll && is_near(fixture.view.scroll.first_cell, first_cell_limit));
    for (float delta : deltas) {
        scroll = scroll_event(&fixture, delta, 0.0f);
        fixture_frame_with_events(&fixture, &scroll, 1);
        CHECK(is_near(fixture.view.scroll.first_cell, first_cell_limit) && top_line(&fixture) == WIDE_LINE - 3);
        CHECK(strip_shows(&fixture, (double)fixture.view.scroll.first_cell, extent));
    }
    StripLook look = strip_look(&fixture);
    Rectangle track = fixture.geometry.horizontal_scrollbar;
    CHECK(look.thumb.x + look.thumb.width == track.x + track.width);
    // Several events in one frame end there too.
    PlatformEvent events[3] = {scroll_event(&fixture, 50.0f * cell_width, 0.0f),
                               scroll_event(&fixture, -400.0f * cell_width, 0.0f),
                               scroll_event(&fixture, -400.0f * cell_width, 0.0f)};
    fixture_frame_with_events(&fixture, events, 3);
    CHECK(is_near(fixture.view.scroll.first_cell, first_cell_limit));
    // Back to the left it goes freely, and down to cell 0.
    scroll = scroll_event(&fixture, 30.0f * cell_width, 0.0f);
    result = fixture_frame_with_events(&fixture, &scroll, 1);
    CHECK(result.did_scroll && is_near(fixture.view.scroll.first_cell, first_cell_limit - 30.0f));
    scroll = scroll_event(&fixture, 1.0e6f, 0.0f);
    fixture_frame_with_events(&fixture, &scroll, 1);
    CHECK(fixture.view.scroll.first_cell == 0.0f);

    // The widest row of the frame decides, wherever it stands: as the last row and as the first
    // one it lets the view go to its end, and one row further up or down there is nothing to go to.
    const uint32_t lines_with_the_wide_row[] = {WIDE_LINE - ROW_COUNT + 1, WIDE_LINE};
    for (uint32_t line : lines_with_the_wide_row) {
        frame_at_line(&fixture, line, 0.0f);
        scroll = scroll_event(&fixture, -1.0e6f, 0.0f);
        fixture_frame_with_events(&fixture, &scroll, 1);
        CHECK(is_near(fixture.view.scroll.first_cell, first_cell_limit));
    }
    const uint32_t lines_without_the_wide_row[] = {WIDE_LINE - ROW_COUNT, WIDE_LINE + 1};
    for (uint32_t line : lines_without_the_wide_row) {
        frame_at_line(&fixture, line, 0.0f);
        scroll = scroll_event(&fixture, -1.0e6f, 0.0f);
        result = fixture_frame_with_events(&fixture, &scroll, 1);
        CHECK(!result.did_scroll && fixture.view.scroll.first_cell == 0.0f);
    }
    // The rows as they are before the event scrolls: one that brings the wide line into view
    // does not yet go sideways, and one that takes it out of view still does.
    frame_at_line(&fixture, WIDE_LINE - ROW_COUNT, 0.0f);
    scroll = scroll_event(&fixture, -40.0f * cell_width, -cell_height);
    fixture_frame_with_events(&fixture, &scroll, 1);
    CHECK(fixture.view.scroll.first_cell == 0.0f && top_line(&fixture) == WIDE_LINE - ROW_COUNT + 1);
    fixture_frame_with_events(&fixture, &scroll, 1);
    CHECK(is_near(fixture.view.scroll.first_cell, 40.0f) && top_line(&fixture) == WIDE_LINE - ROW_COUNT + 2);
    frame_at_line(&fixture, WIDE_LINE, 0.0f);
    fixture_frame_with_events(&fixture, &scroll, 1);
    CHECK(is_near(fixture.view.scroll.first_cell, 40.0f) && top_line(&fixture) == WIDE_LINE + 1);

    // Scrolled further than the rows reach, as the view is now that the wide line has left: scroll
    // input does not take it further, and takes it back by what it says.
    scroll = scroll_event(&fixture, -1.0e6f, 0.0f);
    result = fixture_frame_with_events(&fixture, &scroll, 1);
    CHECK(!result.did_scroll && is_near(fixture.view.scroll.first_cell, 40.0f));
    CHECK(
        strip_shows(&fixture, (double)fixture.view.scroll.first_cell, (double)fixture.view.scroll.first_cell + CELL_COUNT));
    scroll = scroll_event(&fixture, 15.0f * cell_width, 0.0f);
    result = fixture_frame_with_events(&fixture, &scroll, 1);
    CHECK(result.did_scroll && is_near(fixture.view.scroll.first_cell, 25.0f));
    scroll = scroll_event(&fixture, -15.0f * cell_width, 0.0f);
    result = fixture_frame_with_events(&fixture, &scroll, 1);
    CHECK(!result.did_scroll && is_near(fixture.view.scroll.first_cell, 25.0f));
    // The same beyond the end of the wide line with that line in view.
    frame_at_line(&fixture, WIDE_LINE - 3, 400.0f);
    result = fixture_frame_with_events(&fixture, &scroll, 1);
    CHECK(!result.did_scroll && fixture.view.scroll.first_cell == 400.0f);
    scroll = scroll_event(&fixture, 50.0f * cell_width, 0.0f);
    fixture_frame_with_events(&fixture, &scroll, 1);
    CHECK(is_near(fixture.view.scroll.first_cell, 350.0f));
    // A view whose cell is not a number is at cell 0, and scrolling leaves it at a number.
    frame_at_line(&fixture, WIDE_LINE - 3, NAN);
    scroll = scroll_event(&fixture, -1.0e6f, 0.0f);
    fixture_frame_with_events(&fixture, &scroll, 1);
    CHECK(fixture.view.scroll.first_cell == 0.0f);
    fixture_frame_with_events(&fixture, &scroll, 1);
    CHECK(is_near(fixture.view.scroll.first_cell, first_cell_limit));

    // A row of exactly the cells of the viewport leaves one cell to go to: the one behind its
    // end, where the caret stands. With one cell less everything is in view.
    fixture_destroy(&fixture);
    for (uint32_t cell_count = CELL_COUNT - 1; cell_count <= CELL_COUNT; cell_count += 1) {
        uint8_t line[CELL_COUNT + 1];
        memset(line, 'x', sizeof(line));
        line[cell_count] = '\n';
        fixture_create(&fixture, 1.0f, {line, cell_count + 1}, Language::PlainText);
        fixture_set_rectangle(&fixture);
        fixture_frame(&fixture);
        scroll = scroll_event(&fixture, -1.0e6f, 0.0f);
        fixture_frame_with_events(&fixture, &scroll, 1);
        CHECK(fixture.view.scroll.first_cell == (cell_count == CELL_COUNT ? 1.0f : 0.0f));
        fixture_destroy(&fixture);
    }

    // Ghost rows count as rows, while they are shown.
    fixture_create(&fixture, 1.0f, string_literal("one\ntwo\nthree\n"), Language::PlainText);
    fixture_set_rectangle(&fixture);
    StringBuilder base = string_builder_create(1024, &arena);
    string_builder_append(&base, string_literal("one\n"));
    for (uint32_t cell = 0; cell < 200; cell += 1) string_builder_append_byte(&base, 'g');
    string_builder_append(&base, string_literal("\ntwo\nthree\n"));
    fixture_set_base(&fixture, string_builder_string(&base));
    fixture.settings.should_show_ghost_rows = false;
    fixture_frame(&fixture);
    scroll = scroll_event(&fixture, -1.0e6f, 0.0f);
    fixture_frame_with_events(&fixture, &scroll, 1);
    CHECK(fixture.view.scroll.first_cell == 0.0f);
    fixture.settings.should_show_ghost_rows = true;
    fixture_frame(&fixture);
    fixture_frame_with_events(&fixture, &scroll, 1);
    CHECK(is_near(fixture.view.scroll.first_cell, (float)(201 - CELL_COUNT)));

    // With soft wrap nothing scrolls sideways.
    fixture.settings.should_wrap_lines = true;
    fixture_frame(&fixture);
    fixture_frame_with_events(&fixture, &scroll, 1);
    CHECK(fixture.view.scroll.first_cell == 0.0f);
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

// Rows of SEGMENT_SIZE_LIMIT bytes: the frame measures them within its limit and stays within the
// time of a frame, for letters and for the bytes that are slowest to cut into clusters.
static void test_cost() {
    Arena arena = arena_create(64 << 20);
    const uint32_t row_count = 200;
    const uint32_t row_size = 3 * (SEGMENT_SIZE_LIMIT / 3);
    const char *const names[] = {"letters", "wide clusters", "invalid bytes", "letters with combining marks"};
    const String units[] = {string_literal("abc"), string_literal("\xE6\xBC\xA2"), string_literal("\xFF\xFE\x80"),
                            string_literal("e\xCC\x81")};
    const uint32_t unit_cell_counts[] = {3, 2, 0, 1};
    for (uint32_t index = 0; index < 4; index += 1) {
        arena_rewind(&arena, 0);
        StringBuilder text = string_builder_create((uint64_t)row_count * (row_size + 1), &arena);
        for (uint32_t row = 0; row < row_count; row += 1) {
            // The last rows are twice as wide as a row of letters, and too far down to be measured.
            String unit = row < row_count - 8 ? units[index] : string_literal("\tx\t");
            for (uint32_t offset = 0; offset < row_size; offset += 3) string_builder_append(&text, unit);
            string_builder_append_byte(&text, '\n');
        }
        ASSERT(!text.is_truncated);
        Fixture fixture = {};
        fixture_create_unlexed(&fixture, 1.0f, string_builder_string(&text), Language::PlainText);
        glyph_atlas_destroy(&fixture.atlas);
        glyph_atlas_create(&fixture.atlas, {}, FONT_SIZE_MINIMUM, 1.0f, 1.2f);
        UiMetrics metrics = ui_metrics(&fixture.atlas);
        fixture.frame_width = 1200.0f;
        fixture.frame_height = (float)row_count * metrics.cell_height + floorf(1.5f * metrics.cell_width);
        fixture.rectangle = {0.0f, 0.0f, fixture.frame_width, fixture.frame_height};
        fixture_frame(&fixture);
        fixture_frame(&fixture);
        CHECK(fixture.geometry.viewport_row_count == row_count && scrollbar_is_shown(&fixture));
        uint64_t frame_nanoseconds = fixture.update_thread_nanoseconds;
        StripLook look = strip_look(&fixture);
        Rectangle track = fixture.geometry.horizontal_scrollbar;
        CHECK(look.thumb_count == 1 && look.thumb.x == track.x);
        // What the thumb says about the extent: that of the rows the limit lets the frame measure.
        if (unit_cell_counts[index] != 0) {
            double extent = (double)(row_size / 3 * unit_cell_counts[index]) + 1.0;
            double thumb_width = floor((double)track.width * (double)fixture.geometry.viewport_cell_count / extent + 0.5);
            CHECK((double)look.thumb.width == maximum(thumb_width, (double)metrics.row_height));
        }
        // While the thumb is held nothing is measured: the difference is what measuring costs.
        PlatformEvent press = pointer_event(PlatformEventKind::PointerPress, look.thumb.x + 2.0f, track.y + 2.0f);
        fixture_frame_with_events(&fixture, &press, 1);
        fixture_frame(&fixture);
        printf(
            "200 rows of %u bytes of %s in view: a frame takes %llu us of this thread, %llu us without measuring the rows\n",
            row_size, names[index], (unsigned long long)(frame_nanoseconds / 1000),
            (unsigned long long)(fixture.update_thread_nanoseconds / 1000));
        // The numbers of the optimized build are the ones that count; the check is that no
        // configuration comes near the time of measuring every row.
        CHECK(frame_nanoseconds < 500ull * 1000 * 1000);
        // Scroll input is not held to the rows that were measured, since a row that was not may
        // be wider: it goes as far as the view lets it, here beyond the end of the widest row.
        PlatformEvent release = pointer_event(PlatformEventKind::PointerRelease, look.thumb.x + 2.0f, track.y + 2.0f);
        fixture_frame_with_events(&fixture, &release, 1);
        CHECK(fixture.view.scroll.first_cell == 0.0f);
        PlatformEvent scroll = scroll_event(&fixture, -1.0e9f, 0.0f);
        fixture_frame_with_events(&fixture, &scroll, 1);
        CHECK(fixture.view.scroll.first_cell == (float)VIEW_FIRST_CELL_LIMIT);
        printf("    that frame with scroll input to the right takes %llu us of this thread\n",
               (unsigned long long)(fixture.update_thread_nanoseconds / 1000));
        CHECK(fixture.update_thread_nanoseconds < 500ull * 1000 * 1000);
        fixture_destroy(&fixture);
    }
    arena_destroy(&arena);
}

int main() {
    test_when_it_is_shown();
    test_room();
    test_dragging();
    test_scroll_input_ends_at_the_rows();
    test_cost();
    return test_finish("app_editor_area_horizontal_scrollbar");
}
