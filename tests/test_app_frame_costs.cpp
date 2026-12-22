#include "test_app_measure.h"

// What a frame costs in ordinary work at scale: the processor time of the main loop thread per
// app_run_frame call, scene by scene, as median, 99th percentile and worst, with the phases of the
// worst frame and what the frame hands to the GPU. A frame has 8.3 ms at 120 Hz; the bar is a
// median below 1 ms and a worst frame below 2 ms, in the plain run of the optimized build.
// CX_MEASURE_FULL=1 runs the sizes and the ten thousand frames per scene of the report.
// An argument runs only the scenes whose name contains it.

constexpr uint64_t FRAME_MEDIAN_NANOSECONDS_LIMIT = 1000000;
constexpr uint64_t FRAME_WORST_NANOSECONDS_LIMIT = 2000000;

static const char *scene_filter;
static uint32_t frame_count;
static String source_repository;
static String source_path;
static String other_source_path;
static uint64_t source_line_count;

static bool scene_is_wanted(const char *scene) {
    return scene_filter == nullptr || strstr(scene, scene_filter) != nullptr;
}

// Reports the scene and holds it to the bar.
static void scene_end(const char *scene) {
    MeasuredSummary summary = measure_report(scene);
    CHECK(summary.frame_count > 0);
    if (!test_is_measuring()) return;
    CHECK(summary.median_nanoseconds < FRAME_MEDIAN_NANOSECONDS_LIMIT);
    CHECK(summary.worst_nanoseconds < FRAME_WORST_NANOSECONDS_LIMIT);
}

// A repository with a source file of source_line_count lines whose work tree differs from HEAD in
// every 97th line, and a second, small file.
static void source_repository_create() {
    source_line_count = measure_scale(100000, 100000, 4000);
    source_repository = repository_create("source", "");
    source_path = path_in(source_repository, "large.cpp");
    other_source_path = path_in(source_repository, "other.cpp");
    uint64_t used_size = git_arena.used_size;
    CHECK(test_file_write(source_path, measure_source_text(&git_arena, source_line_count, 0)));
    CHECK(test_file_write(other_source_path, measure_source_text(&git_arena, 400, 0)));
    commit_all(source_repository, "first");
    CHECK(test_file_write(source_path, measure_source_text(&git_arena, source_line_count, 97)));
    CHECK(test_file_write(other_source_path, measure_source_text(&git_arena, 400, 7)));
    arena_rewind(&git_arena, used_size);
}

static const DocumentDiff *active_diff() {
    return &app.tabs[app_active_tab(&app)].diff;
}

static void source_open(uint32_t width, uint32_t height) {
    String paths[] = {source_repository, other_source_path, source_path};
    app_begin(width, height, 2.0f, paths, 3);
    CHECK(run("wait") && active_file_is("large.cpp"));
    CHECK(active_diff()->has_hunks && active_diff()->hunks.count >= source_line_count / 97 / 2);
}

// Typing in the middle of the file: a character per frame, a new line now and then, and every
// 64 frames the jobs that the typing started are waited for.
static void scene_typing() {
    if (!scene_is_wanted("typing")) return;
    source_open(2400, 1600);
    CHECK(run("key Control+G\ntext 50000\nkey Return\nwait"));
    measure_begin();
    const char *letters[] = {"v", "a", "l", "u", "e", " ", "+", "=", " ", "1", ";"};
    for (uint32_t frame = 0; frame < frame_count; frame += 1) {
        PlatformEvent event = text_event(letters[frame % 11]);
        if (frame % 44 == 43) event = key_event(Key::Return, 0, false);
        measure_event(&event);
        if (frame % 64 == 63) measure_until_idle();
    }
    measure_until_idle();
    scene_end("typing, 100000 lines of C++ with hunks");
    app_end();
}

static void scene_scrolling() {
    if (!scene_is_wanted("scrolling")) return;
    source_open(2400, 1600);
    Rectangle area = app.layout.editor_area;
    float x = area.x + area.width / 2.0f;
    float y = area.y + area.height / 2.0f;
    float row_height = app.ui.metrics.row_height;

    measure_begin();
    for (uint32_t frame = 0; frame < frame_count; frame += 1) {
        float delta = frame % 2000 < 1000 ? -row_height : row_height;
        PlatformEvent event = scroll_event(x, y, delta, ScrollPhase::Continue);
        measure_event(&event);
    }
    measure_until_idle();
    scene_end("scrolling by a row per frame");

    measure_begin();
    for (uint32_t frame = 0; frame < frame_count; frame += 1) {
        float delta = frame % 4000 < 2000 ? -area.height : area.height;
        PlatformEvent event = scroll_event(x, y, delta, ScrollPhase::Continue);
        measure_event(&event);
    }
    measure_until_idle();
    scene_end("scrolling by a page per frame");

    measure_begin();
    for (uint32_t frame = 0; frame < frame_count; frame += 1) {
        PlatformEvent event = key_event(frame % 4000 < 2000 ? Key::PageDown : Key::PageUp, 0, true);
        measure_event(&event);
    }
    measure_until_idle();
    scene_end("PageDown and PageUp held");
    app_end();
}

static void scene_held_key() {
    if (!scene_is_wanted("held")) return;
    source_open(2400, 1600);
    measure_begin();
    for (uint32_t frame = 0; frame < frame_count; frame += 1) {
        PlatformEvent event = key_event(frame % 6000 < 3000 ? Key::Down : Key::Up, 0, true);
        measure_event(&event);
    }
    measure_until_idle();
    scene_end("Down and Up held");

    CHECK(run("key Control+G\ntext 30000\nkey Return\nwait"));
    measure_begin();
    for (uint32_t frame = 0; frame < frame_count; frame += 1) {
        PlatformEvent event = text_event("x");
        measure_event(&event);
        if (frame % 256 == 255) measure_until_idle();
    }
    measure_until_idle();
    scene_end("a letter held");

    measure_begin();
    for (uint32_t frame = 0; frame < frame_count; frame += 1) {
        PlatformEvent event = key_event(Key::Backspace, 0, true);
        measure_event(&event);
        if (frame % 256 == 255) measure_until_idle();
    }
    measure_until_idle();
    scene_end("Backspace held");
    app_end();
}

// A selection dragged up and down inside the viewport, and held below it so that it scrolls.
static void scene_dragging() {
    if (!scene_is_wanted("dragging")) return;
    source_open(2400, 1600);
    Rectangle area = app.layout.editor_area;
    float left = area.x + 200.0f;
    float top = area.y + 20.0f;
    PlatformEvent event = pointer_event(PlatformEventKind::PointerMove, left, top);
    measure_event(&event);
    event = pointer_event(PlatformEventKind::PointerPress, left, top);
    measure_event(&event);
    measure_begin();
    for (uint32_t frame = 0; frame < frame_count; frame += 1) {
        uint32_t phase = frame % 400;
        float travel = (float)(phase < 200 ? phase : 400 - phase) / 200.0f;
        event = pointer_event(PlatformEventKind::PointerMove, left + travel * (area.width - 300.0f),
                              top + travel * (area.height - 40.0f));
        measure_event(&event);
    }
    scene_end("dragging a selection inside the viewport");

    event = pointer_event(PlatformEventKind::PointerMove, left + 300.0f, area.y + area.height + 300.0f);
    measure_frame(&event, 1);
    measure_begin();
    for (uint32_t frame = 0; frame < frame_count; frame += 1) measure_frame(nullptr, 0);
    scene_end("dragging a selection below the viewport");
    event = pointer_event(PlatformEventKind::PointerRelease, left + 300.0f, area.y + area.height + 300.0f);
    measure_frame(&event, 1);
    CHECK(run("wait"));
    app_end();
}

// The window gets another size in every frame while the lines wrap.
static void scene_resizing() {
    if (!scene_is_wanted("resizing")) return;
    source_open(2400, 1600);
    CHECK(run("key Option+Command+Z\nwait") && app.settings.should_wrap_lines);
    CHECK(run("key Control+G\ntext 50000\nkey Return\nwait"));
    measure_begin();
    for (uint32_t frame = 0; frame < frame_count; frame += 1) {
        uint32_t phase = frame % 600;
        uint32_t travel = phase < 300 ? phase : 600 - phase;
        PlatformEvent event = {};
        event.kind = PlatformEventKind::WindowResize;
        event.width = 900 + travel * 5;
        event.height = 700 + travel * 3;
        event.scale_factor = 2.0f;
        measure_event(&event);
    }
    measure_until_idle();
    scene_end("resizing in every frame, soft wrap on");
    app_end();
}

// Two tabs of one project in turn, the large file and a small one.
static void scene_switching_tabs() {
    if (!scene_is_wanted("switching")) return;
    source_open(2400, 1600);
    measure_begin();
    for (uint32_t frame = 0; frame < frame_count; frame += 1) {
        PlatformEvent event =
            key_event(Key::Tab, frame % 2 == 0 ? MODIFIER_CONTROL : MODIFIER_CONTROL | MODIFIER_SHIFT, false);
        measure_event(&event);
    }
    measure_until_idle();
    scene_end("switching between two tabs in every frame");
    app_end();
}

static void press_at(float x, float y) {
    PlatformEvent event = pointer_event(PlatformEventKind::PointerMove, x, y);
    measure_event(&event);
    event = pointer_event(PlatformEventKind::PointerPress, x, y);
    measure_event(&event);
    event = pointer_event(PlatformEventKind::PointerRelease, x, y);
    measure_event(&event);
}

// The find strip with a pattern that most lines of the large file hold, typed and deleted a
// character per frame.
static void scene_finding() {
    if (!scene_is_wanted("finding")) return;
    source_open(2400, 1600);
    CHECK(run("key Command+F\nwait") && app.focus == Focus::FindStrip);
    measure_begin();
    const char *letters[] = {"v", "a", "l", "u", "e"};
    for (uint32_t frame = 0; frame < frame_count; frame += 1) {
        uint32_t phase = frame % 10;
        PlatformEvent event = phase < 5 ? text_event(letters[phase]) : key_event(Key::Backspace, 0, false);
        measure_event(&event);
        if (frame % 50 == 49) measure_until_idle();
    }
    measure_until_idle();
    scene_end("find strip, typing a pattern of 100000 matches");

    CHECK(run("text value\nwait"));
    measure_begin();
    for (uint32_t frame = 0; frame < frame_count; frame += 1) {
        PlatformEvent event =
            key_event(Key::G, frame % 3000 < 2000 ? MODIFIER_COMMAND : MODIFIER_COMMAND | MODIFIER_SHIFT, true);
        measure_event(&event);
    }
    measure_until_idle();
    scene_end("find strip, next and previous match held");
    app_end();
}

// A window that fills the largest display there is, 6016 x 3384 pixels: the source file, and text
// whose wrapped lines fill every cell, each scrolled by a page per frame. The cost of a frame grows
// with the cells that hold a glyph.
static void scene_large_display() {
    if (!scene_is_wanted("display")) return;
    constexpr uint32_t WIDTH = 6016;
    constexpr uint32_t HEIGHT = 3384;
    source_open(WIDTH, HEIGHT);
    Rectangle area = app.layout.editor_area;
    measure_begin();
    for (uint32_t frame = 0; frame < frame_count; frame += 1) {
        float delta = frame % 400 < 200 ? -area.height : area.height;
        PlatformEvent event =
            scroll_event(area.x + area.width / 2.0f, area.y + area.height / 2.0f, delta, ScrollPhase::Continue);
        measure_event(&event);
    }
    measure_until_idle();
    scene_end("scrolling by a page, a window of 6016 x 3384 pixels");
    app_end();

    String directory = test_path(&files, "prose");
    CHECK(mkdir(test_c_string(directory), 0755) == 0);
    String path = path_in(directory, "prose.txt");
    uint64_t used_size = git_arena.used_size;
    uint64_t line_count = measure_scale(3000, 3000, 100);
    StringBuilder text = string_builder_create(line_count * 2048, &git_arena);
    for (uint64_t line = 0; line < line_count; line += 1) {
        for (uint32_t word = 0; word < 150; word += 1) {
            string_builder_append(&text, string_literal("word"));
            string_builder_append_uint64(&text, line * 150 + word);
            string_builder_append_byte(&text, word == 149 ? '\n' : ' ');
        }
    }
    CHECK(!text.is_truncated && test_file_write(path, string_builder_string(&text)));
    arena_rewind(&git_arena, used_size);
    app_begin(WIDTH, HEIGHT, 2.0f, &path, 1);
    CHECK(run("wait\nkey Option+Command+Z\nwait") && app.settings.should_wrap_lines && active_file_is("prose.txt"));
    area = app.layout.editor_area;
    measure_begin();
    for (uint32_t frame = 0; frame < frame_count; frame += 1) {
        float delta = frame % 400 < 200 ? -area.height : area.height;
        PlatformEvent event =
            scroll_event(area.x + area.width / 2.0f, area.y + area.height / 2.0f, delta, ScrollPhase::Continue);
        measure_event(&event);
    }
    measure_until_idle();
    scene_end("scrolling by a page, the same window full of wrapped text");

    // The most that a frame can be asked to draw: the same at the smallest font size, every frame
    // a page that the one before did not show. It is outside the bar and within the frame.
    while (app_font_size(&app) > FONT_SIZE_MINIMUM) app_change_font_size(&app, -1);
    CHECK(run("wait"));
    measure_begin();
    for (uint32_t frame = 0; frame < frame_count; frame += 1) {
        float delta = frame % 40 < 20 ? -area.height : area.height;
        PlatformEvent event =
            scroll_event(area.x + area.width / 2.0f, area.y + area.height / 2.0f, delta, ScrollPhase::Continue);
        measure_event(&event);
    }
    measure_until_idle();
    MeasuredSummary smallest = measure_report("scrolling by a page, the same at the smallest font size");
    CHECK(smallest.instance_count_maximum < DRAW_INSTANCE_LIMIT / 2);
    if (test_is_measuring()) CHECK(smallest.worst_nanoseconds < APP_HEADLESS_FRAME_NANOSECONDS);
    app_end();
}

static String many_files_directory;
static uint32_t many_file_count;

// Quick open in a project of many files: a pattern typed and deleted a character per frame.
static void scene_quick_open() {
    if (!scene_is_wanted("quick open")) return;
    many_file_count = (uint32_t)measure_scale(100000, 20000, 400);
    many_files_directory = test_path(&files, "many");
    CHECK(mkdir(test_c_string(many_files_directory), 0755) == 0);
    uint64_t start = time_now_nanoseconds();
    measure_write_tree(many_files_directory, many_file_count, 500, "");
    printf("(the fixture: %u files written in %.1f s)\n", many_file_count, test_seconds_since(start));
    start = time_now_nanoseconds();
    app_begin(2400, 1600, 2.0f, &many_files_directory, 1);
    CHECK(run("wait"));
    printf("(a project of %u files: listed %.2f s after the start)\n", many_file_count, test_seconds_since(start));
    const ProjectFileIndex *index = project_files_index(&app, app.active_project_index);
    CHECK(index != nullptr && index->entry_count > many_file_count);
    CHECK(run("key Command+P\nwait") && app.focus == Focus::QuickOpen);
    measure_begin();
    const char *letters[] = {"f", "0", "9", "c", "p", "p"};
    for (uint32_t frame = 0; frame < frame_count; frame += 1) {
        uint32_t phase = frame % 12;
        PlatformEvent event = phase < 6 ? text_event(letters[phase]) : key_event(Key::Backspace, 0, false);
        measure_event(&event);
        if (frame % 6 == 5) measure_until_idle();
    }
    measure_until_idle();
    scene_end("quick open, typing in a project of 100000 files");
    app_end();
}

// The pointer moving over the files tree of a project whose directory holds ten thousand files,
// and the tree scrolled.
static void scene_side_panel() {
    if (!scene_is_wanted("side panel")) return;
    uint32_t file_count = (uint32_t)measure_scale(10000, 10000, 300);
    String directory = test_path(&files, "flat");
    CHECK(mkdir(test_c_string(directory), 0755) == 0);
    measure_write_files(directory, "file", file_count, "");
    app_begin(2400, 1600, 2.0f, &directory, 1);
    CHECK(run("wait"));
    uint32_t row_count = 0;
    side_panel_rows(&app, app.active_project_index, SidePanelTreeKind::Files, &row_count);
    CHECK(row_count == file_count);
    Rectangle panel = app.layout.side_panel;
    float row_height = app.ui.metrics.row_height;
    measure_begin();
    for (uint32_t frame = 0; frame < frame_count; frame += 1) {
        uint32_t phase = frame % 200;
        float travel = (float)(phase < 100 ? phase : 200 - phase) / 100.0f;
        PlatformEvent event = pointer_event(PlatformEventKind::PointerMove, panel.x + 40.0f + travel * (panel.width - 80.0f),
                                            panel.y + 3.0f * row_height + travel * (panel.height - 5.0f * row_height));
        measure_event(&event);
    }
    scene_end("pointer over the files tree, 10000 rows");

    float x = panel.x + panel.width / 2.0f;
    float y = panel.y + panel.height / 2.0f;
    measure_begin();
    for (uint32_t frame = 0; frame < frame_count; frame += 1) {
        float delta = frame % 4000 < 2000 ? -3.0f * row_height : 3.0f * row_height;
        PlatformEvent event = scroll_event(x, y, delta, ScrollPhase::Continue);
        measure_event(&event);
    }
    scene_end("scrolling the files tree, 10000 rows");

    CHECK(run("key Shift+Command+E\nwait") && app.focus == Focus::SidePanel);
    measure_begin();
    for (uint32_t frame = 0; frame < frame_count; frame += 1) {
        PlatformEvent event = key_event(frame % 4000 < 2000 ? Key::Down : Key::Up, 0, true);
        measure_event(&event);
    }
    scene_end("Down and Up held in the files tree, 10000 rows");
    app_end();
}

// The changes tree of a project in which ten thousand files differ from the base: the pointer
// moving over it, the tree scrolled, and a file of it typed in.
static void scene_changes_tree() {
    if (!scene_is_wanted("changes")) return;
    uint32_t file_count = (uint32_t)measure_scale(10000, 10000, 300);
    String directory = repository_create("changed", "");
    measure_commit_tree(directory, file_count, 100);
    measure_write_tree(directory, file_count, 100, "int changed;\n");
    String file_path = path_in(directory, "d0000/f000050.cpp");
    String paths[] = {directory, file_path};
    app_begin(2400, 1600, 2.0f, paths, 2);
    uint32_t project_index = project_of(directory);
    CHECK(run("key Shift+Command+K\nwait") && wait_for_changed_count(project_index, file_count));
    CHECK(run("wait") && app.projects[project_index].side_panel.shown_tree == SidePanelTreeKind::Changes);
    uint32_t row_count = 0;
    side_panel_rows(&app, project_index, SidePanelTreeKind::Changes, &row_count);
    CHECK(row_count == file_count + file_count / 100);
    Rectangle panel = app.layout.side_panel;
    float row_height = app.ui.metrics.row_height;
    measure_begin();
    for (uint32_t frame = 0; frame < frame_count; frame += 1) {
        uint32_t phase = frame % 200;
        float travel = (float)(phase < 100 ? phase : 200 - phase) / 100.0f;
        PlatformEvent event = pointer_event(PlatformEventKind::PointerMove, panel.x + 40.0f + travel * (panel.width - 80.0f),
                                            panel.y + 3.0f * row_height + travel * (panel.height - 5.0f * row_height));
        measure_event(&event);
    }
    scene_end("pointer over the changes tree, 10000 changed files");

    float x = panel.x + panel.width / 2.0f;
    float y = panel.y + panel.height / 2.0f;
    measure_begin();
    for (uint32_t frame = 0; frame < frame_count; frame += 1) {
        float delta = frame % 4000 < 2000 ? -3.0f * row_height : 3.0f * row_height;
        PlatformEvent event = scroll_event(x, y, delta, ScrollPhase::Continue);
        measure_event(&event);
    }
    scene_end("scrolling the changes tree, 10000 changed files");

    // Typing in a changed file while the tree is shown; the list of changed files follows the
    // saves, which a watch reports in a window.
    Rectangle area = app.layout.editor_area;
    press_at(area.x + area.width / 2.0f, area.y + area.height / 2.0f);
    CHECK(app.focus == Focus::EditorArea);
    measure_begin();
    for (uint32_t frame = 0; frame < frame_count; frame += 1) {
        PlatformEvent event = text_event("y");
        if (frame % 40 == 39) event = key_event(Key::Return, 0, false);
        measure_event(&event);
        if (frame % 200 == 199) {
            event = key_event(Key::S, MODIFIER_COMMAND, false);
            measure_event(&event);
            measure_until_idle();
            project_git_request_changed_files(&app, project_index);
            measure_until_idle();
        }
    }
    measure_until_idle();
    scene_end("typing and saving, changes tree of 10000 files");
    app_end();
}

static String project_directories[APP_PROJECT_LIMIT];

// Sixteen projects with sixteen tabs each, which is every document the table holds
// (APP_DOCUMENT_LIMIT): the tabs and the projects selected in turn, and typing.
static void scene_many_projects() {
    if (!scene_is_wanted("projects")) return;
    constexpr uint32_t PROJECT_TAB_COUNT = APP_DOCUMENT_LIMIT / APP_PROJECT_LIMIT;
    uint64_t start = time_now_nanoseconds();
    char name[32];
    for (uint32_t project = 0; project < APP_PROJECT_LIMIT; project += 1) {
        snprintf(name, sizeof(name), "project%02u", project);
        project_directories[project] = repository_create(name, "");
        uint64_t used_size = git_arena.used_size;
        String text = measure_source_text(&git_arena, 600, 0);
        String changed_text = measure_source_text(&git_arena, 600, 50);
        for (uint32_t file = 0; file <= PROJECT_TAB_COUNT; file += 1) {
            snprintf(name, sizeof(name), "source%02u.cpp", file);
            CHECK(test_file_write(path_in(project_directories[project], name), text));
        }
        commit_all(project_directories[project], "first");
        for (uint32_t file = 0; file < PROJECT_TAB_COUNT; file += 2) {
            snprintf(name, sizeof(name), "source%02u.cpp", file);
            CHECK(test_file_write(path_in(project_directories[project], name), changed_text));
        }
        arena_rewind(&git_arena, used_size);
    }
    printf("(the fixture: %u repositories of %u files in %.1f s)\n", APP_PROJECT_LIMIT, PROJECT_TAB_COUNT + 1,
           test_seconds_since(start));
    start = time_now_nanoseconds();
    app_begin(2400, 1600, 2.0f, project_directories, APP_PROJECT_LIMIT);
    for (uint32_t project = 0; project < APP_PROJECT_LIMIT; project += 1) {
        for (uint32_t file = 0; file < PROJECT_TAB_COUNT; file += 1) {
            snprintf(name, sizeof(name), "source%02u.cpp", file);
            uint64_t used_size = git_arena.used_size;
            CHECK(app_open_path(&app, path_in(project_directories[project], name)));
            arena_rewind(&git_arena, used_size);
        }
        app_run_until_idle(&app);
    }
    CHECK(run("wait"));
    uint32_t tab_count = 0;
    for (uint32_t index = 0; index < APP_TAB_LIMIT; index += 1) tab_count += app.tabs[index].is_used ? 1 : 0;
    printf("(%u projects with %u tabs each: %u tabs and %u documents open after %.2f s)\n", APP_PROJECT_LIMIT,
           PROJECT_TAB_COUNT, tab_count, used_document_count(), test_seconds_since(start));
    CHECK(tab_count == APP_DOCUMENT_LIMIT && used_document_count() == APP_DOCUMENT_LIMIT);
    // One file more, in any project, is refused and says why.
    snprintf(name, sizeof(name), "source%02u.cpp", PROJECT_TAB_COUNT);
    CHECK(!app_open_path(&app, path_in(project_directories[3], name)));
    CHECK(message_starts_with("cannot open ") && used_document_count() == APP_DOCUMENT_LIMIT);
    CHECK(run("key Escape\nwait"));

    measure_begin();
    for (uint32_t frame = 0; frame < frame_count; frame += 1) {
        PlatformEvent event = key_event(Key::Tab, MODIFIER_CONTROL, false);
        measure_event(&event);
        if (frame % 100 == 99) measure_until_idle();
    }
    measure_until_idle();
    scene_end("next tab in every frame, 16 projects of 16 tabs");

    measure_begin();
    for (uint32_t frame = 0; frame < frame_count; frame += 1) {
        PlatformEvent event = key_event((Key)((uint32_t)Key::Digit1 + frame % 9), MODIFIER_COMMAND, false);
        measure_event(&event);
        if (frame % 100 == 99) measure_until_idle();
    }
    measure_until_idle();
    scene_end("another project in every frame, 16 projects of 16 tabs");

    measure_begin();
    for (uint32_t frame = 0; frame < frame_count; frame += 1) {
        PlatformEvent event = text_event("z");
        if (frame % 40 == 39) event = key_event(Key::Return, 0, false);
        measure_event(&event);
        if (frame % 64 == 63) measure_until_idle();
    }
    measure_until_idle();
    scene_end("typing, 16 projects of 16 tabs");

    measure_begin();
    for (uint32_t frame = 0; frame < frame_count; frame += 1) measure_frame(nullptr, 0);
    scene_end("frames without an event, 16 projects of 16 tabs");
    app_end();
}

int main(int argument_count, char **arguments) {
    project_git_tests_begin();
    scene_filter = argument_count > 1 ? arguments[1] : nullptr;
    frame_count = (uint32_t)measure_scale(10000, 1500, 60);
    measure_print_load();
    source_repository_create();

    scene_typing();
    scene_scrolling();
    scene_held_key();
    scene_dragging();
    scene_resizing();
    scene_switching_tabs();
    scene_large_display();
    scene_finding();
    scene_quick_open();
    scene_side_panel();
    scene_changes_tree();
    scene_many_projects();

    measure_print_load();
    project_git_tests_end();
    return test_finish("app_frame_costs");
}
