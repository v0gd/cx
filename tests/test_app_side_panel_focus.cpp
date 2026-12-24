#include <math.h>
#include <sys/stat.h>

#include "platform/platform_test.h"
#include "test_app_side_panel_fixture.h"

// Who has the keyboard after a press in the side panel: the panel, so that Up and Down go on from
// the pressed row, and it keeps it wherever the pointer goes. A pointer that moves or scrolls
// takes no focus: the document in the editor area is scrolled under the pointer while the keys go
// on showing files. A press in the editor area, Return on a file and Escape give the editor area
// the focus. A key that moves the selected row to the row of a file shows the file; a held key
// shows the file at which it comes to rest.

// A place in the window, in pixels.
struct Place {
    float x;
    float y;
};

static uint32_t row_of(const char *path) {
    uint32_t row_count = 0;
    SidePanelTreeKind kind = panel()->shown_tree;
    side_panel_rows(&app, app.active_project_index, kind, &row_count);
    static uint8_t bytes[8192];
    for (uint32_t row_index = 0; row_index < row_count; row_index += 1) {
        uint64_t size = 0;
        bool has_path = side_panel_row_path(&app, app.active_project_index, kind, row_index, bytes, sizeof(bytes), &size);
        if (has_path && string_equals({bytes, size}, string_from_c_string(path))) return row_index;
    }
    return INVALID_INDEX;
}

static bool selected_is(const char *path) {
    uint32_t row_index = row_of(path);
    return row_index != INVALID_INDEX && shown_tree()->selected_row == row_index;
}

// The caret of the active tab, which only a key that reaches the editor area moves.
static uint64_t caret_offset() {
    const Tab *tab = &app.tabs[app_active_tab(&app)];
    return tab->view.selections.items[tab->view.main_selection_index].caret_offset;
}

static uint32_t tab_count() {
    return app.projects[app.active_project_index].tab_count;
}

// One frame with a key, and nothing behind it: what the application is like before it is idle.
static void send_key(Key key, bool is_repeat) {
    PlatformEvent event = key_event(key, 0);
    event.is_repeat = is_repeat;
    CHECK(app_event_capacity(&app) > 0);
    app_run_frame(&app, &event, 1);
}

static Place center_of(Rectangle rectangle) {
    return {rectangle.x + rectangle.width / 2.0f, rectangle.y + rectangle.height / 2.0f};
}

// Where the divider stands: `cell_count` cells right of where it stood, to less than a pixel.
static bool divider_moved_by(Rectangle before, float cell_count) {
    return fabsf(app.layout.side_panel_divider.x - (before.x + cell_count * app.ui.metrics.cell_width)) < 0.5f;
}

// The middle of the row of a path, which is in view.
static Place row_place(const char *path) {
    run_idle();
    ListView view = list_view(panel_row_count());
    uint32_t row_index = row_of(path);
    CHECK(row_index != INVALID_INDEX && row_is_in_view(&view, row_index));
    return {view.rows.x + view.rows.width / 2.0f, row_y(&view, row_index) + view.row_height / 2.0f};
}

static PlatformEvent pointer_event(PlatformEventKind kind, Place place) {
    PlatformEvent event = {};
    event.kind = kind;
    event.x = place.x;
    event.y = place.y;
    event.button = PointerButton::Left;
    event.press_count = 1;
    return event;
}

// One frame for each event, as press_row sends them.
static void send_at(PlatformEventKind kind, Place place) {
    send_pointer(kind, place.x, place.y);
}

static void move_pointer(Place place) {
    send_at(PlatformEventKind::PointerMove, place);
    app_run_until_idle(&app);
}

// The files tree shows src, alpha.txt, beta.txt and gamma.txt; the changes tree the three files.
static void begin_focus_project(const char *name, SidePanelTreeKind kind) {
    project_directory = test_path(&files, name);
    CHECK(mkdir(test_c_string(project_directory), 0755) == 0);
    make_directory("src");
    make_file("src/inner.txt", "inner\n");
    make_file("alpha.txt", "alpha one\nalpha two\nalpha three\nalpha four\n");
    make_file("beta.txt", "beta one\nbeta two\nbeta three\nbeta four\n");
    make_file("gamma.txt", "gamma one\ngamma two\ngamma three\ngamma four\n");
    run_in_project("git init -q -b main . && git add -A && git commit -q -m one");
    make_file("alpha.txt", "alpha one\nalpha 2\nalpha three\nalpha four\n");
    make_file("beta.txt", "beta one\nbeta 2\nbeta three\nbeta four\n");
    make_file("gamma.txt", "gamma one\ngamma 2\ngamma three\ngamma four\n");
    app_begin(1200, 700, 1.0f, &project_directory, 1);
    app_run_until_idle(&app);
    if (kind == SidePanelTreeKind::Changes) {
        press_key(Key::K, MODIFIER_SHIFT | MODIFIER_COMMAND);
        press_key(Key::Escape, 0);
    }
    run_idle();
    CHECK(app.focus == Focus::EditorArea && panel()->shown_tree == kind);
    CHECK(row_of("alpha.txt") + 1 == row_of("beta.txt") && row_of("beta.txt") + 1 == row_of("gamma.txt"));
    CHECK(row_of("gamma.txt") + 1 == panel_row_count());
}

// A press on a file row shows the file and leaves the keys with the panel: Up and Down move the
// selected row and show its file, in the preview tab the press took (test_app_tab_preview.cpp),
// and move no caret; Return gives the focus to the file of the selected row.
static void test_press_keeps_the_focus(SidePanelTreeKind kind) {
    bool is_files = kind == SidePanelTreeKind::Files;
    begin_focus_project(is_files ? "press-files" : "press-changes", kind);
    press_row(row_of("beta.txt"));
    CHECK(active_file_is("beta.txt") && app.focus == Focus::SidePanel && selected_is("beta.txt") && tab_count() == 1);
    save_frame(is_files ? "side_panel_focus_files" : "side_panel_focus_changes");
    press_key(Key::Down, 0);
    CHECK(selected_is("gamma.txt") && active_file_is("gamma.txt") && app.focus == Focus::SidePanel && tab_count() == 1);
    CHECK(caret_offset() == 0);
    // At the last row the key moves nothing.
    press_key(Key::Down, 0);
    CHECK(selected_is("gamma.txt") && active_file_is("gamma.txt") && tab_count() == 1);
    press_key(Key::Up, 0);
    CHECK(selected_is("beta.txt") && active_file_is("beta.txt") && tab_count() == 1 && caret_offset() == 0);
    press_key(Key::Up, 0);
    CHECK(selected_is("alpha.txt") && active_file_is("alpha.txt") && app.focus == Focus::SidePanel && tab_count() == 1);
    save_frame(is_files ? "side_panel_focus_files_keys" : "side_panel_focus_changes_keys");

    press_key(Key::Return, 0);
    app_run_until_idle(&app);
    CHECK(active_file_is("alpha.txt") && app.focus == Focus::EditorArea && selected_is("alpha.txt") && tab_count() == 1);
    uint64_t caret = caret_offset();
    press_key(Key::Down, 0);
    CHECK(caret_offset() != caret && selected_is("alpha.txt") && active_file_is("alpha.txt"));

    // The same row again, whose tab Return has kept, and the row of another file: a press on
    // either leaves the keys with the panel.
    press_row(row_of("alpha.txt"));
    CHECK(app.focus == Focus::SidePanel && active_file_is("alpha.txt") && tab_count() == 1);
    press_row(row_of("beta.txt"));
    CHECK(app.focus == Focus::SidePanel && active_file_is("beta.txt") && tab_count() == 2);
    app_end();
}

// Every key that moves the selected row to the row of a file shows the file; the row of a
// directory shows nothing, and the tab that was shown stays.
static void test_keys_show_files() {
    begin_focus_project("keys", SidePanelTreeKind::Files);
    press_row(row_of("beta.txt"));
    CHECK(active_file_is("beta.txt") && tab_count() == 1);
    press_key(Key::Home, 0);
    CHECK(selected_is("src") && active_file_is("beta.txt") && tab_count() == 1);
    press_key(Key::End, 0);
    CHECK(selected_is("gamma.txt") && active_file_is("gamma.txt") && tab_count() == 1);
    press_key(Key::PageUp, 0);
    CHECK(selected_is("src") && active_file_is("gamma.txt"));
    press_key(Key::Down, 0);
    CHECK(selected_is("alpha.txt") && active_file_is("alpha.txt") && tab_count() == 1);
    press_key(Key::PageDown, 0);
    CHECK(selected_is("gamma.txt") && active_file_is("gamma.txt") && tab_count() == 1);

    // Right expands the directory and shows nothing, then goes to its first row; Left goes back
    // to the directory, and the file stays shown.
    press_key(Key::Home, 0);
    press_key(Key::Right, 0);
    CHECK(selected_is("src") && row_of("src/inner.txt") != INVALID_INDEX && active_file_is("gamma.txt"));
    press_key(Key::Right, 0);
    CHECK(selected_is("src/inner.txt") && active_file_is("inner.txt") && tab_count() == 1);
    press_key(Key::Left, 0);
    CHECK(selected_is("src") && active_file_is("inner.txt") && app.focus == Focus::SidePanel);
    press_key(Key::Left, 0);
    CHECK(selected_is("src") && row_of("src/inner.txt") == INVALID_INDEX && active_file_is("inner.txt"));
    CHECK(tab_count() == 1);

    // The focus of a command shows files with its keys as well, and no file by itself.
    press_key(Key::Escape, 0);
    CHECK(app.focus == Focus::EditorArea);
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    CHECK(app.focus == Focus::SidePanel && active_file_is("inner.txt"));
    press_key(Key::End, 0);
    CHECK(selected_is("gamma.txt") && active_file_is("gamma.txt") && tab_count() == 1);
    app_end();
}

// While a key is held the rows only move. The file of the row at which the key comes to rest is
// shown, once, when the row has rested; a key that is pressed anew, a press and the focus going
// away each end the wait, and the pointer going away does not.
static void test_held_key(SidePanelTreeKind kind) {
    bool is_files = kind == SidePanelTreeKind::Files;
    begin_focus_project(is_files ? "held-key-files" : "held-key-changes", kind);
    press_row(row_of("alpha.txt"));
    CHECK(active_file_is("alpha.txt") && tab_count() == 1);
    send_key(Key::Down, false);
    CHECK(selected_is("beta.txt") && active_file_is("beta.txt") && tab_count() == 1);
    send_key(Key::Down, true);
    CHECK(selected_is("gamma.txt") && active_file_is("beta.txt") && tab_count() == 1);
    // A key that moves nothing leaves the wait as it is: the key is held at the last row.
    uint64_t rest_time = panel()->key_rest_time_nanoseconds;
    send_key(Key::Down, true);
    send_key(Key::Down, true);
    CHECK(selected_is("gamma.txt") && active_file_is("beta.txt"));
    CHECK(rest_time != 0 && panel()->key_rest_time_nanoseconds == rest_time);
    app_run_until_idle(&app);
    CHECK(selected_is("gamma.txt") && active_file_is("gamma.txt") && tab_count() == 1);
    CHECK(app.focus == Focus::SidePanel && panel()->key_rest_time_nanoseconds == 0);

    // Past a row and back while held: the row that is passed is not shown, and the wait starts
    // anew with every move.
    press_key(Key::W, MODIFIER_COMMAND);
    CHECK(tab_count() == 0 && app.focus == Focus::SidePanel);
    press_row(row_of("alpha.txt"));
    CHECK(active_file_is("alpha.txt") && tab_count() == 1 && app.focus == Focus::SidePanel);
    send_key(Key::Down, true);
    uint64_t first_time = panel()->key_rest_time_nanoseconds;
    send_key(Key::Down, true);
    CHECK(selected_is("gamma.txt") && panel()->key_rest_time_nanoseconds > first_time && first_time != 0);
    send_key(Key::Up, true);
    send_key(Key::Up, true);
    CHECK(selected_is("alpha.txt") && active_file_is("alpha.txt") && tab_count() == 1);
    // Frames of less than the rest show nothing yet.
    for (uint32_t frame = 0; frame < 4; frame += 1) app_run_frame(&app, nullptr, 0);
    CHECK(tab_count() == 1 && panel()->key_rest_time_nanoseconds != 0);
    send_key(Key::Down, true);
    app_run_until_idle(&app);
    CHECK(selected_is("beta.txt") && active_file_is("beta.txt") && tab_count() == 1);

    // A key pressed anew shows its row at once and ends the wait for another.
    send_key(Key::Down, true);
    send_key(Key::Up, false);
    CHECK(selected_is("beta.txt") && active_file_is("beta.txt") && panel()->key_rest_time_nanoseconds == 0);
    send_key(Key::Down, true);
    send_key(Key::Up, false);
    send_key(Key::Up, false);
    CHECK(selected_is("alpha.txt") && active_file_is("alpha.txt") && panel()->key_rest_time_nanoseconds == 0);
    app_run_until_idle(&app);
    CHECK(active_file_is("alpha.txt") && tab_count() == 1);

    // Escape and a press on a row end the wait: the row at which the held key stood is not shown.
    send_key(Key::Down, true);
    send_key(Key::Down, true);
    send_key(Key::Escape, false);
    app_run_until_idle(&app);
    CHECK(selected_is("gamma.txt") && active_file_is("alpha.txt") && tab_count() == 1 && app.focus == Focus::EditorArea);
    Place beta = row_place("beta.txt");
    press_row(row_of("alpha.txt"));
    send_key(Key::Down, true);
    send_key(Key::Down, true);
    send_at(PlatformEventKind::PointerMove, beta);
    send_at(PlatformEventKind::PointerPress, beta);
    send_at(PlatformEventKind::PointerRelease, beta);
    CHECK(selected_is("beta.txt") && active_file_is("beta.txt") && panel()->key_rest_time_nanoseconds == 0);
    app_run_until_idle(&app);
    CHECK(selected_is("beta.txt") && active_file_is("beta.txt") && tab_count() == 1 && app.focus == Focus::SidePanel);
    // The pointer that leaves the panel ends nothing: the file at which the key rests is shown.
    send_key(Key::Down, true);
    send_at(PlatformEventKind::PointerMove, center_of(app.layout.editor_area));
    CHECK(selected_is("gamma.txt") && active_file_is("beta.txt") && panel()->key_rest_time_nanoseconds != 0);
    app_run_until_idle(&app);
    CHECK(selected_is("gamma.txt") && active_file_is("gamma.txt") && tab_count() == 1 && app.focus == Focus::SidePanel);
    app_end();
}

// The pointer takes no focus by moving: inside the panel, over every other part of the window and
// out of the window the keys stay with the panel. A press in the editor area gives it the keys,
// and the pointer that comes back over the panel without a press gives the panel nothing.
static void test_pointer_takes_no_focus(SidePanelTreeKind kind) {
    bool is_files = kind == SidePanelTreeKind::Files;
    begin_focus_project(is_files ? "pointer-files" : "pointer-changes", kind);
    Place editor = center_of(app.layout.editor_area);
    press_row(row_of("beta.txt"));
    CHECK(app.focus == Focus::SidePanel);
    Rectangle side = app.layout.side_panel;
    Rectangle list = list_rectangle();
    const Place places[] = {row_place("alpha.txt"),
                            {side.x + 4.0f, side.y + 4.0f},
                            center_of(app.layout.side_panel_divider),
                            {list.x + list.width / 2.0f, list.y + list.height - 3.0f},
                            center_of(app.layout.title_strip),
                            center_of(app.layout.tab_strip),
                            center_of(app.layout.status_line),
                            {side.x + side.width, side.y + side.height / 2.0f},
                            {side.x + side.width / 2.0f, side.y - 1.0f},
                            editor};
    for (uint32_t index = 0; index < sizeof(places) / sizeof(places[0]); index += 1) {
        move_pointer(places[index]);
        CHECK(app.focus == Focus::SidePanel && selected_is("beta.txt") && active_file_is("beta.txt"));
    }
    send_pointer(PlatformEventKind::PointerLeave, 0.0f, 0.0f);
    app_run_until_idle(&app);
    CHECK(app.focus == Focus::SidePanel);

    // With the pointer over the document the keys go on from the pressed row, and text is nobody's.
    move_pointer(editor);
    press_key(Key::Down, 0);
    CHECK(selected_is("gamma.txt") && active_file_is("gamma.txt") && caret_offset() == 0 && app.focus == Focus::SidePanel);
    PlatformEvent text = {};
    text.kind = PlatformEventKind::TextInput;
    text.text = string_literal("dropped ");
    app_run_frame(&app, &text, 1);
    app_run_until_idle(&app);
    CHECK(!app_document_is_unsaved(&app, active_document()) && app.focus == Focus::SidePanel);

    // A press in the editor area: keys and text are the document's.
    send_at(PlatformEventKind::PointerMove, editor);
    send_at(PlatformEventKind::PointerPress, editor);
    send_at(PlatformEventKind::PointerRelease, editor);
    app_run_until_idle(&app);
    CHECK(app.focus == Focus::EditorArea && selected_is("gamma.txt") && active_file_is("gamma.txt"));
    uint64_t caret = caret_offset();
    press_key(Key::Up, 0);
    CHECK(caret_offset() != caret && selected_is("gamma.txt"));
    move_pointer(row_place("alpha.txt"));
    CHECK(app.focus == Focus::EditorArea);
    caret = caret_offset();
    press_key(Key::Up, 0);
    CHECK(caret_offset() != caret && selected_is("gamma.txt") && active_file_is("gamma.txt"));
    text.text = string_literal("typed ");
    app_run_frame(&app, &text, 1);
    app_run_until_idle(&app);
    String bytes = document_bytes(&app.documents[active_document()].document, &files.arena);
    CHECK(string_find(bytes, string_literal("typed "), 0) != INVALID_OFFSET);
    app_end();
}

// The wheel and the trackpad scroll what is under the pointer and take no focus: the document
// that a key showed is scrolled while the keys stay with the panel, and the next key shows the
// next file.
static void test_scrolling_the_document_keeps_the_focus() {
    project_directory = test_path(&files, "scrolling");
    CHECK(mkdir(test_c_string(project_directory), 0755) == 0);
    StringBuilder lines = string_builder_create(16384, &files.arena);
    for (uint32_t line = 0; line < 400; line += 1) {
        char bytes[32];
        snprintf(bytes, sizeof(bytes), "line %03u of many\n", line);
        string_builder_append(&lines, string_from_c_string(bytes));
    }
    CHECK(test_file_write(join(project_directory, "first.txt"), string_builder_string(&lines)));
    CHECK(test_file_write(join(project_directory, "second.txt"), string_builder_string(&lines)));
    app_begin(1200, 700, 1.0f, &project_directory, 1);
    app_run_until_idle(&app);
    run_idle();
    press_row(row_of("first.txt"));
    CHECK(app.focus == Focus::SidePanel && active_file_is("first.txt") && tab_count() == 1);

    Place editor = center_of(app.layout.editor_area);
    PlatformEvent scroll = {};
    scroll.kind = PlatformEventKind::Scroll;
    scroll.x = editor.x;
    scroll.y = editor.y;
    scroll.delta_y = -12.0f * app.ui.metrics.row_height;
    for (uint32_t round = 0; round < 2; round += 1) {
        const char *name = round == 0 ? "first.txt" : "second.txt";
        move_pointer(editor);
        const View *view = &app.tabs[app_active_tab(&app)].view;
        CHECK(app.focus == Focus::SidePanel && active_file_is(name) && view->scroll.top_offset == 0);
        app_run_frame(&app, &scroll, 1);
        app_run_until_idle(&app);
        uint64_t top_offset = view->scroll.top_offset;
        CHECK(top_offset > 0 && app.focus == Focus::SidePanel && files_tree()->scroll_y == 0.0);
        app_run_frame(&app, &scroll, 1);
        app_run_until_idle(&app);
        CHECK(view->scroll.top_offset > top_offset && app.focus == Focus::SidePanel && caret_offset() == 0);
        CHECK(selected_is(name) && active_file_is(name) && tab_count() == 1);
        // The key is the panel's, with the pointer where it scrolled.
        if (round == 0) press_key(Key::Down, 0);
    }
    CHECK(selected_is("second.txt") && !app_document_is_unsaved(&app, active_document()));
    // A press where it scrolled is the document's, and so are the keys from then on.
    send_at(PlatformEventKind::PointerMove, editor);
    send_at(PlatformEventKind::PointerPress, editor);
    send_at(PlatformEventKind::PointerRelease, editor);
    app_run_until_idle(&app);
    CHECK(app.focus == Focus::EditorArea && caret_offset() > 0);
    uint64_t caret = caret_offset();
    press_key(Key::Down, 0);
    CHECK(caret_offset() > caret && selected_is("second.txt") && active_file_is("second.txt"));
    app_end();
}

// A press on a row gives the panel the focus wherever the button is released and wherever the
// pointer is by the time the press is applied: a press, its release and the pointer leaving may
// all arrive in one frame.
static void test_press_and_pointer_in_one_frame() {
    begin_focus_project("held", SidePanelTreeKind::Files);
    Place editor = center_of(app.layout.editor_area);
    Place beta = row_place("beta.txt");
    Place alpha = row_place("alpha.txt");

    send_at(PlatformEventKind::PointerMove, beta);
    send_at(PlatformEventKind::PointerPress, beta);
    app_run_until_idle(&app);
    CHECK(active_file_is("beta.txt") && app.focus == Focus::SidePanel);
    send_at(PlatformEventKind::PointerMove, editor);
    app_run_until_idle(&app);
    CHECK(app.focus == Focus::SidePanel);
    // A release over the editor area is no press there.
    send_at(PlatformEventKind::PointerRelease, editor);
    app_run_until_idle(&app);
    CHECK(app.focus == Focus::SidePanel && caret_offset() == 0);
    press_key(Key::Down, 0);
    CHECK(selected_is("gamma.txt") && active_file_is("gamma.txt"));

    // All of it in one frame.
    PlatformEvent events[4] = {
        pointer_event(PlatformEventKind::PointerMove, alpha), pointer_event(PlatformEventKind::PointerPress, alpha),
        pointer_event(PlatformEventKind::PointerRelease, alpha), pointer_event(PlatformEventKind::PointerMove, editor)};
    app_run_frame(&app, events, 4);
    app_run_until_idle(&app);
    CHECK(active_file_is("alpha.txt") && selected_is("alpha.txt") && app.focus == Focus::SidePanel);
    // And with the pointer leaving the window instead.
    events[0] = pointer_event(PlatformEventKind::PointerMove, beta);
    events[1] = pointer_event(PlatformEventKind::PointerPress, beta);
    events[2] = pointer_event(PlatformEventKind::PointerRelease, beta);
    events[3] = pointer_event(PlatformEventKind::PointerLeave, {});
    app_run_frame(&app, events, 4);
    app_run_until_idle(&app);
    CHECK(active_file_is("beta.txt") && selected_is("beta.txt") && app.focus == Focus::SidePanel);
    // A key behind a press of the same frame is the panel's: it waits for the frame after the press.
    events[0] = pointer_event(PlatformEventKind::PointerMove, alpha);
    events[1] = pointer_event(PlatformEventKind::PointerPress, alpha);
    events[2] = pointer_event(PlatformEventKind::PointerRelease, alpha);
    events[3] = key_event(Key::Down, 0);
    app_run_frame(&app, events, 4);
    app_run_until_idle(&app);
    CHECK(active_file_is("beta.txt") && selected_is("beta.txt") && app.focus == Focus::SidePanel);
    CHECK(caret_offset() == 0);
    press_key(Key::Up, 0);
    CHECK(active_file_is("alpha.txt") && caret_offset() == 0);
    // A press in the editor area and a move back over the panel in one frame: the press counts.
    events[0] = pointer_event(PlatformEventKind::PointerMove, editor);
    events[1] = pointer_event(PlatformEventKind::PointerPress, editor);
    events[2] = pointer_event(PlatformEventKind::PointerRelease, editor);
    events[3] = pointer_event(PlatformEventKind::PointerMove, alpha);
    app_run_frame(&app, events, 4);
    app_run_until_idle(&app);
    CHECK(app.focus == Focus::EditorArea && active_file_is("alpha.txt"));
    app_end();
}

// The divider is the panel's edge: dragged, it stays under the pointer, also when the last move
// and the release arrive in one frame, and the panel keeps the focus it has wherever the drag
// ends: past the widest the panel gets, the pointer ends beside the panel.
static void test_divider_drag() {
    begin_focus_project("divider", SidePanelTreeKind::Files);
    float cell_width = app.ui.metrics.cell_width;
    press_row(row_of("beta.txt"));
    CHECK(app.focus == Focus::SidePanel);

    Rectangle divider = app.layout.side_panel_divider;
    Place start = center_of(divider);
    Place wider = {start.x + 6.0f * cell_width, start.y};
    send_at(PlatformEventKind::PointerMove, start);
    send_at(PlatformEventKind::PointerPress, start);
    send_at(PlatformEventKind::PointerMove, wider);
    send_at(PlatformEventKind::PointerRelease, wider);
    app_run_until_idle(&app);
    CHECK(divider_moved_by(divider, 6.0f) && app.focus == Focus::SidePanel);

    divider = app.layout.side_panel_divider;
    start = center_of(divider);
    wider = {start.x + 9.0f * cell_width, start.y};
    send_at(PlatformEventKind::PointerMove, start);
    send_at(PlatformEventKind::PointerPress, start);
    PlatformEvent events[2] = {pointer_event(PlatformEventKind::PointerMove, wider),
                               pointer_event(PlatformEventKind::PointerRelease, wider)};
    app_run_frame(&app, events, 2);
    app_run_until_idle(&app);
    CHECK(divider_moved_by(divider, 9.0f) && app.focus == Focus::SidePanel);
    press_key(Key::Down, 0);
    CHECK(selected_is("gamma.txt"));

    // Narrower than the panel gets: the pointer ends inside the panel.
    start = center_of(app.layout.side_panel_divider);
    Place narrow = {app.layout.side_panel.x + 2.0f, start.y};
    send_at(PlatformEventKind::PointerMove, start);
    send_at(PlatformEventKind::PointerPress, start);
    events[0] = pointer_event(PlatformEventKind::PointerMove, narrow);
    events[1] = pointer_event(PlatformEventKind::PointerRelease, narrow);
    app_run_frame(&app, events, 2);
    app_run_until_idle(&app);
    CHECK(app.side_panel_cell_count == SIDE_PANEL_CELL_COUNT_MINIMUM && app.focus == Focus::SidePanel);
    CHECK(rectangle_contains(app.layout.side_panel, narrow.x, narrow.y));

    // Wider than the panel gets: half of the window.
    start = center_of(app.layout.side_panel_divider);
    Place widest = {app.layout.window.width - 10.0f, start.y};
    send_at(PlatformEventKind::PointerMove, start);
    send_at(PlatformEventKind::PointerPress, start);
    send_at(PlatformEventKind::PointerMove, widest);
    app_run_until_idle(&app);
    CHECK(app.focus == Focus::SidePanel);
    send_at(PlatformEventKind::PointerRelease, widest);
    app_run_until_idle(&app);
    CHECK(!rectangle_contains(app.layout.side_panel, widest.x, widest.y) && app.focus == Focus::SidePanel);
    CHECK(app.layout.side_panel.width <= app.layout.window.width / 2.0f);
    press_key(Key::Up, 0);
    CHECK(selected_is("beta.txt") && active_file_is("beta.txt"));
    app_end();
}

// ShowFiles and ShowChanges give the same focus as a press: it stays wherever the pointer is,
// until Escape.
static void test_focus_from_a_command_stays() {
    begin_focus_project("command", SidePanelTreeKind::Files);
    Place editor = center_of(app.layout.editor_area);
    move_pointer(editor);
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    CHECK(app.focus == Focus::SidePanel && selected_is("src"));
    move_pointer({editor.x + 20.0f, editor.y + 10.0f});
    CHECK(app.focus == Focus::SidePanel);
    CHECK(tab_count() == 0);
    press_key(Key::Down, 0);
    CHECK(selected_is("alpha.txt") && active_file_is("alpha.txt") && tab_count() == 1);
    move_pointer(row_place("gamma.txt"));
    move_pointer(editor);
    send_pointer(PlatformEventKind::PointerLeave, 0.0f, 0.0f);
    app_run_until_idle(&app);
    CHECK(app.focus == Focus::SidePanel);
    press_key(Key::Down, 0);
    CHECK(selected_is("beta.txt") && active_file_is("beta.txt") && tab_count() == 1 && app.focus == Focus::SidePanel);

    press_row(row_of("gamma.txt"));
    CHECK(app.focus == Focus::SidePanel && active_file_is("gamma.txt"));
    move_pointer(editor);
    CHECK(app.focus == Focus::SidePanel);

    press_row(row_of("beta.txt"));
    press_key(Key::K, MODIFIER_SHIFT | MODIFIER_COMMAND);
    CHECK(app.focus == Focus::SidePanel && panel()->shown_tree == SidePanelTreeKind::Changes);
    move_pointer(editor);
    CHECK(app.focus == Focus::SidePanel);
    press_key(Key::Escape, 0);
    CHECK(app.focus == Focus::EditorArea);
    // Escape after a press, with the pointer still over the panel.
    press_row(row_of("beta.txt"));
    CHECK(app.focus == Focus::SidePanel);
    press_key(Key::Escape, 0);
    CHECK(app.focus == Focus::EditorArea);
    move_pointer(row_place("alpha.txt"));
    CHECK(app.focus == Focus::EditorArea);
    app_end();
}

// Presses that open no file give the same focus: a directory row, the room below the last row.
// The other buttons give none.
static void test_presses_that_open_nothing() {
    begin_focus_project("nothing", SidePanelTreeKind::Files);
    Place editor = center_of(app.layout.editor_area);
    press_row(row_of("src"));
    CHECK(app.focus == Focus::SidePanel && row_of("src/inner.txt") != INVALID_INDEX);
    press_key(Key::Left, 0);
    CHECK(selected_is("src") && row_of("src/inner.txt") == INVALID_INDEX && tab_count() == 0);
    move_pointer(editor);
    CHECK(app.focus == Focus::SidePanel);
    press_key(Key::Escape, 0);
    CHECK(app.focus == Focus::EditorArea);

    Rectangle list = list_rectangle();
    Place below = {list.x + list.width / 2.0f, list.y + list.height - 3.0f};
    send_at(PlatformEventKind::PointerMove, below);
    send_at(PlatformEventKind::PointerPress, below);
    send_at(PlatformEventKind::PointerRelease, below);
    app_run_until_idle(&app);
    CHECK(app.focus == Focus::SidePanel && selected_is("src"));
    press_key(Key::Right, 0);
    CHECK(selected_is("src") && row_of("src/inner.txt") != INVALID_INDEX && tab_count() == 0);
    press_key(Key::Escape, 0);
    CHECK(app.focus == Focus::EditorArea && tab_count() == 0);

    static const PointerButton OTHER_BUTTONS[] = {PointerButton::Right, PointerButton::Middle};
    Place alpha = row_place("alpha.txt");
    for (uint32_t button = 0; button < 2; button += 1) {
        send(PlatformEventKind::PointerMove, alpha.x, alpha.y, OTHER_BUTTONS[button]);
        send(PlatformEventKind::PointerPress, alpha.x, alpha.y, OTHER_BUTTONS[button]);
        send(PlatformEventKind::PointerRelease, alpha.x, alpha.y, OTHER_BUTTONS[button]);
        app_run_until_idle(&app);
        CHECK(app.focus == Focus::EditorArea && tab_count() == 0);
    }
    app_end();
}

// A popup that was opened from the panel gives the focus back to it when it closes, wherever the
// pointer is by then.
static void test_popup_gives_the_focus_back() {
    begin_focus_project("popup", SidePanelTreeKind::Files);
    Place editor = center_of(app.layout.editor_area);
    press_row(row_of("beta.txt"));
    press_key(Key::P, MODIFIER_COMMAND);
    run_idle();
    CHECK(app.focus == Focus::QuickOpen);
    press_key(Key::Escape, 0);
    CHECK(app.focus == Focus::SidePanel && !app.quick_open.is_open);
    press_key(Key::Down, 0);
    CHECK(selected_is("gamma.txt"));

    press_key(Key::P, MODIFIER_COMMAND);
    run_idle();
    move_pointer(editor);
    CHECK(app.focus == Focus::QuickOpen && app.quick_open.is_open);
    press_key(Key::Escape, 0);
    CHECK(app.focus == Focus::SidePanel && !app.quick_open.is_open);
    press_key(Key::Up, 0);
    CHECK(selected_is("beta.txt") && active_file_is("beta.txt"));

    // The focus of a command, likewise.
    press_key(Key::Escape, 0);
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    press_key(Key::P, MODIFIER_COMMAND);
    run_idle();
    press_key(Key::Escape, 0);
    CHECK(app.focus == Focus::SidePanel);
    // The panel hidden while it has the focus, and shown again under the pointer: the editor
    // area has the keys.
    press_row(row_of("beta.txt"));
    CHECK(app.focus == Focus::SidePanel);
    press_key(Key::B, MODIFIER_COMMAND);
    CHECK(app.focus == Focus::EditorArea && !app.is_side_panel_visible);
    press_key(Key::B, MODIFIER_COMMAND);
    run_idle();
    CHECK(app.focus == Focus::EditorArea && app.is_side_panel_visible);
    app_end();
}

int main() {
    app_tests_begin();
    test_git_environment_set(files.user_directory);
    platform_test_silence_watches(true);
    test_press_keeps_the_focus(SidePanelTreeKind::Files);
    test_press_keeps_the_focus(SidePanelTreeKind::Changes);
    test_keys_show_files();
    test_held_key(SidePanelTreeKind::Files);
    test_held_key(SidePanelTreeKind::Changes);
    test_pointer_takes_no_focus(SidePanelTreeKind::Files);
    test_pointer_takes_no_focus(SidePanelTreeKind::Changes);
    test_scrolling_the_document_keeps_the_focus();
    test_press_and_pointer_in_one_frame();
    test_divider_drag();
    test_focus_from_a_command_stays();
    test_presses_that_open_nothing();
    test_popup_gives_the_focus_back();
    test_files_end(&files);
    return test_finish("app_side_panel_focus");
}
