#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "platform/platform_test.h"
#include "test_app_side_panel_fixture.h"

// What a press on a row of the files tree opens, for everything a row can name by the time it is
// pressed: a file, a file that is open already, a link, a pipe, something that is gone or is a
// directory by now, a file of a gigabyte, and a project or an editor that has no room for a tab.
// The watches are silent: the index is as old as the test says, and the rows under a press do
// not change between the frame that places it and the frame that takes it.

static uint32_t row_of(const char *path) {
    uint32_t row_count = 0;
    side_panel_rows(&app, app.active_project_index, SidePanelTreeKind::Files, &row_count);
    uint8_t bytes[PROJECT_FILE_PATH_SIZE_LIMIT];
    for (uint32_t row_index = 0; row_index < row_count; row_index += 1) {
        uint64_t size = 0;
        bool has_path = side_panel_row_path(&app, app.active_project_index, SidePanelTreeKind::Files, row_index, bytes,
                                            sizeof(bytes), &size);
        if (has_path && string_equals({bytes, size}, string_from_c_string(path))) return row_index;
    }
    return INVALID_INDEX;
}

static uint32_t used_tab_count() {
    uint32_t count = 0;
    for (uint32_t index = 0; index < APP_TAB_LIMIT; index += 1) count += app.tabs[index].is_used ? 1 : 0;
    return count;
}

static void link_to(const char *target, const char *relative_path) {
    CHECK(symlink(target, test_c_string(join(project_directory, relative_path))) == 0);
}

// Two presses in quick succession at the same place, as the platform reports them.
static void press_row_twice(uint32_t row_index) {
    run_idle();
    uint32_t row_count = 0;
    side_panel_rows(&app, app.active_project_index, panel()->shown_tree, &row_count);
    ListView view = list_view(row_count);
    CHECK(row_index < row_count && row_is_in_view(&view, row_index));
    PlatformEvent event = {};
    event.x = view.rows.x + view.rows.width / 2.0f;
    event.y = row_y(&view, row_index) + view.row_height / 2.0f;
    event.button = PointerButton::Left;
    event.kind = PlatformEventKind::PointerMove;
    app_run_frame(&app, &event, 1);
    for (uint8_t press_count = 1; press_count <= 2; press_count += 1) {
        event.press_count = press_count;
        event.kind = PlatformEventKind::PointerPress;
        app_run_frame(&app, &event, 1);
        event.kind = PlatformEventKind::PointerRelease;
        app_run_frame(&app, &event, 1);
    }
    app_run_until_idle(&app);
}

static void make_opening_project() {
    project_directory = test_path(&files, "opening");
    String outside = test_path(&files, "outside");
    CHECK(mkdir(test_c_string(project_directory), 0755) == 0 && mkdir(test_c_string(outside), 0755) == 0);
    CHECK(test_file_write(join(outside, "target.txt"), string_literal("outside\n")));
    make_directory("sub");
    make_file("a.txt", "a\n");
    make_file("gone.txt", "gone\n");
    make_file("sub/b.txt", "b\n");
    make_file("was-file", "file\n");
    CHECK(mkfifo(test_c_string(join(project_directory, "pipe")), 0644) == 0);
    link_to("a.txt", "link-file");
    link_to("../outside/target.txt", "link-out");
    link_to("sub", "link-directory");
    link_to("nowhere", "link-nowhere");
    int descriptor = open(test_c_string(join(project_directory, "gigabyte.bin")), O_CREAT | O_WRONLY, 0644);
    CHECK(descriptor >= 0 && ftruncate(descriptor, (off_t)1 << 30) == 0);
    if (descriptor >= 0) close(descriptor);
    String resolved = {};
    CHECK(file_path_resolve(project_directory, &files.arena, &resolved) == FileResult::Ok);
    project_directory = resolved;
}

static void test_opening_files() {
    make_opening_project();
    app_begin(1400, 900, 2.0f, &project_directory, 1);
    uint32_t project_index = app.active_project_index;
    CHECK(row_of("a.txt") != INVALID_INDEX && used_tab_count() == 0);

    // A file, and the same file again: one tab, and the panel keeps the keyboard.
    press_row(row_of("a.txt"));
    CHECK(active_file_is("a.txt") && used_tab_count() == 1 && app.focus == Focus::SidePanel);
    uint32_t first_tab = app_active_tab(&app);
    press_row(row_of("a.txt"));
    CHECK(app_active_tab(&app) == first_tab && used_tab_count() == 1 && used_document_count() == 1);
    // Two presses in quick succession keep the tab, which is the preview tab until then
    // (test_app_tab_preview.cpp), and open one tab; on a directory they are two toggles.
    CHECK(app.tabs[first_tab].is_preview);
    press_row_twice(row_of("a.txt"));
    CHECK(app_active_tab(&app) == first_tab && used_tab_count() == 1 && !app.tabs[first_tab].is_preview);
    press_row_twice(row_of("gone.txt"));
    CHECK(active_file_is("gone.txt") && used_tab_count() == 2 && used_document_count() == 2);
    press_row_twice(row_of("sub"));
    CHECK(row_of("sub/b.txt") == INVALID_INDEX && app.focus == Focus::SidePanel);
    press_row(row_of("sub"));
    press_row_twice(row_of("sub/b.txt"));
    CHECK(active_file_is("b.txt") && used_tab_count() == 3);

    // A link to a file opens the file it points to: the tab the file has already, and for a file
    // outside the project a tab of this project.
    press_row(row_of("link-file"));
    CHECK(app_active_tab(&app) == first_tab && used_tab_count() == 3);
    press_row_twice(row_of("link-out"));
    CHECK(active_file_is("target.txt") && used_tab_count() == 4 &&
          app.tabs[app_active_tab(&app)].project_index == project_index);
    CHECK(!path_is_inside(project_directory, app_document_path(&app, active_document())));
    uint32_t outside_tab = app_active_tab(&app);
    // A link to a directory and a link to nothing say what they are; no tab, and the panel keeps the keyboard.
    press_row(row_of("link-directory"));
    CHECK(message_is("cannot open link-directory: it is a symbolic link to a directory"));
    CHECK(app_active_tab(&app) == outside_tab && used_tab_count() == 4 && app.focus == Focus::SidePanel);
    press_row(row_of("link-nowhere"));
    CHECK(message_starts_with("cannot open link-nowhere: ") && used_tab_count() == 4 && app.focus == Focus::SidePanel);

    // What the index still lists and the disk no longer has as a file.
    CHECK(unlink(test_c_string(join(project_directory, "was-file"))) == 0);
    CHECK(mkdir(test_c_string(join(project_directory, "was-file")), 0755) == 0);
    press_row(row_of("was-file"));
    CHECK(message_is("cannot open was-file: it is a directory now") && used_tab_count() == 4);
    CHECK(unlink(test_c_string(join(project_directory, "sub/b.txt"))) == 0);
    press_row(row_of("sub/b.txt"));
    CHECK(active_file_is("b.txt") && used_tab_count() == 4);
    // The changes are reported: the rows are those of the disk again, and a press finds its row.
    uint32_t watch_id = app.projects[project_index].watch_id;
    platform_test_add_watch_change(watch_id, string_literal(""), false);
    platform_test_add_watch_change(watch_id, string_literal("sub"), false);
    PlatformEvent events[16];
    app_run_frame(&app, events, platform_wait_events(events, 16, 0.0));
    app_run_until_idle(&app);
    CHECK(row_of("sub/b.txt") == INVALID_INDEX && row_of("was-file") != INVALID_INDEX);
    uint32_t row_count = 0;
    CHECK(side_panel_rows(&app, project_index, SidePanelTreeKind::Files, &row_count)[row_of("was-file")].is_directory);
    press_row(row_of("gone.txt"));
    CHECK(active_file_is("gone.txt") && used_tab_count() == 4);
    CHECK(unlink(test_c_string(join(project_directory, "gone.txt"))) == 0);
    uint32_t document_count = used_document_count();
    // A pipe is no file to load, and nothing waits for someone to write into it.
    press_row(row_of("pipe"));
    CHECK(run("wait") && used_document_count() == document_count);
    CHECK(message_starts_with("cannot load ") && used_tab_count() == 4);
    CHECK(string_ends_with(status_line_message(&app), string_literal("/pipe: it is not a regular file")));

    // A gigabyte: the press costs a few system calls, the bytes are a job's.
    side_panel_rows(&app, project_index, SidePanelTreeKind::Files, &row_count);
    ListView view = list_view(row_count);
    PlatformEvent press = {};
    press.kind = PlatformEventKind::PointerPress;
    press.x = view.rows.x + view.rows.width / 2.0f;
    press.y = row_y(&view, row_of("gigabyte.bin")) + view.row_height / 2.0f;
    press.button = PointerButton::Left;
    press.press_count = 1;
    send_pointer(PlatformEventKind::PointerMove, press.x, press.y);
    double press_milliseconds = frame_milliseconds(&press);
    CHECK(active_file_is("gigabyte.bin") && used_tab_count() == 5 && press_milliseconds < 100.0);
    printf("the frame of a press on a file of a gigabyte: %.3f ms of the main loop thread\n", press_milliseconds);
    send_pointer(PlatformEventKind::PointerRelease, press.x, press.y);

    // A file that is gone and has a tab: its own row and the row of a link to it both show the
    // tab, for a file inside the project and for one outside of it.
    CHECK(unlink(test_c_string(join(project_directory, "a.txt"))) == 0);
    CHECK(unlink(test_c_string(join(path_directory(project_directory), "outside/target.txt"))) == 0);
    uint32_t tab_count = used_tab_count();
    press_row(row_of("gone.txt"));
    CHECK(active_file_is("gone.txt") && used_tab_count() == tab_count && app.focus == Focus::SidePanel);
    press_row(row_of("a.txt"));
    CHECK(app_active_tab(&app) == first_tab && app.focus == Focus::SidePanel);
    press_row(row_of("gone.txt"));
    press_row(row_of("link-file"));
    CHECK(app_active_tab(&app) == first_tab && app.status_line.message_kind == MessageKind::Information &&
          app.focus == Focus::SidePanel);
    press_row(row_of("link-out"));
    CHECK(app_active_tab(&app) == outside_tab && app.status_line.message_kind == MessageKind::Information &&
          used_tab_count() == tab_count);
    // A link whose target never had a tab says that it cannot be opened, as before.
    press_row(row_of("link-nowhere"));
    CHECK(message_starts_with("cannot open link-nowhere: ") && app_active_tab(&app) == outside_tab);
    app_end();
}

// A file that a tab of another project shows gets a tab of its own project, with the same document.
static void test_file_open_in_another_project() {
    project_directory = test_path(&files, "first");
    String second = test_path(&files, "second");
    CHECK(mkdir(test_c_string(project_directory), 0755) == 0 && mkdir(test_c_string(second), 0755) == 0);
    make_file("shared.txt", "shared\n");
    String paths[2];
    CHECK(file_path_resolve(project_directory, &files.arena, &paths[0]) == FileResult::Ok);
    CHECK(file_path_resolve(second, &files.arena, &paths[1]) == FileResult::Ok);
    project_directory = paths[0];
    app_begin(1400, 900, 2.0f, paths, 2);
    CHECK(app.project_count == 2);
    uint32_t second_project = project_find_containing(&app, paths[1]);
    uint32_t first_project = project_find_containing(&app, paths[0]);
    uint32_t second_tab = tab_open(&app, second_project, join(paths[0], "shared.txt"));
    CHECK(second_tab != INVALID_INDEX && run("wait") && used_document_count() == 1);
    project_select(&app, first_project);
    run_idle();
    press_row(row_of("shared.txt"));
    uint32_t tab_index = app_active_tab(&app);
    CHECK(tab_index != second_tab && app.tabs[tab_index].project_index == first_project && used_tab_count() == 2);
    CHECK(app.tabs[tab_index].document_index == app.tabs[second_tab].document_index && used_document_count() == 1);
    CHECK(app.focus == Focus::SidePanel);
    app_end();
}

// No room for another tab: the message of the core, no tab, and the panel keeps the keyboard.
static void test_no_room_for_a_tab() {
    project_directory = test_path(&files, "full");
    CHECK(mkdir(test_c_string(project_directory), 0755) == 0);
    make_file("one.txt", "one\n");
    make_file("two.txt", "two\n");
    String resolved = {};
    CHECK(file_path_resolve(project_directory, &files.arena, &resolved) == FileResult::Ok);
    project_directory = resolved;
    app_begin(1400, 900, 2.0f, &project_directory, 1);
    uint32_t project_index = app.active_project_index;
    press_row(row_of("one.txt"));
    CHECK(active_file_is("one.txt") && run("wait"));
    uint32_t one_tab = app_active_tab(&app);
    // Every further tab of the project shows the same document, so only the tabs run out.
    while (project_has_room_for_tab(&app, project_index)) {
        tab_open_document(&app, project_index, app.tabs[one_tab].document_index);
    }
    CHECK(app.projects[project_index].tab_count == PROJECT_TAB_LIMIT);
    uint32_t last_tab = app_active_tab(&app);
    status_line_set_message(&app, MessageKind::Information, {});
    press_row(row_of("two.txt"));
    CHECK(status_line_message(&app).size > 0 && app.status_line.message_kind != MessageKind::Information);
    CHECK(app_active_tab(&app) == last_tab && used_tab_count() == PROJECT_TAB_LIMIT && used_document_count() == 1);
    CHECK(app.focus == Focus::SidePanel && files_tree()->selected_row == row_of("two.txt"));
    // The file that has a tab is still shown by a press.
    press_row(row_of("one.txt"));
    CHECK(active_file_is("one.txt") && used_tab_count() == PROJECT_TAB_LIMIT && app.focus == Focus::SidePanel);
    app_end();
}

int main() {
    app_tests_begin();
    platform_test_silence_watches(true);
    test_opening_files();
    test_file_open_in_another_project();
    test_no_room_for_a_tab();
    test_files_end(&files);
    return test_finish("app_side_panel_opening");
}
