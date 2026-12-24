#include <math.h>
#include <sys/stat.h>

#include "platform/platform_test.h"
#include "test_app_side_panel_fixture.h"

// Who has the keyboard after a press in the side panel: the panel, so that Up and Down go on from
// the pressed row, and the editor area again as soon as the pointer is over the panel no more
// while the left button is not held. The focus that ShowFiles or ShowChanges gave the panel stays
// wherever the pointer is.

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

// A press on a file row opens the file and leaves the keys with the panel: Up and Down move the
// selected row and neither the caret nor the tab; Return opens the file of the selected row for
// editing.
static void test_press_keeps_the_focus(SidePanelTreeKind kind) {
    bool is_files = kind == SidePanelTreeKind::Files;
    begin_focus_project(is_files ? "press-files" : "press-changes", kind);
    press_row(row_of("beta.txt"));
    CHECK(active_file_is("beta.txt") && app.focus == Focus::SidePanel && selected_is("beta.txt"));
    save_frame(is_files ? "side_panel_focus_files" : "side_panel_focus_changes");
    uint32_t tab_count = app.projects[app.active_project_index].tab_count;
    uint64_t caret = caret_offset();
    press_key(Key::Down, 0);
    CHECK(selected_is("gamma.txt") && app.focus == Focus::SidePanel);
    press_key(Key::Down, 0);
    CHECK(selected_is("gamma.txt"));
    press_key(Key::Up, 0);
    press_key(Key::Up, 0);
    CHECK(selected_is("alpha.txt") && app.focus == Focus::SidePanel);
    CHECK(active_file_is("beta.txt") && caret_offset() == caret);
    CHECK(app.projects[app.active_project_index].tab_count == tab_count);

    press_key(Key::Return, 0);
    app_run_until_idle(&app);
    CHECK(active_file_is("alpha.txt") && app.focus == Focus::EditorArea && selected_is("alpha.txt"));
    CHECK(app.projects[app.active_project_index].tab_count == tab_count + 1);
    caret = caret_offset();
    press_key(Key::Down, 0);
    CHECK(caret_offset() != caret && selected_is("alpha.txt"));

    // The same row again, and the row of the file that the active tab shows: a press on either
    // leaves the keys with the panel.
    press_row(row_of("alpha.txt"));
    CHECK(app.focus == Focus::SidePanel && active_file_is("alpha.txt"));
    press_row(row_of("beta.txt"));
    CHECK(app.focus == Focus::SidePanel && active_file_is("beta.txt"));
    CHECK(app.projects[app.active_project_index].tab_count == tab_count + 1);
    app_end();
}

// The pointer inside the panel changes nothing. Over any other part of the window, or out of the
// window, the keys are the document's again, and coming back without a press gives the panel
// nothing.
static void test_pointer_gives_the_focus_back(SidePanelTreeKind kind) {
    bool is_files = kind == SidePanelTreeKind::Files;
    begin_focus_project(is_files ? "pointer-files" : "pointer-changes", kind);
    Place editor = center_of(app.layout.editor_area);
    press_row(row_of("beta.txt"));
    CHECK(app.focus == Focus::SidePanel);
    Rectangle side = app.layout.side_panel;
    Rectangle list = list_rectangle();
    const Place inside[] = {row_place("alpha.txt"),
                            {side.x + 4.0f, side.y + 4.0f},
                            center_of(app.layout.side_panel_divider),
                            {side.x + side.width - 1.0f, side.y + side.height - 1.0f},
                            {list.x + list.width / 2.0f, list.y + list.height - 3.0f}};
    for (uint32_t index = 0; index < sizeof(inside) / sizeof(inside[0]); index += 1) {
        move_pointer(inside[index]);
        CHECK(app.focus == Focus::SidePanel && rectangle_contains(side, inside[index].x, inside[index].y));
    }
    press_key(Key::Down, 0);
    CHECK(selected_is("gamma.txt") && active_file_is("beta.txt"));

    move_pointer(editor);
    CHECK(app.focus == Focus::EditorArea);
    uint64_t caret = caret_offset();
    press_key(Key::Down, 0);
    CHECK(caret_offset() != caret && selected_is("gamma.txt"));
    move_pointer(row_place("alpha.txt"));
    CHECK(app.focus == Focus::EditorArea);
    caret = caret_offset();
    press_key(Key::Down, 0);
    CHECK(caret_offset() != caret && selected_is("gamma.txt"));

    // One pixel beside the panel is not over it.
    const Place outside[] = {center_of(app.layout.title_strip),
                             center_of(app.layout.tab_strip),
                             center_of(app.layout.status_line),
                             {side.x + side.width, side.y + side.height / 2.0f},
                             {side.x + side.width / 2.0f, side.y + side.height},
                             {side.x + side.width / 2.0f, side.y - 1.0f}};
    for (uint32_t index = 0; index < sizeof(outside) / sizeof(outside[0]); index += 1) {
        press_row(row_of("beta.txt"));
        CHECK(app.focus == Focus::SidePanel);
        move_pointer(outside[index]);
        CHECK(app.focus == Focus::EditorArea && !rectangle_contains(side, outside[index].x, outside[index].y));
    }
    press_row(row_of("beta.txt"));
    CHECK(app.focus == Focus::SidePanel);
    send_pointer(PlatformEventKind::PointerLeave, 0.0f, 0.0f);
    app_run_until_idle(&app);
    CHECK(app.focus == Focus::EditorArea && active_file_is("beta.txt"));
    // Text is the document's too.
    PlatformEvent text = {};
    text.kind = PlatformEventKind::TextInput;
    text.text = string_literal("typed ");
    app_run_frame(&app, &text, 1);
    app_run_until_idle(&app);
    String bytes = document_bytes(&app.documents[active_document()].document, &files.arena);
    CHECK(string_find(bytes, string_literal("typed "), 0) != INVALID_OFFSET);
    app_end();
}

// While the left button is held the focus waits. A press, its release and the pointer leaving
// may all arrive in one frame.
static void test_held_button() {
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
    send_at(PlatformEventKind::PointerRelease, editor);
    app_run_until_idle(&app);
    CHECK(app.focus == Focus::EditorArea);

    // Out and back with the button held, and released over the panel.
    send_at(PlatformEventKind::PointerMove, beta);
    send_at(PlatformEventKind::PointerPress, beta);
    send_at(PlatformEventKind::PointerMove, editor);
    send_at(PlatformEventKind::PointerMove, alpha);
    send_at(PlatformEventKind::PointerRelease, alpha);
    app_run_until_idle(&app);
    CHECK(app.focus == Focus::SidePanel && selected_is("beta.txt"));
    press_key(Key::Down, 0);
    CHECK(selected_is("gamma.txt"));
    move_pointer(editor);
    CHECK(app.focus == Focus::EditorArea);

    // All of it in one frame: the file is open, and the keys never stay with the panel.
    PlatformEvent events[4] = {
        pointer_event(PlatformEventKind::PointerMove, alpha), pointer_event(PlatformEventKind::PointerPress, alpha),
        pointer_event(PlatformEventKind::PointerRelease, alpha), pointer_event(PlatformEventKind::PointerMove, editor)};
    app_run_frame(&app, events, 4);
    app_run_until_idle(&app);
    CHECK(active_file_is("alpha.txt") && selected_is("alpha.txt") && app.focus == Focus::EditorArea);
    // And with the pointer leaving the window instead.
    events[0] = pointer_event(PlatformEventKind::PointerMove, beta);
    events[1] = pointer_event(PlatformEventKind::PointerPress, beta);
    events[2] = pointer_event(PlatformEventKind::PointerRelease, beta);
    events[3] = pointer_event(PlatformEventKind::PointerLeave, {});
    app_run_frame(&app, events, 4);
    app_run_until_idle(&app);
    CHECK(active_file_is("beta.txt") && selected_is("beta.txt") && app.focus == Focus::EditorArea);
    // A key behind a press of the same frame is the panel's: it waits for the frame after the press.
    events[0] = pointer_event(PlatformEventKind::PointerMove, alpha);
    events[1] = pointer_event(PlatformEventKind::PointerPress, alpha);
    events[2] = pointer_event(PlatformEventKind::PointerRelease, alpha);
    events[3] = key_event(Key::Down, 0);
    app_run_frame(&app, events, 4);
    app_run_until_idle(&app);
    CHECK(active_file_is("alpha.txt") && selected_is("beta.txt") && app.focus == Focus::SidePanel);
    CHECK(caret_offset() == 0);
    app_end();
}

// The divider is the panel's edge: dragged, it stays under the pointer, and the panel keeps the
// focus a press gave it, also when the last move and the release arrive in one frame. Past the
// widest the panel gets, the pointer ends beside the panel.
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
    CHECK(!rectangle_contains(app.layout.side_panel, widest.x, widest.y) && app.focus == Focus::EditorArea);
    CHECK(app.layout.side_panel.width <= app.layout.window.width / 2.0f);
    app_end();
}

// ShowFiles and ShowChanges give a focus that stays wherever the pointer is, until a press in
// the panel; the command after a press makes it stay again.
static void test_focus_from_a_command_stays() {
    begin_focus_project("command", SidePanelTreeKind::Files);
    Place editor = center_of(app.layout.editor_area);
    move_pointer(editor);
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    CHECK(app.focus == Focus::SidePanel && selected_is("src"));
    move_pointer({editor.x + 20.0f, editor.y + 10.0f});
    CHECK(app.focus == Focus::SidePanel);
    press_key(Key::Down, 0);
    CHECK(selected_is("alpha.txt"));
    move_pointer(row_place("gamma.txt"));
    move_pointer(editor);
    send_pointer(PlatformEventKind::PointerLeave, 0.0f, 0.0f);
    app_run_until_idle(&app);
    CHECK(app.focus == Focus::SidePanel);
    press_key(Key::Down, 0);
    CHECK(selected_is("beta.txt") && app.projects[app.active_project_index].tab_count == 0);

    press_row(row_of("gamma.txt"));
    CHECK(app.focus == Focus::SidePanel && active_file_is("gamma.txt"));
    move_pointer(editor);
    CHECK(app.focus == Focus::EditorArea);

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
    press_key(Key::Down, 0);
    CHECK(selected_is("src/inner.txt") && app.projects[app.active_project_index].tab_count == 0);
    move_pointer(editor);
    CHECK(app.focus == Focus::EditorArea);

    Rectangle list = list_rectangle();
    Place below = {list.x + list.width / 2.0f, list.y + list.height - 3.0f};
    send_at(PlatformEventKind::PointerMove, below);
    send_at(PlatformEventKind::PointerPress, below);
    send_at(PlatformEventKind::PointerRelease, below);
    app_run_until_idle(&app);
    CHECK(app.focus == Focus::SidePanel && selected_is("src/inner.txt"));
    press_key(Key::Up, 0);
    CHECK(selected_is("src"));
    move_pointer(editor);
    CHECK(app.focus == Focus::EditorArea && app.projects[app.active_project_index].tab_count == 0);

    static const PointerButton OTHER_BUTTONS[] = {PointerButton::Right, PointerButton::Middle};
    Place alpha = row_place("alpha.txt");
    for (uint32_t button = 0; button < 2; button += 1) {
        send(PlatformEventKind::PointerMove, alpha.x, alpha.y, OTHER_BUTTONS[button]);
        send(PlatformEventKind::PointerPress, alpha.x, alpha.y, OTHER_BUTTONS[button]);
        send(PlatformEventKind::PointerRelease, alpha.x, alpha.y, OTHER_BUTTONS[button]);
        app_run_until_idle(&app);
        CHECK(app.focus == Focus::EditorArea && app.projects[app.active_project_index].tab_count == 0);
    }
    app_end();
}

// A popup that was opened from the panel gives the focus back to it when it closes: the panel
// keeps it while the pointer is still over it, and the editor area has it otherwise.
static void test_popup_closed_with_the_pointer_elsewhere() {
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
    CHECK(app.focus == Focus::EditorArea && !app.quick_open.is_open);

    // The focus of a command stays through a popup, wherever the pointer is.
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    press_key(Key::P, MODIFIER_COMMAND);
    run_idle();
    press_key(Key::Escape, 0);
    CHECK(app.focus == Focus::SidePanel);
    // The panel hidden while it has the focus of a press, and shown again under the pointer: the
    // editor area has the keys.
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
    test_pointer_gives_the_focus_back(SidePanelTreeKind::Files);
    test_pointer_gives_the_focus_back(SidePanelTreeKind::Changes);
    test_held_button();
    test_divider_drag();
    test_focus_from_a_command_stays();
    test_presses_that_open_nothing();
    test_popup_closed_with_the_pointer_elsewhere();
    test_files_end(&files);
    return test_finish("app_side_panel_focus");
}
