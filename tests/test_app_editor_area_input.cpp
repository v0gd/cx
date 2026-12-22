#include "test_app_editor_area_fixture.h"

// Pointer and scroll input: presses at pixel positions against offsets written down by hand and
// against view_press_pointer called with the row and cell the pixel stands for.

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

static float pixel_x(const Fixture *fixture, float cell) {
    return fixture->geometry.viewport.x + cell * fixture->ui.metrics.cell_width;
}

static float pixel_y(const Fixture *fixture, float row) {
    return fixture->geometry.viewport.y + (row + 0.5f) * fixture->ui.metrics.cell_height;
}

// A press and a release at (x, y), each in a frame of its own.
static EditorAreaResult fixture_press(Fixture *fixture, float x, float y, uint8_t modifiers, uint8_t press_count) {
    PlatformEvent press = pointer_event(PlatformEventKind::PointerPress, x, y, modifiers, press_count);
    EditorAreaResult result = fixture_frame_with_events(fixture, &press, 1);
    PlatformEvent release = pointer_event(PlatformEventKind::PointerRelease, x, y, modifiers, 0);
    fixture_frame_with_events(fixture, &release, 1);
    return result;
}

static uint64_t press_caret_offset(Fixture *fixture, float row, float cell) {
    fixture_press(fixture, pixel_x(fixture, cell), pixel_y(fixture, row), 0, 1);
    CHECK(fixture->view.selections.count == 1);
    const Selection *selection = &fixture->view.selections.items[0];
    CHECK(selection->anchor_offset == selection->caret_offset);
    return selection->caret_offset;
}

static bool views_have_equal_selections(const View *a, const View *b) {
    if (a->selections.count != b->selections.count || a->main_selection_index != b->main_selection_index) return false;
    for (uint64_t index = 0; index < a->selections.count; index += 1) {
        const Selection *left = &a->selections.items[index];
        const Selection *right = &b->selections.items[index];
        if (left->anchor_offset != right->anchor_offset || left->caret_offset != right->caret_offset) return false;
    }
    return true;
}

static void test_presses_by_hand() {
    Fixture fixture = {};
    // Offsets: line 0 at 0, line 1 at 7, line 2 at 8, line 3 at 20, line 4 at 24.
    fixture_create(&fixture, 1.0f, string_literal("ab\tdef\n\n\xE6\xBC\xA2\xE5\xAD\x97 wide\nx\x01y\nlast"),
                   Language::PlainText);
    fixture.settings.tab_width = 4;
    fixture.rectangle = {40.0f, 30.0f, 700.0f, 400.0f};
    EditorAreaResult result = fixture_frame(&fixture);
    CHECK(!result.was_pressed);

    CHECK(press_caret_offset(&fixture, 0.0f, 0.2f) == 0);
    CHECK(press_caret_offset(&fixture, 0.0f, 0.8f) == 1);
    CHECK(press_caret_offset(&fixture, 0.0f, 1.6f) == 2);
    // The tab character covers cells 2 and 3.
    CHECK(press_caret_offset(&fixture, 0.0f, 2.4f) == 2);
    CHECK(press_caret_offset(&fixture, 0.0f, 3.6f) == 3);
    CHECK(press_caret_offset(&fixture, 0.0f, 4.3f) == 3);
    CHECK(press_caret_offset(&fixture, 0.0f, 4.7f) == 4);
    // Behind the end of a row, and anywhere on an empty row.
    CHECK(press_caret_offset(&fixture, 0.0f, 30.0f) == 6);
    CHECK(press_caret_offset(&fixture, 1.0f, 12.0f) == 7);
    // Wide clusters: cells 0-1 and 2-3.
    CHECK(press_caret_offset(&fixture, 2.0f, 0.7f) == 8);
    CHECK(press_caret_offset(&fixture, 2.0f, 1.3f) == 11);
    CHECK(press_caret_offset(&fixture, 2.0f, 2.9f) == 11);
    CHECK(press_caret_offset(&fixture, 2.0f, 3.2f) == 14);
    CHECK(press_caret_offset(&fixture, 2.0f, 4.6f) == 15);
    // The escape covers cells 1 and 2.
    CHECK(press_caret_offset(&fixture, 3.0f, 1.8f) == 21);
    CHECK(press_caret_offset(&fixture, 3.0f, 2.2f) == 22);
    // Below the last row: the last row.
    CHECK(press_caret_offset(&fixture, 12.0f, 2.2f) == 26);
    CHECK(press_caret_offset(&fixture, 12.0f, 80.0f) == 28);

    // The frame of the press reports it; the next does not.
    PlatformEvent press =
        pointer_event(PlatformEventKind::PointerPress, pixel_x(&fixture, 1.0f), pixel_y(&fixture, 4.0f), 0, 1);
    result = fixture_frame_with_events(&fixture, &press, 1);
    CHECK(result.was_pressed && !result.did_scroll && !result.needs_another_frame);
    PlatformEvent release = pointer_event(PlatformEventKind::PointerRelease, press.x, press.y, 0, 0);
    result = fixture_frame_with_events(&fixture, &release, 1);
    CHECK(!result.was_pressed);
    // The right button is not the area's.
    press.button = PointerButton::Right;
    press.x = pixel_x(&fixture, 0.0f);
    press.y = pixel_y(&fixture, 0.0f);
    fixture_frame_with_events(&fixture, &press, 1);
    release.button = PointerButton::Right;
    fixture_frame_with_events(&fixture, &release, 1);
    CHECK(fixture.view.selections.items[0].caret_offset == 25);

    // Shift extends, Option adds, two presses select the word, three the line.
    fixture_press(&fixture, pixel_x(&fixture, 4.2f), pixel_y(&fixture, 2.0f), MODIFIER_SHIFT, 1);
    CHECK(fixture.view.selections.count == 1);
    CHECK(fixture.view.selections.items[0].anchor_offset == 25 && fixture.view.selections.items[0].caret_offset == 14);
    fixture_press(&fixture, pixel_x(&fixture, 0.9f), pixel_y(&fixture, 0.0f), MODIFIER_OPTION, 1);
    CHECK(fixture.view.selections.count == 2 && fixture.view.main_selection_index == 0);
    CHECK(fixture.view.selections.items[0].caret_offset == 1);
    fixture_press(&fixture, pixel_x(&fixture, 6.5f), pixel_y(&fixture, 2.0f), 0, 2);
    CHECK(fixture.view.selections.count == 1);
    CHECK(fixture.view.selections.items[0].anchor_offset == 15 && fixture.view.selections.items[0].caret_offset == 19);
    fixture_press(&fixture, pixel_x(&fixture, 6.5f), pixel_y(&fixture, 2.0f), 0, 3);
    CHECK(fixture.view.selections.items[0].anchor_offset == 8 && fixture.view.selections.items[0].caret_offset == 20);

    // A press in the gutter selects the line, a drag there selects lines.
    float gutter_x = fixture.geometry.gutter.x + 2.0f;
    press = pointer_event(PlatformEventKind::PointerPress, gutter_x, pixel_y(&fixture, 0.0f), 0, 1);
    result = fixture_frame_with_events(&fixture, &press, 1);
    CHECK(result.was_pressed);
    CHECK(fixture.view.selections.items[0].anchor_offset == 0 && fixture.view.selections.items[0].caret_offset == 7);
    PlatformEvent move = pointer_event(PlatformEventKind::PointerMove, gutter_x, pixel_y(&fixture, 3.0f), 0, 0);
    fixture_frame_with_events(&fixture, &move, 1);
    CHECK(fixture.view.selections.items[0].anchor_offset == 0 && fixture.view.selections.items[0].caret_offset == 24);
    release = pointer_event(PlatformEventKind::PointerRelease, gutter_x, pixel_y(&fixture, 3.0f), 0, 0);
    fixture_frame_with_events(&fixture, &release, 1);

    // A drag: press, moves and release, here all in one frame; a move after the release is none.
    PlatformEvent events[5] = {
        pointer_event(PlatformEventKind::PointerPress, pixel_x(&fixture, 0.9f), pixel_y(&fixture, 0.0f), 0, 1),
        pointer_event(PlatformEventKind::PointerMove, pixel_x(&fixture, 9.0f), pixel_y(&fixture, 1.0f), 0, 0),
        pointer_event(PlatformEventKind::PointerMove, pixel_x(&fixture, 3.3f), pixel_y(&fixture, 2.0f), 0, 0),
        pointer_event(PlatformEventKind::PointerRelease, pixel_x(&fixture, 3.3f), pixel_y(&fixture, 2.0f), 0, 0),
        pointer_event(PlatformEventKind::PointerMove, pixel_x(&fixture, 1.0f), pixel_y(&fixture, 4.0f), 0, 0),
    };
    fixture_frame_with_events(&fixture, events, 5);
    CHECK(fixture.view.selections.count == 1);
    CHECK(fixture.view.selections.items[0].anchor_offset == 1 && fixture.view.selections.items[0].caret_offset == 14);
    // The same drag over three frames, backward.
    press = pointer_event(PlatformEventKind::PointerPress, pixel_x(&fixture, 3.3f), pixel_y(&fixture, 2.0f), 0, 1);
    fixture_frame_with_events(&fixture, &press, 1);
    move = pointer_event(PlatformEventKind::PointerMove, pixel_x(&fixture, 0.9f), pixel_y(&fixture, 0.0f), 0, 0);
    fixture_frame_with_events(&fixture, &move, 1);
    CHECK(fixture.view.selections.items[0].anchor_offset == 14 && fixture.view.selections.items[0].caret_offset == 1);
    release = pointer_event(PlatformEventKind::PointerRelease, move.x, move.y, 0, 0);
    fixture_frame_with_events(&fixture, &release, 1);
    move = pointer_event(PlatformEventKind::PointerMove, pixel_x(&fixture, 2.0f), pixel_y(&fixture, 4.0f), 0, 0);
    fixture_frame_with_events(&fixture, &move, 1);
    CHECK(fixture.view.selections.items[0].anchor_offset == 14 && fixture.view.selections.items[0].caret_offset == 1);

    // The pointer is a text beam over the viewport, not over the gutter or the scrollbar.
    CHECK(fixture.ui.pointer_shape == PointerShape::TextBeam);
    move.x = gutter_x;
    fixture_frame_with_events(&fixture, &move, 1);
    CHECK(fixture.ui.pointer_shape != PointerShape::TextBeam);
    move.x = fixture.geometry.scrollbar.x + 2.0f;
    fixture_frame_with_events(&fixture, &move, 1);
    CHECK(fixture.ui.pointer_shape != PointerShape::TextBeam);

    // With cells scrolled out at the left a press counts from the first cell of the row.
    fixture.view.scroll.first_cell = 2.0f;
    fixture_frame(&fixture);
    CHECK(press_caret_offset(&fixture, 2.0f, 0.2f) == 11);
    CHECK(press_caret_offset(&fixture, 0.0f, 2.3f) == 3);
    fixture_destroy(&fixture);
}

// Presses on wrapped rows, ghost rows and rows scrolled in part, compared with a second view that
// is pressed at the row and the cell the pixel stands for.
static void test_presses_against_view() {
    Arena arena = arena_create(4 << 20);
    uint64_t seed = 0x5EED0002;
    StringBuilder text = string_builder_create(1 << 16, &arena);
    StringBuilder base_text = string_builder_create(1 << 16, &arena);
    const char *fragments[] = {"word ", "\t", "\xE6\xBC\xA2\xE5\xAD\x97", "\xF0\x9F\x98\x80", "\x01", "identifier_name ",
                               "(x)"};
    for (uint32_t line = 0; line < 80; line += 1) {
        uint64_t start_size = text.size;
        uint32_t fragment_count = 1 + (uint32_t)(random_next(&seed) % 40);
        for (uint32_t index = 0; index < fragment_count; index += 1) {
            string_builder_append(&text, string_from_c_string(fragments[random_next(&seed) % 7]));
        }
        string_builder_append_byte(&text, '\n');
        uint32_t kind = (uint32_t)(random_next(&seed) % 6);
        // The base has the line, has it changed, has two more lines, or does not have it.
        if (kind != 0) string_builder_append(&base_text, {text.data + start_size, text.size - start_size});
        if (kind == 1)
            string_builder_append(&base_text, string_literal("only in the base\nand another \xE6\xBC\xA2 line\n"));
        if (kind == 2) {
            base_text.size -= 1;
            string_builder_append(&base_text, string_literal(" changed\n"));
        }
    }
    Fixture fixture = {};
    fixture_create(&fixture, 1.0f, string_builder_string(&text), Language::PlainText);
    fixture_set_base(&fixture, string_builder_string(&base_text));
    fixture.rectangle = {20.0f, 10.0f, 500.0f, 500.0f};
    View reference = {};
    view_create(&reference);
    view_follow_document(&reference, &fixture.document);
    uint32_t ghost_press_count = 0;
    uint32_t wrapped_press_count = 0;
    for (uint32_t round = 0; round < 400; round += 1) {
        fixture.settings.should_wrap_lines = round % 2 == 0;
        fixture.settings.should_show_ghost_rows = round % 5 != 4;
        fixture.settings.tab_width = 2 + round % 5;
        EditorAreaResult result = fixture_frame(&fixture);
        Layout layout = fixture_layout(&fixture);
        view_scroll_to_fraction(&fixture.view, &layout, (double)(random_next(&seed) % 1000) / 1000.0,
                                fixture.geometry.viewport_row_count);
        view_scroll_by(&fixture.view, &layout, (float)(random_next(&seed) % 100) / 100.0f,
                       round % 4 == 1 ? (float)(random_next(&seed) % 60) / 4.0f : -1000.0f,
                       fixture.geometry.viewport_row_count, fixture.geometry.viewport_cell_count);
        fixture_frame(&fixture);

        uint32_t row_index = (uint32_t)(random_next(&seed) % fixture.geometry.viewport_row_count);
        float cell_in_view = (float)(random_next(&seed) % 4000) / 100.0f;
        float y_in_row = (float)(random_next(&seed) % 100) / 100.0f;
        uint8_t modifiers = round % 7 == 3 ? MODIFIER_SHIFT : round % 7 == 5 ? MODIFIER_OPTION : 0;
        uint8_t press_count = (uint8_t)(1 + (round % 11 == 7 ? 1 : 0) + (round % 13 == 9 ? 2 : 0));
        float top_y = fixture.geometry.viewport.y -
                      floorf(fixture.view.scroll.top_row_fraction * fixture.ui.metrics.cell_height + 0.5f);
        float x = pixel_x(&fixture, cell_in_view);
        float y = top_y + ((float)row_index + y_in_row) * fixture.ui.metrics.cell_height;
        if (y < fixture.geometry.viewport.y) y = fixture.geometry.viewport.y;

        // The row the model finds by walking from the top row.
        RowIterator iterator;
        row_iterator_set(&iterator, &layout, view_top_row(&fixture.view, &layout));
        uint32_t model_row_index = (uint32_t)floorf((y - top_y) / fixture.ui.metrics.cell_height);
        for (uint32_t index = 0; index < model_row_index; index += 1) {
            if (!row_iterator_next(&iterator)) break;
        }
        if (iterator.row.position.is_ghost) ghost_press_count += 1;
        if (iterator.row.position.row > 0) wrapped_press_count += 1;
        float cell = (x - fixture.geometry.viewport.x +
                      floorf(fixture.view.scroll.first_cell * fixture.ui.metrics.cell_width + 0.5f)) /
                     fixture.ui.metrics.cell_width;
        array_clear(&reference.selections);
        for (uint64_t index = 0; index < fixture.view.selections.count; index += 1) {
            *array_append(&reference.selections) = fixture.view.selections.items[index];
        }
        reference.main_selection_index = fixture.view.main_selection_index;
        view_press_pointer(&reference, &fixture.document, &layout, iterator.row.position, cell, press_count,
                           (modifiers & MODIFIER_SHIFT) != 0, (modifiers & MODIFIER_OPTION) != 0);
        result = fixture_press(&fixture, x, y, modifiers, press_count);
        CHECK(result.was_pressed);
        CHECK(views_have_equal_selections(&fixture.view, &reference));
    }
    CHECK(ghost_press_count > 20 && wrapped_press_count > 20);
    view_destroy(&reference);
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

static String numbered_text(Arena *arena, uint32_t line_count) {
    StringBuilder text = string_builder_create((uint64_t)line_count * 80, arena);
    for (uint32_t line = 0; line < line_count; line += 1) {
        string_builder_append(&text, string_literal("line "));
        string_builder_append_uint64(&text, line);
        string_builder_append(&text, string_literal(" with some text that makes it sixty cells wide, more or less\n"));
    }
    ASSERT(!text.is_truncated);
    return string_builder_string(&text);
}

static PlatformEvent scroll_event(const Fixture *fixture, float delta_x, float delta_y, bool is_delta_in_rows) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::Scroll;
    event.x = pixel_x(fixture, 5.0f);
    event.y = pixel_y(fixture, 5.0f);
    event.delta_x = delta_x;
    event.delta_y = delta_y;
    event.is_delta_in_rows = is_delta_in_rows;
    event.scroll_phase = ScrollPhase::Single;
    return event;
}

// What the horizontal scrollbar takes from the bottom of an area whose lines are not wrapped.
static float strip_height(const Fixture *fixture) {
    return floorf(1.5f * ui_metrics(&fixture->atlas).cell_width);
}

static void test_scroll_events() {
    Arena arena = arena_create(4 << 20);
    Fixture fixture = {};
    fixture_create(&fixture, 1.0f, numbered_text(&arena, 300), Language::PlainText);
    fixture.rectangle = {40.0f, 30.0f, 400.0f, 20.0f * ui_metrics(&fixture.atlas).cell_height + strip_height(&fixture)};
    fixture_frame(&fixture);
    Layout layout = fixture_layout(&fixture);
    UiMetrics metrics = fixture.ui.metrics;
    Color text_color = fixture_color(&fixture, ThemeColor::Text);

    // Three rows in pixels; negative moves the content up.
    PlatformEvent scroll = scroll_event(&fixture, 0.0f, -3.0f * metrics.cell_height, false);
    EditorAreaResult result = fixture_frame_with_events(&fixture, &scroll, 1);
    CHECK(result.did_scroll && !result.was_pressed && !result.needs_another_frame);
    CHECK(view_top_row(&fixture.view, &layout).line == 3 && fixture.view.scroll.top_row_fraction == 0.0f);
    // The frame of the event already shows the new rows.
    CHECK(fixture_has_text(&fixture, 0, 0, "line 3", FontStyle::Regular, text_color));
    result = fixture_frame(&fixture);
    CHECK(!result.did_scroll);
    // A wheel counts rows; two events in one frame add up.
    PlatformEvent events[2] = {scroll_event(&fixture, 0.0f, -2.0f, true), scroll_event(&fixture, 0.0f, -1.5f, true)};
    fixture_frame_with_events(&fixture, events, 2);
    CHECK(view_top_row(&fixture.view, &layout).line == 6 && fixture.view.scroll.top_row_fraction == 0.5f);
    float shift = floorf(0.5f * metrics.cell_height + 0.5f);
    CHECK(fixture_has_glyph(&fixture, pixel_x(&fixture, 5.0f), fixture.geometry.viewport.y - shift, string_literal("6"), 1,
                            FontStyle::Regular, text_color));
    scroll = scroll_event(&fixture, 0.0f, 1.5f * metrics.cell_height, false);
    fixture_frame_with_events(&fixture, &scroll, 1);
    CHECK(view_top_row(&fixture.view, &layout).line == 5 && fixture.view.scroll.top_row_fraction == 0.0f);
    // Past the start it stops at the first row.
    scroll = scroll_event(&fixture, 0.0f, 1.0e6f, false);
    result = fixture_frame_with_events(&fixture, &scroll, 1);
    CHECK(result.did_scroll && view_top_row(&fixture.view, &layout).line == 0);
    result = fixture_frame_with_events(&fixture, &scroll, 1);
    CHECK(!result.did_scroll);
    // Sideways by five cells.
    scroll = scroll_event(&fixture, -5.0f * metrics.cell_width, 0.0f, false);
    result = fixture_frame_with_events(&fixture, &scroll, 1);
    CHECK(result.did_scroll && fixture.view.scroll.first_cell == 5.0f);
    CHECK(fixture_has_text(&fixture, 0, 0, "0 with", FontStyle::Regular, text_color));
    // An event over another part of the window is not the area's.
    scroll = scroll_event(&fixture, 0.0f, -3.0f * metrics.cell_height, false);
    scroll.x = 5.0f;
    scroll.y = 5.0f;
    result = fixture_frame_with_events(&fixture, &scroll, 1);
    CHECK(!result.did_scroll);
    // Deltas that are no numbers or absurd leave a view that still draws.
    float absurd[] = {NAN, INFINITY, -INFINITY, -1.0e30f, 1.0e30f};
    for (float value : absurd) {
        events[0] = scroll_event(&fixture, value, value, false);
        events[1] = scroll_event(&fixture, value, -value, true);
        fixture_frame_with_events(&fixture, events, 2);
        CHECK(fixture.view.scroll.first_cell >= 0.0f && fixture.view.scroll.top_offset <= fixture.document.size);
        fixture_frame(&fixture);
    }
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

// A drag held below or above the viewport scrolls every frame, faster the further away it is held.
static void test_drag_scrolls() {
    Arena arena = arena_create(4 << 20);
    Fixture fixture = {};
    fixture_create(&fixture, 1.0f, numbered_text(&arena, 300), Language::PlainText);
    UiMetrics metrics = ui_metrics(&fixture.atlas);
    fixture.rectangle = {40.0f, 200.0f, 400.0f, 20.0f * metrics.cell_height + strip_height(&fixture)};
    fixture_frame(&fixture);
    Layout layout = fixture_layout(&fixture);
    // The last pixel row of the viewport: a pointer one pixel below it is one pixel away.
    float bottom = fixture.geometry.viewport.y + fixture.geometry.viewport.height - 1.0f;

    PlatformEvent press =
        pointer_event(PlatformEventKind::PointerPress, pixel_x(&fixture, 2.0f), pixel_y(&fixture, 1.0f), 0, 1);
    EditorAreaResult result = fixture_frame_with_events(&fixture, &press, 1);
    CHECK(!result.needs_another_frame && fixture.view.selections.items[0].caret_offset == 67 + 2);
    // Four row heights below the viewport: half a row per frame.
    PlatformEvent move =
        pointer_event(PlatformEventKind::PointerMove, pixel_x(&fixture, 2.0f), bottom + 4.0f * metrics.cell_height, 0, 0);
    result = fixture_frame_with_events(&fixture, &move, 1);
    CHECK(result.needs_another_frame && result.did_scroll);
    CHECK(view_top_row(&fixture.view, &layout).line == 0 && fixture.view.scroll.top_row_fraction == 0.5f);
    for (uint32_t frame = 0; frame < 9; frame += 1) {
        result = fixture_frame(&fixture);
        CHECK(result.needs_another_frame && result.did_scroll);
    }
    CHECK(view_top_row(&fixture.view, &layout).line == 5 && fixture.view.scroll.top_row_fraction == 0.0f);
    // The selection reaches to the last row in view: lines 5 to 24 fill the viewport.
    const Selection *selection = &fixture.view.selections.items[0];
    CHECK(selection->anchor_offset == 69);
    CHECK(document_line_at_offset(&fixture.document, selection->caret_offset) == 24);
    // Twice as far: twice as fast.
    move.y = bottom + 8.0f * metrics.cell_height;
    fixture_frame_with_events(&fixture, &move, 1);
    CHECK(view_top_row(&fixture.view, &layout).line == 6 && fixture.view.scroll.top_row_fraction == 0.0f);
    // Far away: one viewport per frame.
    move.y = bottom + 100000.0f;
    fixture_frame_with_events(&fixture, &move, 1);
    CHECK(view_top_row(&fixture.view, &layout).line == 26);
    // Back inside nothing scrolls and no frame is asked for.
    move.y = pixel_y(&fixture, 3.0f);
    result = fixture_frame_with_events(&fixture, &move, 1);
    CHECK(!result.needs_another_frame && !result.did_scroll);
    CHECK(document_line_at_offset(&fixture.document, fixture.view.selections.items[0].caret_offset) == 29);
    // Above the viewport: up, and the selection turns around its anchor.
    move.y = fixture.rectangle.y - 8.0f * metrics.cell_height;
    result = fixture_frame_with_events(&fixture, &move, 1);
    CHECK(result.needs_another_frame);
    CHECK(view_top_row(&fixture.view, &layout).line == 25);
    for (uint32_t frame = 0; frame < 40; frame += 1) result = fixture_frame(&fixture);
    // At the first row there is nothing left to scroll.
    CHECK(view_top_row(&fixture.view, &layout).line == 0 && !result.needs_another_frame && !result.did_scroll);
    CHECK(fixture.view.selections.items[0].anchor_offset == 69 && fixture.view.selections.items[0].caret_offset == 2);
    // After the release the pointer outside scrolls nothing.
    move.y = bottom + 8.0f * metrics.cell_height;
    PlatformEvent release = pointer_event(PlatformEventKind::PointerRelease, move.x, move.y, 0, 0);
    PlatformEvent events[2] = {move, release};
    fixture_frame_with_events(&fixture, events, 2);
    result = fixture_frame(&fixture);
    CHECK(!result.needs_another_frame && !result.did_scroll);
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

static bool fixture_find_thumb(const Fixture *fixture, Rectangle *thumb) {
    Rectangle track = fixture->geometry.scrollbar;
    Color track_color = fixture_color(fixture, ThemeColor::ScrollbarTrack);
    for (uint64_t index = 0; index < fixture->list.instances.count; index += 1) {
        const DrawInstance *instance = &fixture->list.instances.items[index];
        if (instance->kind != DrawKind::Rectangle || color_equals(instance->color, track_color)) continue;
        if (instance->x < track.x || instance->x > track.x + 2.0f || instance->height == track.height) continue;
        if (!color_equals(instance->color, fixture_color(fixture, ThemeColor::ScrollbarThumb)) &&
            !color_equals(instance->color, fixture_color(fixture, ThemeColor::ScrollbarThumbHovered))) {
            continue;
        }
        *thumb = {instance->x, instance->y, instance->width, instance->height};
        return true;
    }
    return false;
}

static void test_scrollbar() {
    Arena arena = arena_create(4 << 20);
    Fixture fixture = {};
    fixture_create(&fixture, 1.0f, numbered_text(&arena, 400), Language::PlainText);
    UiMetrics metrics = ui_metrics(&fixture.atlas);
    fixture.rectangle = {40.0f, 30.0f, 400.0f, 40.0f * metrics.cell_height + strip_height(&fixture)};
    fixture_frame(&fixture);
    Layout layout = fixture_layout(&fixture);
    Rectangle track = fixture.geometry.scrollbar;
    Rectangle thumb = {};
    // Rows 0 to 380 can be the first one: the track stands for them and the 40 rows the viewport
    // shows from the last of them on, and the thumb is the part of it that the viewport is.
    CHECK(fixture_find_thumb(&fixture, &thumb));
    CHECK(thumb.y == track.y);
    CHECK(fabsf(thumb.height - track.height * 40.0f / 420.0f) <= 1.0f);

    // A press on the track puts the middle of the thumb there.
    float track_x = track.x + track.width / 2.0f;
    float press_y = track.y + track.height * 0.5f;
    PlatformEvent press = pointer_event(PlatformEventKind::PointerPress, track_x, press_y, 0, 1);
    EditorAreaResult result = fixture_frame_with_events(&fixture, &press, 1);
    CHECK(result.did_scroll && !result.was_pressed);
    result = fixture_frame(&fixture);
    CHECK(fixture_find_thumb(&fixture, &thumb));
    CHECK(fabsf(thumb.y + thumb.height / 2.0f - press_y) <= 1.5f);
    // The last row can stand in the middle of the viewport: 381 rows can be the first.
    uint64_t top_line = view_top_row(&fixture.view, &layout).line;
    CHECK(top_line >= 188 && top_line <= 192);
    // Dragging the thumb by 100 pixels moves it by 100 pixels.
    float thumb_before = thumb.y;
    PlatformEvent move = pointer_event(PlatformEventKind::PointerMove, track_x, press_y + 100.0f, 0, 0);
    result = fixture_frame_with_events(&fixture, &move, 1);
    CHECK(result.did_scroll);
    fixture_frame(&fixture);
    CHECK(fixture_find_thumb(&fixture, &thumb));
    CHECK(fabsf(thumb.y - thumb_before - 100.0f) <= 1.5f);
    double travel = (double)(track.height - thumb.height);
    uint64_t expected_line = (uint64_t)((double)(thumb.y - track.y) / travel * 381.0);
    top_line = view_top_row(&fixture.view, &layout).line;
    CHECK(top_line + 2 >= expected_line && top_line <= expected_line + 2);
    // To the end: the thumb touches the end of the track, the last line is in view.
    move.y = track.y + track.height + 500.0f;
    fixture_frame_with_events(&fixture, &move, 1);
    fixture_frame(&fixture);
    CHECK(fixture_find_thumb(&fixture, &thumb));
    CHECK(fabsf(thumb.y + thumb.height - (track.y + track.height)) <= 1.5f);
    top_line = view_top_row(&fixture.view, &layout).line;
    CHECK(top_line >= 379 && top_line <= 381);
    // To the start.
    move.y = track.y - 500.0f;
    fixture_frame_with_events(&fixture, &move, 1);
    CHECK(view_top_row(&fixture.view, &layout).line == 0);
    PlatformEvent release = pointer_event(PlatformEventKind::PointerRelease, move.x, move.y, 0, 0);
    fixture_frame_with_events(&fixture, &release, 1);
    // The drag of the scrollbar selected nothing.
    CHECK(fixture.view.selections.count == 1 && fixture.view.selections.items[0].caret_offset == 0);

    // Scrolling by the view moves the thumb in proportion.
    view_scroll_by(&fixture.view, &layout, 190.5f, 0.0f, fixture.geometry.viewport_row_count,
                   fixture.geometry.viewport_cell_count);
    fixture_frame(&fixture);
    CHECK(fixture_find_thumb(&fixture, &thumb));
    CHECK(fabsf(thumb.y - track.y - (float)(travel * 190.5 / 381.0)) <= 1.5f);
    // With everything in view there is no thumb.
    fixture_destroy(&fixture);
    fixture_create(&fixture, 1.0f, string_literal("one\ntwo"), Language::PlainText);
    fixture_frame(&fixture);
    CHECK(!fixture_find_thumb(&fixture, &thumb));
    CHECK(fixture_count_rectangles(&fixture, fixture.geometry.scrollbar,
                                   fixture_color(&fixture, ThemeColor::ScrollbarTrack)) == 1);
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

int32_t main() {
    Arena arena = arena_create(1 << 16);
    String user_directory = test_user_directory_create(&arena);

    test_presses_by_hand();
    test_presses_against_view();
    test_scroll_events();
    test_drag_scrolls();
    test_scrollbar();

    test_directory_remove(user_directory);
    arena_destroy(&arena);
    return test_finish("app_editor_area_input");
}
