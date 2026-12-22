#include <math.h>
#include <sys/stat.h>

#include "test_app_side_panel_changes.h"

// What a frame of the side panel does, judged by counts instead of by times: the steps of deriving
// rows, what they take from their budgets, and the rows a draw reads (SidePanel.derive_step_count,
// derive_work_count, drawn_row_count, following_row_count). side_panel.h states one step a frame
// within the budget and the cost of one row, a draw that reads the rows in view, a bounded number
// of rows looked for when rows take the place of others, and nothing at all in a frame in which
// nothing changed.

static PanelWork work_since(PanelWork before) {
    PanelWork after = panel_work();
    return {after.step_count - before.step_count, after.work_count - before.work_count,
            after.drawn_row_count - before.drawn_row_count};
}

static uint32_t rows_that_fit() {
    return (uint32_t)ceilf(list_rectangle().height / app.ui.metrics.row_height);
}

// The file of the active tab becomes one inside a collapsed directory in the very frame in which
// the rows of a new index are complete: the rows that show the file are a second derivation, and
// its first step waits for the next frame.
static void test_one_step_a_frame() {
    begin_made_project("one-step", 900, 600, 1.0f);
    make_directory("inner");
    make_file("inner/file.txt", "text\n");
    constexpr uint32_t FILE_COUNT = 5000;
    uint8_t name[32];
    for (uint32_t round = 0; round < 2; round += 1) {
        MadeIndex made;
        made_index_begin(&made, FILE_COUNT + 8, (uint64_t)FILE_COUNT * 16 + 64);
        uint32_t inner = made_index_add(&made, 0, string_literal("inner"), ProjectFileKind::Directory);
        made_index_add(&made, inner, string_literal("file.txt"), ProjectFileKind::File);
        for (uint32_t file = 0; file < FILE_COUNT + round; file += 1) {
            made_index_add(&made, 0, numbered_name(name, "other", file, 5, ".txt"), ProjectFileKind::File);
        }
        made_index_install(&made);
        if (round == 0) run_until_rows_are_current(nullptr);
    }
    CHECK(panel_row_count() == FILE_COUNT + 1 && !rows_are_current());
    CHECK(app_open_path(&app, join(project_directory, "inner/file.txt")));
    PanelWork before = panel_work();
    app_run_frame(&app, nullptr, 0);
    PanelWork frame = work_since(before);
    CHECK(frame.step_count == 1 && frame.work_count <= SIDE_PANEL_ROW_BUDGET + SIDE_PANEL_ROW_COST_LIMIT);
    CHECK(files_tree()->shown_generation == files_index()->generation);
    FrameTimes times = run_until_rows_are_current(nullptr);
    CHECK(times.frame_count == 1 && panel_row_count() == FILE_COUNT + 3);
    app_run_until_idle(&app);
    CHECK(files_tree()->selected_row == 1 && side_panel_path_set_contains(&files_tree()->toggled, string_literal("inner")));
    app_end();
}

// A tree of a million entries with every directory expanded: a frame in which nothing changed
// derives nothing and draws nothing, and a frame that is drawn reads the rows in view, wherever
// the list is scrolled to and however it got there.
static void test_frames_of_a_large_tree() {
    begin_made_project("large", 900, 1200, 1.0f);
    constexpr uint32_t TOP_COUNT = 1024;
    constexpr uint32_t MIDDLE_COUNT = 31;
    constexpr uint32_t FILE_COUNT = 31;
    constexpr uint32_t ENTRY_COUNT = 1 + TOP_COUNT * (1 + MIDDLE_COUNT * (1 + FILE_COUNT));
    MadeIndex made;
    made_index_begin(&made, ENTRY_COUNT, (uint64_t)ENTRY_COUNT * 10);
    made_index_add_tree(&made, TOP_COUNT, MIDDLE_COUNT, FILE_COUNT);
    made_index_install(&made);
    expand_all_directories();
    PanelWork before = panel_work();
    FrameTimes times = run_until_rows_are_current(nullptr);
    PanelWork derived = work_since(before);
    // What the rows cost is what the header counts for them, and every step but the last used its
    // budget up.
    uint64_t cost = ENTRY_COUNT - 1 + (uint64_t)TOP_COUNT * (1 + MIDDLE_COUNT) * (SIDE_PANEL_DIRECTORY_COST - 1);
    CHECK(derived.work_count == cost && derived.step_count == times.frame_count);
    CHECK(derived.step_count == (cost + SIDE_PANEL_ROW_BUDGET - 1) / SIDE_PANEL_ROW_BUDGET);
    CHECK(panel_row_count() == ENTRY_COUNT - 1);

    // Nothing changed: no step, no unit of work, no row read, in a hundred frames.
    app_run_until_idle(&app);
    before = panel_work();
    for (uint32_t frame = 0; frame < 100; frame += 1) app_run_frame(&app, nullptr, 0);
    PanelWork idle = work_since(before);
    CHECK(idle.step_count == 0 && idle.work_count == 0 && idle.drawn_row_count == 0);

    // Drawn at the top, at the end, in the middle and where the scrollbar is dragged to: the rows
    // in view and at most one that is cut at each edge.
    uint32_t fit_count = rows_that_fit();
    CHECK(fit_count >= 40);
    PlatformEvent show_files = key_event(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    app_run_frame(&app, &show_files, 1);
    static const Key KEYS[] = {Key::End, Key::Home, Key::PageDown, Key::End, Key::PageUp, Key::Up, Key::Left, Key::Down};
    for (uint32_t index = 0; index < sizeof(KEYS) / sizeof(KEYS[0]); index += 1) {
        PlatformEvent key = key_event(KEYS[index], 0);
        before = panel_work();
        app_run_frame(&app, &key, 1);
        PanelWork frame = work_since(before);
        CHECK(frame.step_count == 0 && frame.drawn_row_count >= fit_count - 1 && frame.drawn_row_count <= fit_count + 1);
    }
    ListView view = list_view(panel_row_count());
    double scroll_limit = (double)panel_row_count() * view.row_height - (double)view.list.height;
    PlatformEvent scroll;
    scroll_event_set(&scroll, 0.0f);
    send_pointer(PlatformEventKind::PointerMove, scroll.x, scroll.y);
    static const float DELTAS[] = {1.0e9f, -37.0f, -1.0e7f, -5.5f, 3.0f, -1.0e9f, 11.0f};
    for (uint32_t index = 0; index < sizeof(DELTAS) / sizeof(DELTAS[0]); index += 1) {
        scroll_event_set(&scroll, DELTAS[index]);
        before = panel_work();
        app_run_frame(&app, &scroll, 1);
        PanelWork frame = work_since(before);
        CHECK(frame.step_count == 0 && frame.drawn_row_count >= fit_count - 1 && frame.drawn_row_count <= fit_count + 1);
        CHECK(files_tree()->scroll_y >= 0.0 && files_tree()->scroll_y <= scroll_limit);
    }
    // The thumb of the scrollbar, dragged from the end of the list to its middle and to its top.
    float track_x = view.list.x + view.list.width - floorf(app.ui.metrics.cell_width * 0.75f);
    float track_bottom = view.list.y + view.list.height - 2.0f;
    files_tree()->scroll_y = scroll_limit;
    run_idle();
    send_pointer(PlatformEventKind::PointerMove, track_x, track_bottom);
    send_pointer(PlatformEventKind::PointerPress, track_x, track_bottom);
    double scroll_y = files_tree()->scroll_y;
    for (uint32_t step = 1; step <= 8; step += 1) {
        PlatformEvent move = {};
        move.kind = PlatformEventKind::PointerMove;
        move.x = track_x;
        move.y = track_bottom - (float)step * view.list.height / 8.0f;
        before = panel_work();
        app_run_frame(&app, &move, 1);
        PanelWork frame = work_since(before);
        CHECK(frame.step_count == 0 && frame.drawn_row_count <= fit_count + 1);
        CHECK(files_tree()->scroll_y < scroll_y);
        scroll_y = files_tree()->scroll_y;
        if (step == 4) CHECK(scroll_y > scroll_limit * 0.4 && scroll_y < scroll_limit * 0.6);
    }
    CHECK(files_tree()->scroll_y == 0.0);
    send_pointer(PlatformEventKind::PointerRelease, track_x, view.list.y);
    app_end();
}

// The row that costs the most: a chain of directories with names of one byte, as long as a row
// can carry, in a tree whose set is not empty, so that every directory of the chain is looked up
// by its whole path. A step of such rows stays within the budget and the cost of one row.
static void test_rows_of_long_chains() {
    begin_made_changes("chains", 1200, 800, 1.0f);
    constexpr uint32_t CHAIN_COUNT = 64;
    constexpr uint64_t CHAIN_SIZE = PROJECT_FILE_PATH_SIZE_LIMIT;
    static uint8_t path[CHAIN_SIZE + 16];
    MadeList made;
    made_list_begin(&made, CHAIN_COUNT + 1, (uint64_t)(CHAIN_COUNT + 1) * (CHAIN_SIZE + 16));
    for (uint32_t chain = 0; chain < CHAIN_COUNT; chain += 1) {
        // "c00/a/a/…/a/f": the first name tells the chains apart.
        numbered_name(path, "c", chain, 2, "");
        uint64_t size = 3;
        while (size + 2 <= CHAIN_SIZE) {
            path[size] = '/';
            path[size + 1] = 'a';
            size += 2;
        }
        memcpy(path + size, "/f", 2);
        made_list_add(&made, {path, size + 2}, GitChangeKind::Modified);
    }
    made_list_add(&made, string_literal("z/one"), GitChangeKind::Modified);
    made_list_install(&made);
    CHECK(side_panel_path_set_insert(&changes_tree()->toggled, string_literal("z")));
    PanelWork before = panel_work();
    FrameTimes times = run_until_rows_are_current(nullptr);
    PanelWork derived = work_since(before);
    // Each chain is one row with its file below it; a row of a chain costs nearly what a row can.
    CHECK(panel_row_count() == 2 * CHAIN_COUNT + 1);
    uint64_t chain_cost = derived.work_count / CHAIN_COUNT;
    CHECK(chain_cost > SIDE_PANEL_ROW_COST_LIMIT * 9 / 10 && chain_cost <= SIDE_PANEL_ROW_COST_LIMIT + 16);
    CHECK(derived.step_count == times.frame_count && derived.step_count >= CHAIN_COUNT / 14);
    uint32_t row_count = 0;
    const SidePanelRow *rows = side_panel_rows(&app, app.active_project_index, SidePanelTreeKind::Changes, &row_count);
    CHECK(rows[0].is_directory && rows[0].is_expanded && rows[0].path_size == CHAIN_SIZE - 1 && rows[1].depth == 1);
    printf("%u rows of chains of %llu directories: %llu units each, %llu steps, longest frame %.3f ms\n", CHAIN_COUNT,
           (unsigned long long)(CHAIN_SIZE / 2), (unsigned long long)chain_cost, (unsigned long long)derived.step_count,
           times.longest_milliseconds);
    app_end();
}

// The changed files of two directories with names of a kilobyte, without those numbered from
// `first_gone` to `end_gone`.
static void install_long_paths(uint32_t file_count, uint32_t first_gone, uint32_t end_gone) {
    constexpr uint64_t DIRECTORY_SIZE = 2 * 1000 + 2;
    static uint8_t path[DIRECTORY_SIZE + 32];
    memset(path, 'a', 1000);
    path[1000] = '/';
    memset(path + 1001, 'b', 1000);
    path[2001] = '/';
    MadeList made;
    made_list_begin(&made, file_count, (uint64_t)file_count * (DIRECTORY_SIZE + 16));
    for (uint32_t file = 0; file < file_count; file += 1) {
        if (file >= first_gone && file < end_gone) continue;
        String name = numbered_name(path + DIRECTORY_SIZE, "f", file, 6, ".c");
        made_list_add(&made, {path, DIRECTORY_SIZE + name.size}, GitChangeKind::Modified);
    }
    made_list_install(&made);
}

// The row at the top of the list and the selected row are gone from new rows, and so is every row
// that stood behind them as far as the panel looks: it looks for SIDE_PANEL_FOLLOWING_ROW_LIMIT
// rows for each and no further, in the one frame in which the new rows take the place of the old.
static void test_rows_in_place_of_a_view_that_is_gone() {
    begin_made_changes("gone-view", 900, 1200, 1.0f);
    constexpr uint32_t FILE_COUNT = 20000;
    constexpr uint32_t TOP_FILE = 10000;
    install_long_paths(FILE_COUNT, 0, 0);
    run_until_rows_are_current(nullptr);
    CHECK(panel_row_count() == FILE_COUNT + 1);
    double row_height = app.ui.metrics.row_height;
    scroll_list((float)-((double)(TOP_FILE + 1) * row_height + 5.0));
    CHECK(changes_tree()->scroll_y == (double)(TOP_FILE + 1) * row_height + 5.0);
    press_row(TOP_FILE + 4);
    press_key(Key::K, MODIFIER_SHIFT | MODIFIER_COMMAND);
    CHECK(changes_tree()->selected_row == TOP_FILE + 4 && panel()->page_row_count + 1 > SIDE_PANEL_FOLLOWING_ROW_LIMIT);
    double scroll_y = changes_tree()->scroll_y;

    // Nothing is gone: no row is looked for in place of another.
    uint64_t looked_count = panel()->following_row_count;
    install_long_paths(FILE_COUNT + 1, 0, 0);
    FrameTimes kept = run_until_rows_are_current(nullptr);
    CHECK(panel()->following_row_count == looked_count && changes_tree()->selected_row == TOP_FILE + 4);
    CHECK(changes_tree()->scroll_y == scroll_y && kept.frame_count == 1);

    // The 500 files from the one in front of the top on are gone.
    install_long_paths(FILE_COUNT + 1, TOP_FILE - 1, TOP_FILE + 499);
    FrameTimes gone = run_until_rows_are_current(nullptr);
    CHECK(panel()->following_row_count == looked_count + 2 * SIDE_PANEL_FOLLOWING_ROW_LIMIT && gone.frame_count == 1);
    CHECK(panel_row_count() == FILE_COUNT + 2 - 500);
    // None was found: the list is scrolled as far as it was, and the selected row is the one at its number.
    CHECK(changes_tree()->scroll_y == scroll_y && changes_tree()->selected_row == TOP_FILE + 4);
    printf("rows of %u changed files with paths of 2 kilobytes take the place of others: %.3f ms with every row found, "
           "%.3f ms with %u rows looked for in vain\n",
           FILE_COUNT, kept.longest_milliseconds, gone.longest_milliseconds, 2 * SIDE_PANEL_FOLLOWING_ROW_LIMIT);
    app_end();
}

int main() {
    app_tests_begin();
    test_git_environment_set(files.user_directory);
    test_one_step_a_frame();
    test_frames_of_a_large_tree();
    test_rows_of_long_chains();
    test_rows_in_place_of_a_view_that_is_gone();
    test_files_end(&files);
    return test_finish("app_side_panel_work");
}
