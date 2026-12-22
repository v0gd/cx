#include <cstdio>
#include <cstdlib>
#include <sys/stat.h>

#include "app/app.h"
#include "app/script.h"
#include "app_test_helpers.h"
#include "platform/platform_test.h"

// Paths of the command line that name a place, "file:line" and "file:line:column": the file is
// opened with the caret there, and a path that names something as it stands is opened as it is.

static String directory;

static String make_file(const char *name, uint32_t line_count) {
    StringBuilder text = string_builder_create((uint64_t)line_count * 32, &files.arena);
    for (uint32_t index = 0; index < line_count; index += 1) {
        string_builder_append(&text, string_literal("line "));
        string_builder_append_uint64(&text, index + 1);
        string_builder_append(&text, string_literal(" of the file\n"));
    }
    String path = join(directory, name);
    CHECK(file_write_all(path, string_builder_string(&text)) == FileResult::Ok);
    return path;
}

static String with_place(String path, const char *place) {
    StringBuilder text = string_builder_create(path.size + 64, &files.arena);
    string_builder_append(&text, path);
    string_builder_append(&text, string_from_c_string(place));
    return string_builder_string(&text);
}

static bool caret_is_visible() {
    const Tab *tab = &app.tabs[app_active_tab(&app)];
    const Document *document = &app.documents[tab->document_index].document;
    uint64_t caret_offset = tab->view.selections.items[tab->view.main_selection_index].caret_offset;
    uint64_t top_line = document_line_at_offset(document, tab->view.scroll.top_offset);
    uint64_t caret_line = document_line_at_offset(document, caret_offset);
    return caret_line >= top_line && caret_line < top_line + 20;
}

static void test_file_and_place() {
    String file = make_file("main.cpp", 300);
    String line_paths[] = {with_place(file, ":120")};
    app_begin(1000, 400, 1.0f, line_paths, 1);
    CHECK(run("wait") && active_file_is("main.cpp") && message_is(""));
    CHECK(status_has_item("line 120, column 1") && caret_is_visible());
    app_end();

    // The session of that run has the caret in line 120: the place of the command line wins.
    String column_paths[] = {with_place(file, ":7:4")};
    app_begin_again(1000, 400, 1.0f, column_paths, 1);
    CHECK(run("wait") && active_file_is("main.cpp") && message_is(""));
    CHECK(status_has_item("line 7, column 4") && used_document_count() == 1);
    app_end();

    // A place behind the end is the end, as it is for go to line.
    String far_paths[] = {with_place(file, ":99999999999999999999:3")};
    app_begin(1000, 400, 1.0f, far_paths, 1);
    CHECK(run("wait") && status_has_item("line 301, column 1") && caret_is_visible());
    app_end();
}

static void test_paths_that_are_no_place() {
    // A file whose name ends like a place is opened as it is.
    String odd = make_file("odd:12", 40);
    app_begin(1000, 400, 1.0f, &odd, 1);
    CHECK(run("wait") && active_file_is("odd:12") && status_has_item("line 1, column 1") && message_is(""));
    app_end();
    String odd_paths[] = {with_place(odd, ":3")};
    app_begin(1000, 400, 1.0f, odd_paths, 1);
    CHECK(run("wait") && active_file_is("odd:12") && status_has_item("line 3, column 1"));
    app_end();

    // Nothing has the name with or without the place: the message names the path as it was given.
    String missing_paths[] = {with_place(join(directory, "missing.txt"), ":5")};
    app_begin(1000, 400, 1.0f, missing_paths, 1);
    CHECK(app.project_count == 0 && message_starts_with("cannot open "));
    CHECK(string_ends_with(status_line_message(&app), string_literal("missing.txt:5: no such file")));
    app_end();

    // A place behind a directory opens the directory as a project; a place that is not finished
    // is no place.
    String directory_paths[] = {with_place(directory, ":3"), with_place(odd, ":")};
    app_begin(1000, 400, 1.0f, directory_paths, 2);
    CHECK(app.project_count == 1 && app_active_tab(&app) == INVALID_INDEX);
    CHECK(string_ends_with(status_line_message(&app), string_literal("odd:12:: no such file")));
    app_end();
}

static void test_several_places() {
    String first = make_file("first.txt", 100);
    String second = make_file("second.txt", 100);
    String paths[] = {with_place(first, ":10"), with_place(second, ":20")};
    app_begin(1000, 400, 1.0f, paths, 2);
    CHECK(run("wait") && active_file_is("second.txt") && status_has_item("line 20, column 1"));
    CHECK(run("key Control+Shift+Tab\nwait") && active_file_is("first.txt") && status_has_item("line 1, column 1"));
    app_end();
}

int main() {
    app_tests_begin();
    platform_test_silence_watches(true);
    directory = test_path(&files, "places");
    CHECK(mkdir(test_c_string(directory), 0755) == 0);

    test_file_and_place();
    test_paths_that_are_no_place();
    test_several_places();

    test_files_end(&files);
    return test_finish("app_open_at_place");
}
