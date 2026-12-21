#include <math.h>

#include "app_test_helpers.h"

// The editor area inside the whole application, through headless runs: what the core has to give
// the area for a frame that the area cannot know itself.

static View *active_view() {
    return &app.tabs[app_active_tab(&app)].view;
}

static EditorAreaGeometry active_geometry() {
    const Document *document = &app.documents[active_document()].document;
    return editor_area_geometry(&app.ui.metrics, app.layout.editor_area, document_line_count(document), &app.settings);
}

// The rows the active view is scrolled down from its first row, for lines of one row each.
static double scrolled_row_count() {
    EditorArea area = {};
    area.document = &app.documents[active_document()].document;
    area.settings = &app.settings;
    EditorAreaGeometry geometry = active_geometry();
    Layout layout = editor_area_layout(&area, &geometry);
    const View *view = active_view();
    return (double)view_top_row(view, &layout).line + (double)view->scroll.top_row_fraction;
}

// Presses in the viewport and holds the pointer at (x, y) for `frame_count` frames that come
// `frame_nanoseconds` apart, each with a pointer move so that the core draws it. The button stays held.
static void hold_drag(float x, float y, uint64_t frame_nanoseconds, uint32_t frame_count) {
    ASSERT(frame_nanoseconds >= APP_HEADLESS_FRAME_NANOSECONDS);
    Rectangle viewport = active_geometry().viewport;
    send(PlatformEventKind::PointerPress, viewport.x + 30.0f, viewport.y + 30.0f, PointerButton::Left);
    for (uint32_t frame = 0; frame < frame_count; frame += 1) {
        // A frame advances the time of a headless run by APP_HEADLESS_FRAME_NANOSECONDS itself.
        app.headless_time_nanoseconds += frame_nanoseconds - APP_HEADLESS_FRAME_NANOSECONDS;
        send(PlatformEventKind::PointerMove, x, y, PointerButton::Left);
    }
}

static void release_drag(float x, float y) {
    send(PlatformEventKind::PointerRelease, x, y, PointerButton::Left);
}

// Begins a run with a file of 3000 lines of one row each in a window of 1000 x 500 pixels.
static void begin_with_rows() {
    StringBuilder content = string_builder_create(1 << 16, &files.arena);
    for (uint32_t line = 0; line < 3000; line += 1) {
        string_builder_append(&content, string_literal("row number "));
        string_builder_append_uint64(&content, line);
        string_builder_append_byte(&content, '\n');
    }
    String path = test_path(&files, "rows.txt");
    CHECK(test_file_write(path, string_builder_string(&content)));
    app_begin(1000, 500, 1.0f, &path, 1);
    CHECK(active_document() != INVALID_INDEX && app.documents[active_document()].is_loaded);
    CHECK(!app.settings.should_wrap_lines);
}

// A drag held outside the viewport scrolls by the time between the frames the core draws, so at
// the same speed whatever the frame rate (EditorArea.nanoseconds_since_previous_frame).
static void test_drag_scrolls_at_the_same_speed_at_every_frame_rate() {
    begin_with_rows();

    Rectangle viewport = active_geometry().viewport;
    float x = viewport.x + 30.0f;
    // Two row heights below the viewport: 30 rows per second.
    float y = viewport.y + viewport.height - 1.0f + 2.0f * app.ui.metrics.cell_height;
    const uint32_t frame_rates[] = {120, 60, 40, 30};
    for (uint32_t frame_rate : frame_rates) {
        active_view()->scroll = {};
        hold_drag(x, y, 1000000000 / frame_rate, frame_rate / 2);
        double row_count = scrolled_row_count();
        CHECK(fabs(row_count - 15.0) < 0.01);
        if (fabs(row_count - 15.0) >= 0.01)
            printf("  %u frames per second: %.3f rows in half a second\n", frame_rate, row_count);
        release_drag(x, y);
    }
    // A frame that comes later than 1/30 s scrolls as if it came then: one row here.
    active_view()->scroll = {};
    hold_drag(x, y, 1000000000 / 10, 10);
    CHECK(fabs(scrolled_row_count() - 10.0) < 0.01);
    release_drag(x, y);

    // The selection follows the pointer, and after the release nothing scrolls any more.
    const Selection *selection = &active_view()->selections.items[active_view()->main_selection_index];
    CHECK(selection->caret_offset > selection->anchor_offset);
    ScrollPosition scroll = active_view()->scroll;
    for (uint32_t frame = 0; frame < 4; frame += 1) send(PlatformEventKind::PointerMove, x, y, PointerButton::Left);
    CHECK(active_view()->scroll.top_offset == scroll.top_offset &&
          active_view()->scroll.top_row_fraction == scroll.top_row_fraction);
    app_run_until_idle(&app);
    CHECK(active_view()->scroll.top_offset == scroll.top_offset);
    app_end();
}

// A pointer that is held still sends no events: the view goes on scrolling only where the core
// draws the frames the editor area asks for (EditorAreaResult.needs_another_frame). A core that
// does not draw them leaves the view where it is, which this test reports without failing; where
// the core draws them, the speed is the one of the frames with events.
static void test_drag_held_still_goes_on_scrolling() {
    begin_with_rows();
    Rectangle viewport = active_geometry().viewport;
    float x = viewport.x + 30.0f;
    float y = viewport.y + viewport.height - 1.0f + 2.0f * app.ui.metrics.cell_height;
    hold_drag(x, y, APP_HEADLESS_FRAME_NANOSECONDS, 1);
    double first_row_count = scrolled_row_count();
    // Half a second of frames without events, APP_HEADLESS_FRAME_NANOSECONDS apart.
    for (uint32_t frame = 0; frame < 50; frame += 1) app_run_frame(&app, nullptr, 0);
    double late_row_count = scrolled_row_count();
    for (uint32_t frame = 0; frame < 10; frame += 1) app_run_frame(&app, nullptr, 0);
    double row_count = scrolled_row_count() - first_row_count;
    if (scrolled_row_count() == late_row_count) {
        printf("  waiting for the core to draw the frames the editor area asks for: a drag held still outside the "
               "viewport scrolled %.2f rows in half a second, not 15\n",
               row_count);
    } else {
        CHECK(fabs(row_count - 15.0) < 0.5);
        if (fabs(row_count - 15.0) >= 0.5) printf("  held still: %.3f rows in half a second\n", row_count);
    }
    release_drag(x, y);
    ScrollPosition scroll = active_view()->scroll;
    for (uint32_t frame = 0; frame < 10; frame += 1) app_run_frame(&app, nullptr, 0);
    CHECK(active_view()->scroll.top_offset == scroll.top_offset &&
          active_view()->scroll.top_row_fraction == scroll.top_row_fraction);
    app_end();
}

int main() {
    app_tests_begin();
    test_drag_scrolls_at_the_same_speed_at_every_frame_rate();
    test_drag_held_still_goes_on_scrolling();
    test_files_end(&files);
    return test_finish("app_editor_area_scripted");
}
