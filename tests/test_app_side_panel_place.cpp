#include <math.h>
#include <sys/stat.h>

#include "platform/platform_test.h"
#include "test_app_side_panel_changes.h"

// The place of a tree across new sources: what the user sees in the list stays where it is when
// entries appear and disappear around it. The expected place is worked out here from the names
// alone, and read back from the draw list: a name that was drawn at a pixel is drawn at the same
// pixel in the frame after the new rows.

constexpr uint32_t DIRECTORY_COUNT = 50;
constexpr uint32_t FILE_COUNT = 20;

// Which entries the next index has: directories d00 to d49 with files f00.txt to f19.txt, without
// the removed ones, and with more files in one directory.
struct TreeShape {
    bool is_directory_removed[DIRECTORY_COUNT];
    bool is_file_removed[DIRECTORY_COUNT][FILE_COUNT];
    uint32_t added_file_counts[DIRECTORY_COUNT];   // "e00.txt" and so on, in front of the f files
};

static TreeShape shape;
static bool is_shape_incomplete;

static void install_shape() {
    MadeIndex made;
    made_index_begin(&made, 1 + DIRECTORY_COUNT * (1 + 2 * FILE_COUNT), 64 * 1024);
    uint8_t name[32];
    for (uint32_t directory = 0; directory < DIRECTORY_COUNT; directory += 1) {
        if (shape.is_directory_removed[directory]) continue;
        uint32_t directory_index =
            made_index_add(&made, 0, numbered_name(name, "d", directory, 2, ""), ProjectFileKind::Directory);
        for (uint32_t file = 0; file < shape.added_file_counts[directory]; file += 1) {
            made_index_add(&made, directory_index, numbered_name(name, "e", file, 2, ".txt"), ProjectFileKind::File);
        }
        for (uint32_t file = 0; file < FILE_COUNT; file += 1) {
            if (shape.is_file_removed[directory][file]) continue;
            made_index_add(&made, directory_index, numbered_name(name, "f", file, 2, ".txt"), ProjectFileKind::File);
        }
    }
    made.index.is_complete = !is_shape_incomplete;
    made_index_install(&made);
}

static uint32_t row_of(SidePanelTreeKind kind, const char *path) {
    uint32_t row_count = 0;
    side_panel_rows(&app, app.active_project_index, kind, &row_count);
    static uint8_t bytes[8192];
    for (uint32_t row_index = 0; row_index < row_count; row_index += 1) {
        uint64_t size = 0;
        bool has_path = side_panel_row_path(&app, app.active_project_index, kind, row_index, bytes, sizeof(bytes), &size);
        if (has_path && string_equals({bytes, size}, string_from_c_string(path))) return row_index;
    }
    return INVALID_INDEX;
}

// The y at which the last frame drew `name` as the name of a row of `depth`; a negative number
// when it is not drawn exactly once in the list.
static float drawn_y(const char *name, uint32_t depth, FontStyle style = FontStyle::Regular) {
    const UiMetrics *metrics = &app.ui.metrics;
    ListView view = list_view(panel_row_count());
    float x = view.rows.x + floorf(metrics->cell_width / 2.0f) + (float)(row_indent(&view, depth) + 2) * metrics->cell_width;
    float found_y = -1.0f;
    uint32_t found_count = 0;
    float first_y = view.list.y - view.row_height + metrics->padding_y;
    for (float y = first_y; y < view.list.y + view.list.height; y += 1.0f) {
        if (!has_text(x, y, string_from_c_string(name), style, theme_color(ThemeColor::Text))) continue;
        found_y = y;
        found_count += 1;
    }
    return found_count == 1 ? found_y : -1.0f;
}

static void scroll_to(SidePanelTreeKind kind, const char *path, double offset) {
    uint32_t row_index = row_of(kind, path);
    CHECK(row_index != INVALID_INDEX);
    SidePanelTree *tree = &panel()->trees[(uint32_t)kind];
    PlatformEvent scroll;
    scroll_event_set(&scroll, (float)(tree->scroll_y - ((double)row_index * (double)app.ui.metrics.row_height + offset)));
    send_pointer(PlatformEventKind::PointerMove, scroll.x, scroll.y);
    app_run_frame(&app, &scroll, 1);
    app_run_until_idle(&app);
    CHECK(tree->scroll_y == (double)row_index * (double)app.ui.metrics.row_height + offset);
}

static String selected_path(SidePanelTreeKind kind) {
    static uint8_t bytes[8192];
    uint64_t size = 0;
    const SidePanelTree *tree = &panel()->trees[(uint32_t)kind];
    if (!side_panel_row_path(&app, app.active_project_index, kind, tree->selected_row, bytes, sizeof(bytes), &size))
        return {};
    return {bytes, size};
}

static bool selected_is(SidePanelTreeKind kind, const char *path) {
    return string_equals(selected_path(kind), string_from_c_string(path));
}

static void test_files_tree_keeps_its_place() {
    begin_made_project("place", 900, 500, 1.0f);
    shape = {};
    install_shape();
    expand_all_directories();
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    run_until_rows_are_current(nullptr);
    CHECK(panel_row_count() == DIRECTORY_COUNT * (1 + FILE_COUNT));
    scroll_to(SidePanelTreeKind::Files, "d30/f05.txt", 7.0);
    press_row(row_of(SidePanelTreeKind::Files, "d30/f10.txt"));
    // The press opened nothing, there is no such file: it selected the row.
    CHECK(selected_is(SidePanelTreeKind::Files, "d30/f10.txt") && app.focus == Focus::SidePanel);
    run_idle();
    float top_y = drawn_y("f06.txt", 1);
    float selected_y = drawn_y("f10.txt", 1);
    CHECK(top_y == list_rectangle().y + app.ui.metrics.row_height - 7.0f + app.ui.metrics.padding_y && selected_y > top_y);
    uint32_t expanded_count = files_tree()->toggled.path_count;

    // A directory above the list goes and another one gets five files more.
    shape.is_directory_removed[10] = true;
    shape.added_file_counts[5] = 5;
    install_shape();
    run_until_rows_are_current(nullptr);
    run_idle();
    CHECK(panel_row_count() == (DIRECTORY_COUNT - 1) * (1 + FILE_COUNT) + 5);
    CHECK(drawn_y("f06.txt", 1) == top_y && drawn_y("f10.txt", 1) == selected_y);
    CHECK(selected_is(SidePanelTreeKind::Files, "d30/f10.txt"));
    // Everything that was expanded still is, the directory that is gone included, for when it is back.
    CHECK(files_tree()->toggled.path_count == expanded_count);
    CHECK(row_of(SidePanelTreeKind::Files, "d49/f19.txt") == panel_row_count() - 1);

    // The selected row goes, with rows above the list: the row behind it is the selected one, and
    // nothing in the list moves but the rows behind the one that went.
    shape.is_file_removed[30][10] = true;
    shape.is_directory_removed[11] = true;
    shape.added_file_counts[5] = 2;
    install_shape();
    run_until_rows_are_current(nullptr);
    run_idle();
    CHECK(selected_is(SidePanelTreeKind::Files, "d30/f11.txt"));
    CHECK(drawn_y("f06.txt", 1) == top_y && drawn_y("f11.txt", 1) == selected_y);

    // The row at the top goes, with rows above the list: the rows behind it stay where they are.
    shape.is_file_removed[30][5] = true;
    shape.is_directory_removed[12] = true;
    shape.added_file_counts[6] = 9;
    install_shape();
    run_until_rows_are_current(nullptr);
    run_idle();
    CHECK(drawn_y("f06.txt", 1) == top_y && selected_is(SidePanelTreeKind::Files, "d30/f11.txt"));

    // Everything in view goes: the list stays scrolled as far as it was, and the selected row is
    // the one at its number.
    double scroll_y = files_tree()->scroll_y;
    uint32_t selected_row = files_tree()->selected_row;
    for (uint32_t directory = 28; directory < 36; directory += 1) shape.is_directory_removed[directory] = true;
    install_shape();
    run_until_rows_are_current(nullptr);
    run_idle();
    CHECK(files_tree()->scroll_y == scroll_y && files_tree()->selected_row == selected_row);
    CHECK(selected_path(SidePanelTreeKind::Files).size > 0);

    // The directory that went comes back: it is expanded as it was.
    shape.is_directory_removed[10] = false;
    install_shape();
    run_until_rows_are_current(nullptr);
    CHECK(row_of(SidePanelTreeKind::Files, "d10/f00.txt") != INVALID_INDEX);

    // An index that its build left incomplete may get the selected row yet: the row is looked for
    // by its path in every index that follows, and until it is found the selected row is the one
    // at its number, however many such indexes arrive.
    scroll_to(SidePanelTreeKind::Files, "d36/f01.txt", 0.0);
    press_row(row_of(SidePanelTreeKind::Files, "d36/f03.txt"));
    selected_row = files_tree()->selected_row;
    CHECK(selected_is(SidePanelTreeKind::Files, "d36/f03.txt"));
    is_shape_incomplete = true;
    shape.is_file_removed[36][3] = true;
    for (uint32_t change = 0; change < 3; change += 1) {
        shape.added_file_counts[49] = change + 1;
        install_shape();
        run_until_rows_are_current(nullptr);
        CHECK(files_tree()->selected_row == selected_row);
    }
    is_shape_incomplete = false;
    shape.is_file_removed[36][3] = false;
    install_shape();
    run_until_rows_are_current(nullptr);
    CHECK(files_tree()->selected_row == selected_row && selected_is(SidePanelTreeKind::Files, "d36/f03.txt"));
    app_end();
}

// The row of the active tab's file is gone to when the active tab changes, and only then: a list
// that the user scrolled away from it stays where it is across new indexes and across frames.
static void test_active_file_is_shown_once() {
    begin_made_project("active", 900, 700, 1.0f);
    make_directory("d02");
    make_directory("d45");
    make_file("d02/f00.txt", "two\n");
    make_file("d45/f00.txt", "forty-five\n");
    shape = {};
    install_shape();
    run_until_rows_are_current(nullptr);
    CHECK(panel_row_count() == DIRECTORY_COUNT);
    CHECK(app_open_path(&app, join(project_directory, "d45/f00.txt")));
    app_run_until_idle(&app);
    run_idle();
    // Only the directory of the file is expanded for it, and the row is in view, bold.
    CHECK(panel_row_count() == DIRECTORY_COUNT + FILE_COUNT && files_tree()->toggled.path_count == 1);
    CHECK(selected_is(SidePanelTreeKind::Files, "d45/f00.txt") && drawn_y("f00.txt", 1, FontStyle::Bold) > 0.0f);
    CHECK(app.focus == Focus::EditorArea);

    // Scrolled away by hand; then the index changes five times.
    PlatformEvent scroll;
    scroll_event_set(&scroll, 1.0e6f);
    send_pointer(PlatformEventKind::PointerMove, scroll.x, scroll.y);
    app_run_frame(&app, &scroll, 1);
    app_run_until_idle(&app);
    CHECK(files_tree()->scroll_y == 0.0 && drawn_y("f00.txt", 1, FontStyle::Bold) < 0.0f);
    for (uint32_t change = 0; change < 5; change += 1) {
        shape.added_file_counts[48] = change + 1;
        install_shape();
        run_until_rows_are_current(nullptr);
        app_run_until_idle(&app);
        CHECK(files_tree()->scroll_y == 0.0);
    }
    run_idle();
    CHECK(drawn_y("f00.txt", 1, FontStyle::Bold) < 0.0f && drawn_y("d00", 0) > 0.0f);
    // Collapsed by hand, the directory of the active file stays collapsed across a new index.
    scroll_event_set(&scroll, -1.0e6f);
    app_run_frame(&app, &scroll, 1);
    app_run_until_idle(&app);
    press_row(row_of(SidePanelTreeKind::Files, "d45"));
    CHECK(panel_row_count() == DIRECTORY_COUNT && files_tree()->toggled.path_count == 0);
    shape.added_file_counts[48] = 0;
    install_shape();
    run_until_rows_are_current(nullptr);
    app_run_until_idle(&app);
    CHECK(panel_row_count() == DIRECTORY_COUNT && files_tree()->toggled.path_count == 0);

    // Another tab becomes the active one: its row is gone to, and back again for the first.
    CHECK(app_open_path(&app, join(project_directory, "d02/f00.txt")));
    app_run_until_idle(&app);
    run_idle();
    CHECK(selected_is(SidePanelTreeKind::Files, "d02/f00.txt") && drawn_y("f00.txt", 1, FontStyle::Bold) > 0.0f);
    CHECK(panel_row_count() == DIRECTORY_COUNT + FILE_COUNT);
    CHECK(run("key Control+Tab\nwait"));
    run_idle();
    CHECK(active_file_is("f00.txt") && selected_is(SidePanelTreeKind::Files, "d45/f00.txt"));
    CHECK(panel_row_count() == DIRECTORY_COUNT + 2 * FILE_COUNT && drawn_y("f00.txt", 1, FontStyle::Bold) > 0.0f);
    app_end();
}

// The changed files of the shape, as a list: every file modified.
static void install_shape_as_list() {
    MadeList made;
    made_list_begin(&made, DIRECTORY_COUNT * 2 * FILE_COUNT, 64 * 1024);
    uint8_t path[32];
    for (uint32_t directory = 0; directory < DIRECTORY_COUNT; directory += 1) {
        if (shape.is_directory_removed[directory]) continue;
        for (uint32_t file = 0; file < shape.added_file_counts[directory] + FILE_COUNT; file += 1) {
            bool is_added = file < shape.added_file_counts[directory];
            uint32_t number = is_added ? file : file - shape.added_file_counts[directory];
            if (!is_added && shape.is_file_removed[directory][number]) continue;
            String directory_part = numbered_name(path, "d", directory, 2, is_added ? "/e" : "/f");
            String name_part = numbered_name(path + directory_part.size, "", number, 2, ".txt");
            made_list_add(&made, {path, directory_part.size + name_part.size}, GitChangeKind::Modified);
        }
    }
    made_list_install(&made);
}

static void test_changes_tree_keeps_its_place() {
    begin_made_changes("changes-place", 900, 500, 1.0f);
    shape = {};
    install_shape_as_list();
    CHECK(side_panel_path_set_insert(&changes_tree()->toggled, string_literal("d03")));
    run_until_rows_are_current(nullptr);
    CHECK(panel_row_count() == DIRECTORY_COUNT * (1 + FILE_COUNT) - FILE_COUNT);
    uint32_t wanted_row = row_of(SidePanelTreeKind::Changes, "d30/f10.txt");
    CHECK(wanted_row != INVALID_INDEX);
    if (wanted_row == INVALID_INDEX) wanted_row = 0;
    PlatformEvent down = key_event(Key::Down, 0);
    for (uint32_t row_index = 0; row_index < wanted_row; row_index += 1) app_run_frame(&app, &down, 1);
    app_run_until_idle(&app);
    CHECK(selected_is(SidePanelTreeKind::Changes, "d30/f10.txt"));
    // Every key showed the file of its row, each in the place of the one before: the preview tab
    // (test_app_tab_preview.cpp). The row of the file that is shown is written in bold.
    CHECK(app.projects[app.active_project_index].tab_count == 1 && active_file_is("f10.txt"));
    scroll_to(SidePanelTreeKind::Changes, "d30/f05.txt", 7.0);
    run_idle();
    float top_y = drawn_y("f06.txt", 1);
    float selected_y = drawn_y("f10.txt", 1, FontStyle::Bold);
    CHECK(top_y == list_rectangle().y + app.ui.metrics.row_height - 7.0f + app.ui.metrics.padding_y && selected_y > top_y);

    shape.is_directory_removed[10] = true;
    shape.added_file_counts[5] = 5;
    install_shape_as_list();
    run_until_rows_are_current(nullptr);
    run_idle();
    CHECK(panel_row_count() == (DIRECTORY_COUNT - 1) * (1 + FILE_COUNT) - FILE_COUNT + 5);
    CHECK(drawn_y("f06.txt", 1) == top_y && drawn_y("f10.txt", 1, FontStyle::Bold) == selected_y);
    CHECK(selected_is(SidePanelTreeKind::Changes, "d30/f10.txt"));

    shape.is_file_removed[30][10] = true;
    shape.is_directory_removed[11] = true;
    shape.added_file_counts[5] = 2;
    install_shape_as_list();
    run_until_rows_are_current(nullptr);
    run_idle();
    CHECK(selected_is(SidePanelTreeKind::Changes, "d30/f11.txt"));
    CHECK(drawn_y("f06.txt", 1) == top_y && drawn_y("f11.txt", 1) == selected_y);

    shape.is_file_removed[30][5] = true;
    shape.is_directory_removed[12] = true;
    shape.added_file_counts[6] = 9;
    install_shape_as_list();
    run_until_rows_are_current(nullptr);
    run_idle();
    CHECK(drawn_y("f06.txt", 1) == top_y && selected_is(SidePanelTreeKind::Changes, "d30/f11.txt"));
    // The directory that was collapsed is still the only one.
    uint32_t row_count = 0;
    const SidePanelRow *rows = side_panel_rows(&app, app.active_project_index, SidePanelTreeKind::Changes, &row_count);
    uint32_t collapsed_row = row_of(SidePanelTreeKind::Changes, "d03");
    CHECK(collapsed_row != INVALID_INDEX && rows[collapsed_row].is_directory && !rows[collapsed_row].is_expanded);
    CHECK(changes_tree()->toggled.path_count == 1 && rows[collapsed_row + 1].is_directory &&
          rows[collapsed_row + 1].is_expanded);
    app_end();
}

// The set of expanded directories at its limit, every path of it in use: the next directory is
// not expanded, by a key or for the active tab's file, and the status line says so each time.
static void test_expanded_set_is_full() {
    begin_made_project("full-set", 900, 500, 1.0f);
    make_directory("real");
    make_file("real/file.txt", "text\n");
    constexpr uint32_t DIRECTORY_LIMIT = SIDE_PANEL_TOGGLED_PATH_LIMIT;
    MadeIndex made;
    made_index_begin(&made, DIRECTORY_LIMIT + 8, (uint64_t)DIRECTORY_LIMIT * 8 + 64);
    uint8_t name[32];
    for (uint32_t directory = 0; directory <= DIRECTORY_LIMIT; directory += 1) {
        made_index_add(&made, 0, numbered_name(name, "d", directory, 5, ""), ProjectFileKind::Directory);
    }
    uint32_t real = made_index_add(&made, 0, string_literal("real"), ProjectFileKind::Directory);
    made_index_add(&made, real, string_literal("file.txt"), ProjectFileKind::File);
    made_index_install(&made);
    for (uint32_t directory = 0; directory < DIRECTORY_LIMIT; directory += 1) {
        CHECK(side_panel_path_set_insert(&files_tree()->toggled, numbered_name(name, "d", directory, 5, "")));
    }
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    run_until_rows_are_current(nullptr);
    CHECK(panel_row_count() == DIRECTORY_LIMIT + 2 && files_tree()->toggled.path_count == DIRECTORY_LIMIT);

    press_key(Key::End, 0);
    press_key(Key::Up, 0);
    CHECK(selected_is(SidePanelTreeKind::Files, "d65536"));
    press_key(Key::Right, 0);
    CHECK(message_is("cannot expand d65536: too many directories are expanded; collapse one first"));
    CHECK(app.status_line.message_kind == MessageKind::Error);
    uint32_t row_count = 0;
    const SidePanelRow *rows = side_panel_rows(&app, app.active_project_index, SidePanelTreeKind::Files, &row_count);
    CHECK(row_count == DIRECTORY_LIMIT + 2 && !rows[DIRECTORY_LIMIT].is_expanded && rows[0].is_expanded);
    CHECK(files_tree()->toggled.path_count == DIRECTORY_LIMIT && rows_are_current());

    CHECK(app_open_path(&app, join(project_directory, "real/file.txt")));
    app_run_until_idle(&app);
    CHECK(active_file_is("file.txt"));
    CHECK(message_is("cannot show real/file.txt in the side panel: too many directories are expanded; collapse one first"));
    CHECK(panel_row_count() == DIRECTORY_LIMIT + 2 && selected_is(SidePanelTreeKind::Files, "d65536"));
    // Said once, not in every frame.
    status_line_set_message(&app, MessageKind::Information, {});
    run_idle();
    CHECK(status_line_message(&app).size == 0);

    // One directory collapsed makes room for one.
    press_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
    press_key(Key::Up, 0);
    press_key(Key::Left, 0);
    CHECK(files_tree()->toggled.path_count == DIRECTORY_LIMIT - 1);
    press_key(Key::Down, 0);
    press_key(Key::Right, 0);
    rows = side_panel_rows(&app, app.active_project_index, SidePanelTreeKind::Files, &row_count);
    CHECK(files_tree()->toggled.path_count == DIRECTORY_LIMIT && rows[DIRECTORY_LIMIT].is_expanded);
    CHECK(status_line_message(&app).size == 0);
    app_end();
}

int main() {
    app_tests_begin();
    test_git_environment_set(files.user_directory);
    platform_test_silence_watches(true);
    test_files_tree_keeps_its_place();
    test_active_file_is_shown_once();
    test_changes_tree_keeps_its_place();
    test_expanded_set_is_full();
    test_files_end(&files);
    return test_finish("app_side_panel_place");
}
