#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

#include "app/quick_open.h"
#include "app_test_helpers.h"
#include "platform/platform_test.h"
#include "test_app_quick_open_model.h"
#include "test_git_fixture.h"

// The popup is driven through events, as a window would drive it. The oracle of its rows is the
// model of test_app_quick_open_model.h over the list of the files that the test put on disk; the
// matching alone is tested against the same model in test_app_quick_open_search.cpp.

static Arena tree_arena;

// A tree that looks like a source project: this repository's own layout.
static const char *const TREE_PATHS[] = {
    "CLAUDE.md",
    "CMakeLists.txt",
    "resources/Info.plist",
    "src/app/app.cpp",
    "src/app/app.h",
    "src/app/command.cpp",
    "src/app/command.h",
    "src/app/main.cpp",
    "src/app/project.cpp",
    "src/app/project.h",
    "src/app/project_files.cpp",
    "src/app/project_files.h",
    "src/app/quick_open.cpp",
    "src/app/quick_open.h",
    "src/app/question.cpp",
    "src/app/question.h",
    "src/base/base.h",
    "src/base/memory.cpp",
    "src/base/memory.h",
    "src/base/string.cpp",
    "src/base/string.h",
    "src/platform/platform.h",
    "src/platform/platform_window.mm",
    "src/text/document.cpp",
    "src/text/document.h",
    "src/text/utf8.cpp",
    "src/text/utf8.h",
    "src/view/layout.cpp",
    "src/view/layout.h",
    "src/view/view.cpp",
    "src/view/view.h",
    "tests/test.cpp",
    "tests/test.h",
    "tests/test_app_quick_open.cpp",
    "tests/test_text_utf8.cpp",
    "tools/generate_unicode_tables.cpp",
};

constexpr uint32_t TREE_PATH_COUNT = sizeof(TREE_PATHS) / sizeof(TREE_PATHS[0]);

static void directories_create(String path) {
    uint8_t bytes[4096];
    ASSERT(path.size < sizeof(bytes));
    memcpy(bytes, path.data, path.size);
    bytes[path.size] = 0;
    for (uint64_t offset = 1; offset < path.size; offset += 1) {
        if (bytes[offset] != '/') continue;
        bytes[offset] = 0;
        mkdir((const char *)bytes, 0755);
        bytes[offset] = '/';
    }
}

// Writes a file of the tree with a few lines, so that a line and a column can be gone to.
static void tree_file_write(String root, String relative_path) {
    String path = path_join(root, relative_path, &tree_arena);
    directories_create(path);
    CHECK(test_file_write(path, string_literal("first line\nsecond line\nthird line with more text\nfourth\n")));
}

static String tree_create(const char *name) {
    String root = path_join(files.directory, string_from_c_string(name), &tree_arena);
    CHECK(mkdir(test_c_string(root), 0755) == 0);
    for (uint32_t index = 0; index < TREE_PATH_COUNT; index += 1)
        tree_file_write(root, string_from_c_string(TREE_PATHS[index]));
    return root;
}

static const QuickOpen *popup() {
    return &app.quick_open;
}

static bool row_is(uint32_t row_index, const char *path) {
    const QuickOpen *quick_open = popup();
    if (row_index >= quick_open->row_count) return false;
    const QuickOpenRow *row = &quick_open->rows[row_index];
    String row_text = {quick_open->row_text + row->path_offset, row->path_size};
    bool is_equal = string_equals(row_text, string_from_c_string(path));
    if (!is_equal) fprintf(stderr, "row %u is %.*s\n", row_index, (int)row_text.size, (const char *)row_text.data);
    return is_equal;
}

static void send_text(String text) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::TextInput;
    event.text = text;
    CHECK(app_event_capacity(&app) > 0);
    app_run_frame(&app, &event, 1);
}

static void send_key(Key key, uint8_t modifiers) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::KeyPress;
    event.key = key;
    event.modifiers = modifiers;
    CHECK(app_event_capacity(&app) > 0);
    app_run_frame(&app, &event, 1);
}

// Reports that `directory` of the active project changed, the way its watch does, and runs the
// frame that receives it: no test waits for the system to notice a change.
static void send_directory_change(String directory) {
    platform_test_add_watch_change(app.projects[app.active_project_index].watch_id, directory, false);
    PlatformEvent events[64];
    uint32_t event_count = platform_wait_events(events, minimum<uint32_t>(64, app_event_capacity(&app)), 0.0);
    app_run_frame(&app, events, event_count);
}

// Replaces the text of the field and waits for the rows.
static void search_for(String text) {
    send_key(Key::A, MODIFIER_COMMAND);
    send_text(text);
    app_run_until_idle(&app);
}

// True when the rows are what the model finds for `pattern` among `model_files`: the same paths
// in the same order, the same counts, and for each row the offsets of a placement with the score
// of the model.
static bool rows_equal_model(const ModelFile *model_files, uint32_t model_file_count, String pattern) {
    static ModelSearch model;
    model_search(model_files, model_file_count, pattern, &model);
    const QuickOpen *quick_open = popup();
    bool is_equal = quick_open->are_rows_matches && quick_open->row_count == model.match_count &&
                    quick_open->row_offset_count == pattern.size && quick_open->file_count == model.file_count &&
                    quick_open->matching_file_count == model.matching_file_count &&
                    quick_open->is_ignored == model.is_ignored && quick_open->note == QuickOpenNote::Count;
    for (uint32_t index = 0; index < model.match_count && is_equal; index += 1) {
        const QuickOpenRow *row = &quick_open->rows[index];
        String path = {quick_open->row_text + row->path_offset, row->path_size};
        const uint32_t *offsets = quick_open->row_offsets + (uint64_t)index * pattern.size;
        is_equal = string_equals(path, model_files[model.matches[index].file_index].path) &&
                   model_placement_score(pattern, path, offsets) == model.matches[index].score &&
                   row->name_offset == model_name_offset(path) && row->tab_index == INVALID_INDEX;
    }
    if (!is_equal) {
        fprintf(stderr, "pattern %.*s: %u rows of %llu matches, the model has %u of %llu\n", (int)pattern.size,
                (const char *)pattern.data, quick_open->row_count, (unsigned long long)quick_open->matching_file_count,
                model.match_count, (unsigned long long)model.matching_file_count);
    }
    return is_equal;
}

static void use_light_theme() {
    CHECK(theme_set_built_in(&app.theme, string_literal("light")));
    app.is_draw_needed = true;
}

// Opening and closing, and the rows of an empty field: the tabs, the one shown last first.
static void test_popup_tabs() {
    String root = tree_create("tabs");
    String paths[] = {path_join(root, string_literal("src/app/app.cpp"), &tree_arena),
                      path_join(root, string_literal("src/text/utf8.h"), &tree_arena),
                      path_join(root, string_literal("CLAUDE.md"), &tree_arena),
                      path_join(root, string_literal("src/view/view.cpp"), &tree_arena)};
    app_begin(1400, 800, 2.0f, &root, 1);
    CHECK(app.project_count == 1 && !popup()->is_open);
    // Without a tab the popup has no rows.
    CHECK(run("key Command+P\nwait") && popup()->is_open && app.focus == Focus::QuickOpen && popup()->row_count == 0);
    CHECK(run("key Escape\nwait") && !popup()->is_open && app.focus == Focus::EditorArea);
    for (uint32_t index = 0; index < 4; index += 1) {
        CHECK(app_open_path(&app, paths[index]));
        app_run_until_idle(&app);
    }
    CHECK(active_file_is("view.cpp") && app.project_count == 1);
    CHECK(run("key Command+P\nwait") && popup()->is_open && popup()->row_count == 3 && popup()->selected_row == 0);
    CHECK(row_is(0, "CLAUDE.md") && row_is(1, "src/text/utf8.h") && row_is(2, "src/app/app.cpp"));
    save_frame("quick_open_tabs_2x");
    // Command+P, Return goes back to the file that was shown before, and again.
    CHECK(run("key Return\nwait") && !popup()->is_open && active_file_is("CLAUDE.md") && app.focus == Focus::EditorArea);
    CHECK(run("key Command+P\nwait") && row_is(0, "src/view/view.cpp") && row_is(1, "src/text/utf8.h"));
    CHECK(run("key Return\nwait") && active_file_is("view.cpp"));
    // Down and Up move the selected row and stop at the ends.
    CHECK(run("key Command+P\nkey Down\nkey Down\nwait") && popup()->selected_row == 2);
    CHECK(run("key Down\nwait") && popup()->selected_row == 2 && run("key Up\nwait") && popup()->selected_row == 1);
    CHECK(run("key Command+Up\nwait") && popup()->selected_row == 0 && run("key Command+Down\nwait"));
    CHECK(popup()->selected_row == 2 && run("key PageUp\nwait") && popup()->selected_row == 0);
    CHECK(run("key Up\nkey PageDown\nwait") && popup()->selected_row == 2 && row_is(2, "src/app/app.cpp"));
    CHECK(run("key Return\nwait") && active_file_is("app.cpp") && !popup()->is_open);
    // Command+P closes the popup as well, and so does a press beside it; a press on a row opens it.
    CHECK(run("key Command+P\nwait") && popup()->is_open && run("key Command+P\nwait") && !popup()->is_open);
    CHECK(run("key Command+P\nwait\npress 20 700\nrelease 20 700\nwait") && !popup()->is_open && active_file_is("app.cpp"));
    CHECK(run("key Command+P\nwait") && row_is(1, "CLAUDE.md"));
    press_item(ui_id(string_literal("quick open row"), 1), PointerButton::Left);
    CHECK(!popup()->is_open && active_file_is("CLAUDE.md") && app.focus == Focus::EditorArea);
    // Keys do not reach the document while the popup is open.
    uint64_t state_id = app.documents[active_document()].document.state_id;
    CHECK(run("key Command+P\ntext x\nkey Backspace\nkey Tab\nkey Command+Z\nwait") && popup()->is_open);
    CHECK(app.documents[active_document()].document.state_id == state_id);
    use_light_theme();
    save_frame("quick_open_tabs_light_2x");
    CHECK(run("key Escape\nwait") && !app.draw_list.is_truncated && app.draw_list.clip_depth == 0);
    app_end();
}

// Typing searches the files of the project; the rows are the best matches.
static void test_popup_search() {
    String root = tree_create("search");
    app_begin(2000, 1000, 2.0f, &root, 1);
    CHECK(run("key Command+P\ntext quick\nwait") && popup()->is_open && popup()->are_rows_matches);
    CHECK(popup()->row_count == 3 && popup()->matching_file_count == 3 && popup()->file_count == TREE_PATH_COUNT);
    CHECK(row_is(0, "src/app/quick_open.h") && row_is(1, "src/app/quick_open.cpp"));
    CHECK(row_is(2, "tests/test_app_quick_open.cpp") && !popup()->has_job && !popup()->is_search_wanted);
    save_frame("quick_open_matches_2x");
    CHECK(run("key Down\nkey Return\nwait") && !popup()->is_open && active_file_is("quick_open.cpp"));
    CHECK(run("key Command+P\ntext zzzz\nwait") && popup()->row_count == 0 && popup()->matching_file_count == 0);
    save_frame("quick_open_no_matches_2x");
    CHECK(run("key Return\nwait") && popup()->is_open && active_file_is("quick_open.cpp"));
    // Return directly behind the text opens the first row of that text, not a row shown before.
    CHECK(run("key Command+A\ntext view\nwait") && row_is(0, "src/view/view.h") && run("key Command+A\ntext utf8"));
    CHECK(run("key Return\nwait") && !popup()->is_open && active_file_is("utf8.h"));
    app_end();
}

// The content of an ignored directory is in the index only when it was requested.
static const char *const IGNORED_PATHS[] = {
    "debug.log", "src/app/trace.log", "tests/quick.log", "build/main.o", "build/quick_open.o", "build/deep/view.o",
};
constexpr uint32_t IGNORED_LISTED_PATH_COUNT = 3;

constexpr uint32_t IGNORED_PATH_COUNT = sizeof(IGNORED_PATHS) / sizeof(IGNORED_PATHS[0]);

// The rows for patterns typed into the popup are those of the model: over a repository laid out
// like this one with ignored files, and over a tree of random names.
static void test_popup_model() {
    uint64_t seed = 0x90DE1;
    uint64_t failure_count = test_failure_count;
    String root = tree_create("model");
    test_git_run(&tree_arena, root, "git init -q .");
    CHECK(test_file_write(path_join(root, string_literal(".gitignore"), &tree_arena), string_literal("build/\n*.log\n")));
    static ModelFile model_files[2048];
    uint32_t model_file_count = 0;
    for (uint32_t index = 0; index < TREE_PATH_COUNT; index += 1) {
        model_files[model_file_count] = {string_from_c_string(TREE_PATHS[index]), false};
        model_file_count += 1;
    }
    model_files[model_file_count] = {string_literal(".gitignore"), false};
    model_file_count += 1;
    for (uint32_t index = 0; index < IGNORED_PATH_COUNT; index += 1) {
        tree_file_write(root, string_from_c_string(IGNORED_PATHS[index]));
        model_files[TREE_PATH_COUNT + 1 + index] = {string_from_c_string(IGNORED_PATHS[index]), true};
    }
    model_file_count += IGNORED_LISTED_PATH_COUNT;
    app_begin(1600, 900, 2.0f, &root, 1);
    CHECK(run("key Command+P\nwait") && popup()->is_open && popup()->note == QuickOpenNote::None);
    const char *const patterns[] = {"quick", "qo",  "QO",   "utf8",  "srcapp", "view",   "h",  ".h",  "cpp",    "main", "o",
                                    ".o",    "log", ".log", "trace", "build",  "ignore", "zz", "CML", "tests/", "a b"};
    for (uint32_t index = 0; index < sizeof(patterns) / sizeof(patterns[0]); index += 1) {
        search_for(string_from_c_string(patterns[index]));
        CHECK(rows_equal_model(model_files, model_file_count, string_from_c_string(patterns[index])));
    }
    // Ignored files are rows only when nothing else matches, and the note says that they are.
    search_for(string_literal(".log"));
    CHECK(popup()->is_ignored && popup()->row_count == 3 && row_is(0, "debug.log") && popup()->file_count == 3);
    search_for(string_literal("cpplog"));
    CHECK(popup()->is_ignored && popup()->row_count == 1 && row_is(0, "src/app/trace.log"));
    search_for(string_literal("lo"));
    CHECK(!popup()->is_ignored && popup()->file_count == TREE_PATH_COUNT + 1 && popup()->row_count > 3);
    // The files of an ignored directory are found once the directory is listed.
    search_for(string_literal("main.o"));
    CHECK(popup()->row_count == 0 && popup()->file_count == TREE_PATH_COUNT + 1 && !popup()->is_ignored);
    CHECK(project_files_add_requested_directory(&app, app.active_project_index, string_literal("build")));
    app_run_until_idle(&app);
    model_file_count += 2;
    CHECK(popup()->row_count == 1 && row_is(0, "build/main.o") && popup()->is_ignored && popup()->file_count == 5);
    CHECK(rows_equal_model(model_files, model_file_count, string_literal("main.o")));
    for (uint32_t round = 0; round < 80; round += 1) {
        uint64_t used_size = tree_arena.used_size;
        String path = model_files[random_next(&seed) % model_file_count].path;
        String pattern = model_pattern_of_path(&seed, path, 1 + round % 9, &tree_arena);
        search_for(pattern);
        // Without a pattern the rows are tabs.
        CHECK(pattern.size == 0 || rows_equal_model(model_files, model_file_count, pattern));
        arena_rewind(&tree_arena, used_size);
        test_report_round("test_popup_model", 0x90DE1, round, failure_count);
    }
    app_end();

    // Random names of few letters in nested directories. The file system folds case and compares
    // normalized names, so the names are lower case ASCII and those it refuses are left out.
    root = path_join(files.directory, string_literal("random"), &tree_arena);
    CHECK(mkdir(test_c_string(root), 0755) == 0);
    model_file_count = 0;
    uint8_t relative_path[256];
    uint32_t directory_sizes[4] = {};
    uint32_t depth = 0;
    while (model_file_count < 600) {
        uint64_t choice = random_next(&seed) % 10;
        if (choice == 0 && depth > 0) depth -= 1;
        uint32_t directory_size = directory_sizes[depth];
        uint64_t name_size = 1 + random_next(&seed) % 9;
        for (uint64_t offset = 0; offset < name_size; offset += 1) {
            relative_path[directory_size + offset] = (uint8_t)"abcest_-. x1"[random_next(&seed) % 12];
        }
        // Names of dots alone are the directory and its parent; a space at the end is hard to tell in a failure.
        if (relative_path[directory_size] == '.' || relative_path[directory_size + name_size - 1] == ' ') continue;
        String relative = {relative_path, directory_size + name_size};
        String path = path_join(root, relative, &tree_arena);
        if (choice == 1 && depth < 3) {
            if (mkdir(test_c_string(path), 0755) != 0) continue;
            relative_path[relative.size] = '/';
            depth += 1;
            directory_sizes[depth] = (uint32_t)relative.size + 1;
            continue;
        }
        struct stat status;
        if (lstat(test_c_string(path), &status) == 0 || !test_file_write(path, string_literal("x\n"))) continue;
        model_files[model_file_count] = {string_copy(relative, &tree_arena), false};
        model_file_count += 1;
    }
    app_begin(1600, 900, 2.0f, &root, 1);
    CHECK(run("key Command+P\nwait") && popup()->is_open);
    uint32_t full_count = 0;
    for (uint32_t round = 0; round < 120; round += 1) {
        uint64_t used_size = tree_arena.used_size;
        String path = model_files[random_next(&seed) % model_file_count].path;
        String pattern = model_pattern_of_path(&seed, path, 1 + round % 6, &tree_arena);
        search_for(pattern);
        // Without a pattern the rows are tabs.
        CHECK(pattern.size == 0 || rows_equal_model(model_files, model_file_count, pattern));
        full_count += popup()->row_count == QUICK_OPEN_MATCH_LIMIT ? 1 : 0;
        arena_rewind(&tree_arena, used_size);
        test_report_round("test_popup_model random", 0x90DE1, round, failure_count);
    }
    // Some patterns match more files than are kept, some fewer.
    CHECK(full_count > 5 && full_count < 115);
    app_end();
}

static bool caret_is(uint64_t offset) {
    uint32_t tab_index = app_active_tab(&app);
    if (tab_index == INVALID_INDEX) return false;
    const View *view = &app.tabs[tab_index].view;
    bool is_there = view->selections.count == 1 && view->selections.items[0].caret_offset == offset &&
                    view->selections.items[0].anchor_offset == offset;
    if (!is_there) fprintf(stderr, "the caret is at %llu\n", (unsigned long long)view->selections.items[0].caret_offset);
    return is_there;
}

// Types `text` into a new popup, presses Return and waits.
static void open_with(const char *text) {
    CHECK(run("key Command+P\nwait") && popup()->is_open);
    search_for(string_from_c_string(text));
    send_key(Key::Return, 0);
    app_run_until_idle(&app);
}

// ":<line>" and ":<line>:<column>" behind the pattern. The files hold
// "first line\nsecond line\nthird line with more text\nfourth\n": lines at 0, 11, 23, 49 and 56.
static void test_popup_place() {
    String root = tree_create("place");
    String clusters_path = path_join(root, string_literal("clusters.txt"), &tree_arena);
    CHECK(test_file_write(clusters_path, string_literal("a\xC3\xA9\xF0\x9F\x98\x80"
                                                        "b\tc\nnext\n")));
    app_begin(1600, 900, 2.0f, &root, 1);
    // A file that is not open yet: the caret goes there when the file is loaded.
    open_with("utf8h:3");
    CHECK(!popup()->is_open && active_file_is("utf8.h") && caret_is(23) && status_has_item("line 3, column 1"));
    open_with("utf8cpp:3:7");
    CHECK(active_file_is("utf8.cpp") && caret_is(29) && status_has_item("line 3, column 7"));
    // Without a pattern the line is one of the file that is shown; the other tabs follow.
    CHECK(run("key Command+P\nwait") && row_is(0, "src/text/utf8.h") && popup()->row_count == 1);
    search_for(string_literal(":2"));
    CHECK(popup()->row_count == 2 && row_is(0, "src/text/utf8.cpp") && row_is(1, "src/text/utf8.h") && popup()->has_line);
    CHECK(popup()->line == 2 && popup()->column == 0 && popup()->pattern_size == 0 && !popup()->are_rows_matches);
    send_key(Key::Return, 0);
    app_run_until_idle(&app);
    CHECK(!popup()->is_open && active_file_is("utf8.cpp") && caret_is(11));
    CHECK(run("key Command+P\nwait"));
    search_for(string_literal(":4:3"));
    CHECK(run("key Down\nkey Return\nwait") && active_file_is("utf8.h") && caret_is(51));
    // A line behind the last is the last, a column behind the end of the line is its end, and
    // numbers that fit no integer are as large as any; 0 is 1.
    open_with(":4:99");
    CHECK(active_file_is("utf8.h") && caret_is(55));
    open_with(":99");
    CHECK(caret_is(56) && status_has_item("line 5, column 1"));
    open_with(":2:99999999999999999999999999999");
    CHECK(caret_is(22));
    open_with(":99999999999999999999999999999:2");
    CHECK(caret_is(56));
    open_with(":0");
    CHECK(caret_is(0));
    open_with(":3:0");
    CHECK(caret_is(23));
    // A selection of the tab makes way for the one caret.
    CHECK(run("key Command+A\nwait") && app.tabs[app_active_tab(&app)].view.selections.items[0].anchor_offset == 0);
    open_with(":2:2");
    CHECK(caret_is(12));
    // The column counts clusters, as the status line does: "a", "é", an emoji, "b", a tab character.
    open_with("clusters:1:4");
    CHECK(active_file_is("clusters.txt") && caret_is(7) && status_has_item("line 1, column 4"));
    open_with(":1:6");
    CHECK(caret_is(9));
    open_with(":1:7");
    CHECK(caret_is(10));

    // What is typed of a place is not part of the pattern.
    CHECK(run("key Command+P\nwait"));
    static ModelFile model_files[TREE_PATH_COUNT + 1];
    for (uint32_t index = 0; index < TREE_PATH_COUNT; index += 1)
        model_files[index] = {string_from_c_string(TREE_PATHS[index]), false};
    model_files[TREE_PATH_COUNT] = {string_literal("clusters.txt"), false};
    const char *const texts[] = {"view:", "view:12", "view:12:", "view:12:3"};
    for (uint32_t index = 0; index < 4; index += 1) {
        search_for(string_from_c_string(texts[index]));
        CHECK(rows_equal_model(model_files, TREE_PATH_COUNT + 1, string_literal("view")));
        CHECK(popup()->has_line == (index > 0) && popup()->line == (index > 0 ? 12 : 0) &&
              popup()->column == (index == 3 ? 3 : 0));
    }
    // Only digits behind a colon are a place: these are patterns with a colon, which no path has.
    const char *const patterns[] = {"view:x", "view:12x", "view:1:2:3x", ":x", "8:", "::"};
    for (uint32_t index = 0; index < 6; index += 1) {
        search_for(string_from_c_string(patterns[index]));
        if (index < 4)
            CHECK(!popup()->has_line &&
                  rows_equal_model(model_files, TREE_PATH_COUNT + 1, string_from_c_string(patterns[index])));
    }
    search_for(string_literal("8:"));
    CHECK(!popup()->has_line && rows_equal_model(model_files, TREE_PATH_COUNT + 1, string_literal("8")));
    search_for(string_literal("::"));
    CHECK(!popup()->has_line && rows_equal_model(model_files, TREE_PATH_COUNT + 1, string_literal(":")));
    // Of three numbers the last two are the place.
    search_for(string_literal("8:1:2:3"));
    CHECK(popup()->has_line && popup()->line == 2 && popup()->column == 3);
    CHECK(rows_equal_model(model_files, TREE_PATH_COUNT + 1, string_literal("8:1")));
    search_for(string_literal("8:2"));
    CHECK(popup()->has_line && rows_equal_model(model_files, TREE_PATH_COUNT + 1, string_literal("8")) &&
          popup()->row_count == 3);
    CHECK(run("key Escape\nwait") && !popup()->is_open);
    // A file that cannot be opened leaves the popup open under the message.
    CHECK(run("key Command+P\nwait"));
    search_for(string_literal("claude"));
    CHECK(row_is(0, "CLAUDE.md") && unlink(test_c_string(path_join(root, string_literal("CLAUDE.md"), &tree_arena))) == 0);
    send_key(Key::Return, 0);
    app_run_until_idle(&app);
    CHECK(popup()->is_open && active_file_is("clusters.txt") && status_line_message(&app).size > 0);
    app_end();
}

static bool clipboard_is(String expected) {
    uint64_t used_size = tree_arena.used_size;
    String text = {};
    bool is_expected =
        platform_read_clipboard_text(&tree_arena, &text) == ClipboardResult::Ok && string_equals(text, expected);
    arena_rewind(&tree_arena, used_size);
    return is_expected;
}

// The clipboard of the field, and the limits of what it takes: a pattern of
// QUICK_OPEN_PATTERN_SIZE_LIMIT bytes is searched, a longer one is not, and a path of 64 KB from
// the clipboard is a pattern that is too long.
static void test_popup_field() {
    String root = tree_create("field");
    String opened_path = path_join(root, string_literal("src/app/main.cpp"), &tree_arena);
    app_begin(1600, 900, 2.0f, &root, 1);
    CHECK(app_open_path(&app, opened_path));
    app_run_until_idle(&app);
    CHECK(active_file_is("main.cpp") && app.project_count == 1);
    uint64_t state_id = app.documents[active_document()].document.state_id;
    CHECK(platform_write_clipboard_text(string_literal("quick")) == ClipboardResult::Ok);
    CHECK(run("key Command+P\nkey Command+V\nwait") && popup()->is_open && popup()->pattern_size == 5);
    CHECK(popup()->row_count == 3 && row_is(0, "src/app/quick_open.h") && popup()->note == QuickOpenNote::Count);
    CHECK(platform_write_clipboard_text(string_literal("other")) == ClipboardResult::Ok);
    CHECK(run("key Shift+Left\nkey Shift+Left\nkey Command+C\nwait") && clipboard_is(string_literal("ck")));
    CHECK(popup()->pattern_size == 5 && run("key Command+X\nwait") && clipboard_is(string_literal("ck")));
    CHECK(popup()->pattern_size == 3 && string_equals({popup()->pattern, 3}, string_literal("qui")));
    CHECK(run("key Command+A\nkey Command+X\nwait") && clipboard_is(string_literal("qui")) && popup()->pattern_size == 0);
    CHECK(!popup()->are_rows_matches && popup()->note == QuickOpenNote::None);
    // Without a selection nothing is copied or cut.
    CHECK(run("key Command+C\nkey Command+X\nwait") && clipboard_is(string_literal("qui")));
    // A line terminator in what is pasted is a space in the field.
    CHECK(platform_write_clipboard_text(string_literal("view\nh")) == ClipboardResult::Ok && run("key Command+V\nwait"));
    CHECK(string_equals({popup()->pattern, popup()->pattern_size}, string_literal("view h")));

    // The limit of a pattern.
    uint8_t *bytes = arena_allocate(&tree_arena, 80 * 1024, 1);
    ASSERT(bytes != nullptr);
    memset(bytes, 'e', 80 * 1024);
    memcpy(bytes, "src/", 4);
    search_for({bytes, QUICK_OPEN_PATTERN_SIZE_LIMIT});
    CHECK(popup()->pattern_size == QUICK_OPEN_PATTERN_SIZE_LIMIT && !popup()->is_pattern_too_long);
    CHECK(popup()->are_rows_matches && popup()->row_count == 0 && popup()->note == QuickOpenNote::Count);
    CHECK(popup()->file_count == TREE_PATH_COUNT && popup()->matching_file_count == 0);
    search_for({bytes, QUICK_OPEN_PATTERN_SIZE_LIMIT + 1});
    CHECK(popup()->is_pattern_too_long && popup()->pattern_size == 0 && popup()->row_count == 0 && !popup()->has_job);
    CHECK(popup()->note == QuickOpenNote::PatternTooLong);
    save_frame("quick_open_pattern_too_long_2x");
    CHECK(run("key Return\nkey Down\nkey PageDown\nwait") && popup()->is_open && active_file_is("main.cpp"));
    // The place is not counted.
    bytes[QUICK_OPEN_PATTERN_SIZE_LIMIT] = ':';
    bytes[QUICK_OPEN_PATTERN_SIZE_LIMIT + 1] = '7';
    search_for({bytes, QUICK_OPEN_PATTERN_SIZE_LIMIT + 2});
    CHECK(!popup()->is_pattern_too_long && popup()->pattern_size == QUICK_OPEN_PATTERN_SIZE_LIMIT && popup()->line == 7);
    bytes[QUICK_OPEN_PATTERN_SIZE_LIMIT] = 'e';
    bytes[QUICK_OPEN_PATTERN_SIZE_LIMIT + 1] = 'e';

    // A path of 64 KB: the field keeps what it has room for, which is too long for a pattern.
    for (uint64_t offset = 4; offset < 65536; offset += 9) bytes[offset] = '/';
    CHECK(platform_write_clipboard_text({bytes, 65536}) == ClipboardResult::Ok);
    uint64_t start = time_now_nanoseconds();
    CHECK(run("key Command+A\nkey Command+V\nwait") && popup()->is_pattern_too_long && popup()->row_count == 0);
    printf("a path of 64 KB pasted into the field: %.2f ms\n", (double)(time_now_nanoseconds() - start) / 1e6);
    CHECK(ui_text_field_text(&popup()->field).size > QUICK_OPEN_PATTERN_SIZE_LIMIT && message_is(""));
    CHECK(ui_text_field_text(&popup()->field).size <= UI_TEXT_FIELD_SIZE_LIMIT);
    // More than the field looks at is not read from the clipboard at all.
    CHECK(platform_write_clipboard_text({bytes, 80 * 1024}) == ClipboardResult::Ok);
    search_for(string_literal("quick"));
    CHECK(run("key Command+V\nwait") && message_is("the clipboard holds too much text for a pattern"));
    CHECK(popup()->pattern_size == 5 && popup()->row_count == 3 && !popup()->is_pattern_too_long);
    // A composition is shown in the field and is not searched for until it is committed.
    PlatformEvent composition = {};
    composition.kind = PlatformEventKind::TextComposition;
    composition.text = string_literal("op");
    app_run_frame(&app, &composition, 1);
    app_run_until_idle(&app);
    CHECK(popup()->pattern_size == 5 && popup()->row_count == 3);
    send_text(string_literal("_open.c"));
    app_run_until_idle(&app);
    CHECK(popup()->pattern_size == 12 && popup()->row_count == 2 && row_is(0, "src/app/quick_open.cpp"));
    CHECK(run("key Escape\nwait") && !popup()->is_open && app.documents[active_document()].document.state_id == state_id);
    CHECK(!app.draw_list.is_truncated);
    app_end();
}

// Frames to look at: rows that have no room for their paths, more rows than are visible, both
// themes, a narrow window and a scale factor of 1.
static void test_popup_pictures() {
    String root = tree_create("pictures");
    const char *const long_paths[] = {
        "a_directory_with_a_rather_long_name_for_no_reason/another_directory_that_goes_on_and_on/"
        "and_a_third_level_to_get_past_the_width/of_any_popup_there_is/target_file.cpp",
        "src/target_with_a_file_name_that_is_far_too_long_to_be_shown_in_one_row_of_the_popup_whatever_its_width_"
        "because_it_goes_on_and_on_and_on_until_it_ends.cpp",
        "src/\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E/target_\xE6\x96\x87\xE6\x9B\xB8.txt",
    };
    for (uint32_t index = 0; index < 3; index += 1) tree_file_write(root, string_from_c_string(long_paths[index]));
    app_begin(1800, 1000, 2.0f, &root, 1);
    CHECK(run("key Command+P\nwait"));
    search_for(string_literal("target"));
    CHECK(popup()->row_count == 3 && row_is(0, long_paths[2]) && row_is(1, long_paths[1]) && row_is(2, long_paths[0]));
    save_frame("quick_open_long_path_2x");
    search_for(string_literal("e"));
    CHECK(popup()->row_count > QUICK_OPEN_VISIBLE_ROW_LIMIT && popup()->visible_row_count == QUICK_OPEN_VISIBLE_ROW_LIMIT);
    CHECK(run("key PageDown\nkey Down\nwait") && popup()->selected_row == QUICK_OPEN_VISIBLE_ROW_LIMIT + 1);
    save_frame("quick_open_many_rows_2x");
    // The selected row is kept in view, and the wheel scrolls the rows without moving it.
    CHECK(popup()->scroll_y > 0.0 && run("key Command+Up\nwait") && popup()->scroll_y == 0.0);
    float x = 0.0f;
    float y = 0.0f;
    CHECK(item_center(ui_id(string_literal("quick open row"), 3), &x, &y));
    send(PlatformEventKind::PointerMove, x, y, PointerButton::Left);
    PlatformEvent scroll = {};
    scroll.kind = PlatformEventKind::Scroll;
    scroll.x = x;
    scroll.y = y;
    scroll.delta_y = -100.0f;
    app_run_frame(&app, &scroll, 1);
    app_run_until_idle(&app);
    CHECK(popup()->scroll_y == 100.0 && popup()->selected_row == 0 && popup()->is_open);
    // Dragging the thumb of the scrollbar to the end of its track shows the last rows.
    CHECK(item_center(ui_id(string_literal("quick open scrollbar"), 0), &x, &y));
    send(PlatformEventKind::PointerMove, x, y - 300.0f, PointerButton::Left);
    send(PlatformEventKind::PointerPress, x, y - 300.0f, PointerButton::Left);
    send(PlatformEventKind::PointerMove, x, y + 2000.0f, PointerButton::Left);
    send(PlatformEventKind::PointerRelease, x, y + 2000.0f, PointerButton::Left);
    app_run_until_idle(&app);
    double row_height = (double)app.ui.metrics.row_height;
    CHECK(popup()->is_open && popup()->scroll_y == (double)(popup()->row_count - QUICK_OPEN_VISIBLE_ROW_LIMIT) * row_height);

    use_light_theme();
    search_for(string_literal("target"));
    save_frame("quick_open_long_path_light_2x");
    search_for(string_literal("quick"));
    save_frame("quick_open_matches_light_2x");
    search_for(string_literal("zzzz"));
    save_frame("quick_open_no_matches_light_2x");
    CHECK(!app.draw_list.is_truncated && app.draw_list.clip_depth == 0);
    app_end();

    // A narrow and low window: the field alone, fewer rows, names cut at their end.
    app_begin(520, 360, 2.0f, &root, 1);
    CHECK(run("key Command+P\nwait"));
    search_for(string_literal("target"));
    CHECK(popup()->row_count == 3 && popup()->visible_row_count == 3);
    save_frame("quick_open_narrow_2x");
    search_for(string_literal("e"));
    CHECK(popup()->visible_row_count > 0 && popup()->visible_row_count < 8 && run("key PageDown\nwait"));
    CHECK(popup()->selected_row == popup()->visible_row_count);
    save_frame("quick_open_low_2x");
    CHECK(!app.draw_list.is_truncated && app.draw_list.clip_depth == 0);
    app_end();
    // A window with no room for anything.
    app_begin(40, 30, 2.0f, &root, 1);
    CHECK(run("key Command+P\ntext e\nwait\nkey Down\nkey PageDown\nwait") && popup()->is_open);
    CHECK(run("key Return\nwait") && !popup()->is_open && !app.draw_list.is_truncated && app.draw_list.clip_depth == 0);
    app_end();

    app_begin(1000, 600, 1.0f, &root, 1);
    CHECK(run("key Command+P\nwait"));
    search_for(string_literal("srcappcpp"));
    CHECK(popup()->row_count > 3);
    save_frame("quick_open_matches_1x");
    // Names with bytes that are drawn as escapes: a control code, a tab character and a newline.
    // (Names that are not UTF-8 cannot be made on this file system; test_app_quick_open_search.cpp has them.)
    tree_file_write(root, string_literal("odd/control\x01"
                                         "code_tab\tcharacter_new\nline.txt"));
    send_directory_change({});
    app_run_until_idle(&app);
    search_for(string_literal("oddcodeline"));
    CHECK(popup()->row_count == 1 && row_is(0, "odd/control\x01"
                                               "code_tab\tcharacter_new\nline.txt"));
    save_frame("quick_open_escapes_1x");
    CHECK(run("key Return\nwait") && !popup()->is_open &&
          active_file_is("control\x01"
                         "code_tab\tcharacter_new\nline.txt"));
    CHECK(!app.draw_list.is_truncated && app.draw_list.clip_depth == 0);
    app_end();
}

// The holders of indexes without the side panels: the projects, their builds and the search jobs.
static uint32_t index_holder_count() {
    const ProjectFileIndexPool *pool = &app.project_file_indexes;
    uint32_t count = 0;
    for (uint32_t index = 0; index < PROJECT_FILE_INDEX_LIMIT; index += 1)
        count += pool->holder_counts[index] - side_panel_index_hold_count(&app, &pool->items[index]);
    return count;
}

// The search jobs that exist in any state: allocated, queued, running, finished and not released.
static uint32_t search_job_count() {
    uint32_t count = 0;
    pthread_mutex_lock(&app.jobs.queue.mutex);
    for (uint32_t index = 0; index < JOB_LIMIT; index += 1) {
        bool is_used = app.jobs.queue.states[index] != JobState::Free;
        count += is_used && app.jobs.items[index].kind == (uint8_t)QuickOpenJobKind::Search ? 1 : 0;
    }
    pthread_mutex_unlock(&app.jobs.queue.mutex);
    return count;
}

static String selected_path() {
    const QuickOpen *quick_open = popup();
    if (quick_open->selected_row >= quick_open->row_count) return {};
    const QuickOpenRow *row = &quick_open->rows[quick_open->selected_row];
    return {quick_open->row_text + row->path_offset, row->path_size};
}

// A new index while the popup is open: the rows are searched again and the selected row stays on
// its path.
static void test_popup_follows_index() {
    String root = tree_create("follows");
    app_begin(1600, 900, 2.0f, &root, 1);
    static ModelFile model_files[TREE_PATH_COUNT + 2];
    uint32_t model_file_count = TREE_PATH_COUNT;
    for (uint32_t index = 0; index < TREE_PATH_COUNT; index += 1)
        model_files[index] = {string_from_c_string(TREE_PATHS[index]), false};
    CHECK(run("key Command+P\nwait"));
    search_for(string_literal("quick"));
    CHECK(run("key Down\nwait") && string_equals(selected_path(), string_literal("src/app/quick_open.cpp")));
    uint64_t generation = project_files_index(&app, app.active_project_index)->generation;
    // A file that comes first: the selected row moves down with its path.
    tree_file_write(root, string_literal("src/quick.c"));
    model_files[model_file_count] = {string_literal("src/quick.c"), false};
    model_file_count += 1;
    send_directory_change(string_literal("src"));
    app_run_until_idle(&app);
    CHECK(project_files_index(&app, app.active_project_index)->generation > generation && popup()->is_open);
    CHECK(rows_equal_model(model_files, model_file_count, string_literal("quick")) && row_is(0, "src/quick.c"));
    CHECK(popup()->selected_row == 2 && string_equals(selected_path(), string_literal("src/app/quick_open.cpp")));
    CHECK(popup()->file_count == TREE_PATH_COUNT + 1 && index_holder_count() == 1 && search_job_count() == 0);
    // A file that is gone in front of it: up again.
    CHECK(unlink(test_c_string(path_join(root, string_literal("src/app/quick_open.h"), &tree_arena))) == 0);
    model_files[13] = model_files[model_file_count - 1];
    model_file_count -= 1;
    CHECK(string_equals(string_from_c_string(TREE_PATHS[13]), string_literal("src/app/quick_open.h")));
    send_directory_change(string_literal("src/app"));
    app_run_until_idle(&app);
    CHECK(rows_equal_model(model_files, model_file_count, string_literal("quick")) && popup()->row_count == 3);
    CHECK(popup()->selected_row == 1 && string_equals(selected_path(), string_literal("src/app/quick_open.cpp")));
    // The file of the selected row is gone: the row at its place is selected.
    CHECK(unlink(test_c_string(path_join(root, string_literal("src/app/quick_open.cpp"), &tree_arena))) == 0);
    send_directory_change(string_literal("src/app"));
    app_run_until_idle(&app);
    CHECK(popup()->row_count == 2 && popup()->selected_row == 1 && row_is(1, "tests/test_app_quick_open.cpp"));
    CHECK(unlink(test_c_string(path_join(root, string_literal("tests/test_app_quick_open.cpp"), &tree_arena))) == 0);
    send_directory_change(string_literal("tests"));
    app_run_until_idle(&app);
    CHECK(popup()->row_count == 1 && popup()->selected_row == 0 && row_is(0, "src/quick.c") && popup()->is_open);
    CHECK(run("key Return\nwait") && !popup()->is_open && active_file_is("quick.c"));
    // The rows of tabs do not depend on the index.
    CHECK(run("key Command+P\nwait") && popup()->row_count == 0);
    tree_file_write(root, string_literal("src/other.c"));
    send_directory_change(string_literal("src"));
    app_run_until_idle(&app);
    CHECK(popup()->is_open && popup()->row_count == 0 && !popup()->are_rows_matches && search_job_count() == 0);
    CHECK(run("key Escape\nwait"));

    // A project that was added just now has no index yet: nothing is searched until it has one.
    String second_root = tree_create("follows-second");
    String resolved_root = {};
    CHECK(file_path_resolve(second_root, &tree_arena, &resolved_root) == FileResult::Ok);
    uint32_t project_index = project_add(&app, resolved_root);
    CHECK(project_index != INVALID_INDEX && app.active_project_index == project_index);
    CHECK(project_files_index(&app, project_index)->generation == 0);
    // Command+P, the text and Return in one frame, the frame in which the first build starts.
    PlatformEvent events[3] = {};
    events[0].kind = PlatformEventKind::KeyPress;
    events[0].key = Key::P;
    events[0].modifiers = MODIFIER_COMMAND;
    events[1].kind = PlatformEventKind::TextInput;
    events[1].text = string_literal("quick");
    events[2].kind = PlatformEventKind::KeyPress;
    events[2].key = Key::Return;
    CHECK(app_event_capacity(&app) >= 3);
    app_run_frame(&app, events, 3);
    // An index that is not there after the frame was not there in it.
    bool had_index = project_files_index(&app, project_index)->generation != 0;
    CHECK(popup()->is_open && popup()->project_index == project_index && popup()->pattern_size == 5);
    CHECK(had_index || (popup()->note == QuickOpenNote::ListingFiles && !popup()->has_job && popup()->row_count == 0));
    // Return waits for the rows as well.
    CHECK(had_index || popup()->is_choice_waiting);
    printf("a project without an index yet: the popup said \"listing files\": %s\n",
           had_index ? "no, the index was there" : "yes");
    app_run_until_idle(&app);
    CHECK(!popup()->is_open && active_file_is("quick_open.h") && app.active_project_index == project_index);
    CHECK(index_holder_count() == 2 && search_job_count() == 0);
    app_end();
}

constexpr uint32_t LARGE_FILE_LIMIT = 100000;
static ModelFile large_files[LARGE_FILE_LIMIT + 256];
static uint32_t large_file_count;

static String large_root;

// A tree of empty files on disk, 50 in a directory, with the names of a source project: a hundred
// thousand where numbers are measured, and elsewhere as many as it takes for a search to outlast a
// frame. Made once for all the tests that need it; the list of its files is large_files.
static String large_tree() {
    uint64_t seed = 0x1A26E;
    if (large_root.size > 0) return large_root;
    uint32_t file_count = test_is_measuring() ? LARGE_FILE_LIMIT : 6000;
    String root = path_join(files.directory, string_literal("large"), &tree_arena);
    large_root = root;
    CHECK(mkdir(test_c_string(root), 0755) == 0);
    uint64_t start = time_now_nanoseconds();
    char relative_path[256];
    large_file_count = 0;
    for (uint32_t index = 0; index < file_count; index += 1) {
        uint32_t directory = index / 50;
        const char *module = MODEL_MODULES[directory % MODEL_MODULE_COUNT];
        if (index % 50 == 0) {
            snprintf(relative_path, sizeof(relative_path), "%s_%u", module, directory / MODEL_MODULE_COUNT);
            mkdir(test_c_string(path_join(root, string_from_c_string(relative_path), &tree_arena)), 0755);
            snprintf(relative_path, sizeof(relative_path), "%s_%u/src", module, directory / MODEL_MODULE_COUNT);
            mkdir(test_c_string(path_join(root, string_from_c_string(relative_path), &tree_arena)), 0755);
        }
        snprintf(relative_path, sizeof(relative_path), "%s_%u/src/%s_%u%s", module, directory / MODEL_MODULE_COUNT,
                 MODEL_PARTS[random_next(&seed) % MODEL_PART_COUNT], index,
                 MODEL_EXTENSIONS[random_next(&seed) % MODEL_EXTENSION_COUNT]);
        String relative = string_copy(string_from_c_string(relative_path), &tree_arena);
        int32_t descriptor = open(test_c_string(path_join(root, relative, &tree_arena)), O_WRONLY | O_CREAT | O_EXCL, 0644);
        if (descriptor < 0) continue;
        close(descriptor);
        large_files[large_file_count] = {relative, false};
        large_file_count += 1;
    }
    CHECK(large_file_count == file_count);
    printf("a tree of %u files on disk: made in %.0f ms\n", file_count, (double)(time_now_nanoseconds() - start) / 1e6);
    return root;
}

// Adds a file to the tree and to large_files, and tells the application.
static void large_tree_add_file(String root, uint32_t number) {
    char relative_path[64];
    snprintf(relative_path, sizeof(relative_path), "app_0/src/quick_added_%u.cpp", number);
    String relative = string_copy(string_from_c_string(relative_path), &tree_arena);
    CHECK(test_file_write(path_join(root, relative, &tree_arena), {}));
    large_files[large_file_count] = {relative, false};
    large_file_count += 1;
    send_directory_change(string_literal("app_0/src"));
}

// A key press in every frame for 100 frames, each of which changes the pattern while the search
// for the one before may still run: never more than one search job exists, the index is lent to
// at most that one, and the rows at the end are those of the last pattern.
static void test_popup_key_every_frame() {
    String root = large_tree();
    app_begin(1600, 900, 2.0f, &root, 1);
    CHECK(project_files_index(&app, app.active_project_index)->entry_count > large_file_count);
    CHECK(run("key Command+P\nwait") && popup()->is_open && index_holder_count() == 1);
    const char *const typed = "e_s.cpplayout";
    uint32_t typed_size = (uint32_t)strlen(typed);
    uint8_t expected[16];
    uint32_t expected_size = 0;
    uint32_t running_frame_count = 0;
    uint32_t waiting_frame_count = 0;
    uint32_t rows_change_count = 0;
    uint8_t rows_pattern[QUICK_OPEN_PATTERN_SIZE_LIMIT];
    uint32_t rows_pattern_size = 0;
    double longest_frame_milliseconds = 0.0;
    uint64_t start = time_now_nanoseconds();
    for (uint32_t frame = 0; frame < 100; frame += 1) {
        // Thirteen bytes are typed and removed again, over and over.
        uint32_t step = frame % (2 * typed_size);
        uint64_t frame_start = time_now_nanoseconds();
        if (step < typed_size) {
            send_text({(const uint8_t *)typed + step, 1});
            expected[expected_size] = (uint8_t)typed[step];
            expected_size += 1;
        } else {
            send_key(Key::Backspace, 0);
            expected_size -= 1;
        }
        longest_frame_milliseconds =
            maximum(longest_frame_milliseconds, (double)(time_now_nanoseconds() - frame_start) / 1e6);
        uint32_t job_count = search_job_count();
        CHECK(job_count <= 1 && job_count == (popup()->has_job ? 1u : 0u) && index_holder_count() == 1 + job_count);
        running_frame_count += job_count;
        waiting_frame_count += popup()->has_job && popup()->is_search_wanted ? 1 : 0;
        if (popup()->row_offset_count != rows_pattern_size ||
            memcmp(popup()->row_pattern, rows_pattern, rows_pattern_size) != 0) {
            rows_change_count += 1;
            rows_pattern_size = popup()->row_offset_count;
            memcpy(rows_pattern, popup()->row_pattern, rows_pattern_size);
        }
    }
    double typing_milliseconds = (double)(time_now_nanoseconds() - start) / 1e6;
    app_run_until_idle(&app);
    printf("a key press in each of 100 frames over %u files: %.1f ms, the longest frame %.2f ms; a search existed in %u "
           "frames and another waited in %u; the rows changed %u times\n",
           large_file_count, typing_milliseconds, longest_frame_milliseconds, running_frame_count, waiting_frame_count,
           rows_change_count);
    String pattern = {expected, expected_size};
    CHECK(string_equals({popup()->pattern, popup()->pattern_size}, pattern) &&
          string_equals(pattern, string_literal("e_s.")));
    CHECK(rows_equal_model(large_files, large_file_count, pattern) && popup()->row_count > 0);
    CHECK(search_job_count() == 0 && index_holder_count() == 1 && running_frame_count > 0);

    // Closed while a search runs, opened again and typed into at once: the new search waits for
    // the old job to be taken.
    search_for(string_literal("e"));
    send_text(string_literal("s"));
    send_key(Key::Escape, 0);
    CHECK(!popup()->is_open && search_job_count() <= 1);
    send_key(Key::P, MODIFIER_COMMAND);
    send_text(string_literal("view"));
    CHECK(popup()->is_open && search_job_count() <= 1 && index_holder_count() <= 2);
    app_run_until_idle(&app);
    CHECK(rows_equal_model(large_files, large_file_count, string_literal("view")) && search_job_count() == 0);
    // The application ends while a search runs.
    send_text(string_literal("s"));
    app_end();
}

// The project is closed while a search of it runs.
static void test_popup_project_closed() {
    String root = large_tree();
    String second_root = tree_create("closed-second");
    String roots[2] = {second_root, root};
    app_begin(1600, 900, 2.0f, roots, 2);
    CHECK(app.project_count == 2 && string_equals(project_path(&app, app.active_project_index), root));
    uint32_t project_index = app.active_project_index;
    CHECK(run("key Command+P\nwait") && popup()->is_open && index_holder_count() == 2);
    send_text(string_literal("e"));
    CHECK(popup()->has_job && search_job_count() == 1 && index_holder_count() == 3);
    uint64_t start = time_now_nanoseconds();
    CHECK(project_close(&app, project_index));
    app_run_frame(&app, nullptr, 0);
    CHECK(!popup()->is_open && app.focus == Focus::EditorArea && app.project_count == 1);
    app_run_until_idle(&app);
    printf("a project of %u files closed while it is searched: idle again after %.1f ms\n", large_file_count,
           (double)(time_now_nanoseconds() - start) / 1e6);
    CHECK(!popup()->has_job && search_job_count() == 0 && index_holder_count() == 1 && !popup()->is_open);
    // The popup works for the project that is left, whose index of the table may be the same.
    CHECK(run("key Command+P\ntext quick\nwait") && popup()->is_open && popup()->row_count == 3);
    CHECK(row_is(0, "src/app/quick_open.h") && popup()->file_count == TREE_PATH_COUNT);
    // Another project becomes the active one: the popup closes.
    String third_root = tree_create("closed-third");
    String resolved_root = {};
    CHECK(file_path_resolve(third_root, &tree_arena, &resolved_root) == FileResult::Ok);
    uint32_t third_project_index = project_add(&app, resolved_root);
    CHECK(third_project_index != INVALID_INDEX && app.active_project_index == third_project_index && popup()->is_open);
    // Return in the frame that follows, ahead of its update: it opens nothing.
    uint32_t left_project_index = popup()->project_index;
    uint32_t tab_count = app.projects[left_project_index].tab_count;
    send_key(Key::Return, 0);
    CHECK(!popup()->is_open && app.focus == Focus::EditorArea && app.active_project_index == third_project_index);
    app_run_until_idle(&app);
    CHECK(app_active_tab(&app) == INVALID_INDEX && message_is("") && search_job_count() == 0);
    CHECK(app.projects[left_project_index].tab_count == tab_count && app.project_count == 2);
    CHECK(run("key Command+P\ntext quick\nkey Return\nwait") && active_file_is("quick_open.h"));
    CHECK(app.active_project_index == third_project_index);
    app_end();
}

// A new index as often as the application builds one, a hundred times, while the popup shows the
// rows of a pattern: a search that runs is not cancelled for it, at most one search job exists,
// rows keep arriving, the selected row stays on its path, and the indexes are given back.
static void test_popup_index_every_frame() {
    String root = large_tree();
    app_begin(1600, 900, 2.0f, &root, 1);
    CHECK(run("key Command+P\nwait"));
    search_for(string_literal("quick"));
    CHECK(rows_equal_model(large_files, large_file_count, string_literal("quick")) && popup()->row_count > 100);
    CHECK(run("key Down\nkey Down\nkey Down\nwait") && popup()->selected_row == 3);
    String kept_path = string_copy(selected_path(), &tree_arena);
    uint64_t generation = project_files_index(&app, app.active_project_index)->generation;
    uint64_t first_generation = generation;
    uint64_t searched_generation = popup()->searched_index_generation;
    uint32_t search_count = 0;
    uint32_t overlap_count = 0;
    uint64_t frame_count = 0;
    uint32_t holder_count_limit = 0;
    uint64_t start = time_now_nanoseconds();
    for (uint32_t step = 0; step < 100; step += 1) {
        large_tree_add_file(root, step);
        // Frames without events until the index is replaced, as a window would have them.
        for (uint32_t frame = 0;
             frame < 2000000 && project_files_index(&app, app.active_project_index)->generation == generation; frame += 1) {
            app_run_frame(&app, nullptr, 0);
            frame_count += 1;
            uint32_t job_count = search_job_count();
            CHECK(job_count <= 1 && job_count == (popup()->has_job ? 1u : 0u));
            // The pattern stays, so no search is ever asked to stop.
            if (popup()->has_job) CHECK(!job_control_is_cancel_requested(&app.jobs.items[popup()->job_index].control));
            holder_count_limit = maximum(holder_count_limit, index_holder_count());
            if (popup()->searched_index_generation != searched_generation) {
                search_count += 1;
                searched_generation = popup()->searched_index_generation;
            }
            if (frame % 64 == 63) usleep(50);
        }
        CHECK(project_files_index(&app, app.active_project_index)->generation > generation);
        generation = project_files_index(&app, app.active_project_index)->generation;
        // A search of the index before that still runs goes on.
        if (popup()->has_job) {
            overlap_count += app.jobs.items[popup()->job_index].quick_open_parameters.index->generation < generation ? 1 : 0;
        }
        CHECK(popup()->is_open && popup()->row_count > 100 && string_equals(selected_path(), kept_path));
    }
    double milliseconds = (double)(time_now_nanoseconds() - start) / 1e6;
    app_run_until_idle(&app);
    printf("%llu indexes of %u files in %.0f ms and %llu frames while the popup is open: %u searches; a search of an "
           "older index still ran when %u of the indexes came; at most %u holders of indexes\n",
           (unsigned long long)(generation - first_generation), large_file_count, milliseconds,
           (unsigned long long)frame_count, search_count, overlap_count, holder_count_limit);
    CHECK(rows_equal_model(large_files, large_file_count, string_literal("quick")) &&
          string_equals(selected_path(), kept_path));
    CHECK(popup()->file_count == large_file_count && search_job_count() == 0 && index_holder_count() == 1);
    // The watch of the system may have reported the new files as well, for an index more.
    CHECK(search_count > 10 && project_files_index(&app, app.active_project_index)->generation >= generation);
    CHECK(popup()->searched_index_generation == project_files_index(&app, app.active_project_index)->generation);
    app_end();
}

// The numbers of the header: from a key press to the frame that shows its rows, and what a frame
// costs while the popup is open.
static void test_popup_measurements() {
    String root = large_tree();
    app_begin(2880, 1800, 2.0f, &root, 1);
    CHECK(run("key Command+P\nwait") && popup()->is_open);
    const char *const patterns[] = {"e", "qo", "quickopen", "viewlayoutcpp", "zzzz"};
    PlatformEvent events[64];
    for (uint32_t index = 0; index < 5; index += 1) {
        String pattern = string_from_c_string(patterns[index]);
        search_for(string_literal("x"));
        send_key(Key::A, MODIFIER_COMMAND);
        // As the main loop runs: the frame of the key press, then a frame whenever the platform has
        // something, which is the wake of the job that finished.
        uint64_t start = time_now_nanoseconds();
        send_text(pattern);
        uint32_t frame_count = 1;
        while (popup()->note != QuickOpenNote::Count && frame_count < 100000) {
            uint32_t event_count = platform_wait_events(events, 64, 0.001);
            app_run_frame(&app, events, event_count);
            frame_count += 1;
        }
        double milliseconds = (double)(time_now_nanoseconds() - start) / 1e6;
        printf("%u files, from the key press of \"%s\" to the frame that shows its %u rows: %.1f ms in %u frames\n",
               large_file_count, patterns[index], popup()->row_count, milliseconds, frame_count);
        CHECK(popup()->note == QuickOpenNote::Count &&
              string_equals({popup()->row_pattern, popup()->row_offset_count}, pattern));
        app_run_until_idle(&app);
    }
    search_for(string_literal("e"));
    CHECK(popup()->row_count == QUICK_OPEN_MATCH_LIMIT && popup()->visible_row_count == QUICK_OPEN_VISIBLE_ROW_LIMIT);
    constexpr uint32_t FRAME_COUNT = 200;
    double milliseconds[3] = {};
    for (uint32_t state = 0; state < 3; state += 1) {
        // The popup with all its rows, the popup scrolled by a key in every frame, and no popup.
        if (state == 2) CHECK(run("key Escape\nwait") && !popup()->is_open);
        uint64_t start = time_now_nanoseconds();
        for (uint32_t frame = 0; frame < FRAME_COUNT; frame += 1) {
            app.is_draw_needed = true;
            if (state == 1) {
                send_key(frame % 100 < 50 ? Key::Down : Key::Up, 0);
            } else {
                app_run_frame(&app, nullptr, 0);
            }
        }
        milliseconds[state] = (double)(time_now_nanoseconds() - start) / 1e6 / FRAME_COUNT;
    }
    printf(
        "a frame of a window of 1440 by 900 points at scale 2: %.3f ms with the popup and its %u rows, %.3f ms while a key "
        "moves the selected row, %.3f ms without the popup\n",
        milliseconds[0], QUICK_OPEN_VISIBLE_ROW_LIMIT, milliseconds[1], milliseconds[2]);
    CHECK(!app.draw_list.is_truncated);
    app_end();
}

int main() {
    app_tests_begin();
    test_git_environment_set(files.user_directory);
    tree_arena = arena_create(256ull << 20);
    test_popup_tabs();
    test_popup_search();
    test_popup_model();
    test_popup_place();
    test_popup_field();
    test_popup_pictures();
    test_popup_follows_index();
    test_popup_key_every_frame();
    test_popup_project_closed();
    test_popup_index_every_frame();
    test_popup_measurements();
    arena_destroy(&tree_arena);
    test_files_end(&files);
    return test_finish("app_quick_open");
}
