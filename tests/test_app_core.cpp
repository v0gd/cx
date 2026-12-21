#include <cstdio>
#include <cstdlib>

#include "app/app.h"
#include "app/script.h"
#include "app/strip_button.h"
#include "app_test_helpers.h"
#include "text/line_hash.h"

static void test_options() {
    uint8_t message_bytes[256];
    StringBuilder message = {message_bytes, 0, sizeof(message_bytes), false};
    static AppOptions options;
    const char *plain[] = {"cx", "a.txt", "src"};
    CHECK(app_options_parse(&options, plain, 3, &message));
    CHECK(!options.is_headless && options.path_count == 2 && string_equals(options.paths[1], string_literal("src")));
    const char *headless[] = {"cx", "--headless", "--size", "640x480", "--scale", "1.5", "--script", "s", "--", "--odd"};
    CHECK(app_options_parse(&options, headless, 10, &message));
    CHECK(options.is_headless && options.headless_width == 640 && options.headless_height == 480);
    CHECK(options.headless_scale_factor == 1.5f && string_equals(options.script_path, string_literal("s")));
    CHECK(options.path_count == 1 && string_equals(options.paths[0], string_literal("--odd")));
    const char *bad_size[] = {"cx", "--headless", "--size", "0x480"};
    CHECK(!app_options_parse(&options, bad_size, 4, &message));
    const char *bad_scale[] = {"cx", "--headless", "--scale", "nine"};
    CHECK(!app_options_parse(&options, bad_scale, 4, &message));
    const char *missing[] = {"cx", "--headless", "--script"};
    CHECK(!app_options_parse(&options, missing, 3, &message));
    const char *unknown[] = {"cx", "--fast"};
    message.size = 0;
    CHECK(!app_options_parse(&options, unknown, 2, &message));
    CHECK(string_equals(string_builder_string(&message), string_literal("unknown option: --fast")));
    const char *windowed_script[] = {"cx", "--script", "s"};
    CHECK(!app_options_parse(&options, windowed_script, 3, &message));
}

static void test_script_keys() {
    Key key = Key::None;
    uint8_t modifiers = 0;
    CHECK(script_parse_key(string_literal("Command+S"), &key, &modifiers) && key == Key::S && modifiers == MODIFIER_COMMAND);
    CHECK(script_parse_key(string_literal("Shift+Left"), &key, &modifiers) && key == Key::Left &&
          modifiers == MODIFIER_SHIFT);
    CHECK(script_parse_key(string_literal("Control+Shift+Tab"), &key, &modifiers) && key == Key::Tab);
    CHECK(modifiers == (MODIFIER_CONTROL | MODIFIER_SHIFT));
    CHECK(script_parse_key(string_literal("Option+Command+Up"), &key, &modifiers) && key == Key::Up);
    CHECK(script_parse_key(string_literal("Command+="), &key, &modifiers) && key == Key::Equal);
    CHECK(script_parse_key(string_literal("Command+-"), &key, &modifiers) && key == Key::Minus);
    CHECK(script_parse_key(string_literal("Command+/"), &key, &modifiers) && key == Key::Slash);
    CHECK(script_parse_key(string_literal("Shift+Command+]"), &key, &modifiers) && key == Key::RightBracket);
    CHECK(script_parse_key(string_literal("Command+0"), &key, &modifiers) && key == Key::Digit0);
    CHECK(script_parse_key(string_literal("Command+Plus"), &key, &modifiers) && key == Key::Plus);
    CHECK(script_parse_key(string_literal("F7"), &key, &modifiers) && key == Key::F7 && modifiers == 0);
    CHECK(script_parse_key(string_literal("PageDown"), &key, &modifiers) && key == Key::PageDown);
    CHECK(!script_parse_key(string_literal("Hyper+S"), &key, &modifiers));
    CHECK(!script_parse_key(string_literal("Command+Sx"), &key, &modifiers));
    CHECK(!script_parse_key(string_literal(""), &key, &modifiers));
    CHECK(!script_parse_key(string_literal("None"), &key, &modifiers));
}

static void test_script_steps() {
    app_begin(800, 480, 2.0f, nullptr, 0);
    CHECK(app_wait_timeout_seconds(&app) < 0.0);
    CHECK(app.window.width == 800 && app.window.height == 480);
    uint64_t frame_count = app.drawn_frame_count;
    CHECK(run(
        "# a comment\n\nmove 10 10\npress 10 10\nrelease 10 10\npress 20 20 2 right Shift+Option\nscroll 0 -30\r\nwait\n"));
    CHECK(app.script.pointer_x == 20.0f && app.script.pointer_y == 20.0f);
    CHECK(app.drawn_frame_count > frame_count);
    CHECK(run("resize 640 400\nwait"));
    CHECK(app.window.width == 640 && app.window.height == 400 && app.layout.window.width == 640.0f);
    CHECK(run("choose /tmp/some where\n"));
    CHECK(app.script.has_chosen_path);
    String chosen = {};
    CHECK(app_choose_open_path(&app, &files.arena, &chosen) && string_equals(chosen, string_literal("/tmp/some where")));
    CHECK(!app.script.has_chosen_path && !app_choose_open_path(&app, &files.arena, &chosen));
    CHECK(!app_choose_save_path(&app, files.directory, string_literal("a.txt"), &files.arena, &chosen));

    CHECK(run_fails_with("wait\nfly 1 2\nwait", "line 2: unknown step: fly"));
    CHECK(run_fails_with("key Command+Nothing", "line 1: unknown key: Command+Nothing"));
    CHECK(run_fails_with("press 10", "line 1: a pointer step needs <x> <y>: press 10"));
    CHECK(run_fails_with("press 10 10 7", "line 1: unknown count, button or modifier: press 10 10 7"));
    CHECK(run_fails_with("scroll up", "line 1: scroll needs <delta_x> <delta_y>: scroll up"));
    CHECK(run_fails_with("resize 0 10", "line 1: resize needs <width> <height> of 1 to 16384 pixels: resize 0 10"));
    CHECK(run_fails_with("frame /nonexistent-directory/frame.png",
                         "line 1: the frame could not be saved to /nonexistent-directory/frame.png"));
    CHECK(run_fails_with("frame", "line 1: frame needs the path of a PNG file"));
    CHECK(run_fails_with("answer Save", "line 1: no open question has the button: Save"));
    CHECK(run_fails_with("choose", "line 1: choose needs a path of at most 4096 bytes"));
    uint8_t message_bytes[256];
    StringBuilder message = {message_bytes, 0, sizeof(message_bytes), false};
    CHECK(!script_run_file(&app, test_path(&files, "no-such.script"), &message));

    String script_path = test_path(&files, "steps.script");
    String png_path = test_path(&files, "steps.png");
    StringBuilder script = string_builder_create(4096, &files.arena);
    string_builder_append(&script, string_literal("resize 800 480\nframe "));
    string_builder_append(&script, png_path);
    string_builder_append(&script, string_literal("\n"));
    CHECK(test_file_write(script_path, string_builder_string(&script)));
    message.size = 0;
    CHECK(script_run_file(&app, script_path, &message));
    String png = test_file_bytes(&files, png_path);
    CHECK(png.size > 8 && memcmp(png.data, "\x89PNG", 4) == 0);
    app_end();
}

static void test_empty_window() {
    for (uint32_t scale = 1; scale <= 2; scale += 1) {
        app_begin(600 * scale, 350 * scale, (float)scale, nullptr, 0);
        save_frame(scale == 2 ? "empty_2x" : "empty_1x");
        CHECK(app_wait_timeout_seconds(&app) < 0.0);
        CHECK(!app.draw_list.is_truncated && app.draw_list.clip_depth == 0);
        app_end();
    }
}

static void test_document_table() {
    app_begin(800, 480, 2.0f, nullptr, 0);
    String path = test_path(&files, "table.cpp");
    CHECK(test_file_write(path, string_literal("one\r\ntwo\r\n")));
    uint32_t document_index = app_document_open(&app, path);
    CHECK(document_index != INVALID_INDEX && app_document_open(&app, path) == document_index);
    CHECK(app_document_find(&app, path) == document_index);
    AppDocument *entry = &app.documents[document_index];
    CHECK(entry->is_used && !entry->is_loaded && entry->job_count == 1 && app.jobs.started_count == 1);
    app_document_retain(&app, document_index);
    app_run_until_idle(&app);
    CHECK(entry->is_loaded && entry->job_count == 0 && app.jobs.started_count == 0);
    CHECK(string_equals(document_bytes(&entry->document, &files.arena), string_literal("one\r\ntwo\r\n")));
    CHECK(entry->line_terminator == LineTerminator::CarriageReturnLineFeed && entry->encoding == FileEncoding::Utf8);
    CHECK(entry->language == Language::Cpp && entry->is_valid_utf8 && !entry->is_read_only);
    CHECK(!app_document_is_unsaved(&app, document_index));
    CHECK(string_equals(app_document_path(&app, document_index), path));
    app_document_release(&app, document_index);
    CHECK(!entry->is_used && app_document_find(&app, path) == INVALID_INDEX);

    String missing_path = test_path(&files, "missing.txt");
    document_index = app_document_open(&app, missing_path);
    CHECK(document_index != INVALID_INDEX);
    app_run_until_idle(&app);
    CHECK(!app.documents[document_index].is_used);
    CHECK(message_starts_with("cannot load ") &&
          string_ends_with(status_line_message(&app), string_literal("missing.txt: no such file")));
    CHECK(app.status_line.message_kind == MessageKind::Error);

    // Released while it loads: the job is cancelled or finishes, and the entry is freed either way.
    document_index = app_document_open(&app, path);
    app_document_retain(&app, document_index);
    app_document_release(&app, document_index);
    CHECK(app_document_find(&app, path) == INVALID_INDEX);
    uint32_t second_index = app_document_open(&app, path);
    CHECK(second_index != INVALID_INDEX && second_index != document_index);
    app_document_retain(&app, second_index);
    app_run_until_idle(&app);
    CHECK(!app.documents[document_index].is_used && app.documents[second_index].is_loaded);

    uint8_t *long_path = arena_allocate(&files.arena, APP_PATH_SIZE_LIMIT + 1, 1);
    memset(long_path, 'a', APP_PATH_SIZE_LIMIT + 1);
    long_path[0] = '/';
    CHECK(app_document_open(&app, {long_path, APP_PATH_SIZE_LIMIT + 1}) == INVALID_INDEX);
    CHECK(string_ends_with(status_line_message(&app), string_literal(": the path is too long")));
    status_line_set_message(&app, MessageKind::Information, string_literal("plain"));
    status_line_dismiss_problem(&app);
    CHECK(message_is("plain"));
    status_line_set_message(&app, MessageKind::Error, string_literal("wrong"));
    status_line_dismiss_problem(&app);
    CHECK(message_is(""));
    // A loaded document that is still open when the application ends is freed with it.
    app_end();
}

// The directories and files most tests open:
//   <directory>/alpha/one.cpp, two.py, three.txt     <directory>/beta/four.go, <directory>/alpha/inner/five.sh
static String alpha;
static String beta;
static String inner;

static void tree_create() {
    alpha = test_path(&files, "alpha");
    beta = test_path(&files, "beta");
    inner = join(alpha, "inner");
    CHECK(mkdir(test_c_string(alpha), 0755) == 0 && mkdir(test_c_string(beta), 0755) == 0);
    CHECK(mkdir(test_c_string(inner), 0755) == 0);
    CHECK(test_file_write(join(alpha, "one.cpp"), string_literal("int one() {\n    return 1;\n}\n")));
    CHECK(test_file_write(join(alpha, "two.py"), string_literal("def two():\n    return 2\n")));
    CHECK(test_file_write(join(alpha, "three.txt"), string_literal("three\n")));
    CHECK(test_file_write(join(beta, "four.go"), string_literal("package four\n")));
    CHECK(test_file_write(join(inner, "five.sh"), string_literal("#!/bin/sh\necho five\n")));
}

static void test_projects_and_tabs() {
    String paths[] = {alpha,
                      join(alpha, "one.cpp"),
                      join(alpha, "two.py"),
                      join(beta, "four.go"),
                      join(alpha, "one.cpp"),
                      join(beta, "missing.txt")};
    app_begin(1400, 500, 2.0f, paths, 6);
    CHECK(message_starts_with("cannot open ") &&
          string_ends_with(status_line_message(&app), string_literal("missing.txt: no such file")));
    CHECK(app.project_count == 2 && used_document_count() == 3);
    uint32_t alpha_index = app.project_order[0];
    uint32_t beta_index = app.project_order[1];
    CHECK(string_equals(project_path(&app, alpha_index), alpha) && string_equals(project_path(&app, beta_index), beta));
    CHECK(app.projects[alpha_index].tab_count == 2 && app.projects[beta_index].tab_count == 1);
    CHECK(app.active_project_index == alpha_index && active_file_is("one.cpp"));
    CHECK(app.documents[active_document()].is_loaded && app_wait_timeout_seconds(&app) < 0.0);

    CHECK(run("key Control+Tab\nwait") && active_file_is("two.py"));
    CHECK(run("key Control+Tab\nwait") && active_file_is("one.cpp"));
    CHECK(run("key Control+Shift+Tab\nwait") && active_file_is("two.py"));
    CHECK(run("key Shift+Command+[\nwait") && active_file_is("one.cpp"));
    CHECK(run("key Shift+Command+]\nwait") && active_file_is("two.py"));
    CHECK(run("key Command+2\nwait") && app.active_project_index == beta_index && active_file_is("four.go"));
    CHECK(run("key Command+9\nwait") && app.active_project_index == beta_index);
    CHECK(run("key Command+1\nwait") && app.active_project_index == alpha_index && active_file_is("two.py"));

    // A press selects a tab, a press on its close button and a middle press close one.
    uint32_t one_tab = app.projects[alpha_index].tab_indices[0];
    uint32_t two_tab = app.projects[alpha_index].tab_indices[1];
    press_item(ui_id(string_literal("tab"), one_tab), PointerButton::Left);
    CHECK(active_file_is("one.cpp"));
    press_item(ui_id(string_literal("strip button close"), ui_id(string_literal("tab"), one_tab)), PointerButton::Left);
    CHECK(app.projects[alpha_index].tab_count == 1 && active_file_is("two.py") && used_document_count() == 2);
    press_item(ui_id(string_literal("tab"), two_tab), PointerButton::Middle);
    CHECK(app.projects[alpha_index].tab_count == 0 && app_active_tab(&app) == INVALID_INDEX && used_document_count() == 1);
    CHECK(run("key Command+W\nkey Control+Tab\nwait") && app.project_count == 2);

    // The "+" button asks for a path; a file outside every project brings its directory as a project.
    StringBuilder choose = string_builder_create(4096, &files.arena);
    string_builder_append(&choose, string_literal("choose "));
    string_builder_append(&choose, join(inner, "five.sh"));
    string_builder_append_byte(&choose, 0);
    CHECK(run((const char *)choose.data));
    press_item(ui_id(string_literal("add project"), 0), PointerButton::Left);
    CHECK(app.project_count == 2 && app.active_project_index == alpha_index && active_file_is("five.sh"));
    CHECK(app.documents[active_document()].language == Language::Bash);
    choose.size = 0;
    string_builder_append(&choose, string_literal("choose "));
    string_builder_append(&choose, inner);
    string_builder_append(&choose, string_literal("\nkey Shift+Command+O\nwait"));
    string_builder_append_byte(&choose, 0);
    CHECK(run((const char *)choose.data));
    CHECK(app.project_count == 3 && string_equals(project_path(&app, app.active_project_index), inner));
    uint32_t inner_index = app.active_project_index;
    // The innermost project takes a file; the same file in two projects is one document.
    CHECK(app_open_path(&app, join(inner, "five.sh")) && app.active_project_index == inner_index);
    CHECK(app.projects[inner_index].tab_count == 1 && used_document_count() == 2);
    CHECK(app.documents[active_document()].tab_count == 2);
    // Without an answer the panel changes nothing, and opening what is open selects it.
    CHECK(run("key Shift+Command+O\nwait") && app.project_count == 3);
    CHECK(app_open_path(&app, alpha) && app.active_project_index == alpha_index && app.project_count == 3);

    press_item(ui_id(string_literal("project"), beta_index), PointerButton::Left);
    CHECK(app.active_project_index == beta_index);
    press_item(ui_id(string_literal("strip button close"), ui_id(string_literal("project"), beta_index)),
               PointerButton::Left);
    CHECK(app.project_count == 2 && !app.projects[beta_index].is_used && used_document_count() == 1);
    CHECK(app.active_project_index == inner_index);
    press_item(ui_id(string_literal("project"), alpha_index), PointerButton::Middle);
    CHECK(app.project_count == 1 && app.documents[active_document()].tab_count == 1);
    CHECK(app_wait_timeout_seconds(&app) < 0.0);
    app_end();
}

// Tabs that do not fit scroll; the active one is always brought into view.
static void test_tab_strip_scrolling() {
    String paths[24];
    for (uint32_t index = 0; index < 24; index += 1) {
        StringBuilder name = string_builder_create(64, &files.arena);
        string_builder_append(&name, string_literal("scrolled-file-number-"));
        string_builder_append_uint64(&name, index);
        string_builder_append(&name, string_literal(".txt"));
        paths[index] = path_join(beta, string_builder_string(&name), &files.arena);
        CHECK(test_file_write(paths[index], string_literal("x\n")));
    }
    app_begin(900, 400, 1.0f, paths, 24);
    Project *project = &app.projects[app.active_project_index];
    CHECK(project->tab_count == 24 && project->active_tab_position == 23);
    Rectangle strip = app.layout.tab_strip;
    float x = 0.0f;
    float y = 0.0f;
    CHECK(project->tab_strip_scroll_x > 0.0f);
    CHECK(item_center(ui_id(string_literal("tab"), project->tab_indices[23]), &x, &y));
    CHECK(!item_center(ui_id(string_literal("tab"), project->tab_indices[0]), &x, &y));
    save_frame("tab_strip_scrolled_1x");
    float scroll_end = project->tab_strip_scroll_x;
    StringBuilder steps = string_builder_create(256, &files.arena);
    string_builder_append(&steps, string_literal("move "));
    string_builder_append_uint64(&steps, (uint64_t)(strip.x + strip.width / 2.0f));
    string_builder_append_byte(&steps, ' ');
    string_builder_append_uint64(&steps, (uint64_t)(strip.y + strip.height / 2.0f));
    string_builder_append(&steps, string_literal("\nscroll 0 150\nwait\n"));
    string_builder_append_byte(&steps, 0);
    CHECK(run((const char *)steps.data));
    CHECK(project->tab_strip_scroll_x == scroll_end - 150.0f);
    CHECK(run("scroll 100000 0\nwait") && project->tab_strip_scroll_x == 0.0f);
    CHECK(item_center(ui_id(string_literal("tab"), project->tab_indices[0]), &x, &y));
    CHECK(run("scroll -100000 0\nwait") && project->tab_strip_scroll_x == scroll_end);
    for (uint32_t step = 0; step < 24; step += 1) {
        CHECK(run("key Control+Tab\nwait"));
        uint32_t tab_index = project->tab_indices[project->active_tab_position];
        Rectangle button = {};
        for (uint64_t index = 0; index < app.ui.items.count; index += 1) {
            if (app.ui.items.items[index].id == ui_id(string_literal("tab"), tab_index))
                button = app.ui.items.items[index].rectangle;
        }
        // The item is the part inside the strip: the whole button is in view when it has its full width.
        CHECK(button.width ==
              strip_button_width(&app, path_file_name(app_document_path(&app, app.tabs[tab_index].document_index))));
    }
    app_end();
}

static void test_key_table() {
    uint32_t binding_count = 0;
    const KeyBinding *bindings = command_key_bindings(&binding_count);
    bool has_binding[(uint32_t)Command::Count] = {};
    for (uint32_t index = 0; index < binding_count; index += 1) {
        const KeyBinding *binding = &bindings[index];
        CHECK(binding->key != Key::None && binding->command != Command::None && binding->command < Command::Count);
        has_binding[(uint32_t)binding->command] = true;
        CHECK(command_find_key_binding(binding->key, binding->modifiers) == binding);
        ViewCommand view_command = ViewCommand::Count;
        bool is_movement =
            command_view_command(binding->command, &view_command) && view_command <= ViewCommand::MoveDocumentEnd;
        CHECK(!binding->should_extend_selection || (is_movement && (binding->modifiers & MODIFIER_SHIFT) != 0));
    }
    for (uint32_t command = 1; command < (uint32_t)Command::Count; command += 1) {
        CHECK(has_binding[command]);
        CHECK(command_name((Command)command).size > 0);
    }
    for (uint32_t view_command = 0; view_command < (uint32_t)ViewCommand::Count; view_command += 1) {
        ViewCommand mapped = ViewCommand::Count;
        CHECK(command_view_command((Command)(view_command + 1), &mapped) && mapped == (ViewCommand)view_command);
    }
    ViewCommand mapped = ViewCommand::Count;
    CHECK(!command_view_command(Command::None, &mapped) && !command_view_command(Command::Cut, &mapped));
    CHECK(command_find_key_binding(Key::S, MODIFIER_COMMAND)->command == Command::Save);
    CHECK(command_find_key_binding(Key::F7, MODIFIER_SHIFT)->command == Command::PreviousHunk);
    CHECK(command_find_key_binding(Key::S, MODIFIER_CONTROL) == nullptr);
    CHECK(string_equals(command_name(Command::SaveAs), string_literal("save as")));
    CHECK(string_equals(command_name(Command::ShowChanges), string_literal("show changes")));
}

// The commands of the second half say that they are missing; those of later parts do nothing.
static void test_commands_without_effect() {
    String paths[] = {join(alpha, "one.cpp")};
    app_begin(1000, 400, 1.0f, paths, 1);
    const char *unavailable[] = {"Shift+Command+S", "Command+O", "Command+N", "Option+Z", "Command+=",
                                 "Command+Plus",    "Command+-", "Command+0", "Command+,"};
    for (const char *key : unavailable) {
        status_line_set_message(&app, MessageKind::Information, {});
        StringBuilder step = string_builder_create(64, &files.arena);
        string_builder_append(&step, string_literal("key "));
        string_builder_append(&step, string_from_c_string(key));
        string_builder_append_byte(&step, 0);
        CHECK(run((const char *)step.data));
        CHECK(string_ends_with(status_line_message(&app), string_literal(" is not available yet")));
    }
    const char *later[] = {"Command+F",       "Command+G", "Shift+Command+G", "Option+Command+F",
                           "Control+G",       "Command+P", "Shift+Command+B", "Shift+Command+E",
                           "Shift+Command+K", "F7",        "Shift+F7",        "Option+Command+G"};
    status_line_set_message(&app, MessageKind::Error, string_literal("an error"));
    for (const char *key : later) {
        StringBuilder step = string_builder_create(64, &files.arena);
        string_builder_append(&step, string_literal("key "));
        string_builder_append(&step, string_from_c_string(key));
        string_builder_append_byte(&step, 0);
        CHECK(run((const char *)step.data));
        CHECK(message_is(""));
    }
    CHECK(run("key Control+S\nkey F12\nwait") && message_is("") && app.focus == Focus::EditorArea);
    app_end();
}

static void test_side_panel() {
    String paths[] = {join(alpha, "one.cpp")};
    app_begin(1600, 600, 2.0f, paths, 1);
    float cell_width = app.ui.metrics.cell_width;
    CHECK(app.is_side_panel_visible && app.side_panel_cell_count == SIDE_PANEL_CELL_COUNT_DEFAULT);
    CHECK(status_has_item("UTF-8") && status_has_item("LF") && status_has_item("4 spaces"));
    CHECK(status_has_item((const char *)language_name(Language::Cpp).data));
    Rectangle divider = app.layout.side_panel_divider;
    CHECK(app.layout.side_panel.width == 30.0f * cell_width + divider.width);
    CHECK(app.layout.tab_strip.x == app.layout.side_panel.width && app.layout.editor_area.x == app.layout.side_panel.width);
    CHECK(app.layout.editor_area.y == app.layout.tab_strip.y + app.layout.tab_strip.height);
    CHECK(app.layout.find_strip.height == 0.0f);
    CHECK(app.layout.status_line.y == app.layout.editor_area.y + app.layout.editor_area.height);
    CHECK(app.layout.status_line.y + app.layout.status_line.height == 600.0f);

    // Dragging the divider resizes the panel in whole cells, from 16 cells to half the window.
    float grab_x = divider.x + 1.0f;
    float grab_y = divider.y + 50.0f;
    send(PlatformEventKind::PointerMove, grab_x, grab_y, PointerButton::Left);
    CHECK(app.pointer_shape == PointerShape::ResizeHorizontal);
    send(PlatformEventKind::PointerPress, grab_x, grab_y, PointerButton::Left);
    send(PlatformEventKind::PointerMove, grab_x + 10.0f * cell_width, grab_y, PointerButton::Left);
    app_run_until_idle(&app);
    CHECK(app.side_panel_cell_count == 40 && app.layout.side_panel.width == 40.0f * cell_width + divider.width);
    send(PlatformEventKind::PointerMove, 5.0f, grab_y, PointerButton::Left);
    CHECK(app.side_panel_cell_count == SIDE_PANEL_CELL_COUNT_MINIMUM);
    send(PlatformEventKind::PointerMove, 1590.0f, grab_y, PointerButton::Left);
    app_run_until_idle(&app);
    CHECK(app.side_panel_cell_count == (uint32_t)(800.0f / cell_width) && app.layout.side_panel.width <= 800.0f);
    send(PlatformEventKind::PointerRelease, 1590.0f, grab_y, PointerButton::Left);
    send(PlatformEventKind::PointerMove, 1000.0f, 300.0f, PointerButton::Left);
    app_run_until_idle(&app);
    CHECK(app.side_panel_cell_count == (uint32_t)(800.0f / cell_width));
    // A narrower window shows the panel with at most half of it and keeps the width the user chose.
    CHECK(run("resize 600 600\nwait") && app.layout.side_panel.width == 300.0f);
    CHECK(run("key Command+B\nwait") && !app.is_side_panel_visible && app.layout.side_panel.width == 0.0f);
    CHECK(app.layout.tab_strip.x == 0.0f && app.layout.tab_strip.width == 600.0f);
    CHECK(run("key Command+B\nwait") && app.is_side_panel_visible);
    app_end();
}

static void test_save_without_changes() {
    String path = test_path(&files, "saved.txt");
    CHECK(test_file_write(path, string_literal("kept\r\nas it is")));
    String paths[] = {path};
    app_begin(1000, 400, 1.0f, paths, 1);
    uint32_t document_index = active_document();
    FileIdentity loaded_identity = app.documents[document_index].identity;
    CHECK(run("key Command+S"));
    CHECK(app.documents[document_index].save_job_index != INVALID_INDEX || message_is("saved saved.txt"));
    CHECK(run("wait") && message_is("saved saved.txt") && app.status_line.message_kind == MessageKind::Information);
    CHECK(test_file_equals(path, string_literal("kept\r\nas it is")));
    CHECK(app.documents[document_index].save_job_index == INVALID_INDEX && app.documents[document_index].job_count == 0);
    CHECK(!file_identity_equals(&loaded_identity, &app.documents[document_index].identity));
    CHECK(!app_document_is_unsaved(&app, document_index) && app_wait_timeout_seconds(&app) < 0.0);

    // Someone else writes the file: the next save says so and replaces nothing.
    CHECK(test_file_write(path, string_literal("written by another program, and longer")));
    CHECK(run("key Command+S\nwait"));
    CHECK(message_is("saved.txt was not saved: the file changed on disk since it was loaded"));
    CHECK(app.status_line.message_kind == MessageKind::Error);
    CHECK(test_file_equals(path, string_literal("written by another program, and longer")));
    // An error stays until the next command.
    CHECK(run("move 10 10\nwait") && message_starts_with("saved.txt was not saved"));
    CHECK(run("key Command+B\nwait") && message_is(""));
    app_end();
}

// Appends presses and releases that alternate between two places; pair p is at place p % 2.
static uint32_t add_pairs(PlatformEvent *events, uint32_t event_count, uint32_t pair_count, const float *x, const float *y) {
    for (uint32_t pair = 0; pair < pair_count; pair += 1) {
        PlatformEvent press = {};
        press.kind = PlatformEventKind::PointerPress;
        press.x = x[pair % 2];
        press.y = y[pair % 2];
        press.press_count = 1;
        events[event_count] = press;
        press.kind = PlatformEventKind::PointerRelease;
        events[event_count + 1] = press;
        event_count += 2;
    }
    return event_count;
}

// More presses and releases than one frame of the Ui holds arrive in one batch: none is lost and
// their order is kept.
static void test_waiting_events() {
    String paths[] = {join(alpha, "one.cpp"), join(alpha, "two.py")};
    app_begin(1000, 400, 1.0f, paths, 2);
    const Project *project = &app.projects[app.active_project_index];
    float x[2] = {};
    float y[2] = {};
    CHECK(item_center(ui_id(string_literal("tab"), project->tab_indices[0]), &x[0], &y[0]));
    CHECK(item_center(ui_id(string_literal("tab"), project->tab_indices[1]), &x[1], &y[1]));
    static PlatformEvent events[256];
    PlatformEvent key = {};
    key.kind = PlatformEventKind::KeyPress;
    key.key = Key::Tab;
    key.modifiers = MODIFIER_CONTROL;
    uint32_t event_count = 0;
    // A key behind presses waits for the next frame, and so does everything behind the key.
    event_count = add_pairs(events, event_count, 5, x, y);
    events[event_count] = key;
    event_count += 1;
    event_count = add_pairs(events, event_count, 120, x, y);
    CHECK(app_event_capacity(&app) == 256);
    app_run_frame(&app, events, event_count);
    CHECK(app.waiting_events.count == 241 && app_wait_timeout_seconds(&app) == 0.0);
    CHECK(active_file_is("one.cpp"));
    // The next batch fills the frame of the Ui: what does not fit waits again, in order.
    event_count = 0;
    event_count = add_pairs(events, event_count, 127, x, y);
    events[event_count] = key;
    event_count += 1;
    app_run_frame(&app, events, event_count);
    CHECK(app.waiting_events.count == 239 && active_file_is("two.py"));
    app_run_until_idle(&app);
    CHECK(app.waiting_events.count == 0 && app.waiting_text.used_size == 0);
    // The last pair selected the first tab, and the key behind it went on to the second.
    CHECK(active_file_is("two.py") && app.projects[app.active_project_index].active_tab_position == 1);
    event_count = 0;
    event_count = add_pairs(events, event_count, 127, x, y);
    app_run_frame(&app, events, event_count);
    app_run_until_idle(&app);
    CHECK(active_file_is("one.cpp"));
    app_end();
}

// Two runs of one script draw the same pixels.
static void test_identical_frames() {
    Arena arena = arena_create(64ull << 20);
    String frames[2] = {};
    for (uint32_t run_index = 0; run_index < 2; run_index += 1) {
        app_begin(800, 480, 2.0f, nullptr, 0);
        status_line_set_message(&app, MessageKind::Warning, string_literal("the same in every run"));
        CHECK(run("move 300 12\npress 300 12\nrelease 300 12\nwait\n"));
        save_frame("identical");
        frames[run_index] = frame_pixels(&arena);
        app_end();
    }
    CHECK(frames[0].size == 800 * 480 * 4 && string_equals(frames[0], frames[1]));
    arena_destroy(&arena);
}

int main() {
    app_tests_begin();

    test_options();
    test_script_keys();
    test_script_steps();
    tree_create();
    test_document_table();
    test_projects_and_tabs();
    test_tab_strip_scrolling();
    test_key_table();
    test_commands_without_effect();
    test_side_panel();
    test_save_without_changes();
    test_waiting_events();
    test_empty_window();
    test_identical_frames();

    test_files_end(&files);
    return test_finish("app_core");
}
