#include <math.h>
#include <sys/stat.h>

#include "test_app_side_panel_changes.h"

// The changes tree, and the colors of the files tree, at their limits and on lists of changed
// files made to hurt. The lists are ones the test makes and shows as a finished run of
// project_git does, since no test should have to change a hundred thousand files; the oracle is
// the naive model of test_app_side_panel_changes.h where it is fast enough, and the shape the
// list was made with elsewhere.
//
// The times are CPU times of the thread and are printed; the checks give room for a debug build
// under Guard Malloc and only keep a frame from growing by an order of magnitude unnoticed.

constexpr double FRAME_MILLISECOND_LIMIT = 500.0;

static const GitChangeKind KINDS[5] = {GitChangeKind::Added, GitChangeKind::Untracked, GitChangeKind::Modified,
                                       GitChangeKind::Removed, GitChangeKind::Conflicted};

static const SidePanelRow *changes_rows(uint32_t *row_count) {
    return side_panel_rows(&app, app.active_project_index, SidePanelTreeKind::Changes, row_count);
}

// The row of a path, found by asking every row for its path.
static uint32_t changes_row(String path) {
    uint32_t row_count = 0;
    changes_rows(&row_count);
    static uint8_t bytes[8192];
    for (uint32_t row_index = 0; row_index < row_count; row_index += 1) {
        uint64_t size = 0;
        bool has_path = side_panel_row_path(&app, app.active_project_index, SidePanelTreeKind::Changes, row_index, bytes,
                                            sizeof(bytes), &size);
        if (has_path && string_equals({bytes, size}, path)) return row_index;
    }
    return INVALID_INDEX;
}

static bool status_starts_with(const char *expected) {
    return string_starts_with(status_line_message(&app), string_from_c_string(expected));
}

static void drop_shown_list() {
    ProjectGit *git = &app.projects[app.active_project_index].git;
    ASSERT(git->changed_list_index != INVALID_INDEX && git->list_job_index == INVALID_INDEX);
    ProjectGitChangedList *list = &app.git_tables.changed_lists[git->changed_list_index];
    list->is_released = true;
    if (list->job_count == 0) {
        arena_destroy(&list->arena);
        *list = {};
    }
    git->changed_list_index = INVALID_INDEX;
    app.is_draw_needed = true;
}

// A list that is taken away while its rows are derived: the panel gives the list back and stops,
// it does not hold it until another list arrives.
static void test_list_dropped_while_deriving() {
    begin_made_changes("dropped", 1600, 800, 2.0f);
    drop_shown_list();
    run_idle();
    CHECK(list_says("listing changed files") && !side_panel_is_deriving(&app, app.active_project_index));
    MadeList made;
    made_list_begin(&made, 400, 400 * 16);
    for (uint32_t index = 0; index < 400; index += 1) {
        char path[16];
        snprintf(path, sizeof(path), "file-%04u.cpp", index);
        made_list_add(&made, string_from_c_string(path), GitChangeKind::Modified);
    }
    panel()->row_budget = 64;
    made_list_install(&made);
    app_run_frame(&app, nullptr, 0);
    CHECK(side_panel_is_deriving(&app, app.active_project_index) && made.list->job_count == 1);
    drop_shown_list();
    CHECK(made.list->is_used && made.list->is_released);
    for (uint32_t frame = 0; frame < 4; frame += 1) app_run_frame(&app, nullptr, 0);
    CHECK(!side_panel_is_deriving(&app, app.active_project_index) && !made.list->is_used);
    CHECK(list_says("listing changed files") && panel_row_count() == 0);
    panel()->row_budget = SIDE_PANEL_ROW_BUDGET;
    app_end();
}

// The lines that stand for no rows, the row of a list that was cut, and the note of a file that
// was not read.
static void test_states() {
    begin_made_changes("states", 1600, 800, 2.0f);
    app.side_panel_cell_count = 40;
    CHECK(changes_equal_model() && list_says("no changed files"));
    CHECK(button_has_label(changes_button_rectangle(), "Changes 0"));

    // The first list is not there yet.
    drop_shown_list();
    run_idle();
    CHECK(list_says("listing changed files") && button_has_label(changes_button_rectangle(), "Changes"));
    CHECK(button_has_label(base_button_rectangle(), "base: HEAD") && panel_row_count() == 0);
    press_key(Key::Down, 0);
    press_key(Key::Return, 0);
    press_key(Key::End, 0);
    CHECK(changes_tree()->selected_row == INVALID_INDEX && app.focus == Focus::SidePanel);
    // What the tree says of a repository that is looked for, cannot be read or has no base is
    // tested with repositories in those states (test_app_side_panel_repository.cpp, and below).

    MadeList made;
    made_list_begin(&made, 8, 256);
    made_list_add(&made, string_literal("a/one.cpp"), GitChangeKind::Modified, false, true);
    made_list_add(&made, string_literal("a/two.cpp"), GitChangeKind::Modified);
    made_list_add(&made, string_literal("b.cpp"), GitChangeKind::Removed);
    made.list->is_truncated = true;
    made_list_install(&made);
    model_read_made_list(&made);
    CHECK(changes_equal_model() && panel_row_count() == 5 && changes_tree()->selected_row == 0);
    CHECK(button_has_label(changes_button_rectangle(), "Changes 3"));
    uint32_t row_count = 0;
    const SidePanelRow *rows = changes_rows(&row_count);
    CHECK(rows[4].kind == SidePanelRowKind::MoreEntries && rows[4].depth == 0 && rows[4].parent_row == INVALID_INDEX);
    ListView view = list_view(5);
    const UiMetrics *metrics = &app.ui.metrics;
    float x = view.rows.x + floorf(metrics->cell_width / 2.0f) + 2.0f * metrics->cell_width;
    CHECK(has_text(x, row_y(&view, 4) + metrics->padding_y, string_literal("more changed files not shown"),
                   FontStyle::Italic, theme_color(ThemeColor::TextDim)));
    save_frame("side_panel_changes_cut_unverified");
    // The row that says so is selected like any other and does nothing.
    press_key(Key::End, 0);
    CHECK(changes_tree()->selected_row == 4);
    press_key(Key::Return, 0);
    press_key(Key::Right, 0);
    press_key(Key::Left, 0);
    press_row(4);
    CHECK(changes_tree()->selected_row == 4 && app.focus == Focus::SidePanel && panel_row_count() == 5);
    // It is found again in the next list that was cut, and the last row is taken when it is gone.
    made_list_begin(&made, 8, 256);
    made_list_add(&made, string_literal("a/one.cpp"), GitChangeKind::Modified, false, true);
    made_list_add(&made, string_literal("c.cpp"), GitChangeKind::Added);
    made_list_add(&made, string_literal("d.cpp"), GitChangeKind::Added);
    made.list->is_truncated = true;
    made_list_install(&made);
    model_read_made_list(&made);
    CHECK(changes_equal_model() && panel_row_count() == 5 && changes_tree()->selected_row == 4);
    made_list_begin(&made, 8, 256);
    made_list_add(&made, string_literal("a/one.cpp"), GitChangeKind::Modified, false, true);
    made_list_install(&made);
    model_read_made_list(&made);
    CHECK(changes_equal_model() && panel_row_count() == 2 && changes_tree()->selected_row == 1);

    // The pointer over a row says what the marker means.
    Rectangle list = list_rectangle();
    send_pointer(PlatformEventKind::PointerMove, list.x + list.width / 2.0f, row_y(&view, 1) + 2.0f);
    run_idle();
    CHECK(message_is("a/one.cpp: modified, unverified: it was touched but not read"));
    send_pointer(PlatformEventKind::PointerMove, list.x + list.width / 2.0f, row_y(&view, 0) + 2.0f);
    run_idle();
    CHECK(message_is("a/"));
    send_pointer(PlatformEventKind::PointerMove, list.x + list.width / 2.0f, row_y(&view, 3) + 2.0f);
    run_idle();
    CHECK(message_is(""));

    // A row of a list that has been replaced opens what the list shown now has at its path.
    made_list_begin(&made, 8, 256);
    made_list_add(&made, string_literal("README.md"), GitChangeKind::Modified);
    made_list_add(&made, string_literal("gone.cpp"), GitChangeKind::Modified);
    made_list_install(&made);
    model_read_made_list(&made);
    CHECK(changes_equal_model() && panel_row_count() == 2);
    made_list_begin(&made, 8, 256);
    made_list_add(&made, string_literal("A.md"), GitChangeKind::Removed);
    made_list_add(&made, string_literal("README.md"), GitChangeKind::Modified);
    made_list_install(&made);
    // No frame between the new list and the presses: the rows are still those of the list
    // before, in which README.md is the last one.
    PlatformEvent events[2] = {};
    events[0] = key_event(Key::End, 0);
    events[1] = key_event(Key::Return, 0);
    app_run_frame(&app, events, 2);
    CHECK(active_file_is("README.md") && app.focus == Focus::EditorArea);
    model_read_made_list(&made);
    CHECK(changes_equal_model() && panel_row_count() == 2 && used_changed_list_count() == 1);
    press_key(Key::K, MODIFIER_SHIFT | MODIFIER_COMMAND);
    made_list_begin(&made, 8, 256);
    made_list_add(&made, string_literal("A.md"), GitChangeKind::Removed);
    made_list_install(&made);
    events[0] = key_event(Key::End, 0);
    app_run_frame(&app, events, 2);
    CHECK(status_starts_with("README.md is not a changed file any more") && app.focus == Focus::SidePanel);
    CHECK(active_file_is("README.md"));
    model_read_made_list(&made);
    CHECK(changes_equal_model() && panel_row_count() == 1 && used_changed_list_count() == 1);
    app_end();

    // A repository that cannot be read, for real: one in a format this reader does not know.
    project_directory = test_path(&files, "unreadable");
    CHECK(mkdir(test_c_string(project_directory), 0755) == 0);
    make_file("a.txt", "a\n");
    run_in_project("git init -q -b main . && git add -A && git commit -q -m one && "
                   "git config core.repositoryformatversion 1 && git config extensions.refStorage reftable");
    app_begin(1000, 800, 2.0f, &project_directory, 1);
    press_key(Key::K, MODIFIER_SHIFT | MODIFIER_COMMAND);
    run_idle();
    CHECK(app.projects[app.active_project_index].git.repository_state == ProjectGitRepositoryState::Unreadable);
    CHECK(list_says("the repository cannot be read") && button_has_label(changes_button_rectangle(), "Changes"));
    CHECK(base_button_rectangle().height == 0.0f);
    app_end();
}

// "d<directory>/s<subdirectory>/f<file>.cpp", in the order of the list.
static void made_list_add_tree(MadeList *made, uint32_t directory_count, uint32_t subdirectory_count, uint32_t file_count,
                               uint32_t salt) {
    uint8_t path[64];
    for (uint32_t directory = 0; directory < directory_count; directory += 1) {
        uint64_t directory_size = numbered_name(path, "d", directory, 4, "/").size;
        for (uint32_t subdirectory = 0; subdirectory < subdirectory_count; subdirectory += 1) {
            uint64_t size = directory_size + numbered_name(path + directory_size, "s", subdirectory, 2, "/").size;
            for (uint32_t file = 0; file < file_count; file += 1) {
                uint64_t path_size = size + numbered_name(path + size, "f", file, 2, ".cpp").size;
                uint32_t number = (directory * subdirectory_count + subdirectory) * file_count + file + salt;
                GitChangeKind kind = KINDS[number % 5];
                made_list_add(made, {path, path_size}, kind, false, kind == GitChangeKind::Modified && number % 3 == 0);
            }
        }
    }
}

// A hundred thousand changed files: rows in steps within the budget, frames that do not grow with
// the list, and the keys and the scrollbar over all of it.
static void test_many_changed_files() {
    begin_made_changes("many", 900, 1300, 1.0f);
    constexpr uint32_t DIRECTORY_COUNT = 500;
    constexpr uint32_t SUBDIRECTORY_COUNT = 10;
    constexpr uint32_t FILE_COUNT = 20;
    constexpr uint32_t CHANGE_COUNT = DIRECTORY_COUNT * SUBDIRECTORY_COUNT * FILE_COUNT;
    constexpr uint32_t ROW_COUNT = CHANGE_COUNT + DIRECTORY_COUNT * (1 + SUBDIRECTORY_COUNT);
    MadeList made;
    uint64_t start = thread_nanoseconds();
    made_list_begin(&made, CHANGE_COUNT, (uint64_t)CHANGE_COUNT * 20);
    made_list_add_tree(&made, DIRECTORY_COUNT, SUBDIRECTORY_COUNT, FILE_COUNT, 0);
    double make_milliseconds = thread_seconds_since(start) * 1e3;
    made_list_install(&made);
    uint64_t step_count = panel()->derive_step_count;
    FrameTimes times = run_until_rows_are_current(nullptr);
    uint64_t steps = panel()->derive_step_count - step_count;
    CHECK(panel_row_count() == ROW_COUNT && times.longest_milliseconds < FRAME_MILLISECOND_LIMIT);
    // A changed file has its cost, and a directory what its row and the search for its end cost.
    uint64_t least_cost = (uint64_t)CHANGE_COUNT * SIDE_PANEL_CHANGED_FILE_COST +
                          (uint64_t)DIRECTORY_COUNT * (1 + SUBDIRECTORY_COUNT) * SIDE_PANEL_DIRECTORY_COST;
    CHECK(steps >= least_cost / SIDE_PANEL_ROW_BUDGET && steps <= 2 * least_cost / SIDE_PANEL_ROW_BUDGET + 2);
    model_read_made_list(&made);
    CHECK(changes_equal_model() && changes_model_row_count == ROW_COUNT);
    CHECK(button_has_label(changes_button_rectangle(), "Changes 100000"));
    printf("%u changed files (list made in %.2f ms): %u rows after %llu steps, %.2f ms in all, longest frame %.3f ms\n",
           CHANGE_COUNT, make_milliseconds, ROW_COUNT, (unsigned long long)steps, times.total_milliseconds,
           times.longest_milliseconds);

    PlatformEvent end = key_event(Key::End, 0);
    double end_milliseconds = frame_milliseconds(&end);
    double idle_milliseconds = frame_milliseconds(nullptr);
    CHECK(changes_tree()->selected_row == ROW_COUNT - 1 && drawn_changes_equal_model());
    PlatformEvent scroll;
    scroll_event_set(&scroll, 40000.0f * app.ui.metrics.row_height);
    double scroll_milliseconds = frame_milliseconds(&scroll);
    CHECK(drawn_changes_equal_model() && changes_tree()->scroll_y > 60000.0 * app.ui.metrics.row_height);
    CHECK(end_milliseconds < FRAME_MILLISECOND_LIMIT && scroll_milliseconds < FRAME_MILLISECOND_LIMIT);
    printf("%u changed files: frame after End %.3f ms, after a scroll %.3f ms, with nothing changed %.3f ms\n", CHANGE_COUNT,
           end_milliseconds, scroll_milliseconds, idle_milliseconds);

    // One directory collapsed: every row behind it moves, in steps.
    PlatformEvent home = key_event(Key::Home, 0);
    frame_milliseconds(&home);
    PlatformEvent left = key_event(Key::Left, 0);
    FrameTimes collapse = run_until_rows_are_current(&left);
    model_expand(string_literal("d0000"));
    CHECK(changes_equal_model() && changes_model_row_count == ROW_COUNT - SUBDIRECTORY_COUNT * (FILE_COUNT + 1));
    CHECK(collapse.longest_milliseconds < FRAME_MILLISECOND_LIMIT);
    // Expanded again with a sixteenth of the budget: the steps are what the costs say, a changed
    // file its own and a directory at least that of its row.
    panel()->row_budget = SIDE_PANEL_ROW_BUDGET / 16;
    PlatformEvent right = key_event(Key::Right, 0);
    step_count = panel()->derive_step_count;
    FrameTimes expand = run_until_rows_are_current(&right);
    steps = panel()->derive_step_count - step_count;
    model_collapse(string_literal("d0000"));
    CHECK(changes_equal_model() && changes_model_row_count == ROW_COUNT);
    CHECK(steps >= 16 * least_cost / SIDE_PANEL_ROW_BUDGET && steps <= 32 * least_cost / SIDE_PANEL_ROW_BUDGET + 2);
    CHECK(16 * least_cost / SIDE_PANEL_ROW_BUDGET >= 25 && expand.longest_milliseconds < FRAME_MILLISECOND_LIMIT);
    panel()->row_budget = SIDE_PANEL_ROW_BUDGET;
    // Every directory collapsed: the set is asked once for each, and none of their files is looked at.
    uint8_t name[16];
    for (uint32_t directory = 0; directory < DIRECTORY_COUNT; directory += 1) {
        String path = numbered_name(name, "d", directory, 4, "");
        CHECK(side_panel_path_set_insert(&changes_tree()->toggled, path));
    }
    step_count = panel()->derive_step_count;
    FrameTimes all = run_until_rows_are_current(nullptr);
    CHECK(panel_row_count() == DIRECTORY_COUNT && panel()->derive_step_count - step_count == 1);
    CHECK(DIRECTORY_COUNT * 64 < SIDE_PANEL_ROW_BUDGET);
    CHECK(changes_row(string_literal("d0499")) == DIRECTORY_COUNT - 1 && all.longest_milliseconds < FRAME_MILLISECOND_LIMIT);
    printf("%u changed files: one directory collapsed in %u frames, longest %.3f ms; all %u collapsed in %.3f ms\n",
           CHANGE_COUNT, collapse.frame_count, collapse.longest_milliseconds, DIRECTORY_COUNT, all.longest_milliseconds);
    app_end();
}

// The list is replaced in every frame while the user scrolls and moves the selected row: the tree
// goes on drawing rows of a list it holds, takes a newer one whenever its rows are complete,
// holds no more than two lists, and keeps the place by the paths.
static void test_list_replaced_every_frame() {
    begin_made_changes("replaced", 900, 1200, 1.0f);
    // A smaller budget instead of a longer list: the rows take several frames.
    panel()->row_budget = SIDE_PANEL_ROW_BUDGET / 8;
    constexpr uint32_t DIRECTORY_COUNT = 500;
    constexpr uint32_t SUBDIRECTORY_COUNT = 10;
    constexpr uint32_t FILE_COUNT = 20;
    constexpr uint32_t CHANGE_COUNT = DIRECTORY_COUNT * SUBDIRECTORY_COUNT * FILE_COUNT;
    constexpr uint32_t TREE_ROW_COUNT = CHANGE_COUNT + DIRECTORY_COUNT * (1 + SUBDIRECTORY_COUNT);
    constexpr uint32_t FRAME_COUNT = 300;
    constexpr uint32_t SCROLL_FRAME_COUNT = 200;
    MadeList made;
    made_list_begin(&made, CHANGE_COUNT, (uint64_t)CHANGE_COUNT * 20);
    made_list_add_tree(&made, DIRECTORY_COUNT, SUBDIRECTORY_COUNT, FILE_COUNT, 0);
    made_list_install(&made);
    run_until_rows_are_current(nullptr);
    press_key(Key::Down, 0);
    press_key(Key::Down, 0);
    CHECK(panel_row_count() == TREE_ROW_COUNT && changes_tree()->selected_row == 2 && used_changed_list_count() == 1);

    double row_height = (double)app.ui.metrics.row_height;
    double longest_milliseconds = 0.0;
    double install_milliseconds = 0.0;
    uint64_t shown_generation = changes_tree()->shown_generation;
    uint32_t handover_count = 0;
    uint32_t longest_wait = 0;
    uint32_t wait = 0;
    uint32_t longest_used_count = 0;
    double scroll_y = changes_tree()->scroll_y;
    static uint8_t path[8192];
    for (uint32_t frame = 0; frame < FRAME_COUNT; frame += 1) {
        // Every list has one more untracked directory in front, so every row is one further
        // down than before, and every file another kind of change.
        uint64_t start = thread_nanoseconds();
        made_list_begin(&made, CHANGE_COUNT + FRAME_COUNT, (uint64_t)(CHANGE_COUNT + FRAME_COUNT) * 20);
        for (uint32_t file = 0; file <= frame; file += 1) {
            uint8_t name[16];
            made_list_add(&made, numbered_name(name, "a", file, 4, "/"), GitChangeKind::Untracked, true);
        }
        made_list_add_tree(&made, DIRECTORY_COUNT, SUBDIRECTORY_COUNT, FILE_COUNT, frame + 1);
        made_list_install(&made);
        install_milliseconds = maximum(install_milliseconds, thread_seconds_since(start) * 1e3);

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
            CHECK(changes_tree()->scroll_y == (3.0 + 1.0) * (double)SCROLL_FRAME_COUNT * row_height);
        }

        const SidePanelTree *tree = changes_tree();
        wait += 1;
        if (tree->shown_generation != shown_generation) {
            CHECK(tree->shown_generation > shown_generation);
            shown_generation = tree->shown_generation;
            handover_count += 1;
            longest_wait = maximum(longest_wait, wait);
            wait = 0;
        }
        // The list project_git shows, the one of the rows and the one rows are derived from.
        longest_used_count = maximum(longest_used_count, used_changed_list_count());
        CHECK(tree->shown_changes != nullptr && tree->shown_changes->generation == tree->shown_generation);
        uint32_t row_count = panel_row_count();
        CHECK(row_count == tree->shown_changes->count + TREE_ROW_COUNT - CHANGE_COUNT && tree->selected_row < row_count);
        uint64_t size = 0;
        CHECK(side_panel_row_path(&app, app.active_project_index, SidePanelTreeKind::Changes, tree->selected_row, path,
                                  sizeof(path), &size));
        CHECK(tree->scroll_y >= scroll_y || frame >= SCROLL_FRAME_COUNT);
        scroll_y = tree->scroll_y;
    }
    CHECK(handover_count >= FRAME_COUNT / 40 && longest_wait <= 40 && longest_milliseconds < FRAME_MILLISECOND_LIMIT);
    CHECK(longest_used_count <= 3);
    printf("list of %u changed files replaced in each of %u frames: rows of a newer list shown %u times, at most %u frames "
           "apart; longest frame %.2f ms (making the list took up to %.2f ms); at most %u lists alive\n",
           CHANGE_COUNT, FRAME_COUNT, handover_count, longest_wait, longest_milliseconds, install_milliseconds,
           longest_used_count);
    run_until_rows_are_current(nullptr);
    app_run_until_idle(&app);
    model_read_made_list(&made);
    CHECK(changes_equal_model() && used_changed_list_count() == 1);
    // The selected row went down a hundred rows from the third one, which is now 300 rows down.
    CHECK(changes_tree()->selected_row == 2 + FRAME_COUNT + (FRAME_COUNT - SCROLL_FRAME_COUNT));
    ListView view = list_view(panel_row_count());
    CHECK(row_is_in_view(&view, changes_tree()->selected_row));
    app_end();
}

static String filled_path(uint8_t *buffer, uint64_t size, uint8_t first, uint8_t fill) {
    memset(buffer, fill, size);
    buffer[0] = first;
    return {buffer, size};
}

// Changed files whose names are a kilobyte long, are no UTF-8 or hold a newline, and paths that
// are longer than any path of a project: rows as the model has them, cut to their cells, with
// escapes for what is no text; and nothing of it breaks the status line or the session.
static const uint8_t INVALID_NAME_BYTES[] = {'z', 0xFF, 0xFE, '-', 0xC3, '/', 0xE2, 0x82, '.', 't', 'x', 't'};

static void made_list_add_names(MadeList *made) {
    static uint8_t buffer[8192];
    // In the order of the bytes: control characters, then letters, then bytes that are no UTF-8.
    made_list_add(made, string_literal("\x01one\ttab"), GitChangeKind::Untracked);
    // Three directories of a kilobyte: the chain ends where a path of a project does.
    String deep = filled_path(buffer, 3009, 'A', 'x');
    buffer[1000] = '/';
    buffer[2001] = '/';
    buffer[3002] = '/';
    made_list_add(made, deep, GitChangeKind::Modified);
    // As long as a path of git may be.
    String longest = filled_path(buffer, 4096, 'B', 'y');
    buffer[2048] = '/';
    made_list_add(made, longest, GitChangeKind::Removed);
    made_list_add(made, filled_path(buffer, 1000, 'K', 'k'), GitChangeKind::Added);
    made_list_add(made, string_literal("new\nline/in\rside.txt"), GitChangeKind::Modified, false, true);
    made_list_add(made, string_literal("new\nline/other \n.txt"), GitChangeKind::Conflicted);
    made_list_add(made, string_literal("percent % and space/"), GitChangeKind::Untracked, true);
    made_list_add(made, {INVALID_NAME_BYTES, sizeof(INVALID_NAME_BYTES)}, GitChangeKind::Modified);
}

static void test_names() {
    begin_made_changes("names", 1200, 1000, 1.0f);
    const uint8_t *invalid_bytes = INVALID_NAME_BYTES;
    MadeList made;
    made_list_begin(&made, 32, 1 << 16);
    made_list_add_names(&made);
    made_list_install(&made);
    model_read_made_list(&made);
    FrameTimes times = run_until_rows_are_current(nullptr);
    CHECK(changes_equal_model() && times.longest_milliseconds < FRAME_MILLISECOND_LIMIT);
    // README-like rows: the control name, A.../x..., its file, B's directory, its file, K, new\nline
    // with two files, the untracked directory, z's directory and its file.
    CHECK(changes_model_row_count == 12);
    uint32_t row_count = 0;
    const SidePanelRow *rows = changes_rows(&row_count);
    CHECK(rows[0].is_directory && rows[0].path_size == 2001 && !rows[1].is_directory && rows[1].parent_row == 0);
    CHECK(rows[2].is_directory && rows[2].path_size == 2048 && !rows[3].is_directory);
    // The directories stand first, the untracked one among them, then the files: K behind the
    // control character although the list has it in front of "new".
    CHECK(rows[4].is_directory && rows[7].item_index == 6 && rows[8].is_directory && rows[10].item_index == 0);
    CHECK(rows[11].item_index == 3);

    // Every key and every row under the pointer, each row opened and each directory collapsed and
    // expanded: messages at most, never a tab of a file that is not there, never a crash.
    double longest_milliseconds = 0.0;
    ListView view = list_view(row_count);
    for (uint32_t row = 0; row < row_count; row += 1) {
        PlatformEvent move = {};
        move.kind = PlatformEventKind::PointerMove;
        move.x = view.rows.x + view.rows.width / 2.0f;
        move.y = row_y(&view, row) + 2.0f;
        longest_milliseconds = maximum(longest_milliseconds, frame_milliseconds(&move));
        longest_milliseconds = maximum(longest_milliseconds, frame_milliseconds(nullptr));
        CHECK(status_line_message(&app).size > 0);
        // The status line takes any bytes; what it draws of them is its own matter.
        if (row == 9) CHECK(message_starts_with("z\xFF\xFE-\xC3/\xE2\x82.txt: modified"));
    }
    press_key(Key::Home, 0);
    for (uint32_t row = 0; row < row_count; row += 1) {
        PlatformEvent keys[3] = {key_event(Key::Return, 0), key_event(Key::Return, 0), key_event(Key::Down, 0)};
        bool is_directory = rows[row].is_directory;
        longest_milliseconds = maximum(longest_milliseconds, frame_milliseconds(&keys[0]));
        run_until_rows_are_current(nullptr);
        if (is_directory) longest_milliseconds = maximum(longest_milliseconds, frame_milliseconds(&keys[1]));
        run_until_rows_are_current(nullptr);
        // None of these files is on disk: each opens as a removed file or is refused with a message.
        if (app.focus != Focus::SidePanel) press_key(Key::K, MODIFIER_SHIFT | MODIFIER_COMMAND);
        longest_milliseconds = maximum(longest_milliseconds, frame_milliseconds(&keys[2]));
        rows = changes_rows(&row_count);
    }
    CHECK(changes_equal_model() && changes_tree()->selected_row == row_count - 1 && row_count == 12);
    CHECK(longest_milliseconds < FRAME_MILLISECOND_LIMIT);
    printf("changed files with names of a kilobyte, not UTF-8, with newlines, paths of 4096 bytes: longest frame %.3f ms\n",
           longest_milliseconds);

    // The session takes what fits a path of a project, as text of one line each, and gives it back.
    press_key(Key::Home, 0);
    for (uint32_t row = 0; row < 4; row += 1) press_key(Key::Down, 0);
    press_key(Key::Left, 0);
    model_expand(string_literal("new\nline"));
    press_key(Key::Down, 0);
    press_key(Key::Down, 0);
    press_key(Key::Left, 0);
    model_expand({invalid_bytes, 5});
    CHECK(changes_equal_model() && changes_model_row_count == 9);
    static uint8_t session_bytes[SESSION_PART_TEXT_SIZE_LIMIT];
    StringBuilder session = {session_bytes, 0, sizeof(session_bytes), false};
    side_panel_append_session_text(&app, app.active_project_index, &session);
    String text = string_builder_string(&session);
    CHECK(!session.is_truncated && string_find_byte(text, '\n', 0) != INVALID_OFFSET);
    CHECK(string_find(text, string_literal("changes.collapsed = new%0Aline\n"), 0) != INVALID_OFFSET);
    CHECK(string_find(text, string_literal("changes.collapsed = z%FF%FE-%C3\n"), 0) != INVALID_OFFSET);
    CHECK(string_find(text, string_literal("changes.selected = z%FF%FE-%C3/\n"), 0) != INVALID_OFFSET);
    for (uint64_t offset = 0; offset < text.size; offset += 1) CHECK(text.data[offset] == '\n' || text.data[offset] >= 0x20);
    press_key(Key::Right, 0);
    press_key(Key::Home, 0);
    side_panel_restore_session_text(&app, app.active_project_index, text);
    CHECK(changes_equal_model() && changes_model_row_count == 9 && changes_tree()->selected_row == 6);

    // A changed file whose path is longer than a path of a project is not found again by its
    // path: the row at its number is the selected one in the rows of the list that follows.
    press_key(Key::Home, 0);
    for (uint32_t row = 0; row < 3; row += 1) press_key(Key::Down, 0);
    rows = changes_rows(&row_count);
    CHECK(changes_tree()->selected_row == 3 && rows[3].item_index == 2 && !rows[3].is_directory);
    made_list_begin(&made, 32, 1 << 16);
    made_list_add_names(&made);
    made_list_install(&made);
    run_until_rows_are_current(nullptr);
    CHECK(changes_tree()->selected_row == 3);
    press_key(Key::Up, 0);
    CHECK(changes_tree()->selected_row == 2);
    app_end();
}

// Thousands of changed files whose names are as long as a path of git may be: reading a name
// for its "/" is charged to the budget, so the rows take the steps their bytes ask for.
static void test_long_names() {
    begin_made_changes("long-names", 900, 1300, 1.0f);
    constexpr uint32_t FILE_COUNT = 8192;
    constexpr uint32_t NAME_SIZE = 4000;
    static uint8_t name[NAME_SIZE];
    memset(name, 'n', sizeof(name));
    MadeList made;
    made_list_begin(&made, FILE_COUNT, (uint64_t)FILE_COUNT * NAME_SIZE);
    for (uint32_t file = 0; file < FILE_COUNT; file += 1) {
        numbered_name(name, "", file, 6, "");
        made_list_add(&made, {name, sizeof(name)}, GitChangeKind::Modified);
    }
    made_list_install(&made);
    uint64_t step_count = panel()->derive_step_count;
    FrameTimes times = run_until_rows_are_current(nullptr);
    uint64_t steps = panel()->derive_step_count - step_count;
    uint64_t cost = (uint64_t)FILE_COUNT * (SIDE_PANEL_CHANGED_FILE_COST + NAME_SIZE / SIDE_PANEL_PATH_BYTES_PER_ENTRY);
    CHECK(panel_row_count() == FILE_COUNT && steps == (cost + SIDE_PANEL_ROW_BUDGET - 1) / SIDE_PANEL_ROW_BUDGET &&
          steps >= 3);
    CHECK(times.longest_milliseconds < FRAME_MILLISECOND_LIMIT);
    PlatformEvent end = key_event(Key::End, 0);
    double end_milliseconds = frame_milliseconds(&end);
    CHECK(changes_tree()->selected_row == FILE_COUNT - 1 && end_milliseconds < FRAME_MILLISECOND_LIMIT);
    printf(
        "%u changed files with names of %u bytes: rows after %llu steps, longest frame %.3f ms; frame after End %.3f ms\n",
        FILE_COUNT, NAME_SIZE, (unsigned long long)steps, times.longest_milliseconds, end_milliseconds);
    app_end();
}

static ThemeColor path_state_color(ProjectGitPathState state) {
    switch (state) {
    case ProjectGitPathState::Added:
    case ProjectGitPathState::Untracked: return ThemeColor::DiffAddedMarker;
    case ProjectGitPathState::Modified: return ThemeColor::DiffModifiedMarker;
    case ProjectGitPathState::Removed: return ThemeColor::DiffRemovedMarker;
    case ProjectGitPathState::Conflicted: return ThemeColor::ErrorText;
    default: return ThemeColor::Text;
    }
}

static ProjectGitPathState kind_state(GitChangeKind kind) {
    switch (kind) {
    case GitChangeKind::Added: return ProjectGitPathState::Added;
    case GitChangeKind::Untracked: return ProjectGitPathState::Untracked;
    case GitChangeKind::Modified: return ProjectGitPathState::Modified;
    case GitChangeKind::Removed: return ProjectGitPathState::Removed;
    case GitChangeKind::Conflicted: return ProjectGitPathState::Conflicted;
    }
    return ProjectGitPathState::Unchanged;
}

struct DrawnColors {
    uint32_t row_count;       // rows in view
    uint32_t colored_count;   // names drawn in the color of a change
    uint32_t marked_count;    // directories that carry the mark
    bool is_as_expected;
};

// Reads the rows of the files tree that are in view back from the draw list. Every file is
// expected in the color of `file_state`, or of the kind its number in the index gives when
// `has_kind_by_number`; every directory in the plain color with the mark.
static DrawnColors files_drawn_colors(ProjectGitPathState file_state, bool has_kind_by_number) {
    DrawnColors drawn = {};
    drawn.is_as_expected = true;
    uint32_t row_count = 0;
    const SidePanelRow *rows = side_panel_rows(&app, app.active_project_index, SidePanelTreeKind::Files, &row_count);
    const ProjectFileIndex *index = files_index();
    const UiMetrics *metrics = &app.ui.metrics;
    ListView view = list_view(row_count);
    uint32_t file_number = 0;
    for (uint32_t row_index = 0; row_index < row_count; row_index += 1) {
        const SidePanelRow *row = &rows[row_index];
        if (!row->is_directory) file_number += 1;
        if (!row_is_in_view(&view, row_index)) {
            // Far below the viewport nothing more is in view.
            if (drawn.row_count > 0) break;
            continue;
        }
        drawn.row_count += 1;
        String name = project_file_index_name(index, row->item_index);
        ProjectGitPathState state = has_kind_by_number ? kind_state(KINDS[(file_number - 1) % 5]) : file_state;
        ThemeColor color = row->is_directory ? ThemeColor::Text : path_state_color(state);
        uint32_t indent = row_indent(&view, row->depth);
        float x = view.rows.x + floorf(metrics->cell_width / 2.0f) + (float)(indent + 2) * metrics->cell_width;
        float y = row_y(&view, row_index);
        uint32_t name_cell_count = text_cell_count(name) + (row->is_directory ? 1 : 0);
        if (name_cell_count + 2 > view.cell_count - indent - 2) continue;
        bool is_drawn = has_text(x, y + metrics->padding_y, name, FontStyle::Regular, theme_color(color));
        float mark_size = maximum(floorf(metrics->cell_width / 2.0f), 2.0f * metrics->border);
        Rectangle mark = {x + (float)(name_cell_count + 1) * metrics->cell_width,
                          y + floorf((view.row_height - mark_size) / 2.0f), mark_size, mark_size};
        bool has_mark = has_rectangle(mark, theme_color(ThemeColor::DiffModifiedMarker));
        drawn.colored_count += !row->is_directory && is_drawn && color != ThemeColor::Text ? 1 : 0;
        drawn.marked_count += has_mark ? 1 : 0;
        if (!is_drawn || has_mark != row->is_directory) {
            if (drawn.is_as_expected && (has_kind_by_number || file_state != ProjectGitPathState::Unchanged))
                fprintf(stderr, "files row %u: name drawn as expected %u, mark %u\n", row_index, (uint32_t)is_drawn,
                        (uint32_t)has_mark);
            drawn.is_as_expected = false;
        }
    }
    return drawn;
}

// Every file of a tree of a hundred thousand is a changed file: every name in view is colored
// and every directory marked, at the cost of the rows in view.
static void test_every_file_changed() {
    begin_made_changes("every", 900, 1600, 1.0f);
    constexpr uint32_t TOP_COUNT = 200;
    constexpr uint32_t MIDDLE_COUNT = 10;
    constexpr uint32_t FILE_COUNT = 50;
    constexpr uint32_t CHANGE_COUNT = TOP_COUNT * MIDDLE_COUNT * FILE_COUNT;
    constexpr uint32_t ENTRY_COUNT = 1 + TOP_COUNT * (1 + MIDDLE_COUNT * (1 + FILE_COUNT));
    MadeIndex index;
    made_index_begin(&index, ENTRY_COUNT, (uint64_t)ENTRY_COUNT * 10);
    made_index_add_tree(&index, TOP_COUNT, MIDDLE_COUNT, FILE_COUNT);
    made_index_install(&index);
    expand_all_directories();
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    run_until_rows_are_current(nullptr);
    CHECK(panel_row_count() == ENTRY_COUNT - 1);
    PlatformEvent scroll;
    scroll_event_set(&scroll, -3000.0f * app.ui.metrics.row_height);
    frame_milliseconds(&scroll);
    double plain_milliseconds = 1e9;
    for (uint32_t frame = 0; frame < 20; frame += 1)
        plain_milliseconds = minimum(plain_milliseconds, frame_milliseconds(nullptr));
    DrawnColors plain = files_drawn_colors(ProjectGitPathState::Unchanged, false);
    CHECK(!plain.is_as_expected && plain.colored_count == 0 && plain.marked_count == 0 && plain.row_count >= 60);

    MadeList made;
    made_list_begin(&made, CHANGE_COUNT, (uint64_t)CHANGE_COUNT * 32);
    uint8_t path[64];
    for (uint32_t top = 0; top < TOP_COUNT; top += 1) {
        uint64_t top_size = numbered_name(path, "top", top, 4, "/").size;
        for (uint32_t middle = 0; middle < MIDDLE_COUNT; middle += 1) {
            uint64_t size = top_size + numbered_name(path + top_size, "middle", middle, 2, "/").size;
            for (uint32_t file = 0; file < FILE_COUNT; file += 1) {
                uint64_t path_size = size + numbered_name(path + size, "file", file, 2, ".cpp").size;
                made_list_add(&made, {path, path_size}, KINDS[((top * MIDDLE_COUNT + middle) * FILE_COUNT + file) % 5]);
            }
        }
    }
    made_list_install(&made);
    // The new list is a frame of its own, and every frame after it costs the same.
    CHECK(app.is_draw_needed);
    double first_milliseconds = frame_milliseconds(nullptr);
    double colored_milliseconds = 1e9;
    for (uint32_t frame = 0; frame < 20; frame += 1) {
        colored_milliseconds = minimum(colored_milliseconds, frame_milliseconds(nullptr));
    }
    DrawnColors colored = files_drawn_colors(ProjectGitPathState::Unchanged, true);
    CHECK(colored.is_as_expected && colored.row_count == plain.row_count);
    CHECK(colored.colored_count + colored.marked_count == colored.row_count && colored.marked_count >= 1);
    CHECK(button_has_label(changes_button_rectangle(), "Changes 100000"));
    // Everywhere in the tree, by the scrollbar's whole way and by pages.
    double longest_milliseconds = first_milliseconds;
    for (uint32_t step = 0; step < 40; step += 1) {
        scroll_event_set(&scroll, -2617.0f * app.ui.metrics.row_height);
        longest_milliseconds = maximum(longest_milliseconds, frame_milliseconds(&scroll));
        DrawnColors here = files_drawn_colors(ProjectGitPathState::Unchanged, true);
        CHECK(here.is_as_expected && here.colored_count + here.marked_count == here.row_count && here.row_count >= 60);
    }
    CHECK(longest_milliseconds < FRAME_MILLISECOND_LIMIT);
    printf("%u files, every one changed: frame with %u rows in view %.3f ms without a list, %.3f ms with every name colored "
           "and every directory marked (first frame of the list %.3f ms, longest while scrolling %.3f ms)\n",
           CHANGE_COUNT, colored.row_count, plain_milliseconds, colored_milliseconds, first_milliseconds,
           longest_milliseconds);

    // The same files below one untracked directory per top directory instead: everything is
    // untracked, by the directory above it, which costs a search per directory above each row.
    made_list_begin(&made, TOP_COUNT, (uint64_t)TOP_COUNT * 16);
    for (uint32_t top = 0; top < TOP_COUNT; top += 1) {
        made_list_add(&made, numbered_name(path, "top", top, 4, "/"), GitChangeKind::Untracked, true);
    }
    made_list_install(&made);
    double untracked_milliseconds = frame_milliseconds(nullptr);
    for (uint32_t frame = 0; frame < 20; frame += 1) {
        untracked_milliseconds = minimum(untracked_milliseconds, frame_milliseconds(nullptr));
    }
    uint32_t row_count = 0;
    const SidePanelRow *rows = side_panel_rows(&app, app.active_project_index, SidePanelTreeKind::Files, &row_count);
    ListView view = list_view(row_count);
    uint32_t untracked_count = 0;
    uint32_t in_view_count = 0;
    for (uint32_t row_index = 0; row_index < row_count; row_index += 1) {
        if (!row_is_in_view(&view, row_index)) continue;
        in_view_count += 1;
        String name = project_file_index_name(files_index(), rows[row_index].item_index);
        float x = view.rows.x + floorf(app.ui.metrics.cell_width / 2.0f) +
                  (float)(row_indent(&view, rows[row_index].depth) + 2) * app.ui.metrics.cell_width;
        untracked_count += has_text(x, row_y(&view, row_index) + app.ui.metrics.padding_y, name, FontStyle::Regular,
                                    theme_color(ThemeColor::DiffAddedMarker))
                               ? 1
                               : 0;
    }
    CHECK(untracked_count == in_view_count && in_view_count >= 60 && untracked_milliseconds < FRAME_MILLISECOND_LIMIT);
    printf("%u files below %u untracked directories: frame with %u rows in view %.3f ms\n", CHANGE_COUNT, TOP_COUNT,
           in_view_count, untracked_milliseconds);
    app_end();
}

// The worst a row of the files tree can ask of the list: a file at the bottom of a chain of
// directories as deep and with a path as long as the index has them, in a list of a hundred
// thousand changed files that share that path and that holds an untracked directory, so that
// every directory above the file is searched for.
static void test_deep_changed_files() {
    begin_made_changes("deep-changed", 900, 1600, 1.0f);
    constexpr uint32_t CHAIN_COUNT = 100;
    constexpr uint32_t BOTTOM_COUNT = 100000;
    MadeIndex index;
    made_index_begin(&index, CHAIN_COUNT + BOTTOM_COUNT + 8, (uint64_t)CHAIN_COUNT * 20 + (uint64_t)BOTTOM_COUNT * 8 + 64);
    uint32_t parent = 0;
    for (uint32_t depth = 0; depth < CHAIN_COUNT; depth += 1) {
        parent = made_index_add(&index, parent, string_literal("a-directory-name-19"), ProjectFileKind::Directory);
    }
    uint8_t name[16];
    for (uint32_t number = 0; number < BOTTOM_COUNT; number += 1) {
        made_index_add(&index, parent, numbered_name(name, "b", number, 6, ""), ProjectFileKind::File);
    }
    made_index_install(&index);
    static uint8_t chain_path[PROJECT_FILE_PATH_SIZE_LIMIT + 64];
    for (uint32_t depth = 0; depth < CHAIN_COUNT; depth += 1) {
        memcpy(chain_path + 20 * depth, "a-directory-name-19/", 20);
        CHECK(side_panel_path_set_insert(&files_tree()->toggled, {chain_path, 20 * depth + 19}));
    }
    MadeList made;
    made_list_begin(&made, BOTTOM_COUNT + 1, (uint64_t)(BOTTOM_COUNT + 1) * (CHAIN_COUNT * 20 + 8));
    for (uint32_t number = 0; number < BOTTOM_COUNT; number += 1) {
        uint64_t size = CHAIN_COUNT * 20 + numbered_name(chain_path + CHAIN_COUNT * 20, "b", number, 6, "").size;
        made_list_add(&made, {chain_path, size}, GitChangeKind::Modified);
    }
    made_list_add(&made, string_literal("z-untracked/"), GitChangeKind::Untracked, true);
    made_list_install(&made);
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    run_until_rows_are_current(nullptr);
    CHECK(panel_row_count() == CHAIN_COUNT + BOTTOM_COUNT);
    PlatformEvent scroll;
    scroll_event_set(&scroll, -50000.0f * app.ui.metrics.row_height);
    double longest_milliseconds = frame_milliseconds(&scroll);
    double least_milliseconds = 1e9;
    for (uint32_t frame = 0; frame < 20; frame += 1) {
        double milliseconds = frame_milliseconds(nullptr);
        longest_milliseconds = maximum(longest_milliseconds, milliseconds);
        least_milliseconds = minimum(least_milliseconds, milliseconds);
    }
    DrawnColors drawn = files_drawn_colors(ProjectGitPathState::Modified, false);
    CHECK(drawn.row_count >= 60 && longest_milliseconds < FRAME_MILLISECOND_LIMIT);
    printf("%u changed files at the bottom of %u directories, paths of %u bytes, an untracked directory in the list: frame "
           "with %u rows in view %.3f ms, longest %.3f ms; %u names colored\n",
           BOTTOM_COUNT, CHAIN_COUNT, CHAIN_COUNT * 20 + 7, drawn.row_count, least_milliseconds, longest_milliseconds,
           drawn.colored_count);
    app_end();
}

// As many changed files as a list holds, in the shape that takes the most rows: five rows for
// every two files. The rows end at the limit, the status line says so once, and the frames stay
// frames.
static void test_row_limit() {
    begin_made_changes("row-limit", 900, 1300, 1.0f);
    constexpr uint32_t DIRECTORY_COUNT = GIT_CHANGED_FILE_LIMIT / 2;
    MadeList made;
    made_list_begin(&made, 2 * DIRECTORY_COUNT, (uint64_t)DIRECTORY_COUNT * 24);
    uint8_t path[32];
    for (uint32_t directory = 0; directory < DIRECTORY_COUNT; directory += 1) {
        made_list_add(&made, numbered_name(path, "d", directory, 6, "/x/f"), GitChangeKind::Modified);
        made_list_add(&made, numbered_name(path, "d", directory, 6, "/y/g"), GitChangeKind::Added);
    }
    CHECK(made.list->count == GIT_CHANGED_FILE_LIMIT && (uint64_t)DIRECTORY_COUNT * 5 > SIDE_PANEL_ROW_LIMIT);
    made_list_install(&made);
    uint64_t step_count = panel()->derive_step_count;
    FrameTimes times = run_until_rows_are_current(nullptr);
    uint64_t steps = panel()->derive_step_count - step_count;
    CHECK(panel_row_count() == SIDE_PANEL_ROW_LIMIT && times.longest_milliseconds < FRAME_MILLISECOND_LIMIT);
    CHECK(message_is("the side panel does not show all changed files: there are too many rows"));
    CHECK(button_has_label(changes_button_rectangle(), "Changes 1048576"));
    // The rows that are there are whole directories in their order.
    uint32_t row_count = 0;
    const SidePanelRow *rows = changes_rows(&row_count);
    bool is_in_order = true;
    for (uint32_t row = 0; row + 5 <= row_count && is_in_order; row += 5) {
        uint32_t item = row / 5 * 2;
        is_in_order = rows[row].is_directory && rows[row].depth == 0 && rows[row].item_index == item &&
                      rows[row + 1].is_directory && rows[row + 1].depth == 1 && rows[row + 1].parent_row == row &&
                      !rows[row + 2].is_directory && rows[row + 2].depth == 2 && rows[row + 2].item_index == item &&
                      rows[row + 3].is_directory && rows[row + 3].item_index == item + 1 && !rows[row + 4].is_directory &&
                      rows[row + 4].parent_row == row + 3;
    }
    CHECK(is_in_order);
    status_line_dismiss_problem(&app);
    PlatformEvent end = key_event(Key::End, 0);
    double end_milliseconds = frame_milliseconds(&end);
    CHECK(changes_tree()->selected_row == SIDE_PANEL_ROW_LIMIT - 1 && end_milliseconds < FRAME_MILLISECOND_LIMIT);
    // Said once for as long as it lasts: a toggle derives the rows anew and says nothing.
    PlatformEvent home = key_event(Key::Home, 0);
    frame_milliseconds(&home);
    PlatformEvent left = key_event(Key::Left, 0);
    FrameTimes collapse = run_until_rows_are_current(&left);
    CHECK(panel_row_count() == SIDE_PANEL_ROW_LIMIT && message_is("") && rows[1].depth == 0);
    CHECK(collapse.longest_milliseconds < FRAME_MILLISECOND_LIMIT);
    printf(
        "%u changed files in %u directories: %u rows after %llu steps, %.1f ms in all, longest frame %.3f ms; frame after "
        "End %.3f ms; a toggle %u frames, longest %.3f ms\n",
        made.list->count, DIRECTORY_COUNT * 3, row_count, (unsigned long long)steps, times.total_milliseconds,
        times.longest_milliseconds, end_milliseconds, collapse.frame_count, collapse.longest_milliseconds);
    // A list that fits takes the message's reason away, and the next one that does not says it again.
    MadeList small;
    made_list_begin(&small, 4, 64);
    made_list_add(&small, string_literal("d000000/x/f"), GitChangeKind::Modified);
    made_list_install(&small);
    run_until_rows_are_current(nullptr);
    CHECK(panel_row_count() == 1 && message_is("") && used_changed_list_count() == 1);
    app_end();
}

// More directories collapsed than the set holds: the next one is refused with a message, and
// collapses when one of the others was expanded.
static void test_collapsed_set_full() {
    begin_made_changes("set-full", 900, 1300, 1.0f);
    constexpr uint32_t DIRECTORY_COUNT = SIDE_PANEL_TOGGLED_PATH_LIMIT + 8;
    MadeList made;
    made_list_begin(&made, DIRECTORY_COUNT, (uint64_t)DIRECTORY_COUNT * 16);
    uint8_t path[32];
    for (uint32_t directory = 0; directory < DIRECTORY_COUNT; directory += 1) {
        made_list_add(&made, numbered_name(path, "d", directory, 6, "/f"), GitChangeKind::Modified);
    }
    made_list_install(&made);
    for (uint32_t directory = 8; directory < DIRECTORY_COUNT; directory += 1) {
        CHECK(side_panel_path_set_insert(&changes_tree()->toggled, numbered_name(path, "d", directory, 6, "")));
    }
    FrameTimes times = run_until_rows_are_current(nullptr);
    // Twice, so that every path counts as used by the rows shown last.
    CHECK(panel_row_count() == DIRECTORY_COUNT + 8 && changes_tree()->toggled.path_count == SIDE_PANEL_TOGGLED_PATH_LIMIT);
    press_key(Key::Home, 0);
    PlatformEvent left = key_event(Key::Left, 0);
    FrameTimes refused = run_until_rows_are_current(&left);
    CHECK(message_is("cannot collapse d000000: too many directories are collapsed; expand one first"));
    CHECK(panel_row_count() == DIRECTORY_COUNT + 8 && changes_tree()->selected_row == 0);
    status_line_dismiss_problem(&app);
    press_key(Key::End, 0);
    press_key(Key::Right, 0);
    CHECK(panel_row_count() == DIRECTORY_COUNT + 9);
    press_key(Key::Home, 0);
    FrameTimes collapsed = run_until_rows_are_current(&left);
    CHECK(panel_row_count() == DIRECTORY_COUNT + 8 && message_is(""));
    uint32_t row_count = 0;
    const SidePanelRow *rows = changes_rows(&row_count);
    CHECK(!rows[0].is_expanded && rows[1].is_directory && rows[1].is_expanded);
    CHECK(times.longest_milliseconds < FRAME_MILLISECOND_LIMIT && refused.longest_milliseconds < FRAME_MILLISECOND_LIMIT &&
          collapsed.longest_milliseconds < FRAME_MILLISECOND_LIMIT);
    printf(
        "%u collapsed directories: rows in %u frames, longest %.3f ms; a refused collapse %.3f ms; one that fits %.3f ms\n",
        SIDE_PANEL_TOGGLED_PATH_LIMIT, times.frame_count, times.longest_milliseconds, refused.longest_milliseconds,
        collapsed.longest_milliseconds);
    app_end();
}

// A full set makes room by dropping the directories that the rows shown last had no use for.
// Those inside a collapsed directory are among them: when that directory is expanded again,
// they are expanded, as directories are that the user never touched.
static void test_collapsed_set_packed() {
    begin_made_changes("set-packed", 900, 1300, 1.0f);
    constexpr uint32_t INNER_COUNT = SIDE_PANEL_TOGGLED_PATH_LIMIT - 1;
    MadeList made;
    made_list_begin(&made, INNER_COUNT + 2, (uint64_t)(INNER_COUNT + 2) * 24);
    uint8_t path[32];
    for (uint32_t directory = 0; directory < INNER_COUNT; directory += 1) {
        made_list_add(&made, numbered_name(path, "outer/d", directory, 6, "/f"), GitChangeKind::Modified);
    }
    made_list_add(&made, string_literal("z/a/f"), GitChangeKind::Modified);
    made_list_add(&made, string_literal("z/b/f"), GitChangeKind::Modified);
    made_list_install(&made);
    for (uint32_t directory = 0; directory < INNER_COUNT; directory += 1) {
        CHECK(side_panel_path_set_insert(&changes_tree()->toggled, numbered_name(path, "outer/d", directory, 6, "")));
    }
    run_until_rows_are_current(nullptr);
    uint32_t row_count = 0;
    const SidePanelRow *rows = changes_rows(&row_count);
    CHECK(row_count == INNER_COUNT + 6 && rows[0].is_expanded && !rows[1].is_expanded && !rows[INNER_COUNT].is_expanded);
    // The directory around them is collapsed, which fills the set.
    press_key(Key::Home, 0);
    PlatformEvent left = key_event(Key::Left, 0);
    run_until_rows_are_current(&left);
    CHECK(panel_row_count() == 6 && changes_tree()->toggled.path_count == SIDE_PANEL_TOGGLED_PATH_LIMIT);
    // One more: the set drops what the six rows did not use, and has room.
    press_key(Key::Down, 0);
    run_until_rows_are_current(&left);
    CHECK(panel_row_count() == 2 && message_is("") && changes_tree()->toggled.path_count == 2);
    press_key(Key::Home, 0);
    PlatformEvent right = key_event(Key::Right, 0);
    run_until_rows_are_current(&right);
    rows = changes_rows(&row_count);
    CHECK(row_count == 2 * INNER_COUNT + 2 && rows[0].is_expanded && rows[1].is_expanded && !rows[2].is_directory);
    CHECK(rows[2 * INNER_COUNT - 1].is_expanded && !rows[2 * INNER_COUNT + 1].is_expanded);
    app_end();
}

// The order of the rows is the one of the files tree, whatever the order of the list: in every
// directory the directories first, an untracked one that is listed as a whole among them, then
// the files, each group by its names without regard to the case of ASCII letters and then by
// their bytes. And every row is found again in the rows of the next list.
static void test_order_of_rows() {
    begin_made_changes("order", 900, 1300, 1.0f);
    struct OrderItem {
        const char *path;
        bool is_directory;
    };
    // In the order of the bytes, as git lists them.
    const OrderItem ITEMS[] = {{"B.txt", false},  {"Zeta/one", false}, {"a", false},        {"a-b", false},
                               {"a.txt", false},  {"a/x", false},      {"alpha/", true},    {"b.txt", false},
                               {"beta/B", false}, {"beta/a", false},   {"beta/b/c", false}, {"zeta/two", false}};
    constexpr uint32_t ITEM_COUNT = sizeof(ITEMS) / sizeof(ITEMS[0]);
    struct OrderRow {
        uint32_t item_index;
        bool is_directory;
        uint8_t depth;
    };
    // "a" is a directory and, further down, a file that the base had in its place.
    const OrderRow ROWS[] = {{5, true, 0},  {5, false, 1}, {6, false, 0}, {8, true, 0},  {10, true, 1}, {10, false, 2},
                             {9, false, 1}, {8, false, 1}, {1, true, 0},  {1, false, 1}, {11, true, 0}, {11, false, 1},
                             {2, false, 0}, {3, false, 0}, {4, false, 0}, {0, false, 0}, {7, false, 0}};
    constexpr uint32_t ROW_COUNT = sizeof(ROWS) / sizeof(ROWS[0]);
    MadeList made;
    // Each row is selected in turn, and is the selected one in the rows of a list that has one
    // more directory in front, where the row at its number is another one, and of the list
    // without it again.
    for (uint32_t round = 0; round < 3 * ROW_COUNT; round += 1) {
        bool has_directory_in_front = round % 3 == 1;
        uint32_t selected_row = round / 3;
        made_list_begin(&made, ITEM_COUNT + 1, 256);
        if (has_directory_in_front) made_list_add(&made, string_literal("0/"), GitChangeKind::Untracked, true);
        for (uint32_t item = 0; item < ITEM_COUNT; item += 1) {
            GitChangeKind kind = item == 2 ? GitChangeKind::Removed : GitChangeKind::Untracked;
            made_list_add(&made, string_from_c_string(ITEMS[item].path), kind, ITEMS[item].is_directory);
        }
        made_list_install(&made);
        run_until_rows_are_current(nullptr);
        uint32_t row_count = 0;
        const SidePanelRow *rows = changes_rows(&row_count);
        CHECK(row_count == ROW_COUNT + (has_directory_in_front ? 1 : 0));
        if (round == 0) {
            model_read_made_list(&made);
            CHECK(changes_equal_model() && drawn_changes_equal_model());
            for (uint32_t row = 0; row < ROW_COUNT && row < row_count; row += 1) {
                CHECK(rows[row].item_index == ROWS[row].item_index && rows[row].is_directory == ROWS[row].is_directory &&
                      rows[row].depth == ROWS[row].depth);
            }
        }
        if (round % 3 == 0) {
            press_key(Key::Home, 0);
            for (uint32_t down = 0; down < selected_row; down += 1) press_key(Key::Down, 0);
        }
        CHECK(changes_tree()->selected_row == selected_row + (has_directory_in_front ? 1 : 0));
    }
    // The file "a" and the directory "a" are two rows, and the session tells them apart.
    static uint8_t session_bytes[SESSION_PART_TEXT_SIZE_LIMIT];
    for (uint32_t row = 0; row < ROW_COUNT; row += 12) {
        press_key(Key::Home, 0);
        for (uint32_t step = 0; step < row; step += 1) press_key(Key::Down, 0);
        StringBuilder session = {session_bytes, 0, sizeof(session_bytes), false};
        side_panel_append_session_text(&app, app.active_project_index, &session);
        press_key(Key::End, 0);
        side_panel_restore_session_text(&app, app.active_project_index, string_builder_string(&session));
        run_until_rows_are_current(nullptr);
        CHECK(changes_tree()->selected_row == row);
    }
    app_end();
}

// The worst list for the order of the rows: a directory of 2^18 files whose names differ only in
// the case of their letters as far as the list goes, and stand in the order of the rows as the
// bits of their numbers read backwards, so that no two runs of a merge are in order. The rows
// take the frames that many comparisons ask for, and no frame is longer for it.
static void test_names_in_the_worst_order() {
    begin_made_changes("worst-order", 900, 1300, 1.0f);
    constexpr uint32_t BIT_COUNT = 18;
    constexpr uint32_t FILE_COUNT = 1u << BIT_COUNT;
    MadeList made;
    made_list_begin(&made, FILE_COUNT, (uint64_t)FILE_COUNT * 32);
    uint8_t path[32];
    for (uint32_t file = 0; file < FILE_COUNT; file += 1) {
        uint32_t reversed = 0;
        for (uint32_t bit = 0; bit < BIT_COUNT; bit += 1) {
            path[bit] = (file >> (BIT_COUNT - 1 - bit) & 1) != 0 ? 'n' : 'N';
            reversed |= (file >> bit & 1) << (BIT_COUNT - 1 - bit);
        }
        for (uint32_t digit = 0; digit < 7; digit += 1) {
            path[BIT_COUNT + digit] = (uint8_t)('0' + (reversed >> (3 * (6 - digit)) & 7));
        }
        made_list_add(&made, {path, BIT_COUNT + 7}, GitChangeKind::Modified);
    }
    made_list_install(&made);
    uint64_t step_count = panel()->derive_step_count;
    FrameTimes times = run_until_rows_are_current(nullptr);
    uint64_t steps = panel()->derive_step_count - step_count;
    uint32_t row_count = 0;
    const SidePanelRow *rows = changes_rows(&row_count);
    CHECK(row_count == FILE_COUNT && times.longest_milliseconds < FRAME_MILLISECOND_LIMIT);
    bool is_in_order = true;
    for (uint32_t row = 0; row < row_count && is_in_order; row += 1) {
        uint32_t reversed = 0;
        for (uint32_t bit = 0; bit < BIT_COUNT; bit += 1) reversed |= (row >> bit & 1) << (BIT_COUNT - 1 - bit);
        is_in_order = rows[row].item_index == reversed && !rows[row].is_directory && rows[row].depth == 0;
    }
    CHECK(is_in_order);
    // The budget counts every comparison that reads two names, of which a merge sort makes
    // between n/2 log2 n and n log2 n, and every thing a merge moves: the steps are what that
    // asks for, so no step does more than its budget.
    uint64_t comparison_count = (uint64_t)FILE_COUNT * BIT_COUNT;
    CHECK(steps >= comparison_count / 2 * (1 + SIDE_PANEL_NAME_COMPARISON_COST) / SIDE_PANEL_ROW_BUDGET);
    CHECK(steps <= comparison_count * (3 + SIDE_PANEL_NAME_COMPARISON_COST) / SIDE_PANEL_ROW_BUDGET + 16);
    PlatformEvent end = key_event(Key::End, 0);
    double end_milliseconds = frame_milliseconds(&end);
    CHECK(changes_tree()->selected_row == FILE_COUNT - 1 && end_milliseconds < FRAME_MILLISECOND_LIMIT);
    printf("%u changed files of one directory in the worst order: rows after %llu steps, %.1f ms in all, longest frame "
           "%.3f ms; frame after End %.3f ms\n",
           FILE_COUNT, (unsigned long long)steps, times.total_milliseconds, times.longest_milliseconds, end_milliseconds);
    app_end();
}

// Directories deeper than the tree goes, each with a file beside the next directory so that none
// of them joins a chain: the tree ends at its depth and lists what lies deeper by the rest of its
// path. And one chain of that many directories is one row.
static void test_deep_changes() {
    begin_made_changes("deep", 900, 1300, 1.0f);
    constexpr uint32_t LEVEL_COUNT = 400;
    static uint8_t path[2 * LEVEL_COUNT + 8];
    MadeList made;
    made_list_begin(&made, LEVEL_COUNT + 8, (uint64_t)LEVEL_COUNT * (2 * LEVEL_COUNT + 8));
    // "a/a/…/a/b" from the deepest up is the order of the bytes, since "a" stands in front of "b".
    for (uint32_t level = LEVEL_COUNT; level > 0; level -= 1) {
        for (uint32_t offset = 0; offset + 1 < level; offset += 1) memcpy(path + 2 * offset, "a/", 2);
        path[2 * (level - 1)] = 'b';
        made_list_add(&made, {path, 2 * level - 1}, GitChangeKind::Modified);
    }
    for (uint32_t offset = 0; offset < LEVEL_COUNT; offset += 1) memcpy(path + 2 * offset, "c/", 2);
    path[2 * LEVEL_COUNT] = 'f';
    made_list_add(&made, {path, 2 * LEVEL_COUNT + 1}, GitChangeKind::Added);
    made_list_install(&made);
    model_read_made_list(&made);
    FrameTimes times = run_until_rows_are_current(nullptr);
    CHECK(changes_equal_model() && times.longest_milliseconds < FRAME_MILLISECOND_LIMIT);
    // A row per level down to the depth limit, the files of the deeper levels at that depth, and
    // the files beside the directories on the way up; then the chain and its file.
    CHECK(changes_model_row_count == SIDE_PANEL_DEPTH_LIMIT + LEVEL_COUNT + 2);
    uint32_t row_count = 0;
    const SidePanelRow *rows = changes_rows(&row_count);
    CHECK(rows[SIDE_PANEL_DEPTH_LIMIT - 1].is_directory &&
          rows[SIDE_PANEL_DEPTH_LIMIT - 1].depth == SIDE_PANEL_DEPTH_LIMIT - 1);
    CHECK(!rows[SIDE_PANEL_DEPTH_LIMIT].is_directory && rows[SIDE_PANEL_DEPTH_LIMIT].depth == SIDE_PANEL_DEPTH_LIMIT);
    // The chain stands behind the other directory and in front of the file "b".
    CHECK(rows[row_count - 3].is_directory && rows[row_count - 3].path_size == 2 * LEVEL_COUNT - 1 &&
          rows[row_count - 3].depth == 0);
    CHECK(!rows[row_count - 1].is_directory && rows[row_count - 1].depth == 0 &&
          rows[row_count - 1].item_index == LEVEL_COUNT - 1);
    double longest_milliseconds = times.longest_milliseconds;
    press_key(Key::End, 0);
    for (uint32_t step = 0; step < row_count; step += 16) {
        PlatformEvent page = key_event(Key::PageUp, 0);
        longest_milliseconds = maximum(longest_milliseconds, frame_milliseconds(&page));
        CHECK(drawn_changes_equal_model());
    }
    // Collapsing from the deepest directory up, and the chain.
    press_key(Key::Home, 0);
    for (uint32_t level = 0; level + 1 < SIDE_PANEL_DEPTH_LIMIT; level += 1) press_key(Key::Down, 0);
    CHECK(changes_tree()->selected_row == SIDE_PANEL_DEPTH_LIMIT - 1);
    for (uint32_t level = SIDE_PANEL_DEPTH_LIMIT; level > 0; level -= 1) {
        PlatformEvent left = key_event(Key::Left, 0);
        longest_milliseconds = maximum(longest_milliseconds, run_until_rows_are_current(&left).longest_milliseconds);
        for (uint32_t offset = 0; offset < level; offset += 1) memcpy(path + 2 * offset, "a/", 2);
        model_expand({path, 2 * level - 1});
        left = key_event(Key::Left, 0);
        longest_milliseconds = maximum(longest_milliseconds, frame_milliseconds(&left));
        CHECK(changes_tree()->selected_row == (level > 1 ? level - 2 : 0));
    }
    CHECK(changes_equal_model() && changes_model_row_count == 4 && longest_milliseconds < FRAME_MILLISECOND_LIMIT);
    printf("changed files %u directories deep: %u rows, longest frame %.3f ms\n", LEVEL_COUNT, row_count,
           longest_milliseconds);
    app_end();
}

static uint64_t random_state;

static uint32_t random_below(uint32_t limit) {
    random_state = random_state * 6364136223846793005ull + 1442695040888963407ull;
    return (uint32_t)((random_state >> 33) % limit);
}

// Lists of every shape a few names can give, with directories collapsed and expanded at random:
// the rows and what is drawn are those of the naive model, and a list that takes the place of
// another keeps the selected row by its path.
static void test_random_lists() {
    begin_made_changes("random", 1200, 1400, 1.0f);
    app.side_panel_cell_count = 44;
    constexpr uint32_t PATH_LIMIT = 96;
    static uint8_t paths[PATH_LIMIT][64];
    static String sorted[PATH_LIMIT];
    static const char *const NAMES[6] = {"a", "ab", "b", "src", "x.c", "a.h"};
    uint32_t toggle_count = 0;
    for (uint32_t round = 0; round < 300; round += 1) {
        random_state = 0x9E3779B97F4A7C15ull * (round + 1);
        uint32_t path_count = 1 + random_below(round % 3 == 0 ? PATH_LIMIT : 12);
        uint32_t name_count = 2 + random_below(5);
        uint32_t count = 0;
        for (uint32_t index = 0; index < path_count; index += 1) {
            uint32_t depth = 1 + random_below(5);
            uint64_t size = 0;
            for (uint32_t level = 0; level < depth; level += 1) {
                const char *name = NAMES[random_below(name_count)];
                if (level > 0) paths[count][size++] = '/';
                memcpy(paths[count] + size, name, strlen(name));
                size += strlen(name);
            }
            String path = {paths[count], size};
            // In the order of the bytes, without a path twice.
            uint32_t position = 0;
            while (position < count && string_compare(sorted[position], path) < 0) position += 1;
            if (position < count && string_equals(sorted[position], path)) continue;
            memmove(&sorted[position + 1], &sorted[position], (count - position) * sizeof(String));
            sorted[position] = path;
            count += 1;
        }
        // A file is no directory: a path that others lie below is left out, as git has none.
        MadeList made;
        made_list_begin(&made, PATH_LIMIT, PATH_LIMIT * 64);
        for (uint32_t index = 0; index < count; index += 1) {
            String path = sorted[index];
            bool is_above = false;
            for (uint32_t other = index + 1; other < count && !is_above; other += 1) {
                is_above = sorted[other].size > path.size && sorted[other].data[path.size] == '/' &&
                           string_starts_with(sorted[other], path);
            }
            if (is_above) continue;
            GitChangeKind kind = KINDS[random_below(5)];
            bool is_whole_directory = kind == GitChangeKind::Untracked && random_below(4) == 0;
            if (is_whole_directory) {
                uint8_t with_slash[72];
                memcpy(with_slash, path.data, path.size);
                with_slash[path.size] = '/';
                made_list_add(&made, {with_slash, path.size + 1}, kind, true);
            } else {
                made_list_add(&made, path, kind, false, kind == GitChangeKind::Modified && random_below(3) == 0);
            }
        }
        made.list->is_truncated = random_below(8) == 0;
        made_list_install(&made);
        model_read_made_list(&made);
        // What is in the set stays from round to round, as the model's list does.
        bool is_equal = changes_equal_model();
        CHECK(is_equal);
        if (!is_equal) {
            fprintf(stderr, "round %u: %u changed files\n", round, made.list->count);
            break;
        }
        // A few directories toggled, by Return on their rows.
        for (uint32_t step = 0; step < 4 && changes_model_row_count > 0; step += 1) {
            uint32_t row = random_below(changes_model_row_count);
            const ChangesModelRow *model_row = &changes_model_rows[row];
            if (!model_row->is_directory) continue;
            press_key(Key::Home, 0);
            for (uint32_t down = 0; down < row; down += 1) press_key(Key::Down, 0);
            CHECK(changes_tree()->selected_row == row);
            String path = string_slice(model_changes[model_row->item_index].path, 0, model_row->path_size);
            static uint8_t copy[64];
            memcpy(copy, path.data, path.size);
            path.data = copy;
            press_key(Key::Return, 0);
            if (model_row->is_expanded) {
                model_expand(path);
            } else {
                // Expanding takes every directory of the chain out of the set.
                for (uint64_t size = model_row->name_offset + 1; size <= path.size; size += 1) {
                    if (size < path.size && path.data[size] != '/') continue;
                    model_collapse(string_slice(path, 0, size));
                }
            }
            toggle_count += 1;
            is_equal = changes_equal_model();
            CHECK(is_equal);
            if (!is_equal) {
                fprintf(stderr, "round %u: after a toggle of row %u\n", round, row);
                return;
            }
            // The row that was toggled is the selected one in the rows that follow.
            CHECK(changes_tree()->selected_row == row);
        }
    }
    CHECK(toggle_count > 200 && used_changed_list_count() == 1);
    app_end();
}

// Lists of names that the order of the rows and the order of the list disagree about: capital
// letters, names that begin with other names, bytes that stand in front of "/", a file where a
// directory of its name is. The rows are those of the model, which compares whole paths name by
// name, and a row is found again in the rows of a list that follows.
static void test_random_orders() {
    begin_made_changes("orders", 1200, 1400, 1.0f);
    app.side_panel_cell_count = 44;
    constexpr uint32_t PATH_LIMIT = 64;
    static uint8_t paths[PATH_LIMIT][64];
    static String sorted[PATH_LIMIT];
    static const char *const NAMES[20] = {"a",          "A",          "ab",        "aB",         "Ab",
                                          "b",          "B",          "library",   "Library",    "library-old",
                                          "library.d",  "libraryX",   "library x", "prefix_one", "prefix_One",
                                          "prefix_two", "Prefix_two", "prefix_",   "~z",         "z"};
    uint32_t found_count = 0;
    for (uint32_t round = 0; round < 400; round += 1) {
        random_state = 0xD1B54A32D192ED03ull * (round + 1);
        uint32_t path_count = 1 + random_below(round % 2 == 0 ? PATH_LIMIT : 10);
        uint32_t first_name = random_below(20);
        uint32_t name_count = 2 + random_below(18);
        uint32_t count = 0;
        for (uint32_t index = 0; index < path_count; index += 1) {
            uint32_t depth = 1 + random_below(4);
            uint64_t size = 0;
            for (uint32_t level = 0; level < depth; level += 1) {
                const char *name = NAMES[(first_name + random_below(name_count)) % 20];
                if (level > 0) paths[count][size++] = '/';
                memcpy(paths[count] + size, name, strlen(name));
                size += strlen(name);
            }
            // An untracked directory that is listed as a whole.
            if (random_below(8) == 0) paths[count][size++] = '/';
            String path = {paths[count], size};
            uint32_t position = 0;
            while (position < count && string_compare(sorted[position], path) < 0) position += 1;
            if (position < count && string_equals(sorted[position], path)) continue;
            memmove(&sorted[position + 1], &sorted[position], (count - position) * sizeof(String));
            sorted[position] = path;
            count += 1;
        }
        for (uint32_t list_round = 0; list_round < 2; list_round += 1) {
            uint64_t kind_state = 0x2545F4914F6CDD1Dull * (round + 1);
            MadeList made;
            made_list_begin(&made, PATH_LIMIT + 1, PATH_LIMIT * 64);
            // The second list has one more directory, which stands in front of every row.
            if (list_round == 1) made_list_add(&made, string_literal("!/"), GitChangeKind::Untracked, true);
            String whole_directory = {};
            for (uint32_t index = 0; index < count; index += 1) {
                String path = sorted[index];
                kind_state = kind_state * 6364136223846793005ull + 1442695040888963407ull;
                if (whole_directory.size > 0 && string_starts_with(path, whole_directory)) continue;
                bool is_whole_directory = path.data[path.size - 1] == '/';
                bool is_above = false;
                for (uint32_t other = index + 1; other < count && !is_above && !is_whole_directory; other += 1) {
                    is_above = sorted[other].size > path.size && sorted[other].data[path.size] == '/' &&
                               string_starts_with(sorted[other], path);
                }
                // A file that the base has where a directory is now, or none at all.
                if (is_above && (kind_state >> 40 & 1) != 0) continue;
                GitChangeKind kind = is_above             ? GitChangeKind::Removed
                                     : is_whole_directory ? GitChangeKind::Untracked
                                                          : KINDS[(kind_state >> 33) % 5];
                made_list_add(&made, path, kind, is_whole_directory);
                if (is_whole_directory) whole_directory = path;
            }
            made_list_install(&made);
            model_read_made_list(&made);
            bool is_equal = changes_equal_model();
            CHECK(is_equal);
            if (!is_equal) {
                fprintf(stderr, "round %u: %u changed files\n", round, made.list->count);
                for (uint32_t index = 0; index < made.list->count; index += 1) {
                    fprintf(stderr, "  %.*s\n", (int)made.list->items[index].path.size, made.list->items[index].path.data);
                }
                app_end();
                return;
            }
            if (changes_model_row_count == 0) break;
            if (list_round == 1) {
                // The row that was selected is found by its path, one row further down.
                CHECK(changes_tree()->selected_row == found_count % (changes_model_row_count - 1) + 1);
                found_count += 1;
                break;
            }
            uint32_t row = found_count % changes_model_row_count;
            press_key(Key::Home, 0);
            for (uint32_t down = 0; down < row; down += 1) press_key(Key::Down, 0);
            CHECK(changes_tree()->selected_row == row);
        }
    }
    CHECK(found_count > 300);
    app_end();
}

int main() {
    app_tests_begin();
    test_git_environment_set(files.user_directory);
    test_states();
    test_list_dropped_while_deriving();
    test_random_lists();
    test_random_orders();
    test_many_changed_files();
    test_list_replaced_every_frame();
    test_names();
    test_long_names();
    test_every_file_changed();
    test_deep_changed_files();
    test_row_limit();
    test_collapsed_set_full();
    test_collapsed_set_packed();
    test_deep_changes();
    test_order_of_rows();
    test_names_in_the_worst_order();
    test_files_end(&files);
    return test_finish("app_side_panel_changes_limits");
}
