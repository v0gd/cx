#include "test_app_measure.h"

// The main loop as the user meets it: an event is in the picture of the very next frame and that
// picture is final, continuous scrolling draws one frame per event and then waits, and a window in
// which nothing happens wakes only for its timers, whose cost per hour is printed, and one in which
// a job runs sleeps until the job has finished.

static String plain_directory;   // a project without a repository: no job changes the picture
static String plain_path;

static uint64_t draw_list_hash() {
    const DrawList *list = &app.draw_list;
    uint64_t hash = hash_bytes((const uint8_t *)list->instances.items, list->instances.count * sizeof(DrawInstance));
    return hash ^ (hash_bytes((const uint8_t *)list->batches.items, list->batches.count * sizeof(DrawBatch)) * 31);
}

struct EventOutcome {
    uint64_t drawn_frame_count;   // frames drawn by the frame of the event
    uint64_t owed_frame_count;    // frames the loop ran afterwards without waiting
    uint64_t owed_drawn_count;    // of them drawn
    bool is_first_picture_final;  // the frame of the event drew what the last owed frame drew
    bool is_changed;              // the picture differs from the one before the event
};

// One event in a frame of its own, then every frame the main loop runs without waiting. Jobs are
// not waited for: the picture of an event must not depend on one.
static EventOutcome send_event(const PlatformEvent *event) {
    EventOutcome outcome = {};
    uint64_t hash_before = draw_list_hash();
    uint64_t drawn_before = app.drawn_frame_count;
    CHECK(app_event_capacity(&app) > 0);
    app_run_frame(&app, event, 1);
    outcome.drawn_frame_count = app.drawn_frame_count - drawn_before;
    uint64_t first_hash = draw_list_hash();
    if (getenv("CX_FRAME_DIRECTORY") != nullptr) platform_save_frame(path_in(frame_directory, "event-first.png"));
    drawn_before = app.drawn_frame_count;
    while (app_wait_timeout_seconds(&app) == 0.0 && outcome.owed_frame_count < 64) {
        app_run_frame(&app, nullptr, 0);
        outcome.owed_frame_count += 1;
    }
    outcome.owed_drawn_count = app.drawn_frame_count - drawn_before;
    outcome.is_first_picture_final = draw_list_hash() == first_hash;
    if (getenv("CX_FRAME_DIRECTORY") != nullptr && !outcome.is_first_picture_final) {
        static uint32_t saved_count;
        char name[64];
        snprintf(name, sizeof(name), "event-%u-first.png", saved_count);
        rename(test_c_string(path_in(frame_directory, "event-first.png")), test_c_string(path_in(frame_directory, name)));
        snprintf(name, sizeof(name), "event-%u-final.png", saved_count);
        platform_save_frame(path_in(frame_directory, name));
        saved_count += 1;
    }
    outcome.is_changed = first_hash != hash_before;
    return outcome;
}

static uint32_t late_picture_count;

// The event changes the picture, in the frame it arrives in, and no frame after it changes it again.
static void expect_immediate(const char *what, const PlatformEvent *event) {
    EventOutcome outcome = send_event(event);
    bool is_immediate = outcome.drawn_frame_count == 1 && outcome.is_changed && outcome.is_first_picture_final;
    if (!is_immediate || outcome.owed_drawn_count > 0) {
        printf("  %-44s drawn in its frame: %llu, picture changed: %d, final: %d; then %llu frames without waiting, %llu "
               "of them drawn\n",
               what, (unsigned long long)outcome.drawn_frame_count, outcome.is_changed, outcome.is_first_picture_final,
               (unsigned long long)outcome.owed_frame_count, (unsigned long long)outcome.owed_drawn_count);
    }
    late_picture_count += is_immediate ? 0 : 1;
    CHECK(is_immediate);
}

static void settle() {
    app_run_until_idle(&app);
    app.is_draw_needed = true;
    app_run_frame(&app, nullptr, 0);
    app_run_until_idle(&app);
}

// Typing, moving, scrolling, a press on a control, a resize, and the keys of the side panel, the
// find strip and quick open: each is in the picture of the frame that takes the event.
static void test_event_is_in_next_frame() {
    String paths[] = {plain_directory, path_in(plain_directory, "other.cpp"), plain_path};
    app_begin(1600, 1000, 2.0f, paths, 3);
    CHECK(run("wait") && active_file_is("loop.cpp"));
    // The syntax states of the whole file first, so that no pass of the lexer is under way.
    settle();
    Rectangle area = app.layout.editor_area;
    Rectangle panel = app.layout.side_panel;
    float row_height = app.ui.metrics.row_height;
    float x = area.x + area.width / 2.0f;
    float y = area.y + area.height / 2.0f;

    PlatformEvent event = text_event("q");
    expect_immediate("a letter typed", &event);
    event = key_event(Key::Return, 0, false);
    expect_immediate("Return", &event);
    event = key_event(Key::Down, 0, false);
    expect_immediate("Down", &event);
    event = key_event(Key::Right, MODIFIER_SHIFT, false);
    expect_immediate("Shift+Right", &event);
    event = key_event(Key::PageDown, 0, false);
    expect_immediate("PageDown", &event);
    event = key_event(Key::Down, MODIFIER_COMMAND, false);
    expect_immediate("Command+Down, the end of the document", &event);
    event = key_event(Key::Up, MODIFIER_COMMAND, false);
    expect_immediate("Command+Up, the start of the document", &event);
    event = key_event(Key::Z, MODIFIER_COMMAND, false);
    expect_immediate("undo", &event);
    event = scroll_event(x, y, -3.0f * row_height, ScrollPhase::Single);
    expect_immediate("the editor area scrolled", &event);
    event = pointer_event(PlatformEventKind::PointerMove, x, y);
    send_event(&event);
    event = pointer_event(PlatformEventKind::PointerPress, x, y);
    expect_immediate("a press in the editor area", &event);
    event = pointer_event(PlatformEventKind::PointerMove, x + 200.0f, y + 3.0f * row_height);
    expect_immediate("a selection dragged", &event);
    event = pointer_event(PlatformEventKind::PointerRelease, x + 200.0f, y + 3.0f * row_height);
    send_event(&event);
    // A pointer that rests on a control sees what is below it one frame after that moved there
    // (app/ui.h: pointer events are matched against the items of the previous frame), so for the
    // keys that follow the pointer is outside the window.
    event = pointer_event(PlatformEventKind::PointerLeave, 0.0f, 0.0f);
    send_event(&event);
    settle();

    event = {};
    event.kind = PlatformEventKind::WindowResize;
    event.width = 1500;
    event.height = 900;
    event.scale_factor = 2.0f;
    expect_immediate("the window resized", &event);
    event = key_event(Key::Z, MODIFIER_OPTION | MODIFIER_COMMAND, false);
    expect_immediate("soft wrap turned on", &event);
    event.width = 1100;
    event.kind = PlatformEventKind::WindowResize;
    event.height = 900;
    event.scale_factor = 2.0f;
    expect_immediate("the window resized with soft wrap on", &event);
    event = key_event(Key::Z, MODIFIER_OPTION | MODIFIER_COMMAND, false);
    expect_immediate("soft wrap turned off", &event);

    // The side panel: the pointer over a row, a press on a directory, the keys.
    settle();
    panel = app.layout.side_panel;
    event = pointer_event(PlatformEventKind::PointerMove, panel.x + 60.0f, panel.y + 2.5f * row_height);
    expect_immediate("the pointer on a row of the side panel", &event);
    // The rows move in the frame of the scroll; which of them lies below the pointer then shows
    // one frame later.
    const SidePanelTree *tree = &app.projects[app.active_project_index].side_panel.trees[(uint32_t)SidePanelTreeKind::Files];
    double scroll_before = tree->scroll_y;
    event = scroll_event(panel.x + 60.0f, panel.y + 2.5f * row_height, 2.0f * row_height, ScrollPhase::Single);
    EventOutcome scrolled = send_event(&event);
    CHECK(scrolled.drawn_frame_count == 1 && scrolled.is_changed && tree->scroll_y == scroll_before - 2.0 * row_height);
    CHECK(scrolled.owed_frame_count <= 2);
    event = pointer_event(PlatformEventKind::PointerLeave, 0.0f, 0.0f);
    send_event(&event);
    event = key_event(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND, false);
    send_event(&event);
    settle();
    CHECK(app.focus == Focus::SidePanel);
    event = key_event(Key::Up, 0, false);
    expect_immediate("Up in the side panel", &event);
    expect_immediate("Up in the side panel again", &event);
    event = key_event(Key::PageUp, 0, false);
    expect_immediate("PageUp in the side panel", &event);
    event = key_event(Key::Down, 0, false);
    expect_immediate("Down in the side panel", &event);
    event = key_event(Key::Home, 0, false);
    expect_immediate("Home in the side panel", &event);
    event = key_event(Key::Escape, 0, false);
    send_event(&event);
    settle();

    // The strips and popups.
    event = key_event(Key::B, MODIFIER_COMMAND, false);
    expect_immediate("the side panel hidden", &event);
    expect_immediate("the side panel shown", &event);
    settle();
    event = key_event(Key::F, MODIFIER_COMMAND, false);
    expect_immediate("the find strip opened", &event);
    settle();
    event = text_event("t");
    expect_immediate("a letter typed into the find strip", &event);
    settle();
    event = key_event(Key::Escape, 0, false);
    expect_immediate("the find strip closed", &event);
    settle();
    event = key_event(Key::P, MODIFIER_COMMAND, false);
    expect_immediate("quick open opened", &event);
    settle();
    event = text_event("l");
    expect_immediate("a letter typed into quick open", &event);
    settle();
    event = key_event(Key::Escape, 0, false);
    expect_immediate("quick open closed", &event);
    settle();
    event = key_event(Key::Tab, MODIFIER_CONTROL, false);
    expect_immediate("the next tab", &event);
    if (late_picture_count > 0) printf("  %u events were not complete in the frame that took them\n", late_picture_count);
    app_end();
}

// Scrolling with the fingers: every event is one drawn frame, after which the loop waits for the
// next event, so the display paces it; several events that arrive within one frame are one frame.
static void test_scrolling_draws_one_frame_per_event() {
    String paths[] = {plain_directory, plain_path};
    app_begin(1600, 1000, 2.0f, paths, 2);
    CHECK(run("wait"));
    settle();
    Rectangle area = app.layout.editor_area;
    float x = area.x + area.width / 2.0f;
    float y = area.y + area.height / 2.0f;
    uint64_t drawn_before = app.drawn_frame_count;
    uint32_t owed_count = 0;
    constexpr uint32_t EVENT_COUNT = 600;
    for (uint32_t index = 0; index < EVENT_COUNT; index += 1) {
        ScrollPhase phase = index == 0 ? ScrollPhase::Begin : (index < 400 ? ScrollPhase::Continue : ScrollPhase::Momentum);
        if (index == 399) phase = ScrollPhase::End;
        PlatformEvent event = scroll_event(x, y, index < 300 ? -7.5f : 5.25f, phase);
        app_run_frame(&app, &event, 1);
        owed_count += app_wait_timeout_seconds(&app) == 0.0 ? 1 : 0;
    }
    CHECK(app.drawn_frame_count == drawn_before + EVENT_COUNT);
    CHECK(owed_count == 0);

    static PlatformEvent events[8];
    for (uint32_t index = 0; index < 8; index += 1) events[index] = scroll_event(x, y, -4.0f, ScrollPhase::Continue);
    drawn_before = app.drawn_frame_count;
    app_run_frame(&app, events, 8);
    CHECK(app.drawn_frame_count == drawn_before + 1 && app_wait_timeout_seconds(&app) != 0.0);
    app_end();
}

struct IdleNumbers {
    double seconds;
    uint32_t frame_count;
    uint64_t drawn_count;
    uint64_t job_count;
    uint64_t thread_nanoseconds;
    uint64_t process_nanoseconds;
};

// Runs the main loop with the real clock and the timers of a window for `nanoseconds`.
static IdleNumbers run_window_loop(uint64_t nanoseconds) {
    static PlatformEvent events[64];
    IdleNumbers numbers = {};
    uint64_t drawn_before = app.drawn_frame_count;
    uint64_t thread_start = thread_processor_nanoseconds();
    uint64_t process_start = process_processor_nanoseconds();
    uint64_t start = time_now_nanoseconds();
    uint64_t end = start + nanoseconds;
    uint32_t started_before = app.jobs.started_count;
    while (time_now_nanoseconds() < end) {
        double timeout_seconds = app_wait_timeout_seconds(&app);
        double remaining_seconds = (double)(end - time_now_nanoseconds()) / 1.0e9;
        double wait_seconds = timeout_seconds < 0.0 ? remaining_seconds : minimum(timeout_seconds, remaining_seconds);
        uint32_t event_count = platform_wait_events(events, minimum<uint32_t>(app_event_capacity(&app), 64), wait_seconds);
        if (event_count == 0 && timeout_seconds < 0.0) continue;
        app_run_frame(&app, events, event_count);
        numbers.frame_count += 1;
        if (app.jobs.started_count > started_before) numbers.job_count += app.jobs.started_count - started_before;
        started_before = app.jobs.started_count;
    }
    numbers.seconds = (double)(time_now_nanoseconds() - start) / 1.0e9;
    numbers.drawn_count = app.drawn_frame_count - drawn_before;
    numbers.thread_nanoseconds = thread_processor_nanoseconds() - thread_start;
    numbers.process_nanoseconds = process_processor_nanoseconds() - process_start;
    return numbers;
}

static void print_idle(const char *what, const IdleNumbers *numbers) {
    double per_hour = 3600.0 / numbers->seconds;
    printf("  %-52s %.1f s: %u frames, %llu drawn, %llu jobs; main loop thread %.3f ms, process %.3f ms; per hour: %.0f "
           "frames, %.0f jobs, %.2f s of processor time (%.4f %% of a core)\n",
           what, numbers->seconds, numbers->frame_count, (unsigned long long)numbers->drawn_count,
           (unsigned long long)numbers->job_count, (double)numbers->thread_nanoseconds / 1e6,
           (double)numbers->process_nanoseconds / 1e6, numbers->frame_count * per_hour,
           (double)numbers->job_count * per_hour, (double)numbers->process_nanoseconds / 1e9 * per_hour,
           (double)numbers->process_nanoseconds / 1e7 / numbers->seconds);
}

// A window in which nothing happens. Its timers are the caret (APP_CARET_BLINK_NANOSECONDS) and
// the look at HEAD and the base ref of every project (PROJECT_GIT_CHECK_INTERVAL_NANOSECONDS);
// without the focus there is none. The clock is the real one, so the test takes the time it
// watches; the counts are judged, the processor time is printed.
static void test_idle_window() {
    uint32_t project_count = (uint32_t)measure_scale(APP_PROJECT_LIMIT, 4, 2);
    static String directories[APP_PROJECT_LIMIT + 1];
    char name[32];
    for (uint32_t index = 0; index < project_count; index += 1) {
        snprintf(name, sizeof(name), "idle%02u", index);
        directories[index] = repository_create(name, "");
        write_file(directories[index], "idle.cpp", "int idle = 1;\n");
        commit_all(directories[index], "first");
    }
    directories[project_count] = path_in(directories[0], "idle.cpp");
    app_begin(1600, 1000, 2.0f, directories, project_count + 1);
    CHECK(run("wait") && app.project_count == project_count);
    // The watches of this test are silent: nothing about the making of the fixtures arrives in
    // the time that is watched below.
    CHECK(run("wait"));
    uint64_t seconds = measure_scale(13, 4, 2);

    // Without the focus: nothing is due, ever.
    CHECK(app_wait_timeout_seconds(&app) < 0.0);
    app.is_headless = false;
    PlatformEvent focus = {};
    focus.kind = PlatformEventKind::WindowFocus;
    app_run_frame(&app, &focus, 1);
    app_run_frame(&app, nullptr, 0);
    CHECK(!app.window.is_focused && app_wait_timeout_seconds(&app) < 0.0);
    run_window_loop(100000000);
    IdleNumbers unfocused = run_window_loop(1000000000);
    print_idle("no focus", &unfocused);
    CHECK(unfocused.drawn_count == 0 && unfocused.job_count == 0);

    // With the focus and a caret that does not blink: the check of the repositories alone.
    app.settings.should_blink_caret = false;
    focus.is_focused = true;
    app_run_frame(&app, &focus, 1);
    IdleNumbers settling = run_window_loop(500000000);
    (void)settling;
    IdleNumbers checking = run_window_loop(seconds * 1000000000);
    char label[96];
    snprintf(label, sizeof(label), "focus, caret not blinking, %u repositories", project_count);
    print_idle(label, &checking);
    uint64_t check_count = seconds * 1000000000 / PROJECT_GIT_CHECK_INTERVAL_NANOSECONDS + 1;
    // A check is one job per repository; nothing is drawn for a check that finds nothing new.
    CHECK(checking.job_count <= check_count * project_count);
    CHECK(checking.drawn_count == 0);
    CHECK(checking.frame_count <= check_count * (project_count + 1));

    // With the caret blinking besides.
    app.settings.should_blink_caret = true;
    app.caret_blink_start_nanoseconds = app_time_nanoseconds(&app);
    IdleNumbers blinking = run_window_loop(seconds * 1000000000);
    snprintf(label, sizeof(label), "focus, caret blinking, %u repositories", project_count);
    print_idle(label, &blinking);
    CHECK(blinking.drawn_count <= seconds * 2 + 2);
    app.is_headless = true;
    app_end();
}

// A window while a large file is loaded: the loop sleeps until the job has finished, except that
// it draws the progress ten times a second. The file is sparse, and the clock is the real one.
static void test_loop_sleeps_while_job_runs() {
    constexpr uint64_t PROGRESS_FRAMES_PER_SECOND = 10;
    String path = test_path(&files, "sparse.txt");
    uint64_t size = measure_scale(8ull << 30, 2ull << 30, 256ull << 20);
    int32_t descriptor = open(test_c_string(path), O_CREAT | O_WRONLY, 0644);
    CHECK(descriptor >= 0 && ftruncate(descriptor, (off_t)size) == 0);
    if (descriptor >= 0) close(descriptor);

    platform_test_silence_watches(true);
    app_begin(1600, 1000, 2.0f, nullptr, 0);
    app.is_headless = false;
    PlatformEvent focus = {};
    focus.kind = PlatformEventKind::WindowFocus;
    app_run_frame(&app, &focus, 1);
    run_window_loop(50000000);
    CHECK(app_wait_timeout_seconds(&app) < 0.0);

    CHECK(app_open_path(&app, path));
    uint32_t document_index = active_document();
    CHECK(document_index != INVALID_INDEX && app.documents[document_index].load_job_index != INVALID_INDEX);
    static PlatformEvent events[64];
    IdleNumbers loading = {};
    uint64_t drawn_before = app.drawn_frame_count;
    uint64_t thread_start = thread_processor_nanoseconds();
    uint64_t process_start = process_processor_nanoseconds();
    uint64_t start = time_now_nanoseconds();
    while (app.documents[document_index].load_job_index != INVALID_INDEX && test_seconds_since(start) < 120.0) {
        double timeout_seconds = app_wait_timeout_seconds(&app);
        uint32_t event_count = platform_wait_events(events, minimum<uint32_t>(app_event_capacity(&app), 64),
                                                    timeout_seconds < 0.0 ? 1.0 : timeout_seconds);
        if (event_count == 0 && timeout_seconds < 0.0) continue;
        app_run_frame(&app, events, event_count);
        loading.frame_count += 1;
    }
    loading.seconds = test_seconds_since(start);
    loading.drawn_count = app.drawn_frame_count - drawn_before;
    loading.thread_nanoseconds = thread_processor_nanoseconds() - thread_start;
    loading.process_nanoseconds = process_processor_nanoseconds() - process_start;
    CHECK(app.documents[document_index].is_loaded);
    printf("  a file of %llu MB is loaded in %.2f s: %u frames, %llu drawn; main loop thread %.3f ms, process %.1f ms\n",
           (unsigned long long)(size >> 20), loading.seconds, loading.frame_count, (unsigned long long)loading.drawn_count,
           (double)loading.thread_nanoseconds / 1e6, (double)loading.process_nanoseconds / 1e6);
    // The frame that takes the load, those of the jobs that follow it, and the progress.
    uint64_t frame_limit = (uint64_t)(loading.seconds * (double)PROGRESS_FRAMES_PER_SECOND) + 16;
    CHECK(loading.frame_count <= frame_limit && loading.drawn_count <= frame_limit);
    app.is_headless = true;
    app_end();
    platform_test_silence_watches(false);
    unlink(test_c_string(path));
}

// Runs frames until no job is unfinished and nothing is owed, and returns how many of them were
// drawn although nothing had asked for a draw before the frame and it got no event but a Wake: the
// frames that the results of jobs made the application draw.
static uint64_t frames_drawn_for_jobs() {
    static PlatformEvent events[64];
    uint64_t drawn_count = 0;
    while (app.jobs.started_count > 0 || app_wait_timeout_seconds(&app) == 0.0) {
        bool is_draw_asked = app.is_draw_needed || app.needs_another_frame;
        uint64_t drawn_before = app.drawn_frame_count;
        double wait_seconds = app_wait_timeout_seconds(&app) == 0.0 ? 0.0 : -1.0;
        uint32_t event_count = platform_wait_events(events, minimum<uint32_t>(app_event_capacity(&app), 64), wait_seconds);
        for (uint32_t index = 0; index < event_count; index += 1) {
            is_draw_asked = is_draw_asked || events[index].kind != PlatformEventKind::Wake;
        }
        app_run_frame(&app, events, event_count);
        drawn_count += !is_draw_asked && app.drawn_frame_count > drawn_before ? 1 : 0;
    }
    return drawn_count;
}

// A job whose result changes nothing that is drawn draws no frame: the write of the session a
// while after the last key, the look at the files of the documents when the window gets the
// focus, and the disposal of a document whose tab was closed.
static void test_unchanged_results_draw_no_frame() {
    platform_test_silence_watches(true);
    String paths[] = {plain_directory, plain_path};
    app_begin(1600, 1000, 2.0f, paths, 2);
    CHECK(run("wait") && active_file_is("loop.cpp"));

    PlatformEvent key = key_event(Key::Down, 0, false);
    app_run_frame(&app, &key, 1);
    CHECK(frames_drawn_for_jobs() == 0 && app.session.is_write_requested);
    app.headless_time_nanoseconds += 2 * SESSION_WRITE_DELAY_NANOSECONDS;
    app_run_frame(&app, nullptr, 0);
    CHECK(app.session.write_job_index != INVALID_INDEX);
    uint64_t write_drawn_count = frames_drawn_for_jobs();
    CHECK(app.session.write_job_index == INVALID_INDEX && !app.session.is_write_requested);
    CHECK(write_drawn_count == 0);

    PlatformEvent focus = {};
    focus.kind = PlatformEventKind::WindowFocus;
    app_run_frame(&app, &focus, 1);
    CHECK(frames_drawn_for_jobs() == 0);
    focus.is_focused = true;
    app_run_frame(&app, &focus, 1);
    bool is_check_started = app.check_job_index != INVALID_INDEX;
    uint64_t check_drawn_count = frames_drawn_for_jobs();
    CHECK(is_check_started && app.check_job_index == INVALID_INDEX);
    CHECK(check_drawn_count == 0);

    // The directory of the project is in no repository, which every check finds anew: the status
    // line says so in every frame, also in those that are drawn while the check runs.
    CHECK(status_has_item("no diff: no repository"));
    focus.is_focused = false;
    app_run_frame(&app, &focus, 1);
    CHECK(frames_drawn_for_jobs() == 0);
    focus.is_focused = true;
    app_run_frame(&app, &focus, 1);
    CHECK(app.jobs.started_count > 0 && status_has_item("no diff: no repository"));
    uint64_t repository_drawn_count = frames_drawn_for_jobs();
    CHECK(repository_drawn_count == 0 && status_has_item("no diff: no repository"));

    uint32_t document_index = active_document();
    PlatformEvent close_tab = key_event(Key::W, MODIFIER_COMMAND, false);
    app_run_frame(&app, &close_tab, 1);
    uint64_t dispose_drawn_count = frames_drawn_for_jobs();
    CHECK(app_active_tab(&app) == INVALID_INDEX && !app.documents[document_index].is_used);
    CHECK(dispose_drawn_count == 0);
    printf("  frames drawn for a job that changed nothing: %llu after the write of the session, %llu and %llu after the "
           "checks when the window gets the focus, %llu after the disposal of a document\n",
           (unsigned long long)write_drawn_count, (unsigned long long)check_drawn_count,
           (unsigned long long)repository_drawn_count, (unsigned long long)dispose_drawn_count);
    app_end();
    platform_test_silence_watches(false);
}

int main() {
    project_git_tests_begin();
    measure_print_load();
    plain_directory = test_path(&files, "plain");
    CHECK(mkdir(test_c_string(plain_directory), 0755) == 0);
    CHECK(mkdir(test_c_string(path_in(plain_directory, "directory")), 0755) == 0);
    plain_path = path_in(plain_directory, "loop.cpp");
    uint64_t used_size = git_arena.used_size;
    CHECK(test_file_write(plain_path, measure_source_text(&git_arena, 3000, 0)));
    CHECK(test_file_write(path_in(plain_directory, "other.cpp"), measure_source_text(&git_arena, 200, 0)));
    arena_rewind(&git_arena, used_size);
    measure_write_files(plain_directory, "file", 200, "");
    measure_write_files(path_in(plain_directory, "directory"), "inner", 20, "");

    test_event_is_in_next_frame();
    test_scrolling_draws_one_frame_per_event();
    test_idle_window();
    test_loop_sleeps_while_job_runs();
    test_unchanged_results_draw_no_frame();

    project_git_tests_end();
    return test_finish("app_loop");
}
