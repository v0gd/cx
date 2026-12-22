#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <mach/mach.h>

#include "app/app.h"
#include "app/script.h"
#include "app_test_helpers.h"

// Settings and theme files that are read again and again or are not what they should be, font
// sizes and scale factors at their limits, and what a view shows after soft wrap is switched.

static String tree;
static String settings_directory;
static String settings_path;

static void write_settings(String text) {
    CHECK(file_write_all(settings_path, text) == FileResult::Ok);
}

static String theme_path(const char *name) {
    StringBuilder path = string_builder_create(2048, &files.arena);
    string_builder_append(&path, settings_directory);
    string_builder_append(&path, string_literal("/themes/"));
    string_builder_append(&path, string_from_c_string(name));
    string_builder_append(&path, string_literal(".theme"));
    return string_builder_string(&path);
}

static void send_settings_change() {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::DirectoryChange;
    event.watch_id = app.settings_watch_id;
    app_run_frame(&app, &event, 1);
    app_run_until_idle(&app);
}

static String text_path() {
    String path = join(tree, "text.txt");
    StringBuilder text = string_builder_create(1 << 16, &files.arena);
    for (uint32_t line = 0; line < 400; line += 1) {
        string_builder_append(&text, string_literal("line "));
        string_builder_append_uint64(&text, line);
        string_builder_append(&text, string_literal(" with words that go on and on, far beyond the right edge of a window, "
                                                    "so that soft wrap has something to wrap into a second row\n"));
    }
    CHECK(test_file_write(path, string_builder_string(&text)));
    return path;
}

// The number of frames the application had drawn when its glyph atlas was created: it changes when
// the atlas is created anew, and with nothing else.
static uint64_t atlas_created_frame() {
    return app.drawn_frame_count + 1 - app.atlas.frame_index;
}

// Settings that are read again and ask for the same font leave the glyph atlas as it is, and a
// read that finds no problem takes back what an earlier read said.
static void test_settings_read_again() {
    String path = text_path();
    write_settings(string_literal("tab_width = 3\nfnot_size = 12\n"));
    app_begin(1000, 400, 1.0f, &path, 1);
    CHECK(message_is("settings line 2: unknown key 'fnot_size'") && app.status_line.message_kind == MessageKind::Warning);
    uint64_t created_frame = atlas_created_frame();
    uint32_t glyph_count = app.atlas.glyph_count;
    CHECK(glyph_count > 0);
    for (uint32_t round = 0; round < 3; round += 1) send_settings_change();
    CHECK(atlas_created_frame() == created_frame && app.atlas.glyph_count == glyph_count && app.atlas.made_glyph_count == 0);
    CHECK(message_is("settings line 2: unknown key 'fnot_size'"));

    // The mistake is corrected: nothing is left to say.
    write_settings(string_literal("tab_width = 3\n"));
    send_settings_change();
    CHECK(message_is("") && atlas_created_frame() == created_frame && app.settings.tab_width == 3);
    // What somebody else said in the meantime stays.
    write_settings(string_literal("tab_width = 3\nfnot_size = 12\n"));
    send_settings_change();
    CHECK(message_is("settings line 2: unknown key 'fnot_size'"));
    status_line_set_message(&app, MessageKind::Warning, string_literal("something else went wrong"));
    write_settings(string_literal("tab_width = 5\n"));
    send_settings_change();
    CHECK(message_is("something else went wrong") && app.settings.tab_width == 5);
    status_line_set_message(&app, MessageKind::Information, string_literal(""));
    // An error that is shown keeps its place when a read has problems to report, and it stays
    // when the next read finds none: the report was dropped, so the message is nobody's to remove.
    status_line_set_message(&app, MessageKind::Error, string_literal("something failed"));
    write_settings(string_literal("tab_width = 5\nfnot_size = 12\n"));
    send_settings_change();
    CHECK(message_is("something failed") && app.status_line.message_kind == MessageKind::Error);
    write_settings(string_literal("tab_width = 6\n"));
    send_settings_change();
    CHECK(message_is("something failed") && app.settings.tab_width == 6);
    status_line_set_message(&app, MessageKind::Information, string_literal(""));

    // Another theme and other colors need no new atlas; another size, family or row height does.
    write_settings(string_literal("theme = light\n"));
    send_settings_change();
    CHECK(!app.theme.is_dark && atlas_created_frame() == created_frame && message_is(""));
    write_settings(string_literal("theme = light\nfont_size = 17\n"));
    send_settings_change();
    CHECK(atlas_created_frame() != created_frame && app.atlas.font_size == 17.0f);
    created_frame = atlas_created_frame();
    float cell_height = app.atlas.cell_height;
    write_settings(string_literal("theme = light\nfont_size = 17\nrow_height = 2\n"));
    send_settings_change();
    CHECK(atlas_created_frame() != created_frame && app.atlas.cell_height > cell_height);
    created_frame = atlas_created_frame();
    write_settings(string_literal("theme = light\nfont_size = 17\nrow_height = 2\nfont_family = Menlo\n"));
    send_settings_change();
    CHECK(atlas_created_frame() != created_frame && !app.atlas.is_fallback_font && message_is(""));
    created_frame = atlas_created_frame();
    send_settings_change();
    CHECK(atlas_created_frame() == created_frame);
    // A family that does not exist is reported once for the file that names it, and its atlas is kept too.
    write_settings(string_literal("font_family = No Such Family 4711\n"));
    send_settings_change();
    CHECK(app.atlas.is_fallback_font && message_starts_with("settings: the font family 'No Such Family 4711'"));
    created_frame = atlas_created_frame();
    status_line_set_message(&app, MessageKind::Information, string_literal(""));
    send_settings_change();
    CHECK(atlas_created_frame() == created_frame && message_is(""));
    // The chosen font size goes with the settings as before.
    write_settings(string_literal(""));
    send_settings_change();
    CHECK(message_is("") && run("key Command+=\nwait") && app.atlas.font_size == app.theme.font_size + 1.0f);
    created_frame = atlas_created_frame();
    send_settings_change();
    CHECK(atlas_created_frame() == created_frame && app.atlas.font_size == app.theme.font_size + 1.0f);
    app_end();
    unlink(test_c_string(settings_path));
}

static String repeated(const char *text, uint64_t size) {
    StringBuilder bytes = string_builder_create(size, &files.arena);
    String part = string_from_c_string(text);
    while (bytes.size + part.size <= size) string_builder_append(&bytes, part);
    return string_builder_string(&bytes);
}

// Whatever lies where the settings file and the theme file should be, the application starts with
// its defaults, says what is wrong, and reads a good file when one appears.
static void test_unusable_files() {
    String path = text_path();
    Settings defaults = {};
    settings_set_defaults(&defaults);
    uint64_t seed = 99;
    String random = test_random_bytes(&files.arena, 3000, &seed);
    static uint8_t zeros[2000];
    struct Case {
        String text;
        const char *message_start;
    };
    Case cases[] = {
        {random, "settings: lines 1, 2, 3, 4, 5, 6, 7, 8 cannot be used; line 1: expected key = value, found '"},
        {{zeros, sizeof(zeros)}, "settings line 1: "},
        {string_literal("\xEF\xBB\xBF"), ""},
        {string_literal("\xFF\xFEt\0a\0b\0"), "settings line 1: "},
        {string_literal("tab_width = 3\r\nindent_width = 2\r\n"), ""},
        {string_literal("= 3\n==\n   \n\t\ntab_width\ntab_width =\ntab_width = = 3\n"),
         "settings: lines 1, 2, 5, 6, 7 cannot be used; line 1: expected key = value, found '= 3'"},
        {string_literal("tab_width = 99999999999999999999999999\nfont_size = -1e400\nrow_height = nan\n"),
         "settings: lines 1, 2, 3 cannot be used; line 1: expected a whole number, found '"},
        {repeated("unknown_key = 1\n", 200000),
         "settings: lines 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 and 12484 more cannot be used; line 1: "
         "unknown key 'unknown_key'"},
        {repeated("x", 100000), "settings line 1: "},
        {repeated("tab_width = 2\n", SETTINGS_FILE_SIZE_LIMIT + 14),
         "the default settings are used, cannot read settings: it is too large"},
    };
    for (const Case &one : cases) {
        write_settings(one.text);
        app_begin(1000, 400, 1.0f, &path, 1);
        CHECK(message_starts_with(one.message_start) && (one.message_start[0] != 0 || message_is("")));
        CHECK(app.settings.tab_width >= 1 && app.settings.tab_width <= TAB_WIDTH_LIMIT);
        CHECK(app.settings.row_height_factor >= ROW_HEIGHT_FACTOR_MINIMUM &&
              app.settings.row_height_factor <= ROW_HEIGHT_FACTOR_MAXIMUM);
        CHECK(app.atlas.font_size >= FONT_SIZE_MINIMUM && app.atlas.font_size <= FONT_SIZE_MAXIMUM);
        CHECK(run("text x\nwait") && app.drawn_frame_count > 0);
        // A good file takes its place while the application runs.
        write_settings(string_literal("tab_width = 6\n"));
        send_settings_change();
        CHECK(app.settings.tab_width == 6 && message_is(""));
        app_end();
    }

    // A directory in the place of the settings file, and of a theme file.
    unlink(test_c_string(settings_path));
    CHECK(mkdir(test_c_string(settings_path), 0755) == 0);
    app_begin(1000, 400, 1.0f, &path, 1);
    CHECK(message_is("the default settings are used, cannot read settings: it is a directory"));
    CHECK(app.settings.tab_width == defaults.tab_width);
    // The command that opens the settings file writes nothing and opens nothing: it says why.
    struct stat status;
    uint32_t project_count = app.project_count;
    CHECK(run("key Command+,\nwait") && stat(test_c_string(settings_path), &status) == 0 && S_ISDIR(status.st_mode));
    CHECK(test_directory_entry_count(settings_path) == 0 && app.project_count == project_count);
    CHECK(message_is("cannot open the settings file: it is a directory"));
    app_end();
    CHECK(rmdir(test_c_string(settings_path)) == 0);

    String themes[] = {theme_path("broken"), theme_path("large"), theme_path("directory"), theme_path("loop")};
    CHECK(file_write_all(themes[0], random) == FileResult::Ok);
    CHECK(file_write_all(themes[1], repeated("text = #010203\n", THEME_FILE_SIZE_LIMIT + 15)) == FileResult::Ok);
    CHECK(mkdir(test_c_string(themes[2]), 0755) == 0);
    CHECK(file_write_all(themes[3], string_literal("inherits = loop\ntext = #010203\n")) == FileResult::Ok);
    const char *names[] = {"broken", "large", "directory", "loop"};
    const char *starts[] = {"theme broken: lines 1, 2, 3, 4, 5, 6, 7, 8 cannot be used; line 1: ",
                            "the dark theme is used, cannot read theme large: it is too large",
                            "the dark theme is used, cannot read theme directory: it is a directory", "theme loop line 1: "};
    for (uint32_t index = 0; index < 4; index += 1) {
        StringBuilder text = string_builder_create(64, &files.arena);
        string_builder_append(&text, string_literal("theme = "));
        string_builder_append(&text, string_from_c_string(names[index]));
        string_builder_append_byte(&text, '\n');
        write_settings(string_builder_string(&text));
        app_begin(1000, 400, 1.0f, &path, 1);
        CHECK(message_starts_with(starts[index]) && run("text x\nwait") && app.drawn_frame_count > 0);
        app_end();
    }
    CHECK(rmdir(test_c_string(themes[2])) == 0);
    unlink(test_c_string(settings_path));
}

static uint64_t physical_footprint() {
    task_vm_info_data_t info = {};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) != KERN_SUCCESS) return 0;
    return info.phys_footprint;
}

static void send_resize(uint32_t width, uint32_t height, float scale_factor) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::WindowResize;
    event.width = width;
    event.height = height;
    event.scale_factor = scale_factor;
    app_run_frame(&app, &event, 1);
    app_run_until_idle(&app);
}

// The window moves between displays: the atlas follows the scale factor, and the atlases it
// leaves behind are given back. Then the font sizes at both ends, in windows of every size.
static void test_scale_factors_and_font_sizes() {
    String path = text_path();
    app_begin(1000, 400, 1.0f, &path, 1);
    CHECK(app.atlas.scale_factor == 1.0f);
    float cell_width = app.atlas.cell_width;
    send_resize(2000, 800, 2.0f);
    CHECK(app.atlas.scale_factor == 2.0f && app.atlas.cell_width > cell_width && app.window.width == 2000);
    CHECK(app.ui.metrics.cell_width == app.atlas.cell_width);
    // The same scale factor again makes no new atlas.
    uint64_t created_frame = atlas_created_frame();
    send_resize(1800, 800, 2.0f);
    CHECK(atlas_created_frame() == created_frame);
    for (uint32_t round = 0; round < 8; round += 1) send_resize(1000 + round, 400, round % 2 == 0 ? 1.0f : 2.0f);
    uint64_t footprint_before = physical_footprint();
    for (uint32_t round = 0; round < 100; round += 1) {
        send_resize(1000 + round % 7, 400, round % 2 == 0 ? 1.0f : 2.0f);
        CHECK(app.atlas.scale_factor == (round % 2 == 0 ? 1.0f : 2.0f) && app.atlas.glyph_count > 0);
    }
    uint64_t footprint_after = physical_footprint();
    printf("footprint after 100 changes of the scale factor: %.1f MB, %.1f MB before\n", (double)footprint_after / 1048576.0,
           (double)footprint_before / 1048576.0);
    CHECK(footprint_after < footprint_before + (8ull << 20) || !test_is_footprint_judged());
    // Factors no display has are brought into the range of the atlas.
    send_resize(1000, 400, 0.0f);
    CHECK(app.atlas.scale_factor == GLYPH_ATLAS_SCALE_FACTOR_MINIMUM);
    send_resize(1000, 400, 64.0f);
    CHECK(app.atlas.scale_factor == GLYPH_ATLAS_SCALE_FACTOR_MAXIMUM);
    send_resize(1000, 400, 1.0f);

    // The largest and the smallest font in windows down to nothing.
    static const uint32_t SIZES[][2] = {{1000, 400}, {300, 120}, {90, 40}, {20, 500},
                                        {500, 12},   {1, 1},     {0, 0},   {3000, 2000}};
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        app.chosen_font_size = pass == 0 ? FONT_SIZE_MAXIMUM - 1.0f : FONT_SIZE_MINIMUM + 1.0f;
        app_change_font_size(&app, pass == 0 ? 1 : -1);
        CHECK(app.atlas.font_size == (pass == 0 ? FONT_SIZE_MAXIMUM : FONT_SIZE_MINIMUM));
        app_change_font_size(&app, pass == 0 ? 1 : -1);
        CHECK(message_is(pass == 0 ? "font size 96, the largest" : "font size 6, the smallest"));
        for (const uint32_t *size : SIZES) {
            for (float scale_factor = 1.0f; scale_factor <= 4.0f; scale_factor += 1.0f) {
                send_resize(size[0], size[1], scale_factor);
                CHECK(run("text x\nkey Command+B\nkey PageDown\nkey Command+Up\nwait"));
            }
        }
    }
    app_end();
}

static uint64_t top_line() {
    const Tab *tab = &app.tabs[app_active_tab(&app)];
    return document_line_at_offset(&app.documents[tab->document_index].document, tab->view.scroll.top_offset);
}

static uint64_t caret_line() {
    const Tab *tab = &app.tabs[app_active_tab(&app)];
    const View *view = &tab->view;
    return document_line_at_offset(&app.documents[tab->document_index].document,
                                   view->selections.items[view->main_selection_index].caret_offset);
}

// Soft wrap is switched in a long document: a view that was scrolled away from its caret keeps
// the line it shows at its top; one that shows its caret goes on showing it.
static void test_soft_wrap_keeps_the_place() {
    String path = text_path();
    app_begin(1000, 400, 1.0f, &path, 1);
    Rectangle area = app.layout.editor_area;
    char scroll[160];
    snprintf(scroll, sizeof(scroll), "move %u %u\nscroll 0 %d\nwait", (uint32_t)(area.x + 300.0f),
             (uint32_t)(area.y + 100.0f), (int32_t)(-200.0f * app.atlas.cell_height));
    CHECK(run(scroll) && top_line() == 200 && caret_line() == 0);
    CHECK(run("key Option+Command+Z\nwait") && app.settings.should_wrap_lines);
    CHECK(top_line() == 200 && caret_line() == 0);
    CHECK(run("key Option+Command+Z\nwait") && !app.settings.should_wrap_lines && top_line() == 200);

    // A movement that has nowhere to go brings the caret back into view.
    CHECK(run("key Command+Up\nwait") && top_line() == 0);
    // With the caret in the lower half of the viewport, the rows above it grow and it stays in view.
    uint32_t line_count = (uint32_t)(area.height / app.atlas.cell_height) * 2 / 3;
    for (uint32_t line = 0; line < line_count; line += 1) CHECK(run("key Down"));
    CHECK(run("wait") && top_line() == 0 && caret_line() == line_count);
    CHECK(run("key Option+Command+Z\nwait") && caret_line() == line_count);
    CHECK(top_line() > 0 && top_line() <= caret_line());
    app_end();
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
    mkdir(test_c_string(join(settings_directory, "themes")), 0755);

    test_settings_read_again();
    test_unusable_files();
    test_scale_factors_and_font_sizes();
    test_soft_wrap_keeps_the_place();

    test_files_end(&files);
    return test_finish("app_core_settings");
}
