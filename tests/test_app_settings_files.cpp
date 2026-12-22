#include <cstdio>
#include <cstdlib>

#include "app/app.h"
#include "app/script.h"
#include "app_test_helpers.h"

// The settings file and theme files as the application reads them at start and when they change,
// the commands that go with them (open settings, font size, soft wrap), and what a document says
// about itself when it is loaded: indentation, invalid UTF-8, a file that is kept byte for byte.

static String tree;
static String settings_directory;
static String settings_path;

static void write_settings(const char *text) {
    CHECK(file_write_all(settings_path, string_from_c_string(text)) == FileResult::Ok);
}

static void write_theme(const char *name, const char *text) {
    StringBuilder path = string_builder_create(2048, &files.arena);
    string_builder_append(&path, settings_directory);
    string_builder_append(&path, string_literal("/themes/"));
    string_builder_append(&path, string_from_c_string(name));
    string_builder_append(&path, string_literal(".theme"));
    CHECK(file_write_all(string_builder_string(&path), string_from_c_string(text)) == FileResult::Ok);
}

static void send_settings_change() {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::DirectoryChange;
    event.watch_id = app.settings_watch_id;
    app_run_frame(&app, &event, 1);
}

static bool color_is(ThemeColor color, uint8_t red, uint8_t green, uint8_t blue) {
    Color found = app.theme.colors[(uint32_t)color];
    return found.red == red && found.green == green && found.blue == blue;
}

static void test_settings_at_start() {
    String path = join(tree, "text.txt");
    CHECK(test_file_write(path, string_literal("some text\n")));
    // No settings file: the defaults, the dark theme, nothing to report, and no file is created.
    unlink(test_c_string(settings_path));
    app_begin(1000, 400, 1.0f, &path, 1);
    Settings defaults = {};
    settings_set_defaults(&defaults);
    CHECK(message_is("") && app.settings.tab_width == defaults.tab_width && app.theme.is_dark);
    CHECK(string_equals(app.theme.name, string_literal("dark")) && access(test_c_string(settings_path), F_OK) != 0);
    CHECK(app.settings_watch_id != INVALID_INDEX && app.atlas.font_size == app.theme.font_size);
    app_end();

    // Mistakes are skipped; the lines are named, and what is wrong with the first.
    write_settings("tab_width = 3\nfnot_size = 12\nindent_width = 2\nwrap_lines = maybe\nno equals sign\nfont_size = 15\n");
    app_begin(1000, 400, 1.0f, &path, 1);
    CHECK(message_is("settings: lines 2, 4, 5 cannot be used; line 2: unknown key 'fnot_size'"));
    CHECK(app.status_line.message_kind == MessageKind::Warning);
    CHECK(app.settings.tab_width == 3 && app.settings.indent_width == 2 && !app.settings.should_wrap_lines);
    CHECK(app.atlas.font_size == 15.0f && status_has_item("2 spaces"));
    save_frame("settings_problem_1x");
    // The file is read again when it changes: the document takes the new indentation, and what
    // was reported about the old file is taken back.
    write_settings("indent_with_spaces = false\ntheme = light\n");
    send_settings_change();
    CHECK(run("wait") && message_is(""));
    CHECK(status_has_item("tab characters") && !app.theme.is_dark && app.atlas.font_size == app.theme.font_size);
    CHECK(string_equals(app.theme.name, string_literal("light")));
    // The change reported as the system reports it to the watch of the settings directory. What
    // the system itself reports has tests/test_app_system_watches.cpp.
    write_settings("tab_width = 7\n");
    app_report_change(settings_path);
    app_run_platform_frame(0.0);
    CHECK(run("wait"));
    CHECK(app.settings.tab_width == 7 && app.theme.is_dark && status_has_item("4 spaces"));
    app_end();

    // A settings file that cannot be read.
    CHECK(chmod(test_c_string(settings_path), 0) == 0);
    app_begin(1000, 400, 1.0f, &path, 1);
    CHECK(message_is("the default settings are used, cannot read settings: permission denied"));
    CHECK(app.settings.tab_width == defaults.tab_width);
    app_end();
    CHECK(chmod(test_c_string(settings_path), 0644) == 0);
}

static void test_themes() {
    String path = join(tree, "code.cpp");
    CHECK(test_file_write(path, string_literal("// a comment\nint main() {\n    return \"text\"[0] + 42;\n}\n")));
    write_settings("theme = light\n");
    app_begin(1000, 400, 2.0f, &path, 1);
    CHECK(message_is("") && !app.theme.is_dark && string_equals(app.theme.name, string_literal("light")));
    save_frame("theme_light_2x");
    app_end();

    write_theme("mine", "inherits = light\neditor_background = #102030\ntext = red\ncaret = #FFFFFF\nfont_size = 17\n");
    write_settings("theme = mine\n");
    app_begin(1000, 400, 1.0f, &path, 1);
    CHECK(message_starts_with("theme mine line 3: ") &&
          !string_ends_with(status_line_message(&app), string_literal("more)")));
    CHECK(color_is(ThemeColor::EditorBackground, 0x10, 0x20, 0x30) && color_is(ThemeColor::Caret, 0xFF, 0xFF, 0xFF));
    CHECK(!app.theme.is_dark && string_equals(app.theme.name, string_literal("mine")) && app.atlas.font_size == 17.0f);
    // The font size of the settings goes before the one of the theme. A theme file that changes
    // is read again like the settings file.
    write_settings("theme = mine\nfont_size = 11\n");
    write_theme("mine", "editor_background = #405060\n");
    send_settings_change();
    CHECK(run("wait") && color_is(ThemeColor::EditorBackground, 0x40, 0x50, 0x60) && app.theme.is_dark);
    CHECK(app.atlas.font_size == 11.0f);
    app_end();

    const char *missing[] = {"theme = nowhere\n", "theme = ../settings\n", "theme = .hidden\n", "theme = a/b\n"};
    for (const char *text : missing) {
        write_settings(text);
        app_begin(1000, 400, 1.0f, &path, 1);
        CHECK(message_starts_with("the dark theme is used, cannot read theme ") &&
              string_ends_with(status_line_message(&app), string_literal(": no such file")));
        CHECK(app.theme.is_dark && string_equals(app.theme.name, string_literal("dark")));
        app_end();
    }
    write_settings("font_family = No Such Family 4711\ntab_width = 99\n");
    app_begin(1000, 400, 1.0f, &path, 1);
    CHECK(message_is("settings line 2: out of range, using the nearest allowed value for 'tab_width'; settings: the font "
                     "family 'No Such Family 4711' does not exist or is not monospaced; the system font is used"));
    CHECK(app.atlas.is_fallback_font && app.settings.tab_width == TAB_WIDTH_LIMIT);
    app_end();
    write_settings("font_family = No Such Family 4711\n");
    app_begin(1000, 400, 1.0f, &path, 1);
    CHECK(message_is(
        "settings: the font family 'No Such Family 4711' does not exist or is not monospaced; the system font is used"));
    app_end();
    unlink(test_c_string(settings_path));
}

// Every line that cannot be used is named at once, for both files, and a report of the watch
// that finds both files with the bytes they had says nothing again.
static void test_problems_are_said_once_and_whole() {
    String path = join(tree, "text.txt");
    CHECK(test_file_write(path, string_literal("some text\n")));
    const char *theme_text = "inherits = solarized\ntext = #102030\n\ncaret = white\n# a comment\nno equals sign\n"
                             "border = #1\n\n\n\n\ntoken_keyword = #102030 heavy\n";
    write_theme("mine", theme_text);
    write_settings("theme = mine\n");
    app_begin(1400, 400, 1.0f, &path, 1);
    const char *theme_report = "theme mine: lines 1, 4, 6, 7, 12 cannot be used; line 1: unknown built-in theme 'solarized'";
    CHECK(message_is(theme_report) && app.status_line.message_kind == MessageKind::Warning);
    save_frame("settings_problems_all_lines_1x");

    // The warning goes with the next thing the user does, as every warning does, and a report
    // of the watch about files that did not change does not bring it back.
    CHECK(run("key Right\nwait") && message_is(""));
    send_settings_change();
    CHECK(run("wait") && message_is(""));
    write_theme("mine", theme_text);
    write_settings("theme = mine\n");
    send_settings_change();
    CHECK(run("wait") && message_is(""));
    // A file that changed is reported again, with the problems of both.
    write_settings("theme = mine\ntab_width = many\n");
    send_settings_change();
    CHECK(run("wait"));
    CHECK(message_is("settings line 2: expected a whole number, found 'many'; theme mine: lines 1, 4, 6, 7, 12 cannot be "
                     "used; line 1: unknown built-in theme 'solarized'"));
    CHECK(run("key Right\nwait") && message_is(""));
    send_settings_change();
    CHECK(run("wait") && message_is(""));
    write_theme("mine", "text = #102030\ncaret = white\n");
    send_settings_change();
    CHECK(run("wait"));
    CHECK(message_is("settings line 2: expected a whole number, found 'many'; theme mine line 2: expected a color such as "
                     "#1E1F22, found 'white'"));
    // Put right, the report goes; and nothing is said about files without problems that are read again.
    write_theme("mine", "text = #102030\n");
    write_settings("theme = mine\n");
    send_settings_change();
    CHECK(run("wait") && message_is(""));
    send_settings_change();
    CHECK(run("wait") && message_is(""));
    app_end();

    // More lines than the report holds numbers of.
    StringBuilder many = string_builder_create(4096, &files.arena);
    for (uint32_t index = 0; index < 40; index += 1) string_builder_append(&many, string_literal("unknown = 1\n"));
    CHECK(file_write_all(settings_path, string_builder_string(&many)) == FileResult::Ok);
    app_begin(1400, 400, 1.0f, &path, 1);
    CHECK(
        message_is("settings: lines 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 and 24 more cannot be used; line "
                   "1: unknown key 'unknown'"));
    app_end();
    unlink(test_c_string(settings_path));
}

static void test_open_settings() {
    unlink(test_c_string(settings_path));
    app_begin(1000, 400, 1.0f, &tree, 1);
    CHECK(run("key Command+,\nwait") && active_file_is("settings") && app.project_count == 2);
    CHECK(test_file_equals(settings_path, settings_default_text()));
    CHECK(string_equals(document_bytes(&app.documents[active_document()].document, &files.arena), settings_default_text()));
    CHECK(message_is("") && string_equals(project_path(&app, app.active_project_index), settings_directory));
    // Edited and saved in the editor, the settings apply at once; an existing file is not replaced.
    CHECK(run("key Command+Down\ntext tab_width = 9\nkey Return\ntext bad line\nkey Command+S\nwait"));
    send_settings_change();
    CHECK(run("wait") && app.settings.tab_width == 9 && message_starts_with("settings line "));
    CHECK(run("key Command+W\nwait\nkey Command+,\nwait") && active_file_is("settings") && app.project_count == 2);
    CHECK(string_ends_with(document_bytes(&app.documents[active_document()].document, &files.arena),
                           string_literal("tab_width = 9\nbad line")));
    app_end();
    unlink(test_c_string(settings_path));
}

static void test_font_size_and_soft_wrap() {
    String path = join(tree, "long.txt");
    StringBuilder text = string_builder_create(4096, &files.arena);
    for (uint32_t word = 0; word < 60; word += 1) string_builder_append(&text, string_literal("word after word "));
    string_builder_append(&text, string_literal("\nsecond line\n"));
    CHECK(test_file_write(path, string_builder_string(&text)));
    write_settings("font_size = 13\n");
    app_begin(1000, 400, 2.0f, &path, 1);
    float cell_width = app.atlas.cell_width;
    CHECK(app.atlas.font_size == 13.0f && run("key Command+=\nwait") && message_is("font size 14"));
    CHECK(app.atlas.font_size == 14.0f && app.atlas.cell_width > cell_width &&
          app.ui.metrics.cell_width == app.atlas.cell_width);
    CHECK(run("key Command+Plus\nkey Command+Plus\nwait") && message_is("font size 16") && app_font_size(&app) == 16.0f);
    CHECK(run("key Command+-\nwait") && message_is("font size 15") && app.atlas.font_size == 15.0f);
    // The chosen size stays when the settings are read again, until it is reset.
    send_settings_change();
    CHECK(run("wait") && app.atlas.font_size == 15.0f);
    CHECK(run("key Command+0\nwait") && message_is("font size 13") && app.atlas.font_size == 13.0f);
    CHECK(app.chosen_font_size == 0.0f && app.atlas.cell_width == cell_width);
    StringBuilder steps = string_builder_create(4096, &files.arena);
    for (uint32_t index = 0; index < 20; index += 1) string_builder_append(&steps, string_literal("key Command+=\n"));
    string_builder_append(&steps, string_literal("wait\n"));
    string_builder_append_byte(&steps, 0);
    CHECK(run((const char *)steps.data) && message_is("font size 33") && app.atlas.font_size == 33.0f);
    save_frame("font_size_large_2x");
    for (uint32_t round = 0; round < 4; round += 1) CHECK(run((const char *)steps.data));
    CHECK(message_is("font size 96, the largest") && app.atlas.font_size == FONT_SIZE_MAXIMUM);
    save_frame("font_size_largest_2x");
    steps.size = 0;
    for (uint32_t index = 0; index < 100; index += 1) string_builder_append(&steps, string_literal("key Command+-\n"));
    string_builder_append(&steps, string_literal("wait\n"));
    string_builder_append_byte(&steps, 0);
    CHECK(run((const char *)steps.data) && message_is("font size 6, the smallest") &&
          app.atlas.font_size == FONT_SIZE_MINIMUM);
    save_frame("font_size_smallest_2x");
    CHECK(run("key Command+0\nkey Command+-\nkey Command+-\nkey Command+-\nkey Command+-\nwait") &&
          message_is("font size 9"));
    save_frame("font_size_small_2x");
    CHECK(run("key Command+0\nwait"));

    // Soft wrap: the long line takes several rows, so the second line moves down.
    CHECK(!app.settings.should_wrap_lines && run("key Option+Command+Z\nwait") && message_is("soft wrap on"));
    CHECK(app.settings.should_wrap_lines);
    save_frame("soft_wrap_on_2x");
    CHECK(run("key Command+Down\nwait") && status_has_item("line 3, column 1"));
    CHECK(run("key Option+Command+Z\nwait") && message_is("soft wrap off") && !app.settings.should_wrap_lines);
    save_frame("soft_wrap_off_2x");
    app_end();
    unlink(test_c_string(settings_path));
}

int main() {
    app_tests_begin();
    tree = test_path(&files, "tree");
    CHECK(mkdir(test_c_string(tree), 0755) == 0);
    CHECK(user_directory_path(UserDirectory::Settings, &files.arena, &settings_directory) == FileResult::Ok);
    // Everything below writes there, so it must be the directory of this test and nothing else.
    if (!string_starts_with(settings_directory, files.user_directory)) {
        fprintf(stderr, "the settings directory is not inside the test directory\n");
        return 1;
    }
    settings_path = join(settings_directory, "settings");

    test_settings_at_start();
    test_themes();
    test_problems_are_said_once_and_whole();
    test_open_settings();
    test_font_size_and_soft_wrap();

    test_files_end(&files);
    return test_finish("app_settings_files");
}
