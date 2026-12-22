#pragma once

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <mach/mach.h>
#include <sys/clonefile.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <time.h>

#include "app/app.h"
#include "app/script.h"
#include "app_test_helpers.h"
#include "test_app_huge_files_generator.h"
#include "test_app_huge_files_model.h"
#include "test_git_fixture.h"

// The application with files that are huge or built to break an editor: every operation a user
// does with a file, measured frame by frame in the processor time of the main loop thread, with
// the saved file compared byte for byte against a model (test_app_huge_files_model.h).
//
// The application runs as it does with a window: time is the clock and the budgets of a frame are
// times, not the fixed step sizes of a headless run.
//
// Without arguments the files are a few megabytes, so that the run stays cheap, and only what
// holds in every build is checked. On request:
//     test_app_huge_files <directory> <case>[,<case>...] [<megabytes>]
// makes its test directory, with the files of the cases and the directories of the user, in
// <directory>, which needs up to three times the size of the largest file, and prints one table
// row per file and operation: the time by the clock, the frames, the frames above
// FRAME_BAR_NANOSECONDS, the worst frame by phase (events, update, draw, render) and the footprint.
// The cases are listed by `test_app_huge_files <directory> list`. The numbers are meant for the
// optimized build. With CX_HUGE_FILES_KEEP set the files stay when the run has ended, and the run
// says where.

constexpr uint64_t FRAME_BAR_NANOSECONDS = 2000000;

static String directory;        // where the files of the cases are made
static bool is_on_request;      // a run with arguments: the sizes of the cases, and a row per operation
static uint64_t megabytes_argument;

static uint64_t wall_time() {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static uint64_t thread_time() {
    return test_thread_time_nanoseconds();
}

static double milliseconds(uint64_t nanoseconds) {
    return (double)nanoseconds / 1.0e6;
}

static double megabytes(uint64_t size) {
    return (double)size / (1024.0 * 1024.0);
}

// The footprint of the process without what the graphics driver holds for it: some 230 MB while
// frames are rendered (the footprint program lists them as "Owned physical footprint (unmapped)
// (graphics)"), which it gives back about a second after the last frame, or keeps.
static uint64_t physical_footprint() {
    task_vm_info_data_t info = {};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) != KERN_SUCCESS) return 0;
    uint64_t graphics_size = info.ledger_tag_graphics_footprint > 0 ? (uint64_t)info.ledger_tag_graphics_footprint : 0;
    return info.phys_footprint > graphics_size ? info.phys_footprint - graphics_size : 0;
}

// The footprint once it has stopped moving: memory that jobs release arrives late. Waits at most 4 s.
static uint64_t settled_footprint() {
    if (!is_on_request) return physical_footprint();
    uint64_t footprint = physical_footprint();
    uint32_t unchanged_count = 0;
    for (uint32_t round = 0; round < 40 && unchanged_count < 12; round += 1) {
        usleep(100000);
        uint64_t next = physical_footprint();
        uint64_t difference = next > footprint ? next - footprint : footprint - next;
        unchanged_count = difference < (1ull << 20) ? unchanged_count + 1 : 0;
        footprint = next;
    }
    return footprint;
}

static inline uint64_t volume_free_size() {
    struct statfs status;
    if (statfs(test_c_string(directory), &status) != 0) return 0;
    return (uint64_t)status.f_bavail * (uint64_t)status.f_bsize;
}

struct Cost {
    uint64_t start_nanoseconds;
    uint64_t end_nanoseconds;     // 0 until cost_end
    uint64_t frame_count;
    uint64_t slow_frame_count;    // frames above FRAME_BAR_NANOSECONDS
    uint64_t worst_nanoseconds;   // processor time of the main loop thread in the worst frame
    AppFrameTimes worst_times;
    uint64_t total_nanoseconds;
};

static Cost cost;
static const char *file_label = "";

static void cost_begin() {
    cost = {};
    cost.start_nanoseconds = wall_time();
}

// Ends the time of the row; frames after it still count.
static void cost_end() {
    cost.end_nanoseconds = wall_time();
}

static bool should_print_slow_frames;   // CX_HUGE_FILES_SLOW_FRAMES is set: every frame above the bar is printed

// The page faults of the process so far: a frame that reads pages of a mapped file which are not
// in memory pays for them in its thread's time.
static uint64_t page_fault_count() {
    struct rusage usage = {};
    getrusage(RUSAGE_SELF, &usage);
    return (uint64_t)usage.ru_minflt + (uint64_t)usage.ru_majflt;
}

static void frame(const PlatformEvent *events, uint32_t event_count) {
    uint64_t faults_before = should_print_slow_frames ? page_fault_count() : 0;
    uint64_t start = thread_time();
    app_run_frame(&app, events, event_count);
    uint64_t used = thread_time() - start;
    cost.frame_count += 1;
    cost.total_nanoseconds += used;
    if (used > FRAME_BAR_NANOSECONDS) {
        cost.slow_frame_count += 1;
        if (should_print_slow_frames) {
            // The atlas counts the glyphs of the last frame that drew.
            uint32_t made_glyph_count = app.frame_times.draw_nanoseconds > 0 ? app.atlas.made_glyph_count : 0;
            printf("    frame %llu: %.2f ms (events %.2f, update %.2f, draw %.2f, render %.2f), %u events, %u glyphs made, "
                   "%llu page faults of the process\n",
                   (unsigned long long)cost.frame_count, milliseconds(used),
                   milliseconds(app.frame_times.events_nanoseconds), milliseconds(app.frame_times.update_nanoseconds),
                   milliseconds(app.frame_times.draw_nanoseconds), milliseconds(app.frame_times.render_nanoseconds),
                   event_count, made_glyph_count, (unsigned long long)(page_fault_count() - faults_before));
        }
    }
    if (used > cost.worst_nanoseconds) {
        cost.worst_nanoseconds = used;
        cost.worst_times = app.frame_times;
    }
}

// One wait of the main loop and its frame. False when the main loop would wait for an event of
// the user: no job is unfinished and nothing is due within `patience_seconds`.
static bool frame_of_main_loop(double patience_seconds) {
    static PlatformEvent events[256];
    double timeout_seconds = app_wait_timeout_seconds(&app);
    bool has_jobs = app.jobs.started_count > 0;
    if (!has_jobs && (timeout_seconds < 0.0 || timeout_seconds > patience_seconds)) return false;
    uint32_t event_count = platform_wait_events(events, minimum<uint32_t>(app_event_capacity(&app), 256), timeout_seconds);
    frame(events, event_count);
    return !app.should_quit;
}

static void settle() {
    while (frame_of_main_loop(0.3)) {}
}

static void send_event(const PlatformEvent *event) {
    if (app_event_capacity(&app) == 0) frame(nullptr, 0);
    CHECK(app_event_capacity(&app) > 0);
    frame(event, 1);
}

static void press_key(const char *name) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::KeyPress;
    CHECK(script_parse_key(string_from_c_string(name), &event.key, &event.modifiers));
    send_event(&event);
}

static void type_text(String text) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::TextInput;
    event.text = text;
    send_event(&event);
}

static void send_pointer(PlatformEventKind kind, float x, float y) {
    PlatformEvent event = {};
    event.kind = kind;
    event.x = x;
    event.y = y;
    event.press_count = 1;
    send_event(&event);
}

// One row of the table: what the frames since cost_begin cost.
static void row(const char *operation, const char *note_format, ...) {
    if (!is_on_request) return;
    char note[512];
    va_list arguments;
    va_start(arguments, note_format);
    vsnprintf(note, sizeof(note), note_format, arguments);
    va_end(arguments);
    printf("| %s | %s | %.1f ms | %llu | %llu | %.2f ms (%.2f %.2f %.2f %.2f) | %.0f MB | %s |\n", file_label, operation,
           milliseconds((cost.end_nanoseconds != 0 ? cost.end_nanoseconds : wall_time()) - cost.start_nanoseconds),
           (unsigned long long)cost.frame_count, (unsigned long long)cost.slow_frame_count,
           milliseconds(cost.worst_nanoseconds), milliseconds(cost.worst_times.events_nanoseconds),
           milliseconds(cost.worst_times.update_nanoseconds), milliseconds(cost.worst_times.draw_nanoseconds),
           milliseconds(cost.worst_times.render_nanoseconds), megabytes(physical_footprint()), note);
    fflush(stdout);
}

// The application as a window runs it, with the project `project_directory` and the focus.
static void begin_application(String project_directory) {
    app_begin(1600, 1000, 2.0f, &project_directory, 1);
    app.is_headless = false;
    app.settings.should_blink_caret = false;
    PlatformEvent event = {};
    event.kind = PlatformEventKind::WindowFocus;
    event.is_focused = true;
    frame(&event, 1);
    settle();
}

static void end_application() {
    app.is_headless = true;
    app_end();
}

static const AppDocument *active_entry() {
    uint32_t document_index = active_document();
    return document_index != INVALID_INDEX ? &app.documents[document_index] : nullptr;
}

static View *active_view() {
    return &app.tabs[app_active_tab(&app)].view;
}

static Selection main_selection() {
    const View *view = active_view();
    return view->selections.items[view->main_selection_index];
}

static String status_message_copy() {
    String message = status_line_message(&app);
    uint8_t *copy = arena_allocate(&files.arena, message.size + 1, 1);
    memcpy(copy, message.data, message.size);
    return {copy, message.size};
}

// The items of the status line as the last frame drew them, joined with " | ".
static String status_items_copy() {
    StringBuilder text = string_builder_create(1024, &files.arena);
    for (uint32_t index = 0; index < app.status_line.item_count; index += 1) {
        const StatusItem *item = &app.status_line.items[index];
        if (index > 0) string_builder_append(&text, string_literal(" | "));
        string_builder_append(&text, {item->text, item->text_size});
    }
    return string_builder_string(&text);
}

// A directory of its own for one file, so that the project of a case holds nothing else.
static String case_directory(const char *name) {
    String path = path_join(directory, string_from_c_string(name), &files.arena);
    mkdir(test_c_string(path), 0755);
    return path;
}

static String case_file(String case_path, const char *file_name, HugeFileKind kind, uint64_t size, String pattern) {
    String path = path_join(case_path, string_from_c_string(file_name), &files.arena);
    struct stat status;
    bool is_there = stat(test_c_string(path), &status) == 0 && (uint64_t)status.st_size == size;
    if (!is_there) CHECK(huge_file_write(path, kind, size, pattern));
    return path;
}

// The files of a case are removed when it is done, unless they are kept.
static void remove_case(String case_path) {
    if (getenv("CX_HUGE_FILES_KEEP") == nullptr) test_directory_remove(case_path);
}

struct OpenTimes {
    uint64_t first_text_nanoseconds;   // from the request to the end of the first frame drawn with the document loaded
    uint64_t idle_nanoseconds;
    String items_while_loading;
};

// Opens `path` and runs the main loop until it would wait for the user. While the file loads, a
// page key and a typed letter are sent, which a document that is not loaded must ignore.
static OpenTimes open_file(String path) {
    OpenTimes times = {};
    uint64_t start = wall_time();
    CHECK(app_open_path(&app, path));
    uint32_t document_index = active_document();
    CHECK(document_index != INVALID_INDEX);
    uint32_t loading_frame_count = 0;
    for (;;) {
        uint64_t drawn_frame_count = app.drawn_frame_count;
        bool was_loaded = app.documents[document_index].is_used && app.documents[document_index].is_loaded;
        if (!frame_of_main_loop(0.3)) break;
        // Events are handled before the frame takes the finished load job, so a document that is
        // not loaded now does not get these keys.
        bool is_loading = app.documents[document_index].is_used && !app.documents[document_index].is_loaded;
        if (!was_loaded && is_loading) {
            loading_frame_count += 1;
            if (loading_frame_count == 3) {
                times.items_while_loading = status_items_copy();
                PlatformEvent events[2] = {};
                events[0].kind = PlatformEventKind::KeyPress;
                events[0].key = Key::PageDown;
                events[1].kind = PlatformEventKind::TextInput;
                events[1].text = string_literal("x");
                if (app_event_capacity(&app) >= 2) frame(events, 2);
            }
        }
        bool is_text_drawn = app.documents[document_index].is_used && app.documents[document_index].is_loaded &&
                             app.drawn_frame_count > drawn_frame_count;
        if (times.first_text_nanoseconds == 0 && is_text_drawn) times.first_text_nanoseconds = wall_time() - start;
    }
    times.idle_nanoseconds = wall_time() - start;
    return times;
}

static void go_to_line(uint64_t line_number) {
    char text[32];
    snprintf(text, sizeof(text), "%llu", (unsigned long long)line_number);
    press_key("Control+G");
    type_text(string_from_c_string(text));
    press_key("Return");
}

static bool find_item(uint64_t id, Rectangle *rectangle) {
    for (uint64_t index = 0; index < app.ui.items.count; index += 1) {
        if (app.ui.items.items[index].id != id) continue;
        *rectangle = app.ui.items.items[index].rectangle;
        return true;
    }
    return false;
}

// What a user does to look around in a document, each as one row.
static void measure_movement(bool is_wrapped) {
    const AppDocument *entry = active_entry();
    uint64_t line_count = document_line_count(&entry->document);
    const char *wrap = is_wrapped ? "soft wrap" : "no wrap";

    cost_begin();
    press_key("Command+Down");
    settle();
    CHECK(main_selection().caret_offset == entry->document.size);
    row("to the end (Command+Down)", "%s", wrap);

    cost_begin();
    go_to_line(line_count / 2 + 1);
    settle();
    CHECK(document_line_at_offset(&entry->document, main_selection().caret_offset) == line_count / 2);
    row("go to the middle line", "%s; line %llu of %llu", wrap, (unsigned long long)(line_count / 2 + 1),
        (unsigned long long)line_count);

    cost_begin();
    press_key("Command+Up");
    settle();
    uint32_t page_count = is_on_request ? 1000 : 50;
    uint64_t offset_before = main_selection().caret_offset;
    for (uint32_t page = 0; page < page_count; page += 1) press_key("PageDown");
    settle();
    row("a thousand pages down", "%s; the caret went %llu bytes", wrap,
        (unsigned long long)(main_selection().caret_offset - offset_before));

    // The thumb, pressed at the top of the track and dragged to its bottom.
    press_key("Command+Up");
    settle();
    uint32_t tab_index = app_active_tab(&app);
    Rectangle track = {};
    CHECK(
        find_item(ui_id(string_literal("editor area scrollbar"), ui_id(string_literal("editor area"), tab_index)), &track));
    cost_begin();
    float x = track.x + track.width / 2.0f;
    send_pointer(PlatformEventKind::PointerMove, x, track.y + 2.0f);
    send_pointer(PlatformEventKind::PointerPress, x, track.y + 2.0f);
    uint32_t drag_step_count = is_on_request ? 400 : 40;
    for (uint32_t step = 1; step <= drag_step_count; step += 1) {
        send_pointer(PlatformEventKind::PointerMove, x,
                     track.y + 2.0f + (track.height + 40.0f) * (float)step / (float)drag_step_count);
    }
    uint64_t dragged_top_offset = active_view()->scroll.top_offset;
    send_pointer(PlatformEventKind::PointerRelease, x, track.y + track.height);
    settle();
    row("the scrollbar dragged from top to bottom", "%s; the top row is then at byte %llu of %llu", wrap,
        (unsigned long long)dragged_top_offset, (unsigned long long)entry->document.size);
    if (entry->document.size > 1 << 20) CHECK(dragged_top_offset > entry->document.size / 2);

    // A window that changes its size in every frame while the pages go by.
    press_key("Command+Up");
    settle();
    cost_begin();
    uint32_t resize_count = is_on_request ? 200 : 20;
    for (uint32_t step = 0; step < resize_count; step += 1) {
        PlatformEvent event = {};
        event.kind = PlatformEventKind::WindowResize;
        event.scale_factor = app.window.scale_factor;
        event.width = 1600 - (step * 37) % 900;
        event.height = 1000 - (step * 53) % 600;
        send_event(&event);
        press_key("PageDown");
    }
    PlatformEvent event = {};
    event.kind = PlatformEventKind::WindowResize;
    event.scale_factor = app.window.scale_factor;
    event.width = 1600;
    event.height = 1000;
    send_event(&event);
    settle();
    row("resized in every frame, a page down each", "%s", wrap);
}

// A frame that shows a part of a long line, and the caret moved along it.
static void measure_long_line(const char *wrap) {
    const AppDocument *entry = active_entry();
    static const char *const KEYS[] = {"Option+Right", "Right", "Command+Right",      "Control+E",
                                       "Option+Left",  "Left",  "Command+Left",       "Control+A",
                                       "Down",         "Up",    "Shift+Option+Right", "Command+A"};
    static const char *const NAMES[] = {"a word right", "a cluster right", "to the row end",   "to the line end",
                                        "a word left",  "a cluster left",  "to the row start", "to the line start",
                                        "a row down",   "a row up",        "a word selected",  "all selected"};
    press_key("Command+Up");
    settle();
    for (uint32_t index = 0; index < sizeof(KEYS) / sizeof(KEYS[0]); index += 1) {
        cost_begin();
        uint64_t offset_before = main_selection().caret_offset;
        press_key(KEYS[index]);
        settle();
        String message = status_line_message(&app);
        row(NAMES[index], "%s; the caret went from byte %llu to %llu of %llu; status line \"%.*s\"", wrap,
            (unsigned long long)offset_before, (unsigned long long)main_selection().caret_offset,
            (unsigned long long)entry->document.size, (int)message.size, (const char *)message.data);
    }
    press_key("Escape");
    // From the middle of the line.
    cost_begin();
    go_to_line(1);
    char column[64];
    snprintf(column, sizeof(column), "1:%llu", (unsigned long long)(entry->document.size / 2));
    press_key("Control+G");
    type_text(string_from_c_string(column));
    press_key("Return");
    settle();
    row("go to the middle of the line", "%s; the caret is at byte %llu", wrap,
        (unsigned long long)main_selection().caret_offset);
    for (uint32_t index = 0; index < 4; index += 1) {
        cost_begin();
        uint64_t offset_before = main_selection().caret_offset;
        press_key(KEYS[index]);
        settle();
        String message = status_line_message(&app);
        row(NAMES[index], "%s, from the middle; the caret went from byte %llu to %llu; status line \"%.*s\"", wrap,
            (unsigned long long)offset_before, (unsigned long long)main_selection().caret_offset, (int)message.size,
            (const char *)message.data);
    }
}

static HugeModel model;

static uint64_t selection_start(Selection selection) {
    return minimum(selection.anchor_offset, selection.caret_offset);
}

static uint64_t selection_end(Selection selection) {
    return maximum(selection.anchor_offset, selection.caret_offset);
}

// True when document and model have the same size and the same bytes around the main caret.
static bool document_agrees_with_model() {
    static uint8_t document_bytes_near[4096];
    static uint8_t model_bytes_near[4096];
    const Document *document = &active_entry()->document;
    if (document->size != model.size) return false;
    uint64_t caret_offset = minimum(main_selection().caret_offset, document->size);
    uint64_t start_offset = caret_offset > 2048 ? caret_offset - 2048 : 0;
    uint64_t size = minimum<uint64_t>(4096, document->size - start_offset);
    document_read(document, start_offset, document_bytes_near, size);
    return huge_model_read(&model, start_offset, model_bytes_near, size) &&
           memcmp(document_bytes_near, model_bytes_near, size) == 0;
}

// Types `text` over the main selection, in the application and in the model.
static void type_into_both(String text) {
    Selection selection = main_selection();
    type_text(text);
    CHECK(
        huge_model_replace(&model, selection_start(selection), selection_end(selection) - selection_start(selection), text));
    CHECK(document_agrees_with_model());
}

// One key that removes text at the main caret (Backspace, Delete): the model removes the bytes
// between the places of the caret, or as many bytes behind it as the document lost.
static void remove_in_both(const char *key) {
    Selection before = main_selection();
    uint64_t size_before = active_entry()->document.size;
    press_key(key);
    Selection after = main_selection();
    uint64_t removed_size = size_before - active_entry()->document.size;
    uint64_t start_offset = minimum(selection_start(before), after.caret_offset);
    CHECK(huge_model_replace(&model, start_offset, removed_size, {}));
    CHECK(document_agrees_with_model());
}

// Undo and redo of what the last step did; `kept` says whether the model kept the state before it.
static void undo_and_redo(const char *what) {
    uint64_t size_after = model.size;
    uint64_t state_id_after = active_entry()->document.state_id;
    cost_begin();
    press_key("Command+Z");
    settle();
    CHECK(active_entry()->document.size == model.kept_size && active_entry()->document.state_id != state_id_after);
    row("undo", "of %s", what);
    cost_begin();
    press_key("Shift+Command+Z");
    settle();
    CHECK(active_entry()->document.size == size_after && active_entry()->document.state_id == state_id_after);
    CHECK(document_agrees_with_model());
    row("redo", "of %s", what);
}

struct SaveTimes {
    uint64_t save_nanoseconds;
    uint64_t least_free_size;
    String items_while_saving;
    uint32_t frames_while_saving;
};

// Command+S and the main loop until the save has ended. While it runs the caret is moved in
// every frame the main loop offers, to show that the editor can be used.
static SaveTimes save_document() {
    SaveTimes times = {};
    uint32_t document_index = active_document();
    times.least_free_size = volume_free_size();
    uint64_t start = wall_time();
    press_key("Command+S");
    while (app.documents[document_index].save_job_index != INVALID_INDEX) {
        if (!frame_of_main_loop(0.3)) break;
        times.frames_while_saving += 1;
        times.least_free_size = minimum(times.least_free_size, volume_free_size());
        if (times.frames_while_saving == 3) times.items_while_saving = status_items_copy();
        if (times.frames_while_saving % 8 == 3) press_key(times.frames_while_saving % 16 == 3 ? "PageDown" : "PageUp");
    }
    times.save_nanoseconds = wall_time() - start;
    settle();
    return times;
}

// What the viewport of the active tab shows, as a number: every glyph instance in its first
// VIEWPORT_SIGNATURE_WIDTH pixels with its place relative to the viewport, its glyph and its color.
// Two documents whose viewports show the same rows with the same colors give the same number,
// whatever their gutters are.
constexpr float VIEWPORT_SIGNATURE_WIDTH = 600.0f;

static uint64_t viewport_signature() {
    const AppDocument *entry = active_entry();
    EditorAreaGeometry geometry =
        editor_area_geometry(&app.ui.metrics, app.layout.editor_area, document_line_count(&entry->document), &app.settings);
    uint64_t signature = 0xCBF29CE484222325ull;
    for (uint64_t index = 0; index < app.draw_list.instances.count; index += 1) {
        const DrawInstance *instance = &app.draw_list.instances.items[index];
        if (instance->kind == DrawKind::Rectangle) continue;
        if (!rectangle_contains(geometry.viewport, instance->x, instance->y)) continue;
        if (instance->x - geometry.viewport.x >= VIEWPORT_SIGNATURE_WIDTH) continue;
        uint32_t color = 0;
        memcpy(&color, &instance->color, sizeof(color));
        uint64_t values[5] = {(uint64_t)(int64_t)(instance->x - geometry.viewport.x),
                              (uint64_t)(int64_t)(instance->y - geometry.viewport.y), (uint64_t)instance->atlas_x,
                              (uint64_t)instance->atlas_y, color};
        for (uint64_t value : values) signature = (signature ^ value) * 0x100000001B3ull;
    }
    return signature;
}

// Draws a frame and returns its viewport_signature.
static uint64_t drawn_viewport_signature() {
    app.is_draw_needed = true;
    frame(nullptr, 0);
    return viewport_signature();
}

static bool syntax_is_complete() {
    const AppDocument *entry = active_entry();
    return entry->language == Language::PlainText || syntax_states_next_line(&entry->syntax_states) == INVALID_LINE;
}

static String find_count_text() {
    uint8_t *buffer = arena_allocate(&files.arena, 128, 1);
    return find_strip_count_text(&app, buffer, 128);
}

struct FindTimes {
    uint64_t shown_nanoseconds;   // until the search that selects a match had ended
    uint64_t count_nanoseconds;   // until the count had ended
    String count_text;
};

// Puts `pattern` into the pattern field of the find strip and runs the main loop until the search
// and the count have ended.
static FindTimes find_pattern(String pattern) {
    FindTimes times = {};
    press_key("Command+F");
    press_key("Command+A");
    uint64_t start = wall_time();
    type_text(pattern);
    const FindStrip *strip = &app.find_strip;
    for (;;) {
        if (times.shown_nanoseconds == 0 && strip->search_kind == FindStripSearchKind::None) {
            times.shown_nanoseconds = wall_time() - start;
        }
        if (!frame_of_main_loop(0.3)) break;
    }
    times.count_nanoseconds = wall_time() - start;
    times.count_text = find_count_text();
    return times;
}

static const DocumentDiff *active_diff() {
    return &app.tabs[app_active_tab(&app)].diff;
}

// Runs the main loop until project_git has nothing left to do for the active tab: its base is
// loaded and the hunks are those of a compute job, or it has said why there are none.
static inline void settle_diff() {
    for (uint32_t round = 0; round < 6000; round += 1) {
        settle();
        const Tab *tab = &app.tabs[app_active_tab(&app)];
        bool is_waiting = tab->git.load_job_index != INVALID_INDEX || tab->git.compute_job_index != INVALID_INDEX ||
                          (tab->diff.base_kind == DiffBaseKind::Present && tab->diff.needs_compute && !tab->git.has_refusal);
        if (!is_waiting) break;
        usleep(10000);
        frame(nullptr, 0);
    }
}

static Arena git_arena;

// Makes the directory of a case a repository whose first commit holds its files.
static inline void commit_case(String case_path) {
    if (git_arena.reserved_size == 0) git_arena = arena_create(4ull << 20);
    arena_rewind(&git_arena, 0);
    test_git_run(&git_arena, case_path, "git init -q -b main . && git add -A && git commit -q -m base");
}

// Lets the application look at the files of its documents, as it does when the window gets the focus.
static inline void focus_window() {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::WindowFocus;
    event.is_focused = false;
    frame(&event, 1);
    event.is_focused = true;
    frame(&event, 1);
}
