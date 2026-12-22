#include <fcntl.h>
#include <math.h>
#include <sys/stat.h>
#include <unistd.h>

#include "test_app_side_panel_fixture.h"
#include "test_git_fixture.h"

// The side panel at its limits and on input made to hurt: each case states what must still hold
// and how long a frame may take. The trees are indexes the test makes, since no test should have
// to create a million files; the oracle of a tree whose directories are all expanded is the index
// itself, one row per entry in its order.
//
// The times are printed; the checks give room for a debug build under Guard Malloc on a busy
// machine and only keep a frame from growing by an order of magnitude unnoticed.

constexpr double FRAME_MILLISECOND_LIMIT = 500.0;

// Whether the row, which is in view, is drawn with `text` where its name starts.
static bool row_has_text(uint32_t row_index, uint32_t depth, String text, FontStyle style, ThemeColor color) {
    ListView view = list_view(panel_row_count());
    if (!row_is_in_view(&view, row_index)) return false;
    const UiMetrics *metrics = &app.ui.metrics;
    float x = view.rows.x + floorf(metrics->cell_width / 2.0f) + (float)(row_indent(&view, depth) + 2) * metrics->cell_width;
    return has_text(x, row_y(&view, row_index) + metrics->padding_y, text, style, theme_color(color));
}

static uint32_t list_glyph_count() {
    return glyph_count_in(list_rectangle());
}

// Every entry but the root has its row, in the order of the index.
static bool rows_are_all_entries() {
    const ProjectFileIndex *index = files_index();
    uint32_t row_count = 0;
    const SidePanelRow *rows = side_panel_rows(&app, app.active_project_index, SidePanelTreeKind::Files, &row_count);
    if (row_count != index->entry_count - 1) return false;
    for (uint32_t row_index = 0; row_index < row_count; row_index += 1) {
        const SidePanelRow *row = &rows[row_index];
        const ProjectFileEntry *entry = &index->entries[row_index + 1];
        bool is_directory = entry->kind == ProjectFileKind::Directory;
        uint32_t parent_row = entry->parent_index == 0 ? INVALID_INDEX : entry->parent_index - 1;
        if (row->item_index != row_index + 1 || row->depth != entry->depth - 1 || row->kind != SidePanelRowKind::Item ||
            row->is_directory != is_directory || row->is_expanded != is_directory || row->parent_row != parent_row) {
            fprintf(stderr, "row %u is not entry %u\n", row_index, row_index + 1);
            return false;
        }
    }
    return true;
}

// The set against a plain list: random inserts and removes, then the limits of count and text.
static void test_path_set_limits() {
    begin_made_project("set", 800, 600, 1.0f);
    SidePanelPathSet *set = &files_tree()->toggled;
    constexpr uint32_t NAME_COUNT = 512;
    static bool is_in_model[NAME_COUNT];
    memset(is_in_model, 0, sizeof(is_in_model));
    uint32_t model_count = 0;
    uint64_t seed = 99;
    char name[64];
    for (uint32_t step = 0; step < 200000; step += 1) {
        uint32_t number = (uint32_t)(random_next(&seed) % NAME_COUNT);
        // Names that share long prefixes, and an empty one, which the root never is.
        int32_t size = number == 0 ? 0 : snprintf(name, sizeof(name), "directory/with/a/prefix/%u", number);
        String path = {(const uint8_t *)name, (uint64_t)size};
        uint64_t change_count = set->change_count;
        if (random_next(&seed) % 3 != 0) {
            CHECK(side_panel_path_set_insert(set, path));
            CHECK((set->change_count != change_count) == !is_in_model[number]);
            model_count += is_in_model[number] ? 0 : 1;
            is_in_model[number] = true;
        } else {
            CHECK(side_panel_path_set_remove(set, path) == is_in_model[number]);
            CHECK((set->change_count != change_count) == is_in_model[number]);
            model_count -= is_in_model[number] ? 1 : 0;
            is_in_model[number] = false;
        }
        if (set->path_count != model_count) break;
    }
    CHECK(set->path_count == model_count && model_count > 0);
    for (uint32_t number = 0; number < NAME_COUNT; number += 1) {
        int32_t size = number == 0 ? 0 : snprintf(name, sizeof(name), "directory/with/a/prefix/%u", number);
        CHECK(side_panel_path_set_contains(set, {(const uint8_t *)name, (uint64_t)size}) == is_in_model[number]);
    }
    // 200 thousand inserts and removes never needed more than the reserved room: removed paths
    // were packed away.
    CHECK(set->paths.count <= set->paths.capacity && set->text.count <= set->text.capacity);

    // The count limit. Nothing that the rows could show is dropped to make room.
    for (uint32_t number = 0; number < NAME_COUNT; number += 1) {
        int32_t size = number == 0 ? 0 : snprintf(name, sizeof(name), "directory/with/a/prefix/%u", number);
        side_panel_path_set_remove(set, {(const uint8_t *)name, (uint64_t)size});
    }
    CHECK(set->path_count == 0);
    uint64_t start = thread_nanoseconds();
    for (uint32_t number = 0; number < SIDE_PANEL_TOGGLED_PATH_LIMIT; number += 1) {
        int32_t size = snprintf(name, sizeof(name), "gone/%u", number);
        CHECK(side_panel_path_set_insert(set, {(const uint8_t *)name, (uint64_t)size}));
    }
    printf("path set: %u inserts in %.2f ms\n", SIDE_PANEL_TOGGLED_PATH_LIMIT, thread_seconds_since(start) * 1e3);
    CHECK(set->path_count == SIDE_PANEL_TOGGLED_PATH_LIMIT);
    CHECK(!side_panel_path_set_insert(set, string_literal("one more")));
    CHECK(set->path_count == SIDE_PANEL_TOGGLED_PATH_LIMIT && side_panel_path_set_contains(set, string_literal("gone/0")));
    // Rows derived twice without using a path: it is one of a directory that is gone or lies in a
    // collapsed one, and gives way when room is needed.
    run_until_rows_are_current(nullptr);
    CHECK(side_panel_path_set_remove(set, string_literal("gone/1")));
    run_until_rows_are_current(nullptr);
    CHECK(side_panel_path_set_insert(set, string_literal("one more")));
    CHECK(set->path_count == SIDE_PANEL_TOGGLED_PATH_LIMIT && side_panel_path_set_contains(set, string_literal("gone/0")));
    start = thread_nanoseconds();
    CHECK(side_panel_path_set_insert(set, string_literal("another")));
    printf("path set: insert that drops %u unused paths in %.2f ms\n", SIDE_PANEL_TOGGLED_PATH_LIMIT - 1,
           thread_seconds_since(start) * 1e3);
    CHECK(set->path_count == 2 && !side_panel_path_set_contains(set, string_literal("gone/0")));
    CHECK(side_panel_path_set_contains(set, string_literal("one more")));
    CHECK(side_panel_path_set_remove(set, string_literal("another")));

    // The text limit, with paths of the largest size; a longer path is refused whatever the room.
    static uint8_t long_path[PROJECT_FILE_PATH_SIZE_LIMIT + 1];
    memset(long_path, 'p', sizeof(long_path));
    CHECK(!side_panel_path_set_insert(set, {long_path, PROJECT_FILE_PATH_SIZE_LIMIT + 1}));
    uint32_t long_count = 0;
    while (long_count < SIDE_PANEL_TOGGLED_PATH_LIMIT) {
        memcpy(long_path, &long_count, sizeof(long_count));
        if (!side_panel_path_set_insert(set, {long_path, PROJECT_FILE_PATH_SIZE_LIMIT})) break;
        long_count += 1;
    }
    CHECK(long_count == (SIDE_PANEL_TOGGLED_TEXT_SIZE_LIMIT - 8) / PROJECT_FILE_PATH_SIZE_LIMIT);
    CHECK(set->path_count == long_count + 1 && side_panel_path_set_contains(set, string_literal("one more")));
    CHECK(side_panel_path_set_insert(set, string_literal("short")) && set->path_count == long_count + 2);
    // A full set refuses at once: a hundred thousand inserts that fail, as a session file with
    // that many lines makes them, do not each pack the set.
    start = thread_nanoseconds();
    for (uint32_t number = 0; number < 100000; number += 1) {
        memcpy(long_path, &number, sizeof(number));
        long_path[5] = 'q';
        CHECK(!side_panel_path_set_insert(set, {long_path, PROJECT_FILE_PATH_SIZE_LIMIT}));
    }
    double refused_milliseconds = thread_seconds_since(start) * 1e3;
    printf("path set: 100000 refused inserts in %.2f ms\n", refused_milliseconds);
    CHECK(refused_milliseconds < 5000.0 && set->path_count == long_count + 2);
    app_end();
}

// The largest index there is, every directory expanded, scrolled to its end: rows arrive within
// the budget of each frame, the frames in between show the rows of before, and at the end the
// last entry is drawn where the last row belongs.
static void test_million_entries() {
    begin_made_project("million", 900, 1200, 1.0f);
    constexpr uint32_t TOP_COUNT = 1024;
    constexpr uint32_t MIDDLE_COUNT = 31;
    constexpr uint32_t FILE_COUNT = 31;
    constexpr uint32_t ENTRY_COUNT = 1 + TOP_COUNT * (1 + MIDDLE_COUNT * (1 + FILE_COUNT));
    static_assert(ENTRY_COUNT > 1000000 && ENTRY_COUNT <= PROJECT_FILE_ENTRY_LIMIT);
    MadeIndex made;
    made_index_begin(&made, ENTRY_COUNT, (uint64_t)ENTRY_COUNT * 10);
    made_index_add_tree(&made, TOP_COUNT, MIDDLE_COUNT, FILE_COUNT);
    CHECK(made.index.entry_count == ENTRY_COUNT);
    made_index_install(&made);
    FrameTimes collapsed = run_until_rows_are_current(nullptr);
    CHECK(panel_row_count() == TOP_COUNT && collapsed.longest_milliseconds < FRAME_MILLISECOND_LIMIT);

    uint64_t start = thread_nanoseconds();
    expand_all_directories();
    double insert_milliseconds = thread_seconds_since(start) * 1e3;
    PlatformEvent show_files = key_event(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    uint64_t step_count = panel()->derive_step_count;
    // While the rows are derived the panel shows the ones it has.
    double first_milliseconds = frame_milliseconds(&show_files);
    CHECK(side_panel_is_deriving(&app, app.active_project_index) && panel_row_count() == TOP_COUNT);
    CHECK(row_has_text(0, 0, string_literal("top0000"), FontStyle::Regular, ThemeColor::Text));
    FrameTimes expanded = run_until_rows_are_current(nullptr);
    // No step did more than its budget, and none much less.
    uint64_t cost = ENTRY_COUNT + (uint64_t)TOP_COUNT * (1 + MIDDLE_COUNT) * (SIDE_PANEL_DIRECTORY_COST - 1);
    uint64_t expected_step_count = (cost + SIDE_PANEL_ROW_BUDGET - 1) / SIDE_PANEL_ROW_BUDGET;
    CHECK(panel()->derive_step_count - step_count == expected_step_count && expected_step_count > 4);
    CHECK(rows_are_all_entries() && panel_row_count() == ENTRY_COUNT - 1);
    CHECK(first_milliseconds < FRAME_MILLISECOND_LIMIT && expanded.longest_milliseconds < FRAME_MILLISECOND_LIMIT);
    printf("million entries: %u directories inserted in %.2f ms; %u rows after %u frames, %.2f ms in all, longest %.2f ms\n",
           TOP_COUNT * (1 + MIDDLE_COUNT), insert_milliseconds, panel_row_count(), expanded.frame_count + 1,
           expanded.total_milliseconds + first_milliseconds, maximum(expanded.longest_milliseconds, first_milliseconds));

    // To the end, by key and by a scroll far beyond it.
    PlatformEvent end = key_event(Key::End, 0);
    double end_milliseconds = frame_milliseconds(&end);
    double idle_milliseconds = frame_milliseconds(nullptr);
    uint32_t last_row = ENTRY_COUNT - 2;
    CHECK(files_tree()->selected_row == last_row && rows_are_current());
    CHECK(row_has_text(last_row, 2, string_literal("file30.cpp"), FontStyle::Regular, ThemeColor::Text));
    CHECK(row_has_text(last_row - FILE_COUNT, 1, string_literal("middle30"), FontStyle::Regular, ThemeColor::Text));
    ListView view = list_view(panel_row_count());
    double scroll_limit = (double)panel_row_count() * view.row_height - (double)view.list.height;
    CHECK(files_tree()->scroll_y == scroll_limit && view.rows.width < view.list.width);
    uint32_t rows_in_view = (uint32_t)(view.list.height / view.row_height);
    CHECK(list_glyph_count() <= (rows_in_view + 2) * view.cell_count);
    PlatformEvent scroll;
    scroll_event_set(&scroll, 1.0e9f);
    send_pointer(PlatformEventKind::PointerMove, scroll.x, scroll.y);
    double scroll_milliseconds = frame_milliseconds(&scroll);
    CHECK(files_tree()->scroll_y == 0.0 &&
          row_has_text(0, 0, string_literal("top0000"), FontStyle::Regular, ThemeColor::Text));
    scroll_event_set(&scroll, -1.0e9f);
    scroll_milliseconds = maximum(scroll_milliseconds, frame_milliseconds(&scroll));
    CHECK(files_tree()->scroll_y == scroll_limit);
    CHECK(row_has_text(last_row, 2, string_literal("file30.cpp"), FontStyle::Regular, ThemeColor::Text));
    // Positions this far down are still exact to the pixel: scrolled by one row, the row before
    // the last sits where the last one was.
    scroll_event_set(&scroll, view.row_height);
    frame_milliseconds(&scroll);
    CHECK(files_tree()->scroll_y == scroll_limit - (double)view.row_height);
    CHECK(row_has_text(last_row - 1, 2, string_literal("file29.cpp"), FontStyle::Regular, ThemeColor::Text));
    CHECK(end_milliseconds < FRAME_MILLISECOND_LIMIT && scroll_milliseconds < FRAME_MILLISECOND_LIMIT);
    printf("million entries: frame after End %.3f ms, after a scroll %.3f ms, with nothing changed %.3f ms\n",
           end_milliseconds, scroll_milliseconds, idle_milliseconds);

    // Collapsing the directory before the last: the rows are derived again from the first one, and
    // the selected row is found again by its path.
    press_key(Key::Up, 0);
    for (uint32_t step = 0; step < FILE_COUNT; step += 1) press_key(Key::Up, 0);
    CHECK(files_tree()->selected_row == last_row - FILE_COUNT - 1);
    press_key(Key::Left, 0);
    CHECK(files_tree()->selected_row == last_row - FILE_COUNT - 1 - FILE_COUNT);
    PlatformEvent left = key_event(Key::Left, 0);
    FrameTimes collapse = run_until_rows_are_current(&left);
    CHECK(panel_row_count() == ENTRY_COUNT - 1 - FILE_COUNT && collapse.longest_milliseconds < FRAME_MILLISECOND_LIMIT);
    CHECK(files_tree()->selected_row == last_row - FILE_COUNT - 1 - FILE_COUNT);
    frame_milliseconds(nullptr);
    CHECK(row_has_text(files_tree()->selected_row, 1, string_literal("middle29"), FontStyle::Regular, ThemeColor::Text));
    printf("million entries: one directory collapsed in %u frames, %.2f ms in all, longest %.2f ms\n", collapse.frame_count,
           collapse.total_milliseconds, collapse.longest_milliseconds);
    app_end();
}

// One directory of 200 thousand files, expanded and collapsed again and again.
static void test_wide_directory() {
    begin_made_project("wide", 900, 1200, 1.0f);
    constexpr uint32_t FILE_COUNT = 200000;
    MadeIndex made;
    made_index_begin(&made, FILE_COUNT + 8, (uint64_t)FILE_COUNT * 16 + 64);
    made_index_add(&made, 0, string_literal("before"), ProjectFileKind::File);
    uint32_t wide = made_index_add(&made, 0, string_literal("wide"), ProjectFileKind::Directory);
    char name[32];
    for (uint32_t file = 0; file < FILE_COUNT; file += 1) {
        int32_t size = snprintf(name, sizeof(name), "file%06u.txt", file);
        made_index_add(&made, wide, {(const uint8_t *)name, (uint64_t)size}, ProjectFileKind::File);
    }
    made_index_add(&made, 0, string_literal("zz-after"), ProjectFileKind::File);
    made_index_install(&made);
    run_until_rows_are_current(nullptr);
    CHECK(panel_row_count() == 3);
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    press_key(Key::Down, 0);
    CHECK(files_tree()->selected_row == 1);
    FrameTimes expand = {};
    FrameTimes collapse = {};
    for (uint32_t round = 0; round < 10; round += 1) {
        PlatformEvent toggle = key_event(round % 2 == 0 ? Key::Right : Key::Return, 0);
        FrameTimes times = run_until_rows_are_current(&toggle);
        CHECK(panel_row_count() == FILE_COUNT + 3 && files_tree()->selected_row == 1);
        expand.frame_count = maximum(expand.frame_count, times.frame_count);
        expand.total_milliseconds = maximum(expand.total_milliseconds, times.total_milliseconds);
        expand.longest_milliseconds = maximum(expand.longest_milliseconds, times.longest_milliseconds);
        // The end of the directory and what follows it.
        if (round == 0) {
            press_key(Key::End, 0);
            CHECK(files_tree()->selected_row == FILE_COUNT + 2);
            CHECK(row_has_text(FILE_COUNT + 2, 0, string_literal("zz-after"), FontStyle::Regular, ThemeColor::Text));
            CHECK(row_has_text(FILE_COUNT + 1, 1, string_literal("file199999.txt"), FontStyle::Regular, ThemeColor::Text));
            // Left on a file deep inside goes to its directory, 200 thousand rows up, and shows it.
            press_key(Key::Up, 0);
            press_key(Key::Left, 0);
            CHECK(files_tree()->selected_row == 1 && files_tree()->scroll_y == (double)app.ui.metrics.row_height);
        }
        toggle = key_event(round % 2 == 0 ? Key::Left : Key::Return, 0);
        times = run_until_rows_are_current(&toggle);
        CHECK(panel_row_count() == 3 && files_tree()->selected_row == 1 && files_tree()->scroll_y == 0.0);
        collapse.frame_count = maximum(collapse.frame_count, times.frame_count);
        collapse.total_milliseconds = maximum(collapse.total_milliseconds, times.total_milliseconds);
        collapse.longest_milliseconds = maximum(collapse.longest_milliseconds, times.longest_milliseconds);
        frame_milliseconds(nullptr);
        CHECK(row_has_text(2, 0, string_literal("zz-after"), FontStyle::Regular, ThemeColor::Text));
    }
    CHECK(expand.longest_milliseconds < FRAME_MILLISECOND_LIMIT && collapse.longest_milliseconds < FRAME_MILLISECOND_LIMIT);
    // Collapsed, the directory is one entry of the walk however much lies below it.
    CHECK(expand.frame_count <= 2 && collapse.frame_count == 1);
    printf(
        "directory of %u files: expanded in at most %u frames, %.2f ms, longest frame %.2f ms; collapsed in %u, %.2f ms\n",
        FILE_COUNT, expand.frame_count, expand.total_milliseconds, expand.longest_milliseconds, collapse.frame_count,
        collapse.total_milliseconds);
    CHECK(files_tree()->toggled.path_count == 0);
    app_end();
}

// A chain of directories a thousand deep on disk. The index ends at PROJECT_FILE_DEPTH_LIMIT and
// says so; the panel shows every level it has, the deepest with "more entries not shown" below
// it. Indentation stops growing where the name would get too little room: from there on all rows
// start at the same cell, and the path in the status line tells where the pointer is.
static void test_deep_chain() {
    project_directory = join(files.directory, "deep");
    CHECK(mkdir(test_c_string(project_directory), 0755) == 0);
    int32_t start_directory = open(".", O_RDONLY);
    CHECK(start_directory >= 0 && chdir(test_c_string(project_directory)) == 0);
    for (uint32_t depth = 0; depth < 1000; depth += 1) CHECK(mkdir("d", 0755) == 0 && chdir("d") == 0);
    CHECK(fchdir(start_directory) == 0 && close(start_directory) == 0);
    app_begin(900, 1200, 1.0f, &project_directory, 1);
    model_reset();
    const ProjectFileIndex *index = files_index();
    CHECK(index->entry_count == PROJECT_FILE_DEPTH_LIMIT + 1 && index->is_truncated);
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    uint8_t path[PROJECT_FILE_PATH_SIZE_LIMIT];
    double longest_milliseconds = 0.0;
    for (uint32_t depth = 0; depth < PROJECT_FILE_DEPTH_LIMIT; depth += 1) {
        memset(path + 2 * depth, 'd', 1);
        if (depth > 0) path[2 * depth - 1] = '/';
        model_expand({path, 2 * depth + 1});
        PlatformEvent right = key_event(Key::Right, 0);
        longest_milliseconds = maximum(longest_milliseconds, run_until_rows_are_current(&right).longest_milliseconds);
        right = key_event(Key::Right, 0);
        longest_milliseconds = maximum(longest_milliseconds, frame_milliseconds(&right));
        CHECK(files_tree()->selected_row == depth + 1);
    }
    CHECK(panel_equals_model() && model.row_count == PROJECT_FILE_DEPTH_LIMIT + 2);
    const ModelRow *deepest = &model.rows[PROJECT_FILE_DEPTH_LIMIT - 1];
    const ModelRow *below = &model.rows[PROJECT_FILE_DEPTH_LIMIT];
    CHECK(deepest->is_expanded && deepest->depth == PROJECT_FILE_DEPTH_LIMIT - 1);
    CHECK(below->kind == SidePanelRowKind::MoreEntries && below->depth == PROJECT_FILE_DEPTH_LIMIT);
    CHECK(model.rows[PROJECT_FILE_DEPTH_LIMIT + 1].kind == SidePanelRowKind::MoreEntries);
    CHECK(files_tree()->selected_row == PROJECT_FILE_DEPTH_LIMIT);
    // The rows in view are all deeper than the indentation goes: their names start at one cell.
    ListView view = list_view(model.row_count);
    uint32_t indent_limit = view.cell_count / 2;
    CHECK(row_indent(&view, 30) == indent_limit && row_indent(&view, PROJECT_FILE_DEPTH_LIMIT) == indent_limit);
    CHECK(indent_limit < 30 * SIDE_PANEL_INDENT_CELL_COUNT && view.cell_count - indent_limit - 2 < 22);
    CHECK(row_has_text(PROJECT_FILE_DEPTH_LIMIT - 1, PROJECT_FILE_DEPTH_LIMIT - 1, string_literal("d"), FontStyle::Regular,
                       ThemeColor::Text));
    // What stands below it has the cells of a name at this depth, and is cut like one.
    uint8_t cut_text[32] = "more entries not shown";
    uint32_t cut_size = view.cell_count - indent_limit - 3;
    memcpy(cut_text + cut_size, "\xE2\x80\xA6", 3);
    CHECK(row_has_text(PROJECT_FILE_DEPTH_LIMIT, PROJECT_FILE_DEPTH_LIMIT, {cut_text, cut_size + 3}, FontStyle::Italic,
                       ThemeColor::TextDim));
    // The status line has the whole path of the deepest directory, which ends in a slash as that of every directory.
    float x = view.rows.x + view.rows.width / 2.0f;
    send_pointer(PlatformEventKind::PointerMove, x, row_y(&view, PROJECT_FILE_DEPTH_LIMIT - 1) + view.row_height / 2.0f);
    run_idle();
    String hover_message = status_line_message(&app);
    CHECK(hover_message.size == 2 * PROJECT_FILE_DEPTH_LIMIT && hover_message.data[hover_message.size - 1] == '/' &&
          string_equals(string_slice(hover_message, 0, hover_message.size - 1), {path, 2 * PROJECT_FILE_DEPTH_LIMIT - 1}));
    save_frame("side_panel_deep_chain");
    // Up the chain again by Left, which goes from each directory to the one it lies in.
    press_key(Key::Up, 0);
    for (uint32_t depth = PROJECT_FILE_DEPTH_LIMIT; depth > 1; depth -= 1) {
        PlatformEvent left = key_event(Key::Left, 0);
        longest_milliseconds = maximum(longest_milliseconds, run_until_rows_are_current(&left).longest_milliseconds);
        model_collapse({path, 2 * depth - 1});
        left = key_event(Key::Left, 0);
        longest_milliseconds = maximum(longest_milliseconds, frame_milliseconds(&left));
        CHECK(files_tree()->selected_row == depth - 2);
    }
    CHECK(panel_equals_model() && model.row_count == 3 && longest_milliseconds < FRAME_MILLISECOND_LIMIT);
    printf("chain of directories: %u levels expanded and collapsed by keys, longest frame %.3f ms\n",
           PROJECT_FILE_DEPTH_LIMIT, longest_milliseconds);
    app_end();
}

// An index that is not what its contract says: entries deeper than the limit, depths that jump,
// ranges that end before they begin. The panel shows the rows up to the first entry it cannot
// place and says that rows are missing, once for as long as that lasts.
static void test_broken_index() {
    begin_made_project("broken", 900, 600, 1.0f);
    MadeIndex made;
    made_index_begin(&made, 512, 4096);
    uint32_t parent = 0;
    for (uint32_t depth = 0; depth < 200; depth += 1) {
        parent = made_index_add(&made, parent, string_literal("d"), ProjectFileKind::Directory);
    }
    uint8_t path[PROJECT_FILE_PATH_SIZE_LIMIT];
    made_index_install(&made);
    for (uint32_t depth = 0; depth < 200; depth += 1) {
        path[2 * depth] = 'd';
        if (depth > 0) path[2 * depth - 1] = '/';
        CHECK(side_panel_path_set_insert(&files_tree()->toggled, {path, 2 * depth + 1}));
    }
    run_until_rows_are_current(nullptr);
    frame_milliseconds(nullptr);
    // Deeper than the panel goes, a directory has "more entries not shown" below it.
    uint32_t row_count = 0;
    const SidePanelRow *rows = side_panel_rows(&app, app.active_project_index, SidePanelTreeKind::Files, &row_count);
    CHECK(row_count == SIDE_PANEL_DEPTH_LIMIT + 1 && rows[row_count - 1].kind == SidePanelRowKind::MoreEntries);
    CHECK(rows[row_count - 2].is_expanded && rows[row_count - 2].depth == SIDE_PANEL_DEPTH_LIMIT - 1);
    CHECK(string_equals(status_line_message(&app), {}));

    made_index_begin(&made, 16, 256);
    made_index_add(&made, 0, string_literal("a"), ProjectFileKind::File);
    uint32_t jump = made_index_add(&made, 0, string_literal("jump"), ProjectFileKind::File);
    made_index_add(&made, 0, string_literal("z"), ProjectFileKind::File);
    made.entries[jump].depth = 9;
    made_index_install(&made);
    run_until_rows_are_current(nullptr);
    CHECK(panel_row_count() == 1 && message_starts_with("the side panel does not show all files"));
    status_line_dismiss_problem(&app);

    // Still cut: not said again.
    made_index_begin(&made, 16, 256);
    made_index_add(&made, 0, string_literal("a"), ProjectFileKind::File);
    uint32_t backwards = made_index_add(&made, 0, string_literal("backwards"), ProjectFileKind::Directory);
    made_index_add(&made, 0, string_literal("z"), ProjectFileKind::File);
    ProjectFileEntry *entries = made.entries;
    made_index_install(&made);
    entries[backwards].end_index = 1;
    run_until_rows_are_current(nullptr);
    frame_milliseconds(nullptr);
    CHECK(panel_row_count() == 1 && string_equals(status_line_message(&app), {}));
    // Whole again, and cut again: said again.
    made_index_begin(&made, 16, 256);
    made_index_add(&made, 0, string_literal("a"), ProjectFileKind::File);
    made_index_install(&made);
    run_until_rows_are_current(nullptr);
    CHECK(panel_row_count() == 1 && string_equals(status_line_message(&app), {}));
    made_index_begin(&made, 16, 256);
    made_index_add(&made, 0, string_literal("a"), ProjectFileKind::File);
    made_index_add(&made, 0, string_literal("b"), ProjectFileKind::File);
    entries = made.entries;
    made_index_install(&made);
    entries[2].depth = 0;
    run_until_rows_are_current(nullptr);
    CHECK(panel_row_count() == 1 && message_starts_with("the side panel does not show all files"));
    app_end();
}

static String filled_name(uint8_t *buffer, uint64_t size, uint8_t first, uint8_t fill) {
    memset(buffer, fill, size);
    buffer[0] = first;
    return {buffer, size};
}

// Names no file system here gives but an index may hold: a kilobyte long, not UTF-8, with
// newlines and control bytes, and a path that is longer than a path may be.
static void test_names() {
    begin_made_project("names", 900, 900, 1.0f);
    static uint8_t buffers[4][1024];
    MadeIndex made;
    made_index_begin(&made, 64, 16384);
    uint32_t long_directory = made_index_add(&made, 0, filled_name(buffers[0], 1000, 'a', 'x'), ProjectFileKind::Directory);
    uint32_t inner_directory =
        made_index_add(&made, long_directory, filled_name(buffers[1], 1000, 'b', 'y'), ProjectFileKind::Directory);
    made_index_add(&made, inner_directory, filled_name(buffers[2], 46, 'c', 'z'), ProjectFileKind::File);
    made_index_add(&made, inner_directory, filled_name(buffers[3], 47, 'd', 'z'), ProjectFileKind::File);
    uint32_t too_long =
        made_index_add(&made, inner_directory, string_literal("e-directory-whose-path-is-too-long-by-far-zzzzzzzz"),
                       ProjectFileKind::Directory);
    made_index_add(&made, too_long, string_literal("inside"), ProjectFileKind::File);
    const uint8_t invalid_bytes[] = {'f', 0xFF, 0xFE, '-', 0xC3, '-', 0xE2, 0x82, '.', 't', 'x', 't'};
    made_index_add(&made, 0, {invalid_bytes, sizeof(invalid_bytes)}, ProjectFileKind::File);
    uint32_t odd_directory = made_index_add(&made, 0, string_literal("g\nnew\rline\ttab\x01"), ProjectFileKind::Directory);
    made_index_add(&made, odd_directory, string_literal("h % percent and space"), ProjectFileKind::File);
    static uint8_t wide_name[1023];
    for (uint32_t offset = 0; offset < sizeof(wide_name); offset += 3) memcpy(wide_name + offset, "\xE6\xBC\xA2", 3);
    made_index_add(&made, 0, {wide_name, sizeof(wide_name)}, ProjectFileKind::File);
    static uint8_t combining_name[1001];
    combining_name[0] = 'z';
    for (uint32_t offset = 1; offset < sizeof(combining_name); offset += 2) memcpy(combining_name + offset, "\xCC\x81", 2);
    made_index_add(&made, 0, {combining_name, sizeof(combining_name)}, ProjectFileKind::File);
    made_index_install(&made);
    run_until_rows_are_current(nullptr);
    CHECK(panel_row_count() == 5);

    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    press_key(Key::Right, 0);
    press_key(Key::Right, 0);
    press_key(Key::Right, 0);
    CHECK(panel_row_count() == 9 && files_tree()->selected_row == 1);
    // A directory whose path does not fit a path stays collapsed, and says why.
    press_key(Key::End, 0);
    press_key(Key::Home, 0);
    for (uint32_t step = 0; step < 4; step += 1) press_key(Key::Down, 0);
    CHECK(files_tree()->selected_row == 4);
    press_key(Key::Right, 0);
    CHECK(panel_row_count() == 9);
    CHECK(message_starts_with("cannot expand e-directory-whose-path-is-too-long-by-far-zzzzzzzz: its path is too long"));
    press_key(Key::Return, 0);
    CHECK(panel_row_count() == 9 && message_starts_with("cannot expand e-dir") && app.focus == Focus::SidePanel);
    // A file whose path just fits is given to the editor, which has no such file; one byte more
    // and it is not.
    press_key(Key::Up, 0);
    press_key(Key::Up, 0);
    press_key(Key::Return, 0);
    CHECK(message_starts_with("cannot open ") && app_active_tab(&app) == INVALID_INDEX);
    press_key(Key::Down, 0);
    press_key(Key::Return, 0);
    CHECK(message_starts_with("cannot open dzzzz") && app_active_tab(&app) == INVALID_INDEX);
    CHECK(string_ends_with(status_line_message(&app), string_literal(": its path is too long")));
    status_line_dismiss_problem(&app);

    // Drawn: every name is cut to the cells of its row, bytes that are no text as escapes.
    double longest_milliseconds = frame_milliseconds(nullptr);
    ListView view = list_view(panel_row_count());
    uint32_t name_cell_count = view.cell_count - 2;
    CHECK(list_glyph_count() <= 9 * view.cell_count);
    static uint8_t expected[1024];
    memset(expected, 'x', sizeof(expected));
    expected[0] = 'a';
    memcpy(expected + name_cell_count - 1, "\xE2\x80\xA6", 3);
    CHECK(row_has_text(0, 0, {expected, name_cell_count + 2}, FontStyle::Regular, ThemeColor::Text));
    CHECK(row_has_text(5, 0, {invalid_bytes, sizeof(invalid_bytes)}, FontStyle::Regular, ThemeColor::Text));
    CHECK(row_has_text(6, 0, string_literal("g\nnew\rline\ttab\x01"), FontStyle::Regular, ThemeColor::Text));
    uint32_t wide_count = (name_cell_count - 1) / 2;
    memcpy(expected, wide_name, wide_count * 3);
    memcpy(expected + wide_count * 3, "\xE2\x80\xA6", 3);
    CHECK(row_has_text(7, 0, {expected, wide_count * 3 + 3}, FontStyle::Regular, ThemeColor::Text));
    // The pointer over each row: the status line takes any path.
    for (uint32_t row = 0; row < 9; row += 1) {
        float x = view.rows.x + view.rows.width / 2.0f;
        PlatformEvent move = {};
        move.kind = PlatformEventKind::PointerMove;
        move.x = x;
        move.y = row_y(&view, row) + view.row_height / 2.0f;
        longest_milliseconds = maximum(longest_milliseconds, frame_milliseconds(&move));
        longest_milliseconds = maximum(longest_milliseconds, frame_milliseconds(nullptr));
        // The two rows whose paths are too long have none to show.
        CHECK((status_line_message(&app).size > 0) == (row != 3 && row != 4));
    }
    // A press on one of the two reaches that one and not the other, although neither has a path.
    press_row(4);
    CHECK(files_tree()->selected_row == 4 && message_starts_with("cannot expand e-dir"));
    press_row(3);
    CHECK(files_tree()->selected_row == 3 && message_starts_with("cannot open dzzzz"));
    status_line_dismiss_problem(&app);
    run_idle();
    save_frame("side_panel_names");
    CHECK(longest_milliseconds < FRAME_MILLISECOND_LIMIT);
    printf("names of a kilobyte, not UTF-8, with newlines: longest frame %.3f ms\n", longest_milliseconds);

    // The directory with the newline expanded, written to the session and read back.
    press_key(Key::Home, 0);
    for (uint32_t step = 0; step < 6; step += 1) press_key(Key::Down, 0);
    press_key(Key::Right, 0);
    CHECK(panel_row_count() == 10);
    static uint8_t session_bytes[SESSION_PART_TEXT_SIZE_LIMIT];
    StringBuilder session = {session_bytes, 0, sizeof(session_bytes), false};
    side_panel_append_session_text(&app, app.active_project_index, &session);
    CHECK(!session.is_truncated);
    String text = string_builder_string(&session);
    uint32_t line_count = 0;
    for (uint64_t offset = 0; offset < text.size; offset += 1) {
        CHECK(text.data[offset] == '\n' || (text.data[offset] >= 0x20 && text.data[offset] < 0x7F));
        line_count += text.data[offset] == '\n' ? 1 : 0;
    }
    // All three expanded directories are forgotten, and come back from the text.
    uint8_t path[PROJECT_FILE_PATH_SIZE_LIMIT];
    uint64_t path_size = 0;
    CHECK(side_panel_row_path(&app, app.active_project_index, SidePanelTreeKind::Files, 1, path, sizeof(path), &path_size));
    CHECK(path_size == 2001 && side_panel_path_set_remove(&files_tree()->toggled, {path, path_size}));
    CHECK(side_panel_path_set_remove(&files_tree()->toggled, {path, 1000}));
    CHECK(side_panel_path_set_remove(&files_tree()->toggled, string_literal("g\nnew\rline\ttab\x01")));
    run_until_rows_are_current(nullptr);
    CHECK(panel_row_count() == 5);
    side_panel_restore_session_text(&app, app.active_project_index, text);
    run_until_rows_are_current(nullptr);
    CHECK(line_count == 4 && panel_row_count() == 10 && files_tree()->selected_row == 6);
    app_end();
}

// A hundred thousand directories at the bottom of a chain whose path is as long as a path may be:
// each one is looked up by two kilobytes of path, so a frame takes fewer of them.
static void test_long_paths() {
    begin_made_project("long-paths", 900, 900, 1.0f);
    constexpr uint32_t CHAIN_COUNT = 100;
    constexpr uint32_t BOTTOM_COUNT = 100000;
    MadeIndex made;
    made_index_begin(&made, CHAIN_COUNT + BOTTOM_COUNT + 8, (uint64_t)CHAIN_COUNT * 20 + (uint64_t)BOTTOM_COUNT * 8 + 64);
    uint32_t parent = 0;
    for (uint32_t depth = 0; depth < CHAIN_COUNT; depth += 1) {
        parent = made_index_add(&made, parent, string_literal("a-directory-name-19"), ProjectFileKind::Directory);
    }
    char name[16];
    for (uint32_t number = 0; number < BOTTOM_COUNT; number += 1) {
        int32_t size = snprintf(name, sizeof(name), "b%06u", number);
        made_index_add(&made, parent, {(const uint8_t *)name, (uint64_t)size}, ProjectFileKind::Directory);
    }
    made_index_install(&made);
    static uint8_t chain_path[PROJECT_FILE_PATH_SIZE_LIMIT];
    for (uint32_t depth = 0; depth < CHAIN_COUNT; depth += 1) {
        memcpy(chain_path + 20 * depth, "a-directory-name-19/", 20);
        CHECK(side_panel_path_set_insert(&files_tree()->toggled, {chain_path, 20 * depth + 19}));
    }
    uint64_t step_count = panel()->derive_step_count;
    FrameTimes times = run_until_rows_are_current(nullptr);
    uint64_t steps = panel()->derive_step_count - step_count;
    CHECK(panel_row_count() == CHAIN_COUNT + BOTTOM_COUNT);
    uint64_t path_size = (uint64_t)CHAIN_COUNT * 20 + 7;
    CHECK(path_size <= PROJECT_FILE_PATH_SIZE_LIMIT && path_size > PROJECT_FILE_PATH_SIZE_LIMIT - 64);
    uint64_t directory_cost = SIDE_PANEL_DIRECTORY_COST + path_size / SIDE_PANEL_PATH_BYTES_PER_ENTRY;
    uint64_t least_step_count = (uint64_t)BOTTOM_COUNT * directory_cost / SIDE_PANEL_ROW_BUDGET;
    CHECK(steps >= least_step_count && steps <= least_step_count + 2 && least_step_count > 10);
    CHECK(times.longest_milliseconds < FRAME_MILLISECOND_LIMIT);
    printf("%u directories with paths of %llu bytes: rows after %llu frames, %.2f ms in all, longest %.3f ms\n",
           BOTTOM_COUNT, (unsigned long long)path_size, (unsigned long long)steps, times.total_milliseconds,
           times.longest_milliseconds);
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    press_key(Key::End, 0);
    uint32_t last_row = panel_row_count() - 1;
    CHECK(row_has_text(last_row, CHAIN_COUNT, string_literal("b099999"), FontStyle::Regular, ThemeColor::Text));
    // Expanding the last one is one more path of the largest size in the set.
    PlatformEvent right = key_event(Key::Right, 0);
    run_until_rows_are_current(&right);
    CHECK(panel_row_count() == CHAIN_COUNT + BOTTOM_COUNT && files_tree()->toggled.path_count == CHAIN_COUNT + 1);
    app_end();
}

// The index is replaced in every frame while the user scrolls and moves the selected row: the
// panel goes on drawing rows of an index it holds, takes a newer one whenever its rows are
// complete, holds no more than two indexes, and keeps the place.
static void test_index_replaced_every_frame() {
    begin_made_project("replaced", 900, 1200, 1.0f);
    // A smaller budget instead of a larger tree: rows take five frames, as those of a million
    // entries do, and the test makes its 300 indexes in an eighth of the time.
    panel()->row_budget = SIDE_PANEL_ROW_BUDGET / 8;
    constexpr uint32_t TOP_COUNT = 128;
    constexpr uint32_t MIDDLE_COUNT = 31;
    constexpr uint32_t FILE_COUNT = 31;
    constexpr uint32_t ENTRY_COUNT = 1 + TOP_COUNT * (1 + MIDDLE_COUNT * (1 + FILE_COUNT));
    constexpr uint32_t FRAME_COUNT = 300;
    constexpr uint32_t SCROLL_FRAME_COUNT = 200;
    MadeIndex made;
    made_index_begin(&made, ENTRY_COUNT, (uint64_t)ENTRY_COUNT * 10);
    made_index_add_tree(&made, TOP_COUNT, MIDDLE_COUNT, FILE_COUNT);
    made_index_install(&made);
    expand_all_directories();
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    run_until_rows_are_current(nullptr);
    CHECK(rows_are_all_entries());
    uint32_t holder_count = pool_holder_count();
    CHECK(holder_count == 2);

    double row_height = (double)app.ui.metrics.row_height;
    double longest_milliseconds = 0.0;
    double install_milliseconds = 0.0;
    uint64_t shown_generation = files_tree()->shown_generation;
    uint32_t handover_count = 0;
    uint32_t longest_wait = 0;
    uint32_t wait = 0;
    uint32_t longest_used_count = 0;
    double scroll_y = files_tree()->scroll_y;
    uint8_t path[PROJECT_FILE_PATH_SIZE_LIMIT];
    for (uint32_t frame = 0; frame < FRAME_COUNT; frame += 1) {
        // Every index has one more file in front, so every row is one further down than before.
        uint64_t start = thread_nanoseconds();
        made_index_begin(&made, ENTRY_COUNT + FRAME_COUNT, (uint64_t)(ENTRY_COUNT + FRAME_COUNT) * 10);
        for (uint32_t file = 0; file <= frame; file += 1) {
            uint8_t name[16];
            made_index_add(&made, 0, numbered_name(name, "a", file, 4, ""), ProjectFileKind::File);
        }
        made_index_add_tree(&made, TOP_COUNT, MIDDLE_COUNT, FILE_COUNT);
        made_index_install(&made);
        install_milliseconds = maximum(install_milliseconds, thread_seconds_since(start) * 1e3);

        // Two hundred frames of scrolling, then a hundred of moving the selected row.
        PlatformEvent event;
        if (frame >= SCROLL_FRAME_COUNT) {
            event = key_event(Key::Down, 0);
        } else {
            scroll_event_set(&event, -3.0f * (float)row_height);
            if (frame == 0) send_pointer(PlatformEventKind::PointerMove, event.x, event.y);
        }
        longest_milliseconds = maximum(longest_milliseconds, frame_milliseconds(&event));
        if (frame == SCROLL_FRAME_COUNT - 1) {
            // Scrolled 200 times by three rows, and carried along by the files that arrived in front.
            run_until_rows_are_current(nullptr);
            CHECK(files_tree()->scroll_y == (3.0 + 1.0) * (double)SCROLL_FRAME_COUNT * row_height);
        }

        const SidePanelTree *tree = files_tree();
        wait += 1;
        if (tree->shown_generation != shown_generation) {
            CHECK(tree->shown_generation > shown_generation);
            shown_generation = tree->shown_generation;
            handover_count += 1;
            longest_wait = maximum(longest_wait, wait);
            wait = 0;
        }
        // The panel holds the index of its rows and the one it derives from; besides them the pool
        // has the index in use and those that a job is destroying.
        uint32_t used_count = 0;
        for (uint32_t slot = 0; slot < PROJECT_FILE_INDEX_LIMIT; slot += 1) {
            used_count += app.project_file_indexes.holder_counts[slot] > 0 ? 1 : 0;
        }
        longest_used_count = maximum(longest_used_count, used_count);
        CHECK(tree->shown_index != nullptr && tree->shown_index->generation == tree->shown_generation);
        // The shown rows are rows of the index the panel holds, and the selected row is one of them.
        uint32_t row_count = panel_row_count();
        CHECK(row_count == tree->shown_index->entry_count - 1 && tree->selected_row < row_count);
        uint64_t size = 0;
        CHECK(side_panel_row_path(&app, app.active_project_index, SidePanelTreeKind::Files, tree->selected_row, path,
                                  sizeof(path), &size));
        CHECK(tree->scroll_y >= scroll_y || frame >= SCROLL_FRAME_COUNT);
        scroll_y = tree->scroll_y;
    }
    // The rows take five frames, so about every sixth index is shown; none of the frames waited
    // for rows.
    CHECK(handover_count >= FRAME_COUNT / 12 && longest_wait <= 12 && longest_milliseconds < FRAME_MILLISECOND_LIMIT);
    CHECK(longest_used_count <= 16);
    printf(
        "index of %u entries replaced in each of %u frames: rows of a newer index shown %u times, at most %u frames apart; "
        "longest frame %.2f ms (making the index took up to %.2f ms); at most %u indexes alive\n",
        ENTRY_COUNT, FRAME_COUNT, handover_count, longest_wait, longest_milliseconds, install_milliseconds,
        longest_used_count);
    run_until_rows_are_current(nullptr);
    app_run_until_idle(&app);
    CHECK(rows_are_all_entries() && pool_holder_count() == 2);
    // The selected row went down a hundred rows from the first directory, which is now 300 rows
    // down, and is in view.
    CHECK(files_tree()->selected_row == FRAME_COUNT + (FRAME_COUNT - SCROLL_FRAME_COUNT));
    frame_milliseconds(nullptr);
    ListView view = list_view(panel_row_count());
    CHECK(row_is_in_view(&view, files_tree()->selected_row));
    app_end();
}

// An index of `file_count` files in an expanded directory and `extra_count` files behind it.
static void install_changing_index(uint32_t file_count, uint32_t extra_count) {
    MadeIndex made;
    made_index_begin(&made, 2 + file_count + extra_count, (uint64_t)(2 + file_count + extra_count) * 16);
    uint32_t directory = made_index_add(&made, 0, string_literal("directory"), ProjectFileKind::Directory);
    uint8_t name[16];
    for (uint32_t file = 0; file < file_count; file += 1) {
        made_index_add(&made, directory, numbered_name(name, "file", file, 4, ".cpp"), ProjectFileKind::File);
    }
    for (uint32_t file = 0; file < extra_count; file += 1) {
        made_index_add(&made, 0, numbered_name(name, "made", file, 4, ".o"), ProjectFileKind::File);
    }
    made_index_install(&made);
}

// The index changes ten times a second for a minute, as it does while a build writes files into
// the project. The panel asks the session to write only when the text it keeps there is another
// one, so the write of what the user did is not pushed off until the index rests, and no write
// is prepared for rows that stand where they stood.
static void test_session_requests_while_index_changes() {
    begin_made_project("requests", 900, 600, 1.0f);
    constexpr uint32_t FILE_COUNT = 200;
    constexpr uint32_t CHANGE_COUNT = 600;
    constexpr uint64_t CHANGE_NANOSECONDS = 100000000;
    install_changing_index(FILE_COUNT, 0);
    CHECK(side_panel_path_set_insert(&files_tree()->toggled, string_literal("directory")));
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    for (uint32_t press = 0; press < 60; press += 1) press_key(Key::Down, 0);
    CHECK(files_tree()->selected_row == 60 && files_tree()->scroll_y > 0.0);
    double scroll_y = files_tree()->scroll_y;
    Session *session = &app.session;
    CHECK(session->is_created && session->is_write_requested);

    uint32_t request_count = 0;
    uint32_t write_count = 0;
    uint32_t handover_count = 0;
    uint64_t shown_generation = files_tree()->shown_generation;
    bool was_writing = false;
    for (uint32_t change = 1; change <= CHANGE_COUNT; change += 1) {
        // In the middle of the minute the selected file and the one at the top are removed.
        bool is_removal = change == CHANGE_COUNT / 2;
        if (is_removal) CHECK(!session->is_write_requested);
        install_changing_index(change >= CHANGE_COUNT / 2 ? 20 : FILE_COUNT, change);
        app.headless_time_nanoseconds += CHANGE_NANOSECONDS;
        bool was_requested = session->is_write_requested;
        for (uint32_t frame = 0; frame < 8; frame += 1) {
            app_run_frame(&app, nullptr, 0);
            bool is_writing = session->write_job_index != INVALID_INDEX;
            write_count += is_writing && !was_writing ? 1 : 0;
            was_writing = is_writing;
        }
        request_count += session->is_write_requested && !was_requested ? 1 : 0;
        handover_count += files_tree()->shown_generation != shown_generation ? 1 : 0;
        shown_generation = files_tree()->shown_generation;
        if (is_removal) CHECK(session->is_write_requested && files_tree()->selected_row == 60);
    }
    CHECK(handover_count == CHANGE_COUNT && panel_row_count() == 1 + 20 + CHANGE_COUNT);
    CHECK(files_tree()->scroll_y <= scroll_y);
    // The write of the user's keys and the write after the removal, each a second after its request.
    CHECK(request_count == 1 && write_count == 2 && !session->is_write_requested);
    printf("an index that changes %u times in a minute: %u handovers, %u requests to write the session, %u writes\n",
           CHANGE_COUNT, handover_count, request_count, write_count);
    app_end();
}

int main() {
    app_tests_begin();
    test_git_environment_set(files.user_directory);
    test_path_set_limits();
    test_million_entries();
    test_wide_directory();
    test_deep_chain();
    test_broken_index();
    test_names();
    test_long_paths();
    test_index_replaced_every_frame();
    test_session_requests_while_index_changes();
    test_files_end(&files);
    return test_finish("app_side_panel_limits");
}
