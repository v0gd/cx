#include <time.h>

#include "app_test_helpers.h"
#include "text/utf8.h"

// Editing and saving through the whole application: keys and text arrive as events of a script,
// and the oracle is the file on disk, built independently by the test.

static AppDocument *active_entry() {
    return &app.documents[active_document()];
}

static View *active_view() {
    return &app.tabs[app_active_tab(&app)].view;
}

static bool document_is(String expected) {
    uint64_t used_size = files.arena.used_size;
    String bytes = document_bytes(&active_entry()->document, &files.arena);
    bool is_expected = string_equals(bytes, expected);
    if (!is_expected && bytes.size < 200)
        fprintf(stderr, "the document holds: %.*s\n", (int)bytes.size, (const char *)bytes.data);
    arena_rewind(&files.arena, used_size);
    return is_expected;
}

static bool is_unsaved() {
    return app_document_is_unsaved(&app, active_document());
}

static uint64_t caret_offset() {
    const View *view = active_view();
    return view->selections.items[view->main_selection_index].caret_offset;
}

static String concatenate(String a, String b, String c) {
    StringBuilder builder = string_builder_create(a.size + b.size + c.size + 1, &files.arena);
    string_builder_append(&builder, a);
    string_builder_append(&builder, b);
    string_builder_append(&builder, c);
    string_builder_append_byte(&builder, 0);
    return {builder.data, builder.size - 1};
}

static void begin_with_file(const char *name, String content, String *path) {
    *path = test_path(&files, name);
    CHECK(test_file_write(*path, content));
    app_begin(1000, 500, 1.0f, path, 1);
    CHECK(active_document() != INVALID_INDEX && active_entry()->is_loaded);
}

static void test_type_and_save() {
    String path;
    begin_with_file("typed.txt", string_literal("first\nsecond\n"), &path);
    CHECK(!is_unsaved() && status_has_item("line 1, column 1") && status_has_item("LF") && status_has_item("UTF-8"));
    CHECK(run("text abc\nkey Return\ntext d\nwait"));
    CHECK(document_is(string_literal("abc\ndfirst\nsecond\n")) && is_unsaved());
    CHECK(status_has_item("line 2, column 2"));
    CHECK(test_file_equals(path, string_literal("first\nsecond\n")));
    CHECK(run("key Command+S\nwait") && message_is("saved typed.txt"));
    CHECK(test_file_equals(path, string_literal("abc\ndfirst\nsecond\n")) && !is_unsaved());
    // Typed text that is several bytes, and a save right behind an edit in the same script.
    CHECK(run("key Command+Down\ntext gr\xC3\xBC\xC3\x9F"
              "e \xF0\x9F\x8C\x8D\nkey Command+S\nwait"));
    CHECK(test_file_equals(path, string_literal("abc\ndfirst\nsecond\ngr\xC3\xBC\xC3\x9F"
                                                "e \xF0\x9F\x8C\x8D")));
    CHECK(!is_unsaved() && status_has_item("line 4, column 8") && app_wait_timeout_seconds(&app) < 0.0);
    // Two saves behind each other: the second is refused while the first runs, or runs after it.
    CHECK(run("text !\nkey Command+S\nkey Command+S\nwait"));
    CHECK(test_file_equals(path, string_literal("abc\ndfirst\nsecond\ngr\xC3\xBC\xC3\x9F"
                                                "e \xF0\x9F\x8C\x8D!")));
    CHECK(!is_unsaved());
    app_end();
}

static void test_line_terminators() {
    String path;
    begin_with_file("windows.txt", string_literal("one\r\ntwo\r\n"), &path);
    CHECK(status_has_item("CRLF"));
    CHECK(run("key Control+E\nkey Return\ntext x\nwait"));
    CHECK(document_is(string_literal("one\r\nx\r\ntwo\r\n")));
    // Pasted line terminators become those of the document.
    CHECK(platform_write_clipboard_text(string_literal("p\nq\r\nr")) == ClipboardResult::Ok);
    CHECK(run("key Command+V\nkey Command+S\nwait"));
    CHECK(test_file_equals(path, string_literal("one\r\nxp\r\nq\r\nr\r\ntwo\r\n")) && !is_unsaved());
    app_end();

    begin_with_file("unix.txt", string_literal("one\ntwo\n"), &path);
    CHECK(platform_write_clipboard_text(string_literal("p\r\nq")) == ClipboardResult::Ok);
    CHECK(run("key Control+E\nkey Return\nkey Command+V\nkey Command+S\nwait"));
    CHECK(test_file_equals(path, string_literal("one\np\nq\ntwo\n")));
    app_end();
}

static void test_invalid_utf8() {
    String original = string_literal("caf\xE9 \xC0\x80 \xED\xA0\x80 tail\n\xFF\xFE end\r\x00 after zero\n\x80");
    String path;
    begin_with_file("latin.txt", original, &path);
    CHECK(!active_entry()->is_valid_utf8 && !active_entry()->is_read_only);
    // Saved untouched, the file keeps every byte; edited, it changes only where the edit is.
    CHECK(run("key Command+S\nwait") && test_file_equals(path, original));
    CHECK(run("key Command+Down\ntext \xC3\xA9\nkey Command+Up\ntext >\nkey Right\nkey Right\nkey Right\nkey Right\nkey "
              "Backspace\nkey Command+S\nwait"));
    CHECK(message_is("saved latin.txt"));
    CHECK(test_file_equals(path,
                           string_literal(">caf \xC0\x80 \xED\xA0\x80 tail\n\xFF\xFE end\r\x00 after zero\n\x80\xC3\xA9")));
    app_end();
}

// The bytes of `text` (code points below U+10000 only) as UTF-16 with a byte order mark.
static String utf16_encode(String text, bool is_big_endian) {
    StringBuilder builder = string_builder_create(2 * text.size + 2, &files.arena);
    string_builder_append_byte(&builder, is_big_endian ? 0xFE : 0xFF);
    string_builder_append_byte(&builder, is_big_endian ? 0xFF : 0xFE);
    uint64_t offset = 0;
    while (offset < text.size) {
        DecodedCodePoint decoded = utf8_decode(text.data + offset, text.size - offset);
        offset += decoded.size;
        string_builder_append_byte(&builder, (uint8_t)(is_big_endian ? decoded.code_point >> 8 : decoded.code_point & 0xFF));
        string_builder_append_byte(&builder, (uint8_t)(is_big_endian ? decoded.code_point & 0xFF : decoded.code_point >> 8));
    }
    return string_builder_string(&builder);
}

static void test_utf16() {
    String text = string_literal("h\xC3\xA9llo\r\nw\xC3\xB6rld \xE2\x82\xAC\r\n");
    String edited = string_literal("Zh\xC3\xA9llo\r\nw\xC3\xB6rld \xE2\x82\xAC\r\n\xE4\xB8\xAD");
    for (uint32_t round = 0; round < 2; round += 1) {
        bool is_big_endian = round == 1;
        String path;
        begin_with_file(is_big_endian ? "big.txt" : "little.txt", utf16_encode(text, is_big_endian), &path);
        CHECK(status_has_item(is_big_endian ? "UTF-16 BE" : "UTF-16 LE") && status_has_item("CRLF"));
        CHECK(document_is(text) && active_entry()->has_byte_order_mark);
        CHECK(run("key Command+S\nwait") && test_file_equals(path, utf16_encode(text, is_big_endian)));
        CHECK(run("text Z\nkey Command+Down\ntext \xE4\xB8\xAD\nkey Command+S\nwait"));
        CHECK(test_file_equals(path, utf16_encode(edited, is_big_endian)) && !is_unsaved());
        app_end();
    }
    // A UTF-8 byte order mark is kept as well.
    String path;
    begin_with_file("marked.txt", string_literal("\xEF\xBB\xBFmarked\n"), &path);
    CHECK(status_has_item("UTF-8 BOM") && document_is(string_literal("marked\n")));
    CHECK(run("text un\nkey Command+S\nwait") && test_file_equals(path, string_literal("\xEF\xBB\xBFunmarked\n")));
    app_end();

    // UTF-16 that does not convert back to the same bytes is kept byte for byte and refuses edits.
    String odd = string_literal("\xFF\xFEo\x00"
                                "d\x00"
                                "d");
    begin_with_file("odd.txt", odd, &path);
    CHECK(active_entry()->is_read_only && document_is(odd));
    CHECK(run("text x\nkey Backspace\nkey Return\nkey Command+V\nkey Command+X\nwait"));
    CHECK(message_starts_with("odd.txt is read-only") && document_is(odd) && !is_unsaved());
    CHECK(run("key Right\nkey Shift+Right\nkey Command+C\nkey Command+S\nwait") && test_file_equals(path, odd));
    app_end();
}

static void test_undo_to_saved_state() {
    String path;
    begin_with_file("undone.txt", string_literal("base\n"), &path);
    CHECK(run("text one \nkey Command+S\nwait") && !is_unsaved());
    CHECK(run("key Return\nwait") && is_unsaved());
    CHECK(run("key Command+Z\nwait") && !is_unsaved() && document_is(string_literal("one base\n")));
    CHECK(run("key Command+Z\nwait") && is_unsaved() && document_is(string_literal("base\n")));
    CHECK(run("key Shift+Command+Z\nwait") && !is_unsaved() && document_is(string_literal("one base\n")));
    CHECK(run("key Shift+Command+Z\nwait") && is_unsaved());
    CHECK(run("key Shift+Command+Z\nwait") && is_unsaved() && document_is(string_literal("one \nbase\n")));
    CHECK(test_file_equals(path, string_literal("one base\n")));
    // An unsaved document keeps its tab and its project open until the user has answered.
    uint32_t project_index = app.active_project_index;
    CHECK(run("key Command+W\nwait") && app_active_tab(&app) != INVALID_INDEX && app.question.is_open);
    CHECK(run("answer Cancel\nwait") && app_active_tab(&app) != INVALID_INDEX && is_unsaved());
    CHECK(project_close(&app, project_index) == false && run("wait\nanswer Cancel\nwait") && app.project_count == 1);
    PlatformEvent quit = {};
    quit.kind = PlatformEventKind::QuitRequest;
    app_run_frame(&app, &quit, 1);
    CHECK(!app.should_quit && app.question.is_open && run("answer Cancel\nwait") && !app.should_quit);
    CHECK(run("key Command+S\nwait\nkey Command+W\nwait") && app_active_tab(&app) == INVALID_INDEX);
    app_run_frame(&app, &quit, 1);
    CHECK(app.should_quit);
    app_end();
}

// The pixels of the editor area in the frame drawn last.
static String editor_area_pixels() {
    String frame = frame_pixels(&files.arena);
    Rectangle area = app.layout.editor_area;
    uint64_t row_size = (uint64_t)app.window.width * 4;
    StringBuilder builder = string_builder_create((uint64_t)area.height * (uint64_t)area.width * 4 + 1, &files.arena);
    for (uint64_t y = (uint64_t)area.y; y < (uint64_t)(area.y + area.height); y += 1) {
        string_builder_append(&builder, {frame.data + y * row_size + (uint64_t)area.x * 4, (uint64_t)area.width * 4});
    }
    return string_builder_string(&builder);
}

// One file open in two projects is one document: an edit in either tab is in both.
static void test_two_projects_one_document() {
    String outer = test_path(&files, "outer");
    String nested = join(outer, "nested");
    String path = join(nested, "both.txt");
    CHECK(mkdir(test_c_string(outer), 0755) == 0 && mkdir(test_c_string(nested), 0755) == 0);
    CHECK(test_file_write(path, string_literal("shared line\nsecond line\n")));
    String paths[] = {outer, nested, path};
    app_begin(1000, 500, 1.0f, paths, 3);
    uint32_t outer_index = app.project_order[0];
    uint32_t nested_index = app.project_order[1];
    CHECK(app.project_count == 2 && app.active_project_index == nested_index && app.projects[nested_index].tab_count == 1);
    String resolved = app_document_path(&app, active_document());
    uint32_t outer_tab = tab_open(&app, outer_index, resolved);
    uint32_t nested_tab = app.projects[nested_index].tab_indices[0];
    CHECK(outer_tab != INVALID_INDEX && outer_tab != nested_tab && used_document_count() == 1);
    CHECK(app.tabs[outer_tab].document_index == app.tabs[nested_tab].document_index);
    CHECK(active_entry()->tab_count == 2 && app.active_project_index == outer_index);

    CHECK(run("key Command+Down\ntext typed in the outer project\nkey Command+Up\nwait"));
    CHECK(document_is(string_literal("shared line\nsecond line\ntyped in the outer project")) && is_unsaved());
    String outer_pixels = editor_area_pixels();
    CHECK(run("key Command+2\nwait") && app_active_tab(&app) == nested_tab && is_unsaved());
    CHECK(string_equals(editor_area_pixels(), outer_pixels));
    // The view of the other tab followed: its caret is where it was and it types into the same document.
    CHECK(app.tabs[nested_tab].view.followed_change_sequence == active_entry()->document.change_sequence);
    CHECK(caret_offset() == 0 && run("text nested: \nkey Command+S\nwait"));
    CHECK(test_file_equals(path, string_literal("nested: shared line\nsecond line\ntyped in the outer project")));
    CHECK(run("key Command+1\nwait") && app_active_tab(&app) == outer_tab && !is_unsaved());
    CHECK(document_is(string_literal("nested: shared line\nsecond line\ntyped in the outer project")));
    // Undo belongs to the document: the other tab takes back what this one typed.
    CHECK(run("key Command+Z\nwait") && document_is(string_literal("shared line\nsecond line\ntyped in the outer project")));
    CHECK(is_unsaved() && run("key Shift+Command+Z\nwait") && !is_unsaved());
    // Closing one tab keeps the document for the other.
    CHECK(run("key Command+W\nwait") && used_document_count() == 1 &&
          app.documents[app.tabs[nested_tab].document_index].tab_count == 1);
    CHECK(run("key Command+2\nkey Command+W\nwait") && used_document_count() == 0);
    app_end();
}

static bool views_are_equal(const View *a, const View *b) {
    if (a->selections.count != b->selections.count || a->main_selection_index != b->main_selection_index) return false;
    for (uint64_t index = 0; index < a->selections.count; index += 1) {
        const Selection *left = &a->selections.items[index];
        const Selection *right = &b->selections.items[index];
        if (left->anchor_offset != right->anchor_offset || left->caret_offset != right->caret_offset) return false;
    }
    return true;
}

// Every command of the view has a key, and the key does to the document and the selections of the
// active tab exactly what the command does to a second document and view that the test keeps.
static void test_view_commands_through_keys() {
    StringBuilder content = string_builder_create(1 << 16, &files.arena);
    for (uint32_t line = 0; line < 240; line += 1) {
        string_builder_append(&content, string_literal("    if (value_"));
        string_builder_append_uint64(&content, line);
        string_builder_append(&content, line % 3 == 0 ? string_literal(" > limit) {\n")
                                                      : string_literal(" == other.value) return\tfalse;  // why\n"));
        if (line % 7 == 0)
            string_builder_append(&content, string_literal("\n// a comment line\n\t\tdeeper(call, with, arguments);\n"));
    }
    String path;
    begin_with_file("commands.cpp", string_builder_string(&content), &path);
    static Document model_document;
    static View model_view;
    CHECK(document_create(&model_document, string_builder_string(&content), 0, nullptr));
    view_create(&model_view);
    ViewOptions options = app_document_view_options(&app, active_document());
    CHECK(string_equals(options.line_comment_prefix, string_literal("//")) &&
          string_equals(options.line_terminator, string_literal("\n")));

    uint32_t binding_count = 0;
    const KeyBinding *bindings = command_key_bindings(&binding_count);
    uint32_t effect_counts[(uint32_t)ViewCommand::Count] = {};
    uint32_t key_counts[(uint32_t)ViewCommand::Count] = {};
    uint64_t random_state = 20261221;
    uint32_t difference_count = 0;
    constexpr uint32_t STEP_COUNT = 6000;
    for (uint32_t step = 0; step < STEP_COUNT && difference_count == 0; step += 1) {
        const KeyBinding *binding = &bindings[random_next(&random_state) % binding_count];
        ViewCommand command = ViewCommand::Count;
        if (!command_view_command(binding->command, &command)) continue;
        // Commands that would leave nothing to work on come rarely.
        bool is_sweeping = command == ViewCommand::SelectAll || command == ViewCommand::MoveDocumentStart ||
                           command == ViewCommand::MoveDocumentEnd;
        if (is_sweeping && random_next(&random_state) % 16 != 0) continue;
        EditorAreaGeometry geometry = editor_area_geometry(&app.ui.metrics, app.layout.editor_area,
                                                           document_line_count(&model_document), &app.settings);
        Layout layout = {};
        layout.document = &model_document;
        layout.tab_width = app.settings.tab_width;
        ViewResult result = view_execute_command(&model_view, &model_document, &layout, &options, command,
                                                 binding->should_extend_selection, geometry.viewport_row_count);
        PlatformEvent event = {};
        event.kind = PlatformEventKind::KeyPress;
        event.key = binding->key;
        event.modifiers = binding->modifiers;
        app_run_frame(&app, &event, 1);
        // An undo of many carets takes several frames in both.
        while (result == ViewResult::Unfinished) {
            result = view_execute_command(&model_view, &model_document, &layout, &options, command, false, 1);
        }
        app_run_until_idle(&app);
        key_counts[(uint32_t)command] += 1;
        effect_counts[(uint32_t)command] += result == ViewResult::Ok ? 1 : 0;
        uint64_t used_size = files.arena.used_size;
        bool is_same =
            views_are_equal(active_view(), &model_view) && document_is(document_bytes(&model_document, &files.arena));
        arena_rewind(&files.arena, used_size);
        if (!is_same) {
            difference_count += 1;
            String name = command_name(binding->command);
            fprintf(stderr, "step %u: the key of '%.*s' did something else than the command\n", step, (int)name.size,
                    (const char *)name.data);
        }
    }
    CHECK(difference_count == 0);
    for (uint32_t command = 0; command < (uint32_t)ViewCommand::Count; command += 1) {
        CHECK(key_counts[command] > 0);
        if (effect_counts[command] == 0) {
            String name = command_name((Command)(command + 1));
            fprintf(stderr, "'%.*s' never had an effect\n", (int)name.size, (const char *)name.data);
        }
        CHECK(effect_counts[command] > 0);
    }
    view_destroy(&model_view);
    document_destroy(&model_document);
    app_end();
}

static bool clipboard_is(String expected) {
    uint64_t used_size = files.arena.used_size;
    String text = {};
    bool is_expected =
        platform_read_clipboard_text(&files.arena, &text) == ClipboardResult::Ok && string_equals(text, expected);
    arena_rewind(&files.arena, used_size);
    return is_expected;
}

static void test_clipboard() {
    String path;
    begin_with_file("clipboard.txt", string_literal("alpha beta\ngamma\n"), &path);
    CHECK(run("key Command+D\nkey Command+C\nwait") && clipboard_is(string_literal("alpha")));
    CHECK(document_is(string_literal("alpha beta\ngamma\n")) && !is_unsaved());
    CHECK(run("key Command+Down\nkey Command+V\nkey Command+V\nwait") &&
          document_is(string_literal("alpha beta\ngamma\nalphaalpha")));
    // A cut removes what it copied; without a selection that is the line of the caret.
    CHECK(run("key Command+Up\nkey Option+Right\nkey Shift+Option+Right\nkey Command+X\nwait"));
    CHECK(clipboard_is(string_literal(" beta")) && document_is(string_literal("alpha\ngamma\nalphaalpha")));
    CHECK(run("key Down\nkey Command+X\nwait") && clipboard_is(string_literal("gamma\n")));
    CHECK(document_is(string_literal("alpha\nalphaalpha")));
    CHECK(run("key Command+V\nkey Command+Z\nkey Command+Z\nwait") &&
          document_is(string_literal("alpha\ngamma\nalphaalpha")));
    CHECK(run("key Command+A\nkey Command+C\nwait") && clipboard_is(string_literal("alpha\ngamma\nalphaalpha")));
    app_end();

    // More than EDITING_CLIPBOARD_SIZE_LIMIT is neither copied nor cut nor pasted, and says so.
    uint64_t large_size = EDITING_CLIPBOARD_SIZE_LIMIT + 64;
    uint8_t *large = memory_reserve(large_size);
    for (uint64_t offset = 0; offset < large_size; offset += 1)
        large[offset] = offset % 64 == 63 ? '\n' : (uint8_t)('a' + offset % 26);
    begin_with_file("large_clipboard.txt", {large, large_size}, &path);
    CHECK(platform_write_clipboard_text(string_literal("kept")) == ClipboardResult::Ok);
    CHECK(run("key Command+A\nkey Command+C\nwait") && message_is("more than 8 MB are selected: nothing was copied"));
    CHECK(clipboard_is(string_literal("kept")));
    CHECK(run("key Command+X\nwait") && message_is("more than 8 MB are selected: nothing was cut, the text is still there"));
    CHECK(clipboard_is(string_literal("kept")) && active_entry()->document.size == large_size && !is_unsaved());
    // The refused cut left the selection and the text as they were, and there is nothing to undo.
    const View *cut_view = &app.tabs[app_active_tab(&app)].view;
    CHECK(cut_view->selections.count == 1 && cut_view->selections.items[0].anchor_offset == 0 &&
          cut_view->selections.items[0].caret_offset == large_size);
    CHECK(document_is({large, large_size}));
    CHECK(run("key Command+Z\nwait") && document_is({large, large_size}) && !is_unsaved());
    CHECK(run("key Command+A\nwait"));
    CHECK(platform_write_clipboard_text({large, large_size}) == ClipboardResult::Ok);
    CHECK(run("key Command+V\nwait") && message_is("the clipboard holds more than 8 MB: nothing was pasted"));
    CHECK(active_entry()->document.size == large_size && !is_unsaved());
    // Without a selection a copy and a cut take the line of the caret, and say so when that is too large.
    app_end();
    for (uint64_t offset = 0; offset < large_size; offset += 1) large[offset] = (uint8_t)('a' + offset % 26);
    begin_with_file("large_line.txt", {large, large_size}, &path);
    CHECK(platform_write_clipboard_text(string_literal("kept")) == ClipboardResult::Ok);
    CHECK(run("key Command+C\nwait") && message_is("the lines of the carets hold more than 8 MB: nothing was copied"));
    CHECK(run("key Command+X\nwait") &&
          message_is("the lines of the carets hold more than 8 MB: nothing was cut, the text is still there"));
    CHECK(clipboard_is(string_literal("kept")) && document_is({large, large_size}) && !is_unsaved());
    CHECK(app.tabs[app_active_tab(&app)].view.selections.items[0].caret_offset == 0);
    app_end();
    for (uint64_t offset = 0; offset < large_size; offset += 1)
        large[offset] = offset % 64 == 63 ? '\n' : (uint8_t)('a' + offset % 26);
    begin_with_file("large_clipboard.txt", {large, large_size}, &path);
    // Exactly at the limit everything works.
    CHECK(run("key Command+Up\nkey Shift+Down\nkey Backspace\nkey Command+A\nwait"));
    uint64_t cut_start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    CHECK(run("key Command+X"));
    uint64_t paste_start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    CHECK(active_entry()->document.size == 0 && clipboard_is({large + 64, large_size - 64}) && message_is(""));
    uint64_t read_start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    CHECK(run("key Command+V"));
    uint64_t paste_end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    CHECK(run("wait") && active_entry()->document.size == large_size - 64);
    printf("cut of %llu MB with its frame: %.1f ms; paste with its frame: %.1f ms\n",
           (unsigned long long)(EDITING_CLIPBOARD_SIZE_LIMIT >> 20), (double)(paste_start - cut_start) / 1.0e6,
           (double)(paste_end - read_start) / 1.0e6);
    app_end();
    memory_release(large, large_size);
}

// A part holds the input for a hundred frames (App.is_input_held, set in its update): what is
// typed meanwhile waits and then arrives complete and in order.
static void test_input_hold() {
    String path;
    begin_with_file("held.txt", string_literal(""), &path);
    uint8_t expected[100];
    for (uint32_t frame = 0; frame < 100; frame += 1) {
        // What the update of the holding part does in every frame of its work.
        app.is_input_held = true;
        app_request_frame(&app);
        CHECK(app_wait_timeout_seconds(&app) == 0.0);
        expected[frame] = (uint8_t)('!' + frame % 90);
        uint8_t step[] = {'t', 'e', 'x', 't', ' ', expected[frame], 0};
        CHECK(run((const char *)step));
        CHECK(app.waiting_events.count == frame + 1 && active_entry()->document.size == 0);
    }
    // Events of the window do not wait.
    app.is_input_held = true;
    CHECK(run("resize 900 450") && app.window.width == 900 && app.waiting_events.count == 100);
    const char *held_steps[] = {"key Return", "move 500 300", "press 500 300", "release 500 300"};
    for (const char *held_step : held_steps) {
        app.is_input_held = true;
        CHECK(run(held_step));
    }
    CHECK(app.waiting_events.count == 100 + 4);
    app.is_input_held = true;
    app_request_frame(&app);
    CHECK(active_entry()->document.size == 0);
    CHECK(app_wait_timeout_seconds(&app) == 0.0 && run("wait"));
    CHECK(app.waiting_events.count == 0 && app.waiting_text.used_size == 0);
    CHECK(document_is(concatenate({expected, 100}, string_literal("\n"), {})));
    CHECK(caret_offset() == 101 && app_wait_timeout_seconds(&app) < 0.0);
    app_end();
}

// An undo of more edits than one step reverts goes on frame by frame, and what is typed meanwhile
// arrives after it.
static void test_unfinished_undo() {
    constexpr uint32_t LINE_COUNT = 6000;
    constexpr uint32_t CARET_COUNT = 5000;
    StringBuilder content = string_builder_create(2 * LINE_COUNT, &files.arena);
    for (uint32_t line = 0; line < LINE_COUNT; line += 1) string_builder_append(&content, string_literal("l\n"));
    String path;
    begin_with_file("carets.txt", string_builder_string(&content), &path);
    for (uint32_t caret = 1; caret < CARET_COUNT; caret += 1) CHECK(run("key Option+Command+Down"));
    CHECK(active_view()->selections.count == CARET_COUNT && status_has_item("5000 selections"));
    CHECK(run("text x\nwait") && active_entry()->document.size == 2 * LINE_COUNT + CARET_COUNT);
    uint64_t typed_state_id = active_entry()->document.state_id;
    CHECK(run("key Command+Z"));
    CHECK(app.editing.unfinished_tab_index == app_active_tab(&app) && app.is_input_held);
    CHECK(active_entry()->document.size > 2 * LINE_COUNT && active_entry()->document.size < 2 * LINE_COUNT + CARET_COUNT);
    CHECK(app_wait_timeout_seconds(&app) == 0.0);
    CHECK(run("text y") && app.waiting_events.count == 1);
    CHECK(run("wait") && app.editing.unfinished_tab_index == INVALID_INDEX && app.waiting_events.count == 0);
    CHECK(active_entry()->document.size == 2 * LINE_COUNT + CARET_COUNT &&
          active_entry()->document.state_id != typed_state_id);
    uint64_t used_size = files.arena.used_size;
    String bytes = document_bytes(&active_entry()->document, &files.arena);
    bool is_typed_everywhere = true;
    for (uint32_t line = 0; line < CARET_COUNT; line += 1)
        is_typed_everywhere = is_typed_everywhere && memcmp(bytes.data + 3 * line, "yl\n", 3) == 0;
    CHECK(is_typed_everywhere && bytes.data[3 * CARET_COUNT] == 'l');
    arena_rewind(&files.arena, used_size);
    app_end();
}

static void send_composition(const char *text, uint32_t selection_offset, uint32_t selection_size) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::TextComposition;
    event.text = string_from_c_string(text);
    event.composition_selection_offset = selection_offset;
    event.composition_selection_size = selection_size;
    app_run_frame(&app, &event, 1);
}

// The uncommitted text of an input method is kept beside the document and never in it.
static void test_composition() {
    String paths[2] = {test_path(&files, "composed.txt"), test_path(&files, "other.txt")};
    CHECK(test_file_write(paths[0], string_literal("ab\n")) && test_file_write(paths[1], string_literal("")));
    app_begin(1000, 500, 1.0f, paths, 2);
    CHECK(run("key Control+Tab\nkey Right\nwait") && active_file_is("composed.txt"));
    send_composition("\xE3\x81\x8B\xE3\x82\x93", 3, 3);
    Editing *editing = &app.editing;
    CHECK(editing->composition_size == 6 && editing->composition_selection_offset == 3 &&
          editing->composition_selection_size == 3);
    CHECK(document_is(string_literal("ab\n")) && !is_unsaved());
    send_composition("\xE3\x81\x8B", 9, 9);
    CHECK(editing->composition_size == 3 && editing->composition_selection_offset == 3 &&
          editing->composition_selection_size == 0);
    // Committed text replaces the composition.
    CHECK(run("text \xE6\xBC\xA2\nwait") && editing->composition_size == 0 &&
          document_is(string_literal("a\xE6\xBC\xA2"
                                     "b\n")));
    // An empty composition is a cancelled one; a command, a press and another tab end one.
    send_composition("x", 1, 0);
    send_composition("", 0, 0);
    CHECK(editing->composition_size == 0);
    send_composition("x", 1, 0);
    CHECK(editing->composition_size == 1 && run("key Left\nwait") && editing->composition_size == 0);
    send_composition("y", 1, 0);
    CHECK(editing->composition_size == 1 && run("key Control+Tab\nwait") && editing->composition_size == 0);
    CHECK(active_file_is("other.txt") && run("key Control+Tab\nwait"));
    send_composition("z", 1, 0);
    CHECK(run("press 600 300\nrelease 600 300\nwait") && editing->composition_size == 0);
    CHECK(document_is(string_literal("a\xE6\xBC\xA2"
                                     "b\n")));
    // More than the limit is cut where a code point ends.
    static uint8_t long_text[EDITING_COMPOSITION_SIZE_LIMIT + 8];
    for (uint32_t index = 0; index + 1 < sizeof(long_text); index += 3) memcpy(long_text + index, "\xE3\x81\x8B", 3);
    long_text[sizeof(long_text) - 2] = 0;
    send_composition((const char *)long_text, 0, 0);
    CHECK(editing->composition_size == EDITING_COMPOSITION_SIZE_LIMIT / 3 * 3);
    // A document that refuses edits takes no composition.
    send_composition("", 0, 0);
    active_entry()->is_read_only = true;
    send_composition("q", 1, 0);
    CHECK(editing->composition_size == 0);
    app_end();
}

// A quit request waits for a save that is running, and a path the system sends is opened.
static void test_quit_while_saving() {
    String path;
    begin_with_file("quit.txt", string_literal("quit\n"), &path);
    PlatformEvent quit = {};
    quit.kind = PlatformEventKind::QuitRequest;
    CHECK(run("text saved before the \nkey Command+S"));
    app_run_frame(&app, &quit, 1);
    CHECK(app.should_quit || (app.closing.kind == ClosingKind::Quit && active_entry()->save_job_index != INVALID_INDEX));
    app_run_until_idle(&app);
    CHECK(app.should_quit && test_file_equals(path, string_literal("saved before the quit\n")));
    app_end();

    begin_with_file("first.txt", string_literal("first\n"), &path);
    String second = test_path(&files, "sent.txt");
    CHECK(test_file_write(second, string_literal("sent by the system\n")));
    PlatformEvent open = {};
    open.kind = PlatformEventKind::PathOpen;
    open.text = second;
    app_run_frame(&app, &open, 1);
    app_run_until_idle(&app);
    CHECK(active_file_is("sent.txt") && document_is(string_literal("sent by the system\n")));
    CHECK(app.project_count == 1 && app.projects[app.active_project_index].tab_count == 2);
    app_end();
}

// The start state of every line as the application holds it against a lex of the whole document
// from its first line.
static bool syntax_states_are_complete() {
    const AppDocument *entry = active_entry();
    if (syntax_states_next_line(&entry->syntax_states) != INVALID_LINE) return false;
    static uint8_t line_bytes[SYNTAX_LINE_SIZE_LIMIT];
    SyntaxState state = {};
    for (uint64_t line = 0; line < document_line_count(&entry->document); line += 1) {
        SyntaxState held = syntax_states_at_line(&entry->syntax_states, line);
        if (memcmp(&held, &state, sizeof(SyntaxState)) != 0) return false;
        LineRange range = document_line_range(&entry->document, line);
        uint64_t size = minimum<uint64_t>(range.content_end_offset - range.start_offset, SYNTAX_LINE_SIZE_LIMIT);
        document_read(&entry->document, range.start_offset, line_bytes, size);
        uint32_t token_count = 0;
        state = syntax_lex_line(entry->language, state, {line_bytes, size}, nullptr, 0, &token_count);
    }
    return true;
}

// The syntax states follow every edit and are complete again when the application is idle.
static void test_syntax_states() {
    constexpr uint32_t LINE_COUNT = 40000;
    StringBuilder content = string_builder_create(64ull * LINE_COUNT, &files.arena);
    for (uint32_t line = 0; line < LINE_COUNT; line += 1) {
        string_builder_append(&content, line % 1000 == 999 ? string_literal("const char *text = R\"x(raw\n)x\";\n")
                                                           : string_literal("int value = 1; // comment\n"));
    }
    String path;
    begin_with_file("states.cpp", string_builder_string(&content), &path);
    CHECK(active_entry()->language == Language::Cpp && syntax_states_are_complete());
    // A comment opened at the top changes the start state of every line below, over several frames.
    uint64_t frame_count = app.drawn_frame_count;
    CHECK(run("text /*\nwait") && syntax_states_are_complete());
    SyntaxState inside = syntax_states_at_line(&active_entry()->syntax_states, LINE_COUNT - 1);
    SyntaxState outside = {};
    CHECK(memcmp(&inside, &outside, sizeof(SyntaxState)) != 0 && app.drawn_frame_count > frame_count);
    CHECK(run("key Command+Down\ntext */\nkey Command+Up\nkey Delete\nkey Delete\nwait") && syntax_states_are_complete());
    CHECK(run("key Command+Z\nwait") && syntax_states_are_complete());
    // Lines that come and go, many carets at once, and an undo of all of it.
    for (uint32_t caret = 0; caret < 300; caret += 1) CHECK(run("key Option+Command+Down"));
    CHECK(run("text /* open\nkey Return\nwait") && syntax_states_are_complete());
    CHECK(run("key Command+Z\nkey Command+Z\nkey Escape\nkey Command+L\nkey Backspace\nwait") &&
          syntax_states_are_complete());
    CHECK(app_wait_timeout_seconds(&app) < 0.0);
    app_end();
}

static uint64_t top_line() {
    const Tab *tab = &app.tabs[app_active_tab(&app)];
    EditorArea area = {};
    area.document = &active_entry()->document;
    area.settings = &app.settings;
    EditorAreaGeometry geometry =
        editor_area_geometry(&app.ui.metrics, app.layout.editor_area, document_line_count(area.document), &app.settings);
    Layout layout = editor_area_layout(&area, &geometry);
    return view_top_row(&tab->view, &layout).line;
}

// A script step with the pixel position of a cell of the viewport: "<step> <x> <y><rest>".
static bool run_at_cell(const char *step, uint32_t row, uint32_t cell, const char *rest) {
    EditorAreaGeometry geometry = editor_area_geometry(&app.ui.metrics, app.layout.editor_area,
                                                       document_line_count(&active_entry()->document), &app.settings);
    StringBuilder builder = string_builder_create(256, &files.arena);
    string_builder_append(&builder, string_from_c_string(step));
    string_builder_append_byte(&builder, ' ');
    string_builder_append_uint64(&builder,
                                 (uint64_t)(geometry.viewport.x + ((float)cell + 0.3f) * app.ui.metrics.cell_width));
    string_builder_append_byte(&builder, ' ');
    string_builder_append_uint64(&builder,
                                 (uint64_t)(geometry.viewport.y + ((float)row + 0.5f) * app.ui.metrics.cell_height));
    string_builder_append(&builder, string_from_c_string(rest));
    string_builder_append_byte(&builder, 0);
    return run((const char *)builder.data);
}

static void test_pointer_and_scrolling() {
    StringBuilder content = string_builder_create(1 << 16, &files.arena);
    for (uint32_t line = 0; line < 900; line += 1) {
        string_builder_append(&content, string_literal("row number "));
        string_builder_append_uint64(&content, line);
        string_builder_append_byte(&content, '\n');
    }
    String path;
    begin_with_file("rows.txt", string_builder_string(&content), &path);
    // Without the focus the editor area takes neither text nor its commands, but a save is a save.
    app.focus = Focus::SidePanel;
    CHECK(run("text lost\nkey Delete\nkey Command+V\nkey Shift+Down\nkey Command+S\nwait"));
    CHECK(message_is("saved rows.txt") && !is_unsaved() && caret_offset() == 0 &&
          test_file_equals(path, string_builder_string(&content)));
    CHECK(run_at_cell("move", 3, 4, "") && app.pointer_shape == PointerShape::TextBeam);
    CHECK(run_at_cell("press", 3, 4, "") && run_at_cell("release", 3, 4, "\nwait"));
    CHECK(app.focus == Focus::EditorArea && status_has_item("line 4, column 5"));
    CHECK(run_at_cell("press", 5, 2, " 1 left Shift") && run_at_cell("release", 5, 2, "\nwait"));
    CHECK(status_has_item("line 6, column 3") && status_has_item("24 bytes selected"));
    CHECK(run_at_cell("press", 1, 5, " 2") && run_at_cell("release", 1, 5, "\ntext word\nwait"));
    CHECK(string_starts_with(document_bytes(&active_entry()->document, &files.arena),
                             string_literal("row number 0\nrow word 1\nrow")));

    // Scrolling moves the rows and not the caret; a command that moves the caret brings it back into view.
    CHECK(top_line() == 0 && run("scroll 0 -340\nwait"));
    uint64_t scrolled_line = top_line();
    CHECK(scrolled_line >= 10 && scrolled_line <= 30 && status_has_item("line 2, column 9"));
    CHECK(run("scroll 0 100000\nwait") && top_line() == 0);
    CHECK(run("scroll 0 -60000\nwait") && top_line() > 850 && top_line() < 900);
    CHECK(run("key Left\nwait") && top_line() < 5);
    CHECK(run("key Command+Down\nwait") && top_line() > 850 && status_has_item("line 901, column 1"));
    CHECK(run("key PageUp\nkey PageUp\nwait") && top_line() < 850 && top_line() > 700);
    CHECK(app_wait_timeout_seconds(&app) < 0.0);
    app_end();
}

static bool files_are_equal(String path_a, String path_b) {
    int32_t descriptor_a = open(test_c_string(path_a), O_RDONLY);
    int32_t descriptor_b = open(test_c_string(path_b), O_RDONLY);
    constexpr uint64_t BUFFER_SIZE = 1ull << 20;
    uint8_t *buffer = memory_reserve(2 * BUFFER_SIZE);
    bool is_equal = descriptor_a >= 0 && descriptor_b >= 0;
    while (is_equal) {
        ssize_t size_a = read(descriptor_a, buffer, BUFFER_SIZE);
        ssize_t size_b = read(descriptor_b, buffer + BUFFER_SIZE, BUFFER_SIZE);
        is_equal = size_a >= 0 && size_a == size_b && memcmp(buffer, buffer + BUFFER_SIZE, (uint64_t)size_a) == 0;
        if (size_a <= 0) break;
    }
    memory_release(buffer, 2 * BUFFER_SIZE);
    if (descriptor_a >= 0) close(descriptor_a);
    if (descriptor_b >= 0) close(descriptor_b);
    return is_equal;
}

// Writes `line_count` lines of 64 bytes each between `before` and `after`.
static bool write_lines(String path, String before, uint64_t line_count, String after) {
    FILE *file = fopen(test_c_string(path), "wb");
    if (file == nullptr) return false;
    bool is_written = fwrite(before.data, 1, before.size, file) == before.size;
    for (uint64_t line = 0; line < line_count && is_written; line += 1) {
        is_written =
            fprintf(file, "line %010llu of a file that is mapped from its private copy.\n", (unsigned long long)line) == 64;
    }
    is_written = is_written && fwrite(after.data, 1, after.size, file) == after.size;
    return fclose(file) == 0 && is_written;
}

// A file of 200 MB: loaded, scrolled to its end, edited at both ends and in the middle, saved.
static void test_large_file() {
    uint64_t line_count = (memory_is_guarded() ? 70ull << 20 : 200ull << 20) / 64;
    String path = test_path(&files, "large.txt");
    String expected_path = test_path(&files, "large_expected.txt");
    CHECK(write_lines(path, {}, line_count, {}));
    CHECK(write_lines(expected_path, string_literal("START\n"), line_count, string_literal("END")));
    app_begin(1000, 500, 1.0f, &path, 1);
    CHECK(active_entry()->is_loaded && active_entry()->document.size == line_count * 64);
    CHECK(run("key Command+Down\nwait") && top_line() > line_count - 40 && caret_offset() == line_count * 64);
    CHECK(run("text END\nkey Command+Up\ntext START\nkey Return\nwait") && top_line() == 0);
    CHECK(run("key Command+A\nkey Command+C\nwait") && message_is("more than 8 MB are selected: nothing was copied"));
    CHECK(run("key Command+S\nwait") && message_is("saved large.txt") && !is_unsaved());
    CHECK(files_are_equal(path, expected_path));
    // The saved file is what the document maps now: a second edit and save still work.
    CHECK(run("key Command+Up\nkey Shift+Down\nkey Backspace\nkey Command+Down\nkey Backspace\nkey Backspace\nkey "
              "Backspace\nkey Command+S\nwait"));
    CHECK(write_lines(expected_path, {}, line_count, {}) && files_are_equal(path, expected_path));
    CHECK(app_wait_timeout_seconds(&app) < 0.0);
    app_end();
    unlink(test_c_string(path));
    unlink(test_c_string(expected_path));
}

// A save that fails leaves the document unsaved and the file as it was, and says why.
static void test_failing_save() {
    String directory = test_path(&files, "locked");
    String path = join(directory, "locked.txt");
    CHECK(mkdir(test_c_string(directory), 0755) == 0 && test_file_write(path, string_literal("kept\n")));
    app_begin(1000, 500, 1.0f, &path, 1);
    CHECK(run("text new \nwait") && is_unsaved());
    CHECK(chmod(test_c_string(directory), 0555) == 0 && chmod(test_c_string(path), 0444) == 0);
    // A read-only file and a directory that takes no new file are each asked about; "cancel" saves nothing.
    CHECK(run("key Command+S\nwait") && app.question.is_open && run("answer Cancel\nwait"));
    CHECK(is_unsaved() && test_file_equals(path, string_literal("kept\n")) && message_is("locked.txt was not saved"));
    CHECK(chmod(test_c_string(path), 0644) == 0);
    CHECK(run("key Command+S\nwait") && app.question.is_open && run("answer Cancel\nwait"));
    CHECK(is_unsaved() && test_file_equals(path, string_literal("kept\n")) && message_is("locked.txt was not saved"));
    CHECK(app_wait_timeout_seconds(&app) < 0.0 && active_entry()->save_job_index == INVALID_INDEX);
    // The document is still complete and is saved once the directory allows it.
    CHECK(chmod(test_c_string(directory), 0755) == 0);
    CHECK(run("key Command+S\nwait") && message_is("saved locked.txt") &&
          test_file_equals(path, string_literal("new kept\n")));
    // The file is gone: the save writes it again.
    CHECK(unlink(test_c_string(path)) == 0 && run("text more \nkey Command+S\nwait"));
    CHECK(message_is("saved locked.txt") && !is_unsaved() && test_file_equals(path, string_literal("new more kept\n")));
    app_end();
}

static String source_text(uint32_t line_count) {
    StringBuilder content = string_builder_create(128 * (uint64_t)line_count, &files.arena);
    for (uint32_t line = 0; line < line_count; line += 1) {
        if (line % 12 == 0) {
            string_builder_append(
                &content, string_literal("// Returns the number of entries that are in use.\nstatic uint32_t table_count_"));
            string_builder_append_uint64(&content, line);
            string_builder_append(&content, string_literal("(const Table *table) {\n"));
        } else if (line % 12 == 11) {
            string_builder_append(&content, string_literal("    return count;\n}\n\n"));
        } else {
            string_builder_append(&content, string_literal("    if (table->entries[index + "));
            string_builder_append_uint64(&content, line);
            string_builder_append(&content, string_literal("].is_used && \"text\"[0] == 't') count += 1;\n"));
        }
    }
    return string_builder_string(&content);
}

// Frames of the main states, to be looked at: CX_FRAME_DIRECTORY says where they go.
static void test_frames() {
    String directory = test_path(&files, "frames");
    String second = test_path(&files, "website");
    CHECK(mkdir(test_c_string(directory), 0755) == 0 && mkdir(test_c_string(second), 0755) == 0);
    String paths[] = {join(directory, "table.cpp"), join(directory, "notes.txt"), join(directory, "build.py"),
                      join(second, "index.html")};
    CHECK(test_file_write(paths[0], source_text(200)));
    CHECK(test_file_write(paths[1], string_literal("Things to do\n\n\t- look at every frame\n\t- then look again\n")));
    CHECK(test_file_write(paths[2], string_literal("import os\n\nprint(os.getcwd())\n")));
    CHECK(test_file_write(paths[3],
                          utf16_encode(string_literal("<html>\r\n  <body>caf\xC3\xA9</body>\r\n</html>\r\n"), false)));

    for (uint32_t round = 0; round < 2; round += 1) {
        float scale_factor = round == 0 ? 2.0f : 1.0f;
        app_begin(round == 0 ? 1600 : 800, round == 0 ? 1000 : 500, scale_factor, paths, 3);
        CHECK(run("key Command+1\nkey Control+Tab\nkey Down\nkey Down\nkey Control+E\ntext  (unsaved)\nwait"));
        save_frame(round == 0 ? "three_tabs_one_unsaved_2x" : "three_tabs_one_unsaved_1x");
        CHECK(run("key Command+Up\nkey Down\nkey Down\nkey Shift+Down\nkey Shift+Right\nkey Shift+Right\nwait"));
        save_frame(round == 0 ? "source_file_2x" : "source_file_1x");
        CHECK(theme_set_built_in(&app.theme, string_literal("light")));
        save_frame(round == 0 ? "light_theme_2x" : "light_theme_1x");
        app_end();
    }

    app_begin(1600, 1000, 2.0f, paths, 4);
    CHECK(app.project_count == 2);
    CHECK(run("key Option+Command+Down\nkey Option+Command+Down\nkey Shift+Right\nkey Shift+Right\nwait"));
    CHECK(status_has_item("3 selections") && status_has_item("6 bytes selected") && status_has_item("UTF-16 LE") &&
          status_has_item("CRLF"));
    status_line_set_message(&app, MessageKind::Information, string_literal("saved index.html"));
    save_frame("two_projects_status_line_items_2x");
    StringBuilder message = status_line_begin_message(&app, MessageKind::Error);
    string_builder_append(&message, string_literal("index.html was not saved: "));
    for (uint32_t index = 0; index < 20; index += 1)
        string_builder_append(&message, string_literal("a very long reason that goes on, "));
    status_line_end_message(&app, &message);
    save_frame("long_message_2x");
    CHECK(run("resize 520 300\nwait"));
    save_frame("narrow_window_2x");
    CHECK(run("resize 200 120\nwait"));
    save_frame("tiny_window_2x");
    CHECK(run("resize 1 1\nwait\nresize 1600 1000\nwait"));
    app_end();
}

static int32_t compare_uint64(const void *a, const void *b) {
    uint64_t left = *(const uint64_t *)a;
    uint64_t right = *(const uint64_t *)b;
    return left < right ? -1 : (left > right ? 1 : 0);
}

static uint64_t median(uint64_t *values, uint32_t count) {
    qsort(values, count, sizeof(uint64_t), compare_uint64);
    return values[count / 2];
}

// Prints what a frame and a typed character cost. The numbers are meant for the optimized build.
static void measure_frames() {
    String path = test_path(&files, "measured.cpp");
    CHECK(test_file_write(path, source_text(400)));
    app_begin(1600, 1100, 1.0f, &path, 1);
    EditorAreaGeometry geometry = editor_area_geometry(&app.ui.metrics, app.layout.editor_area,
                                                       document_line_count(&active_entry()->document), &app.settings);
    constexpr uint32_t ROUND_COUNT = 300;
    static uint64_t samples[5][ROUND_COUNT];
    for (uint32_t round = 0; round < ROUND_COUNT; round += 1) {
        app.is_draw_needed = true;
        uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        app_run_frame(&app, nullptr, 0);
        samples[4][round] = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
        samples[0][round] = app.frame_times.events_nanoseconds;
        samples[1][round] = app.frame_times.update_nanoseconds;
        samples[2][round] = app.frame_times.draw_nanoseconds;
        samples[3][round] = app.frame_times.render_nanoseconds;
    }
    printf("frame of the whole window, %u rows of a C++ file, %ux%u pixels, median of %u (us):\n",
           geometry.viewport_row_count, app.window.width, app.window.height, ROUND_COUNT);
    printf("    update %.1f, draw %.1f, render %.1f of CPU; %.1f in all with the wait for the GPU\n",
           (double)median(samples[1], ROUND_COUNT) / 1000.0, (double)median(samples[2], ROUND_COUNT) / 1000.0,
           (double)median(samples[3], ROUND_COUNT) / 1000.0, (double)median(samples[4], ROUND_COUNT) / 1000.0);

    CHECK(run("key Down\nkey Down\nkey Control+E\nwait"));
    for (uint32_t round = 0; round < ROUND_COUNT; round += 1) {
        uint8_t character = (uint8_t)('a' + round % 26);
        PlatformEvent event = {};
        event.kind = PlatformEventKind::TextInput;
        event.text = {&character, 1};
        uint64_t frame_count = app.drawn_frame_count;
        uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        app_run_frame(&app, &event, 1);
        samples[4][round] = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
        CHECK(app.drawn_frame_count == frame_count + 1);
        samples[0][round] = app.frame_times.events_nanoseconds;
        samples[1][round] = app.frame_times.update_nanoseconds;
        samples[2][round] = app.frame_times.draw_nanoseconds;
        samples[3][round] = app.frame_times.render_nanoseconds;
    }
    CHECK(active_entry()->document.size == source_text(400).size + ROUND_COUNT);
    printf("typed character, from its event to the rendered frame, median of %u (us):\n", ROUND_COUNT);
    printf("    event %.1f, update %.1f, draw %.1f, render %.1f of CPU; %.1f in all with the wait for the GPU\n",
           (double)median(samples[0], ROUND_COUNT) / 1000.0, (double)median(samples[1], ROUND_COUNT) / 1000.0,
           (double)median(samples[2], ROUND_COUNT) / 1000.0, (double)median(samples[3], ROUND_COUNT) / 1000.0,
           (double)median(samples[4], ROUND_COUNT) / 1000.0);
    app_end();
}

int main() {
    app_tests_begin();
    test_type_and_save();
    test_line_terminators();
    test_invalid_utf8();
    test_utf16();
    test_undo_to_saved_state();
    test_two_projects_one_document();
    test_view_commands_through_keys();
    test_clipboard();
    test_input_hold();
    test_unfinished_undo();
    test_pointer_and_scrolling();
    test_composition();
    test_syntax_states();
    test_quit_while_saving();
    test_failing_save();
    test_large_file();
    test_frames();
    measure_frames();
    test_files_end(&files);
    return test_finish("app_editing");
}
