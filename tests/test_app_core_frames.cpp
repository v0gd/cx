#include <cstdio>
#include <cstdlib>

#include "app/app.h"
#include "app/script.h"
#include "app_test_helpers.h"

// Events and frames: which frames are drawn, when the application waits and for how long, and the
// order of events that have to wait.

static String tree;

static String write_file(const char *name, String content) {
    String path = join(tree, name);
    CHECK(test_file_write(path, content));
    return path;
}

static String numbered_lines(uint32_t line_count) {
    StringBuilder content = string_builder_create(1 << 20, &files.arena);
    for (uint32_t line = 0; line < line_count; line += 1) {
        string_builder_append(&content, string_literal("row number "));
        string_builder_append_uint64(&content, line);
        string_builder_append_byte(&content, '\n');
    }
    return string_builder_string(&content);
}

static String concatenate_bytes(String first, String second) {
    StringBuilder bytes = string_builder_create(first.size + second.size, &files.arena);
    string_builder_append(&bytes, first);
    string_builder_append(&bytes, second);
    return string_builder_string(&bytes);
}

static const View *active_view() {
    return &app.tabs[app_active_tab(&app)].view;
}

static uint64_t top_line() {
    const Document *document = &app.documents[active_document()].document;
    return document_line_at_offset(document, active_view()->scroll.top_offset);
}

// A drag that is held below the viewport keeps scrolling while no event arrives: the editor area
// asks for another frame, and that frame is drawn.
static void test_drag_keeps_scrolling() {
    String paths[] = {write_file("rows.txt", numbered_lines(2000))};
    app_begin(1000, 500, 1.0f, paths, 1);
    Rectangle area = app.layout.editor_area;
    send(PlatformEventKind::PointerMove, area.x + 200.0f, area.y + 100.0f, PointerButton::Left);
    send(PlatformEventKind::PointerPress, area.x + 200.0f, area.y + 100.0f, PointerButton::Left);
    send(PlatformEventKind::PointerMove, area.x + 200.0f, area.y + area.height + 200.0f, PointerButton::Left);
    uint64_t line_before = top_line();
    uint64_t drawn_before = app.drawn_frame_count;
    for (uint32_t frame = 0; frame < 50; frame += 1) {
        CHECK(app_wait_timeout_seconds(&app) == 0.0);
        app_run_frame(&app, nullptr, 0);
    }
    CHECK(app.drawn_frame_count == drawn_before + 50);
    CHECK(top_line() >= line_before + 50);
    send(PlatformEventKind::PointerRelease, area.x + 200.0f, area.y + area.height + 200.0f, PointerButton::Left);
    app_run_until_idle(&app);
    CHECK(app_wait_timeout_seconds(&app) < 0.0);
    app_end();
}

static String active_bytes() {
    return document_bytes(&app.documents[active_document()].document, &files.arena);
}

// Nothing happens without an event: no frame is drawn, and the main loop would wait without limit.
static void test_idle() {
    String paths[] = {write_file("idle.txt", numbered_lines(300))};
    app_begin(1000, 500, 1.0f, paths, 1);
    CHECK(run("text typed\nwait") && app_wait_timeout_seconds(&app) < 0.0 && app.jobs.started_count == 0);
    // The session is written a while after the last change; with that done nothing is left to do.
    app.headless_time_nanoseconds += 2 * SESSION_WRITE_DELAY_NANOSECONDS;
    app_run_frame(&app, nullptr, 0);
    app_run_until_idle(&app);
    CHECK(app_wait_timeout_seconds(&app) < 0.0 && app.jobs.started_count == 0);
    uint64_t drawn_before = app.drawn_frame_count;
    PlatformEvent wake = {};
    wake.kind = PlatformEventKind::Wake;
    for (uint32_t frame = 0; frame < 200; frame += 1) {
        app_run_frame(&app, &wake, frame % 2);
        CHECK(app_wait_timeout_seconds(&app) < 0.0);
    }
    CHECK(app.drawn_frame_count == drawn_before && !app.is_work_outstanding && app.jobs.started_count == 0);
    // Every event that changes what is shown is drawn once, in its own frame.
    const char *steps[] = {"text a", "key Left", "key Shift+Right", "key Command+B", "key Command+B", "key PageDown"};
    for (const char *step : steps) {
        drawn_before = app.drawn_frame_count;
        CHECK(run(step) && app.drawn_frame_count == drawn_before + 1);
        // Frames that follow by themselves (a pass of the lexer) end, and then nothing is drawn.
        app_run_until_idle(&app);
        uint64_t drawn_when_idle = app.drawn_frame_count;
        app_run_frame(&app, nullptr, 0);
        CHECK(app.drawn_frame_count == drawn_when_idle && app_wait_timeout_seconds(&app) < 0.0);
    }
    app_end();
}

// In a window the caret blinks: the main loop wakes twice a second for it and draws, and does
// nothing else. The clock of this test is the real one.
static void test_caret_blink_wakes() {
    String paths[] = {write_file("blink.txt", numbered_lines(30))};
    app_begin(1000, 500, 1.0f, paths, 1);
    CHECK(run("wait") && app.settings.should_blink_caret);
    PlatformEvent focus = {};
    focus.kind = PlatformEventKind::WindowFocus;
    focus.is_focused = true;
    app.is_headless = false;
    app_run_frame(&app, &focus, 1);
    uint64_t start = time_now_nanoseconds();
    uint64_t thread_start = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
    uint64_t drawn_before = app.drawn_frame_count;
    uint32_t frame_count = 0;
    uint32_t change_count = 0;
    static PlatformEvent events[64];
    while (time_now_nanoseconds() - start < 2300000000ull && frame_count < 1000) {
        double timeout = app_wait_timeout_seconds(&app);
        CHECK(timeout >= 0.0 && timeout <= (double)APP_CARET_BLINK_NANOSECONDS / 1.0e9);
        double rest = (double)(2300000000ull - minimum<uint64_t>(2300000000ull, time_now_nanoseconds() - start)) / 1.0e9;
        uint32_t event_count = platform_wait_events(events, 64, minimum(timeout, rest));
        bool was_visible = app.is_caret_visible;
        app_run_frame(&app, events, event_count);
        frame_count += 1;
        change_count += was_visible != app.is_caret_visible ? 1 : 0;
    }
    uint64_t thread_nanoseconds = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - thread_start;
    printf("caret blink: %u frames, %llu of them drawn, %u changes of the caret and %.2f ms of CPU time in 2.3 s\n",
           frame_count, (unsigned long long)(app.drawn_frame_count - drawn_before), change_count,
           (double)thread_nanoseconds / 1.0e6);
    // The caret changes after 0.5, 1, 1.5 and 2 seconds; on a machine that stalls for half a
    // second one change is missed.
    CHECK(change_count >= 3 && change_count <= 4 && app.drawn_frame_count - drawn_before >= change_count);
    CHECK(frame_count <= 12);
    // Without the focus nothing blinks and nothing wakes.
    focus.is_focused = false;
    app_run_frame(&app, &focus, 1);
    app_run_frame(&app, nullptr, 0);
    CHECK(app.is_caret_visible && app_wait_timeout_seconds(&app) < 0.0);
    app.is_headless = true;
    app_end();
}

// The events of a session: text, keys and presses in the editor area.
static uint32_t session_events(PlatformEvent *events) {
    Rectangle area = app.layout.editor_area;
    uint32_t count = 0;
    static const char *const TEXTS[] = {"first ", "second", " third", "x"};
    for (uint32_t round = 0; round < 12; round += 1) {
        PlatformEvent text = {};
        text.kind = PlatformEventKind::TextInput;
        text.text = string_from_c_string(TEXTS[round % 4]);
        events[count++] = text;
        PlatformEvent key = {};
        key.kind = PlatformEventKind::KeyPress;
        key.key = round % 3 == 0 ? Key::Return : (round % 3 == 1 ? Key::Left : Key::Down);
        key.modifiers = round % 5 == 4 ? MODIFIER_SHIFT : 0;
        events[count++] = key;
        if (round % 4 != 3) continue;
        PlatformEvent pointer = {};
        pointer.kind = PlatformEventKind::PointerMove;
        pointer.x = area.x + 150.0f + 40.0f * (float)round;
        pointer.y = area.y + 30.0f + 15.0f * (float)round;
        pointer.press_count = 1;
        events[count++] = pointer;
        pointer.kind = PlatformEventKind::PointerPress;
        events[count++] = pointer;
        pointer.kind = PlatformEventKind::PointerRelease;
        events[count++] = pointer;
    }
    return count;
}

// The same events one per frame and all in one frame end in the same document, the same
// selections and the same picture; given one by one, each is drawn exactly once.
static void test_batched_events() {
    String path = write_file("batched.txt", numbered_lines(40));
    Arena arena = arena_create(64ull << 20);
    String documents[2] = {};
    String frames[2] = {};
    Selection selections[2] = {};
    static PlatformEvent events[128];
    for (uint32_t run_index = 0; run_index < 2; run_index += 1) {
        CHECK(test_file_write(path, numbered_lines(40)));
        app_begin(1000, 500, 1.0f, &path, 1);
        // Without the side panel, which would list the frame that the first run saves beside the file.
        CHECK(run("key Command+B\nwait") && !app.is_side_panel_visible);
        uint32_t event_count = session_events(events);
        CHECK(event_count <= app_event_capacity(&app));
        if (run_index == 0) {
            for (uint32_t index = 0; index < event_count; index += 1) {
                uint64_t drawn_before = app.drawn_frame_count;
                app_run_frame(&app, &events[index], 1);
                CHECK(app.drawn_frame_count == drawn_before + 1 && app.waiting_events.count == 0);
            }
        } else {
            app_run_frame(&app, events, event_count);
            // A key behind a press waits, with everything behind it.
            CHECK(app.waiting_events.count > 0 && app_wait_timeout_seconds(&app) == 0.0);
        }
        app_run_until_idle(&app);
        CHECK(app.waiting_events.count == 0 && app.waiting_text.used_size == 0);
        save_frame("batched_events");
        frames[run_index] = frame_pixels(&arena);
        String bytes = active_bytes();
        documents[run_index] = string_copy(bytes, &arena);
        CHECK(active_view()->selections.count == 1);
        selections[run_index] = active_view()->selections.items[0];
        app_end();
    }
    CHECK(documents[0].size > numbered_lines(40).size && string_equals(documents[0], documents[1]));
    CHECK(selections[0].anchor_offset == selections[1].anchor_offset &&
          selections[0].caret_offset == selections[1].caret_offset);
    CHECK(frames[0].size == 1000 * 500 * 4 && string_equals(frames[0], frames[1]));
    arena_destroy(&arena);
}

// What the update of a part does in every frame in which it holds the input.
static void hold_input() {
    app.is_input_held = true;
    app_request_frame(&app);
}

// During a hold keys wait until the queue is full; then the application takes no more events, and
// when the hold ends everything it took arrives in order. Events of the window do not wait.
static void test_full_queue() {
    String path = write_file("held.txt", string_literal(""));
    String sent = write_file("sent.txt", string_literal("sent\n"));
    app_begin(1000, 500, 1.0f, &path, 1);
    uint32_t held_document = active_document();
    static PlatformEvent events[256];
    static uint8_t letters[APP_WAITING_EVENT_LIMIT];
    uint32_t taken_count = 0;
    for (uint32_t frame = 0; frame < 64 && app_event_capacity(&app) > 0; frame += 1) {
        hold_input();
        uint32_t capacity = app_event_capacity(&app);
        // An uneven number of events per frame, so that the last frame gets fewer than it asks for.
        uint32_t event_count = minimum<uint32_t>(capacity, 199);
        for (uint32_t index = 0; index < event_count; index += 1) {
            letters[taken_count + index] = (uint8_t)('a' + (taken_count + index) % 26);
            events[index] = {};
            events[index].kind = PlatformEventKind::TextInput;
            events[index].text = {&letters[taken_count + index], 1};
        }
        app_run_frame(&app, events, event_count);
        taken_count += event_count;
        CHECK(app.waiting_events.count == taken_count);
    }
    CHECK(taken_count == APP_WAITING_EVENT_LIMIT && app_event_capacity(&app) == 0);
    CHECK(app.documents[held_document].document.size == 0);
    // Frames go on without events, and the window is still served.
    hold_input();
    app_run_frame(&app, nullptr, 0);
    hold_input();
    PlatformEvent resize = {};
    resize.kind = PlatformEventKind::WindowResize;
    resize.width = 900;
    resize.height = 450;
    resize.scale_factor = 1.0f;
    app_run_frame(&app, &resize, 1);
    CHECK(app.window.width == 900 && app.window.height == 450 && app.waiting_events.count == taken_count);
    hold_input();
    PlatformEvent open = {};
    open.kind = PlatformEventKind::PathOpen;
    open.text = sent;
    app_run_frame(&app, &open, 1);
    CHECK(app.projects[app.active_project_index].tab_count == 2 && active_file_is("sent.txt"));
    hold_input();
    app_run_frame(&app, nullptr, 0);
    CHECK(app.waiting_events.count == taken_count && app_event_capacity(&app) == 0);
    // The hold ends: the text goes to the tab that is active now, complete and in order.
    app_run_until_idle(&app);
    CHECK(app.waiting_events.count == 0 && app.waiting_text.used_size == 0);
    CHECK(app_event_capacity(&app) == 256);
    String expected = concatenate_bytes({letters, taken_count}, string_literal("sent\n"));
    CHECK(string_equals(active_bytes(), expected) && app.documents[held_document].document.size == 0);

    // A quit request during a hold is answered at once: nothing here is unsaved but what was typed.
    hold_input();
    PlatformEvent quit = {};
    quit.kind = PlatformEventKind::QuitRequest;
    app_run_frame(&app, &quit, 1);
    CHECK(app.closing.kind == ClosingKind::Quit && !app.should_quit);
    CHECK(run("wait") && app.question.is_open && run("answer Discard\nwait") && app.should_quit);
    app_end();
}

int main() {
    app_tests_begin();
    tree = files.directory;

    test_drag_keeps_scrolling();
    test_idle();
    test_caret_blink_wakes();
    test_batched_events();
    test_full_queue();

    test_files_end(&files);
    return test_finish("app_core_frames");
}
