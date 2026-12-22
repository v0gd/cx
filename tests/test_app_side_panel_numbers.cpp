#include <math.h>
#include <sys/stat.h>

#include "test_app_side_panel_changes.h"

// Measurements of the side panel on indexes the test makes. The numbers are printed and are
// meant to be read from the optimized build; the checks only keep them from growing by an order
// of magnitude unnoticed, with room for a debug build under Guard Malloc on a busy machine.
//
// Everything runs headless: a frame ends with its draw list and no pixel is made.

constexpr uint32_t ROWS_IN_VIEW = 60;

static uint32_t measured_count(uint32_t count) {
    return test_is_measuring() ? count : maximum(count / 20, 2u);
}

// side_panel_draw alone, between the calls that begin and end the controls of a frame as the
// application makes them: the average of the quietest of five batches, which is the one other
// programs disturbed least. `scroll_delta_y` scrolls the list in every frame.
static double draw_average_microseconds(uint32_t frame_count, float scroll_delta_y, uint64_t *instance_count) {
    Rectangle side = app.layout.side_panel;
    Rectangle inside = {side.x, side.y, side.width - app.layout.side_panel_divider.width, side.height};
    PlatformEvent scroll;
    scroll_event_set(&scroll, scroll_delta_y);
    uint64_t least_nanoseconds = UINT64_MAX;
    for (uint32_t batch = 0; batch < 5; batch += 1) {
        uint64_t nanoseconds = 0;
        for (uint32_t frame = 0; frame < frame_count; frame += 1) {
            ui_begin_frame(&app.ui, &app.draw_list, &app.atlas, &app.theme);
            if (scroll_delta_y != 0.0f) ui_handle_event(&app.ui, &scroll);
            draw_list_begin(&app.draw_list, app.layout.window.width, app.layout.window.height);
            uint64_t start = thread_nanoseconds();
            side_panel_draw(&app, inside);
            nanoseconds += thread_nanoseconds() - start;
            *instance_count = app.draw_list.instances.count;
            ui_end_frame(&app.ui);
        }
        least_nanoseconds = minimum(least_nanoseconds, nanoseconds);
    }
    return (double)least_nanoseconds / 1e3 / (double)frame_count;
}

static double update_average_nanoseconds(uint32_t call_count) {
    uint64_t start = thread_nanoseconds();
    for (uint32_t call = 0; call < call_count; call += 1) side_panel_update(&app);
    return (double)(thread_nanoseconds() - start) / (double)call_count;
}

// A frame with ROWS_IN_VIEW rows in view, every directory of the tree expanded, scrolled into the
// middle of it.
static void measure_frames(const char *name, uint32_t top_count, uint32_t middle_count, uint32_t file_count) {
    begin_made_project(name, 1200, 1600, 1.0f);
    uint32_t entry_count = 1 + top_count * (1 + middle_count * (1 + file_count));
    MadeIndex made;
    made_index_begin(&made, entry_count, (uint64_t)entry_count * 10);
    made_index_add_tree(&made, top_count, middle_count, file_count);
    made_index_install(&made);
    expand_all_directories();
    run_until_rows_are_current(nullptr);
    CHECK(panel_row_count() == entry_count - 1);
    Rectangle list = list_rectangle();
    float row_height = app.ui.metrics.row_height;
    // The window is as high as it takes for the rows to be measured.
    uint32_t rows_in_view = (uint32_t)(list.height / row_height);
    CHECK(rows_in_view >= ROWS_IN_VIEW && rows_in_view < ROWS_IN_VIEW + 8);
    PlatformEvent scroll;
    scroll_event_set(&scroll, -floorf((float)(entry_count / 2) * row_height));
    send_pointer(PlatformEventKind::PointerMove, scroll.x, scroll.y);
    frame_milliseconds(&scroll);
    CHECK(files_tree()->scroll_y > 0.0);

    uint32_t frame_count = measured_count(1000);
    uint64_t instance_count = 0;
    double still_microseconds = draw_average_microseconds(frame_count, 0.0f, &instance_count);
    double scroll_y = files_tree()->scroll_y;
    double scrolled_microseconds = draw_average_microseconds(frame_count, -37.0f, &instance_count);
    // The scroll events arrived: the list went down by them, as far as it goes.
    double scroll_limit = (double)panel_row_count() * (double)row_height - (double)list.height;
    CHECK(files_tree()->scroll_y == minimum(scroll_y + 37.0 * 5.0 * (double)frame_count, scroll_limit));
    // The whole frame, for comparison: events, the update of every part, the draw list of the window.
    double frame_microseconds = 0.0;
    for (uint32_t frame = 0; frame < frame_count; frame += 1) frame_microseconds += frame_milliseconds(nullptr) * 1e3;
    frame_microseconds /= (double)frame_count;
    double idle_nanoseconds = update_average_nanoseconds(measured_count(100000));
    const SidePanelTree *tree = files_tree();
    printf("tree of %u entries, %u rows in view: side_panel_draw %.1f us (%llu instances), %.1f us while scrolling; "
           "the whole frame %.1f us; side_panel_update with nothing changed %.0f ns; rows hold %.1f MB\n",
           entry_count, rows_in_view, still_microseconds, (unsigned long long)instance_count, scrolled_microseconds,
           frame_microseconds, idle_nanoseconds,
           test_megabytes((tree->rows[0].count + tree->rows[1].count) * sizeof(SidePanelRow)));
    CHECK(still_microseconds < 100000.0 && scrolled_microseconds < 100000.0 && idle_nanoseconds < 1.0e6);
    app_end();
}

// The same frames in a repository in which every file of the tree is a changed file: the files
// tree with every name colored and every directory marked, and the changes tree of the same list.
static void measure_changed_frames(const char *name, uint32_t top_count, uint32_t middle_count, uint32_t file_count) {
    begin_made_changes(name, 1200, 1600, 1.0f);
    uint32_t entry_count = 1 + top_count * (1 + middle_count * (1 + file_count));
    uint32_t change_count = top_count * middle_count * file_count;
    MadeIndex index;
    made_index_begin(&index, entry_count, (uint64_t)entry_count * 10);
    made_index_add_tree(&index, top_count, middle_count, file_count);
    made_index_install(&index);
    expand_all_directories();
    MadeList made;
    made_list_begin(&made, change_count, (uint64_t)change_count * 32);
    static const GitChangeKind KINDS[5] = {GitChangeKind::Added, GitChangeKind::Untracked, GitChangeKind::Modified,
                                           GitChangeKind::Removed, GitChangeKind::Conflicted};
    uint8_t path[64];
    uint32_t number = 0;
    for (uint32_t top = 0; top < top_count; top += 1) {
        uint64_t top_size = numbered_name(path, "top", top, 4, "/").size;
        for (uint32_t middle = 0; middle < middle_count; middle += 1) {
            uint64_t size = top_size + numbered_name(path + top_size, "middle", middle, 2, "/").size;
            for (uint32_t file = 0; file < file_count; file += 1) {
                uint64_t path_size = size + numbered_name(path + size, "file", file, 2, ".cpp").size;
                made_list_add(&made, {path, path_size}, KINDS[number % 5]);
                number += 1;
            }
        }
    }
    made_list_install(&made);
    uint32_t frame_count = measured_count(1000);
    uint64_t instance_counts[2] = {};
    double still_microseconds[2] = {};
    double scrolled_microseconds[2] = {};
    FrameTimes steps[2] = {};
    uint64_t step_counts[2] = {};
    const Key keys[2] = {Key::E, Key::K};
    for (uint32_t kind = 0; kind < 2; kind += 1) {
        PlatformEvent show = key_event(keys[kind], MODIFIER_SHIFT | MODIFIER_COMMAND);
        uint64_t step_count = panel()->derive_step_count;
        steps[kind] = run_until_rows_are_current(&show);
        step_counts[kind] = panel()->derive_step_count - step_count;
        CHECK(panel_row_count() == entry_count - 1);
        PlatformEvent scroll;
        scroll_event_set(&scroll, -floorf((float)(entry_count / 2) * app.ui.metrics.row_height));
        send_pointer(PlatformEventKind::PointerMove, scroll.x, scroll.y);
        frame_milliseconds(&scroll);
        CHECK(shown_tree()->scroll_y > 0.0);
        still_microseconds[kind] = draw_average_microseconds(frame_count, 0.0f, &instance_counts[kind]);
        scrolled_microseconds[kind] = draw_average_microseconds(frame_count, -37.0f, &instance_counts[kind]);
        CHECK(still_microseconds[kind] < 100000.0 && scrolled_microseconds[kind] < 100000.0);
        CHECK(steps[kind].longest_milliseconds < 250.0);
    }
    uint32_t rows_in_view = (uint32_t)(list_rectangle().height / app.ui.metrics.row_height);
    printf("tree of %u entries, every file of %u changed, %u rows in view: side_panel_draw of the files tree %.1f us (%llu "
           "instances), %.1f us while scrolling\n",
           entry_count, change_count, rows_in_view + 1, still_microseconds[0], (unsigned long long)instance_counts[0],
           scrolled_microseconds[0]);
    printf("changes tree of %u changed files, %u rows in view: side_panel_draw %.1f us (%llu instances), %.1f us while "
           "scrolling; rows in %llu steps, %.3f ms a step at most\n",
           change_count, rows_in_view, still_microseconds[1], (unsigned long long)instance_counts[1],
           scrolled_microseconds[1], (unsigned long long)step_counts[1], steps[1].longest_milliseconds);
    app_end();
}

// Expanding and collapsing a directory of 100 thousand files, from the key to the rows.
static void measure_wide_directory() {
    begin_made_project("numbers-wide", 1200, 1600, 1.0f);
    constexpr uint32_t FILE_COUNT = 100000;
    MadeIndex made;
    made_index_begin(&made, FILE_COUNT + 8, (uint64_t)FILE_COUNT * 16 + 64);
    made_index_add(&made, 0, string_literal("before"), ProjectFileKind::File);
    uint32_t wide = made_index_add(&made, 0, string_literal("wide"), ProjectFileKind::Directory);
    uint8_t name[32];
    for (uint32_t file = 0; file < FILE_COUNT; file += 1) {
        made_index_add(&made, wide, numbered_name(name, "file", file, 6, ".txt"), ProjectFileKind::File);
    }
    made_index_add(&made, 0, string_literal("zz-after"), ProjectFileKind::File);
    made_index_install(&made);
    run_until_rows_are_current(nullptr);
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    press_key(Key::Down, 0);
    uint32_t round_count = measured_count(40);
    FrameTimes expand = {};
    FrameTimes collapse = {};
    for (uint32_t round = 0; round < round_count; round += 1) {
        PlatformEvent right = key_event(Key::Right, 0);
        FrameTimes times = run_until_rows_are_current(&right);
        CHECK(panel_row_count() == FILE_COUNT + 3);
        expand.frame_count = maximum(expand.frame_count, times.frame_count);
        expand.total_milliseconds += times.total_milliseconds;
        expand.longest_milliseconds = maximum(expand.longest_milliseconds, times.total_milliseconds);
        PlatformEvent left = key_event(Key::Left, 0);
        times = run_until_rows_are_current(&left);
        CHECK(panel_row_count() == 3);
        collapse.frame_count = maximum(collapse.frame_count, times.frame_count);
        collapse.total_milliseconds += times.total_milliseconds;
        collapse.longest_milliseconds = maximum(collapse.longest_milliseconds, times.total_milliseconds);
    }
    printf("directory of %u files: expanded in %u frame(s), %.3f ms on average and %.3f ms at most, frames included; "
           "collapsed in %u frame(s), %.3f ms on average and %.3f ms at most\n",
           FILE_COUNT, expand.frame_count, expand.total_milliseconds / (double)round_count, expand.longest_milliseconds,
           collapse.frame_count, collapse.total_milliseconds / (double)round_count, collapse.longest_milliseconds);
    CHECK(expand.frame_count == 1 && collapse.frame_count == 1 && expand.longest_milliseconds < 1000.0);
    app_end();
}

struct StepTimes {
    uint32_t step_count;
    double total_milliseconds;
    double longest_milliseconds;
};

// Derives the rows anew by side_panel_update alone, one call per step as a frame makes them.
static StepTimes measure_steps() {
    StepTimes times = {};
    // As a toggle does, without changing what is expanded.
    files_tree()->toggled.change_count += 1;
    while (!rows_are_current() && times.step_count < 100000) {
        uint64_t start = thread_nanoseconds();
        side_panel_update(&app);
        double milliseconds = (double)(thread_nanoseconds() - start) / 1e6;
        times.step_count += 1;
        times.total_milliseconds += milliseconds;
        times.longest_milliseconds = maximum(times.longest_milliseconds, milliseconds);
    }
    CHECK(rows_are_current());
    return times;
}

// What one frame spends on deriving rows: the budget is entries, with long paths counted in, so
// the time of a step has to stay in one range whatever the tree looks like.
static void measure_row_steps() {
    begin_made_project("numbers-steps", 1200, 1600, 1.0f);
    constexpr uint32_t TOP_COUNT = 1024;
    constexpr uint32_t MIDDLE_COUNT = 31;
    constexpr uint32_t FILE_COUNT = 31;
    constexpr uint32_t ENTRY_COUNT = 1 + TOP_COUNT * (1 + MIDDLE_COUNT * (1 + FILE_COUNT));
    MadeIndex made;
    made_index_begin(&made, ENTRY_COUNT, (uint64_t)ENTRY_COUNT * 10);
    made_index_add_tree(&made, TOP_COUNT, MIDDLE_COUNT, FILE_COUNT);
    made_index_install(&made);
    expand_all_directories();
    run_until_rows_are_current(nullptr);
    uint32_t round_count = measured_count(20);
    StepTimes tree_steps = {};
    for (uint32_t round = 0; round < round_count; round += 1) {
        StepTimes times = measure_steps();
        tree_steps.total_milliseconds += times.total_milliseconds;
        tree_steps.longest_milliseconds = maximum(tree_steps.longest_milliseconds, times.longest_milliseconds);
        tree_steps.step_count += times.step_count;
    }
    printf("rows of %u entries in %u directories: %u steps of budget %u, %.3f ms a step on average, %.3f ms at most; "
           "%.2f ms for all rows\n",
           ENTRY_COUNT, TOP_COUNT * (1 + MIDDLE_COUNT), tree_steps.step_count / round_count, SIDE_PANEL_ROW_BUDGET,
           tree_steps.total_milliseconds / (double)tree_steps.step_count, tree_steps.longest_milliseconds,
           tree_steps.total_milliseconds / (double)round_count);
    CHECK(tree_steps.longest_milliseconds < 250.0);

    // Only directories, all of them collapsed: every entry is one look into the set.
    constexpr uint32_t DIRECTORY_COUNT = 1000000;
    made_index_begin(&made, DIRECTORY_COUNT + 1, (uint64_t)DIRECTORY_COUNT * 8);
    uint8_t name[32];
    for (uint32_t number = 0; number < DIRECTORY_COUNT; number += 1) {
        made_index_add(&made, 0, numbered_name(name, "d", number, 7, ""), ProjectFileKind::Directory);
    }
    made_index_install(&made);
    run_until_rows_are_current(nullptr);
    CHECK(panel_row_count() == DIRECTORY_COUNT);
    StepTimes directories = measure_steps();
    printf("rows of %u collapsed directories: %.3f ms a step on average, %.3f ms at most, %u steps\n", DIRECTORY_COUNT,
           directories.total_milliseconds / (double)directories.step_count, directories.longest_milliseconds,
           directories.step_count);
    CHECK(directories.longest_milliseconds < 250.0);

    // Directories whose paths are as long as a path may be.
    constexpr uint32_t CHAIN_COUNT = 100;
    constexpr uint32_t BOTTOM_COUNT = 100000;
    made_index_begin(&made, CHAIN_COUNT + BOTTOM_COUNT + 8, (uint64_t)CHAIN_COUNT * 20 + (uint64_t)BOTTOM_COUNT * 8 + 64);
    uint32_t parent = 0;
    for (uint32_t depth = 0; depth < CHAIN_COUNT; depth += 1) {
        parent = made_index_add(&made, parent, string_literal("a-directory-name-19"), ProjectFileKind::Directory);
    }
    for (uint32_t number = 0; number < BOTTOM_COUNT; number += 1) {
        made_index_add(&made, parent, numbered_name(name, "b", number, 6, ""), ProjectFileKind::Directory);
    }
    made_index_install(&made);
    static uint8_t chain_path[PROJECT_FILE_PATH_SIZE_LIMIT];
    for (uint32_t depth = 0; depth < CHAIN_COUNT; depth += 1) {
        memcpy(chain_path + 20 * depth, "a-directory-name-19/", 20);
        CHECK(side_panel_path_set_insert(&files_tree()->toggled, {chain_path, 20 * depth + 19}));
    }
    run_until_rows_are_current(nullptr);
    CHECK(panel_row_count() == CHAIN_COUNT + BOTTOM_COUNT);
    StepTimes long_paths = measure_steps();
    printf("rows of %u directories with paths of 2007 bytes: %.3f ms a step on average, %.3f ms at most, %u steps\n",
           BOTTOM_COUNT, long_paths.total_milliseconds / (double)long_paths.step_count, long_paths.longest_milliseconds,
           long_paths.step_count);
    CHECK(long_paths.longest_milliseconds < 250.0);
    app_end();
}

// The set at its limits, and the session text of a panel with as many expanded directories as
// it writes.
static void measure_set_and_session() {
    begin_made_project("numbers-set", 1200, 1600, 1.0f);
    SidePanelPathSet *set = &files_tree()->toggled;
    uint8_t name[64];
    uint64_t start = thread_nanoseconds();
    for (uint32_t number = 0; number < SIDE_PANEL_TOGGLED_PATH_LIMIT; number += 1) {
        CHECK(side_panel_path_set_insert(set, numbered_name(name, "some/directory/of/the/project/", number, 6, "")));
    }
    double insert_milliseconds = thread_seconds_since(start) * 1e3;
    // Rows derived twice without these paths: the next insert drops all of them and packs the set.
    run_until_rows_are_current(nullptr);
    CHECK(side_panel_path_set_remove(set, numbered_name(name, "some/directory/of/the/project/", 0, 6, "")));
    run_until_rows_are_current(nullptr);
    CHECK(side_panel_path_set_insert(set, string_literal("one")));
    start = thread_nanoseconds();
    CHECK(side_panel_path_set_insert(set, string_literal("two")));
    double pack_milliseconds = thread_seconds_since(start) * 1e3;
    CHECK(set->path_count == 2);
    printf("path set: %u inserts in %.2f ms; the insert that drops and packs them %.3f ms\n", SIDE_PANEL_TOGGLED_PATH_LIMIT,
           insert_milliseconds, pack_milliseconds);

    for (uint32_t number = 0; number < 2048; number += 1) {
        CHECK(side_panel_path_set_insert(set, numbered_name(name, "some/directory/of/the/project/", number, 6, "")));
    }
    static uint8_t session_bytes[SESSION_PART_TEXT_SIZE_LIMIT];
    StringBuilder session = {session_bytes, 0, sizeof(session_bytes), false};
    start = thread_nanoseconds();
    side_panel_append_session_text(&app, app.active_project_index, &session);
    double write_milliseconds = thread_seconds_since(start) * 1e3;
    CHECK(!session.is_truncated);
    String text = string_builder_string(&session);
    start = thread_nanoseconds();
    side_panel_restore_session_text(&app, app.active_project_index, text);
    double read_milliseconds = thread_seconds_since(start) * 1e3;
    CHECK(text.size > SESSION_PART_TEXT_SIZE_LIMIT - 64);
    printf("session text of a panel with %u expanded directories: %llu bytes, appended in %.3f ms, restored in %.3f ms\n",
           set->path_count, (unsigned long long)text.size, write_milliseconds, read_milliseconds);
    CHECK(write_milliseconds < 1000.0 && read_milliseconds < 1000.0 && pack_milliseconds < 1000.0);
    app_end();
}

int main() {
    app_tests_begin();
    test_git_environment_set(files.user_directory);
    measure_frames("numbers-thousand", 1, 37, 26);
    measure_frames("numbers-million", 1024, 31, 31);
    measure_changed_frames("numbers-changed-thousand", 1, 37, 26);
    measure_changed_frames("numbers-changed-million", 1024, 31, 31);
    measure_wide_directory();
    measure_row_steps();
    measure_set_and_session();
    test_files_end(&files);
    return test_finish("app_side_panel_numbers");
}
