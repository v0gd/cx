#include <sys/stat.h>

#include "test_app_find_strip_fixture.h"

// The three text fields of the find strip and who has the keys: every key in every field, the
// input method, the clipboard, the pattern taken from the selection, the go to line popup among
// the other popups, and the inputs of go to line against a model.

static const char *SAMPLE_TEXT = "nihon ni\nhon nihon\n\tni\n";

static String project_directory;

static void begin_in_project(const char *name, String content, uint32_t width, uint32_t height) {
    String path = join(project_directory, name);
    CHECK(test_file_write(path, content));
    String paths[] = {project_directory, path};
    app_begin(width, height, 1.0f, paths, 2);
    CHECK(app.active_project_index != INVALID_INDEX && active_document() != INVALID_INDEX && active_entry()->is_loaded);
}

static bool item_rectangle(uint64_t id, Rectangle *rectangle) {
    for (uint64_t index = 0; index < app.ui.items.count; index += 1) {
        const UiItem *item = &app.ui.items.items[index];
        if (item->id != id) continue;
        *rectangle = item->rectangle;
        return true;
    }
    return false;
}

static bool rectangles_are_equal(Rectangle a, Rectangle b) {
    return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
}

// Where the platform was told the caret is: `cell` cells into the text of the field `name`.
static bool input_rectangle_is(const char *name, float cell) {
    const UiMetrics *metrics = &app.ui.metrics;
    Rectangle field = {};
    if (!item_rectangle(ui_id(string_from_c_string(name), 0), &field)) return false;
    Rectangle told = app.text_input_rectangle;
    float x = floorf(field.x + metrics->border + metrics->padding_x) + cell * metrics->cell_width;
    bool is_expected = told.x == x && told.y >= field.y && told.y + told.height <= field.y + field.height &&
                       told.height == metrics->cell_height && told.width == metrics->cell_width;
    if (!is_expected)
        fprintf(stderr, "the platform was told %.1f, %.1f, %.1f x %.1f; the field is at %.1f, %.1f\n", (double)told.x,
                (double)told.y, (double)told.width, (double)told.height, (double)field.x, (double)field.y);
    return is_expected;
}

static bool input_rectangle_is_of_editor() {
    return app.editing.main_caret_rectangle.height > 0.0f &&
           rectangles_are_equal(app.text_input_rectangle, app.editing.main_caret_rectangle);
}

static void compose(const char *text) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::TextComposition;
    event.text = string_from_c_string(text);
    app_run_frame(&app, &event, 1);
}

static String replacement_text() {
    return ui_text_field_text(&strip()->replacement_field);
}

static String line_text() {
    return ui_text_field_text(&strip()->line_field);
}

static bool composition_sizes_are(uint32_t pattern_size, uint32_t replacement_size, uint32_t line_size) {
    return strip()->pattern_field.composition_size == pattern_size &&
           strip()->replacement_field.composition_size == replacement_size &&
           strip()->line_field.composition_size == line_size;
}

// The input method composes in the field that has the keyboard focus, is told where that field's
// caret is, and loses its uncommitted text when the focus leaves the field in any way.
static void test_input_method() {
    begin_in_project("method.txt", string_from_c_string(SAMPLE_TEXT), 900, 400);
    uint64_t state_id = active_entry()->document.state_id;
    CHECK(input_rectangle_is_of_editor());
    Rectangle editor_caret = app.editing.main_caret_rectangle;

    CHECK(run("key Option+Command+F\ntext ni\nwait") && count_text_is("1 of 4") && input_rectangle_is("find pattern", 2.0f));
    // The uncommitted text is neither the pattern nor in the document, and the place the input
    // method is told is where it begins.
    compose("\xE3\x81\xAB\xE3\x81\xBB");
    CHECK(composition_sizes_are(6, 0, 0) && string_equals(pattern_text(), string_literal("ni")));
    wait_until_idle();
    CHECK(count_text_is("1 of 4") && input_rectangle_is("find pattern", 2.0f) && selection_is(0, 2));
    CHECK(active_entry()->document.state_id == state_id && app.editing.composition_size == 0);
    // Committed, it is typed text: two wide clusters.
    type_text(string_literal("\xE6\x97\xA5\xE6\x9C\xAC"));
    wait_until_idle();
    CHECK(composition_sizes_are(0, 0, 0) && string_equals(pattern_text(), string_literal("ni\xE6\x97\xA5\xE6\x9C\xAC")));
    CHECK(count_text_is("no matches") && input_rectangle_is("find pattern", 6.0f));
    CHECK(run("key Backspace\nkey Backspace\nwait") && count_text_is("1 of 4") && input_rectangle_is("find pattern", 2.0f));

    // The Tab key ends it, and the other field is where the input method goes on.
    compose("\xE3\x81\xAB");
    CHECK(composition_sizes_are(3, 0, 0));
    press_key(Key::Tab, 0);
    CHECK(composition_sizes_are(0, 0, 0) && string_equals(pattern_text(), string_literal("ni")));
    CHECK(strip()->focused_field == FindStripField::Replacement && input_rectangle_is("find replacement", 0.0f));
    compose("\xE3\x81\xBB\xE3\x82\x93");
    CHECK(composition_sizes_are(0, 6, 0) && replacement_text().size == 0 && input_rectangle_is("find replacement", 0.0f));
    // A press on the other field.
    press_item(ui_id(string_literal("find pattern"), 0), PointerButton::Left);
    CHECK(composition_sizes_are(0, 0, 0) && replacement_text().size == 0);
    CHECK(strip()->focused_field == FindStripField::Pattern && app.focus == Focus::FindStrip);
    CHECK(input_rectangle_is("find pattern", 2.0f));

    // A press in the editor area: the input method is back at the caret there.
    compose("\xE3\x81\xAB");
    CHECK(composition_sizes_are(3, 0, 0));
    Rectangle area = app.layout.editor_area;
    CHECK(run("press 400 200\nrelease 400 200\nwait") && area.y < 200.0f && area.y + area.height > 200.0f);
    CHECK(app.focus == Focus::EditorArea && strip()->is_open && composition_sizes_are(0, 0, 0));
    CHECK(string_equals(pattern_text(), string_literal("ni")) && input_rectangle_is_of_editor());
    CHECK(active_entry()->document.state_id == state_id);

    // Another popup takes the keys. Command+F has selected the pattern, which typing and so a
    // composition would replace: the caret goes behind it first.
    CHECK(run("key Command+F\nkey Right\nwait") && app.focus == Focus::FindStrip &&
          input_rectangle_is("find pattern", 2.0f));
    compose("\xE3\x81\xAB");
    CHECK(run("key Command+P\nwait") && app.quick_open.is_open && app.focus == Focus::QuickOpen);
    CHECK(composition_sizes_are(0, 0, 0) && strip()->is_open);
    CHECK(app.ui.text_input_rectangle.height > 0.0f &&
          rectangles_are_equal(app.text_input_rectangle, app.ui.text_input_rectangle));
    // Quick open gives the keys back to the strip when it closes without a file opened.
    CHECK(run("key Escape\nwait") && !app.quick_open.is_open && app.focus == Focus::FindStrip && strip()->is_open);
    CHECK(input_rectangle_is("find pattern", 2.0f) && string_equals(pattern_text(), string_literal("ni")));

    // The go to line popup, from the strip: its field has the input method, and Escape gives it back.
    CHECK(run("key Command+F\nkey Right\nwait") && input_rectangle_is("find pattern", 2.0f));
    compose("\xE3\x81\xAB");
    CHECK(run("key Control+G\nwait") && strip()->is_line_popup_open && composition_sizes_are(0, 0, 0));
    CHECK(input_rectangle_is("go to line field", 0.0f));
    compose("\xEF\xBC\x92");
    CHECK(composition_sizes_are(0, 0, 3) && line_text().size == 0);
    type_text(string_literal("2"));
    CHECK(composition_sizes_are(0, 0, 0) && string_equals(line_text(), string_literal("2")));
    wait_until_idle();
    CHECK(input_rectangle_is("go to line field", 1.0f));
    compose("\xEF\xBC\x93");
    CHECK(run("key Escape\nwait") && !strip()->is_line_popup_open && app.focus == Focus::FindStrip);
    CHECK(composition_sizes_are(0, 0, 0) && input_rectangle_is("find pattern", 2.0f));
    // And from the editor area, where Return puts the caret.
    CHECK(run("key Escape\nwait") && !strip()->is_open && input_rectangle_is_of_editor());
    CHECK(run("key Control+G\nwait") && input_rectangle_is("go to line field", 0.0f));
    compose("\xEF\xBC\x93");
    type_text(string_literal("2"));
    CHECK(run("key Return\nwait") && !strip()->is_line_popup_open && composition_sizes_are(0, 0, 0));
    CHECK(selection_is(9, 9) && input_rectangle_is_of_editor());
    CHECK(!rectangles_are_equal(app.editing.main_caret_rectangle, editor_caret));

    // Escape in the strip with a composition in progress. A composition that begins over the
    // selected pattern has removed it, as typing would.
    CHECK(run("key Command+F\nwait") && string_equals(pattern_text(), string_literal("ni")));
    compose("\xE3\x81\xAB");
    CHECK(composition_sizes_are(3, 0, 0) && pattern_text().size == 0);
    CHECK(run("key Escape\nwait") && !strip()->is_open && composition_sizes_are(0, 0, 0));
    CHECK(pattern_text().size == 0 && input_rectangle_is_of_editor());
    CHECK(active_entry()->document.state_id == state_id && document_is(string_from_c_string(SAMPLE_TEXT)));
    app_end();
}

struct EditorState {
    uint64_t state_id;
    uint64_t change_sequence;
    uint64_t selection_count;
    uint64_t anchor_offset;
    uint64_t caret_offset;
    uint32_t tab_index;
    uint32_t tab_count;
};

static uint32_t used_tab_count() {
    uint32_t count = 0;
    for (uint32_t index = 0; index < APP_TAB_LIMIT; index += 1) count += app.tabs[index].is_used ? 1 : 0;
    return count;
}

static EditorState editor_state() {
    EditorState state = {};
    state.state_id = active_entry()->document.state_id;
    state.change_sequence = active_entry()->document.change_sequence;
    state.selection_count = active_view()->selections.count;
    state.anchor_offset = main_selection()->anchor_offset;
    state.caret_offset = main_selection()->caret_offset;
    state.tab_index = app_active_tab(&app);
    state.tab_count = used_tab_count();
    return state;
}

static bool editor_states_are_equal(const EditorState *a, const EditorState *b) {
    return a->state_id == b->state_id && a->change_sequence == b->change_sequence &&
           a->selection_count == b->selection_count && a->anchor_offset == b->anchor_offset &&
           a->caret_offset == b->caret_offset && a->tab_index == b->tab_index && a->tab_count == b->tab_count;
}

static void report_key(const char *where, Key key, uint8_t modifiers) {
    fprintf(stderr, "%s: key %u with modifiers %u\n", where, (uint32_t)key, (uint32_t)modifiers);
}

// Every key with every set of modifiers while a field has the keyboard focus: no command of the
// editor area acts, in the popup no command at all, and only the keys the header names leave the
// field.
static void test_every_key() {
    begin_in_project("keys.txt", string_from_c_string(SAMPLE_TEXT), 900, 400);
    CHECK(run("key Down\nkey Shift+Right\nkey Shift+Right\nwait") && selection_is(9, 11));
    CHECK(platform_write_clipboard_text(string_literal("7")) == ClipboardResult::Ok);

    // The go to line popup takes every key: only Return, Escape and the key of its command close it.
    for (uint32_t key_index = 1; key_index < (uint32_t)Key::Count; key_index += 1) {
        for (uint8_t modifiers = 0; modifiers < 16; modifiers += 1) {
            Key key = (Key)key_index;
            CHECK(run("key Control+G\ntext 3\nwait") && strip()->is_line_popup_open);
            EditorState before = editor_state();
            uint64_t failure_count = test_failure_count;
            press_key(key, modifiers);
            wait_until_idle();
            EditorState after = editor_state();
            if (key == Key::Return) {
                CHECK(!strip()->is_line_popup_open && app.focus == Focus::EditorArea && selection_is(19, 19));
                CHECK(after.state_id == before.state_id && after.tab_count == before.tab_count);
                CHECK(run("key Up\nkey Home\nkey Shift+Right\nkey Shift+Right\nwait") && selection_is(9, 11));
            } else {
                CHECK(editor_states_are_equal(&before, &after));
                bool is_closing = key == Key::Escape || (key == Key::G && modifiers == MODIFIER_CONTROL);
                CHECK(strip()->is_line_popup_open == !is_closing);
                CHECK(app.focus == (is_closing ? Focus::EditorArea : Focus::FindStrip));
                CHECK(!strip()->is_open && !app.quick_open.is_open && !app.question.is_open && app.project_count == 1);
                CHECK(!app_document_is_unsaved(&app, active_document()) && message_is(""));
            }
            if (test_failure_count != failure_count) report_key("the go to line popup", key, modifiers);
            if (strip()->is_line_popup_open) press_key(Key::Escape, 0);
            CHECK(!strip()->is_line_popup_open && selection_is(9, 11));
        }
    }

    // The two fields of the strip: a key that the key table gives to a command which is not one of
    // the editor area is that command's; every other key leaves the document, the selections and
    // the tabs alone, apart from the keys that go to a match or replace.
    for (uint32_t field_index = 0; field_index < 2; field_index += 1) {
        for (uint32_t key_index = 1; key_index < (uint32_t)Key::Count; key_index += 1) {
            for (uint8_t modifiers = 0; modifiers < 16; modifiers += 1) {
                Key key = (Key)key_index;
                const KeyBinding *binding = command_find_key_binding(key, modifiers);
                ViewCommand view_command = ViewCommand::Count;
                bool is_of_editor =
                    binding != nullptr &&
                    (command_view_command(binding->command, &view_command) || binding->command == Command::Cut ||
                     binding->command == Command::Copy || binding->command == Command::Paste);
                if (binding != nullptr && !is_of_editor) continue;
                bool is_return = key == Key::Return;
                bool is_escape = key == Key::Escape && modifiers == 0;
                CHECK(run("key Option+Command+F\nkey Command+A\ntext zz\nwait") && count_text_is("no matches"));
                if (field_index == 1) CHECK(run("key Tab\nkey Command+A\ntext yy\nwait"));
                CHECK(strip()->focused_field == (field_index == 0 ? FindStripField::Pattern : FindStripField::Replacement));
                EditorState before = editor_state();
                uint64_t failure_count = test_failure_count;
                press_key(key, modifiers);
                wait_until_idle();
                EditorState after = editor_state();
                CHECK(editor_states_are_equal(&before, &after));
                CHECK(strip()->is_open == !is_escape && app.focus == (is_escape ? Focus::EditorArea : Focus::FindStrip));
                CHECK(!strip()->is_line_popup_open && !app.quick_open.is_open && !app.question.is_open);
                CHECK(!app_document_is_unsaved(&app, active_document()));
                bool is_tab = key == Key::Tab && (modifiers & ~MODIFIER_SHIFT) == 0;
                bool is_other_field =
                    strip()->focused_field != (field_index == 0 ? FindStripField::Pattern : FindStripField::Replacement);
                CHECK(is_other_field == is_tab);
                // Nothing matches "zz": Return in its four forms says so or does nothing.
                if (!is_return) CHECK(message_is(""));
                if (test_failure_count != failure_count)
                    report_key(field_index == 0 ? "pattern" : "replacement", key, modifiers);
                if (strip()->is_open) press_key(Key::Escape, 0);
            }
        }
    }
    CHECK(document_is(string_from_c_string(SAMPLE_TEXT)) && selection_is(9, 11));

    // Text is the field's, never the document's, whoever of the three has the focus.
    CHECK(
        run("key Option+Command+F\nkey Command+A\ntext hon\nkey Tab\nkey Command+A\ntext HON\nkey Control+G\ntext 2\nwait"));
    CHECK(string_equals(pattern_text(), string_literal("hon")) && string_equals(replacement_text(), string_literal("HON")));
    CHECK(string_equals(line_text(), string_literal("2")) && document_is(string_from_c_string(SAMPLE_TEXT)));
    CHECK(run("key Escape\nwait") && app.focus == Focus::FindStrip && strip()->focused_field == FindStripField::Replacement);

    // Command+F while the strip is open: the pattern field has the focus again with all of its
    // text selected, so that typing replaces it; the replacement keeps its text.
    CHECK(run("key Option+Command+F\nwait") && strip()->focused_field == FindStripField::Pattern &&
          strip()->has_replacement_row);
    CHECK(strip()->pattern_field.anchor_offset == 0 && strip()->pattern_field.caret_offset == 3);
    CHECK(run("text ni\nwait") && string_equals(pattern_text(), string_literal("ni")));
    CHECK(string_equals(replacement_text(), string_literal("HON")));
    app_end();
}

// The clipboard in the fields, and the pattern taken from the selection.
static void test_field_texts() {
    uint64_t used_size = files.arena.used_size;
    StringBuilder text = string_builder_create(3 * UI_TEXT_FIELD_SIZE_LIMIT + 200, &files.arena);
    string_builder_append(&text, string_literal("one two\none\ttwo\na\xFF"
                                                "b c\n"));
    uint64_t long_line_offset = text.size;
    for (uint32_t index = 0; index < UI_TEXT_FIELD_SIZE_LIMIT + 1; index += 1)
        string_builder_append_byte(&text, (uint8_t)('a' + index % 7));
    string_builder_append(&text, string_literal("\n"));
    begin_in_project("texts.txt", string_builder_string(&text), 900, 400);
    uint64_t state_id = active_entry()->document.state_id;

    // More than a field takes in one paste: nothing is pasted, and a message says so.
    uint64_t large_size = 1 << 20;
    uint8_t *large = arena_allocate(&files.arena, large_size, 1);
    memset(large, 'x', large_size);
    CHECK(platform_write_clipboard_text({large, large_size}) == ClipboardResult::Ok);
    CHECK(run("key Command+F\ntext one\nkey Command+V\nwait") && string_equals(pattern_text(), string_literal("one")));
    CHECK(message_is("the clipboard holds more than a text field takes: nothing was pasted") && count_text_is("1 of 2"));
    // A text with line terminators and a tab character: a field holds one line, so they became
    // spaces, and a message says that the pattern is not the text that was copied.
    CHECK(platform_write_clipboard_text(string_literal("one\ttwo\r\none")) == ClipboardResult::Ok);
    CHECK(run("key Command+A\nkey Command+V\nwait") && string_equals(pattern_text(), string_literal("one two one")));
    CHECK(message_is(
        "a field holds one line of text: the line terminators and tab characters of the clipboard became spaces"));
    CHECK(app.status_line.message_kind == MessageKind::Warning && count_text_is("no matches"));
    CHECK(platform_write_clipboard_text(string_literal("one two")) == ClipboardResult::Ok);
    CHECK(run("key Command+A\nkey Command+V\nwait") && message_is("") && count_text_is("1 of 1") && selection_is(0, 7));
    // Cut and copy of a field never touch the document.
    CHECK(run("key Command+A\nkey Command+X\nwait") && pattern_text().size == 0 &&
          active_entry()->document.state_id == state_id);

    // The pattern from the selection: within one line and text a field holds unchanged.
    CHECK(run("text keep\nkey Escape\nkey Command+Up\nkey Shift+Option+Right\nkey Command+F\nwait"));
    CHECK(string_equals(pattern_text(), string_literal("one")) && selection_is(0, 3) && count_text_is("1 of 2"));
    // Across two lines, with a tab character, with a byte that is no text, longer than a field:
    // the pattern stays.
    CHECK(run("key Escape\nkey Command+Up\nkey Shift+Down\nkey Command+F\nwait") && selection_is(0, 8));
    CHECK(string_equals(pattern_text(), string_literal("one")) && strip()->pattern_field.anchor_offset == 0 &&
          strip()->pattern_field.caret_offset == 3);
    CHECK(run("key Escape\nkey Command+Up\nkey Down\nkey Shift+End\nkey Command+F\nwait") && selection_is(8, 15));
    CHECK(string_equals(pattern_text(), string_literal("one")));
    CHECK(run("key Escape\nkey Command+Up\nkey Down\nkey Down\nkey Shift+End\nkey Command+F\nwait") && selection_is(16, 21));
    CHECK(string_equals(pattern_text(), string_literal("one")));
    CHECK(run("key Escape\nkey Command+Up\nkey Down\nkey Down\nkey Down\nkey Shift+End\nkey Command+F\nwait"));
    CHECK(selection_is(long_line_offset, long_line_offset + UI_TEXT_FIELD_SIZE_LIMIT + 1));
    CHECK(string_equals(pattern_text(), string_literal("one")));
    // Exactly as long as a field: taken.
    CHECK(run("key Escape\nkey Shift+Left\nkey Command+F\nwait"));
    CHECK(selection_is(long_line_offset, long_line_offset + UI_TEXT_FIELD_SIZE_LIMIT));
    CHECK(pattern_text().size == UI_TEXT_FIELD_SIZE_LIMIT && count_text_is("1 of 1"));
    CHECK(active_entry()->document.state_id == state_id);
    app_end();
    arena_rewind(&files.arena, used_size);
}

static void send_quit_request() {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::QuitRequest;
    app_run_frame(&app, &event, 1);
}

// The go to line popup among the other popups, and in a window that is too small for it.
static void test_popups() {
    begin_in_project("popups.txt", string_from_c_string(SAMPLE_TEXT), 900, 400);
    // Quick open has the keys: go to line does not open under it.
    CHECK(run("key Command+P\nwait") && app.quick_open.is_open);
    CHECK(run("key Control+G\nwait") && !strip()->is_line_popup_open && app.quick_open.is_open &&
          app.focus == Focus::QuickOpen);
    CHECK(run("key Escape\nwait") && !app.quick_open.is_open);
    // Go to line has the keys: quick open and the base picker do not open over it.
    CHECK(run("key Control+G\ntext 2\nwait") && strip()->is_line_popup_open);
    CHECK(run("key Command+P\nkey Shift+Command+B\nwait") && strip()->is_line_popup_open && !app.quick_open.is_open);
    CHECK(app.focus == Focus::FindStrip && !app.git_tables.base_picker.is_open);

    // A question is asked over it and gives the keys back to it.
    CHECK(run("key Escape\ntext x\nkey Control+G\ntext 3\nwait") && app_document_is_unsaved(&app, active_document()));
    send_quit_request();
    CHECK(app.question.is_open && app.focus == Focus::Question && strip()->is_line_popup_open);
    CHECK(run("text 9\nwait") && string_equals(line_text(), string_literal("3")));
    CHECK(run("answer Cancel\nwait") && !app.question.is_open && app.focus == Focus::FindStrip);
    CHECK(strip()->is_line_popup_open && run("text 9\nwait") && string_equals(line_text(), string_literal("39")));
    uint64_t line_offset = document_line_range(&active_entry()->document, 2).start_offset;
    CHECK(run("key Backspace\nkey Return\nwait") && !strip()->is_line_popup_open && selection_is(line_offset, line_offset));

    // The tab closes under the popup: there is no document to go to a line of, and it closes.
    CHECK(run("key Command+Z\nkey Control+G\nwait") && strip()->is_line_popup_open);
    tab_destroy(&app, app_active_tab(&app));
    wait_until_idle();
    CHECK(app_active_tab(&app) == INVALID_INDEX && !strip()->is_line_popup_open && app.focus == Focus::EditorArea);
    app_end();

    // In a window too small for it the popup stays inside the window.
    const uint32_t sizes[][2] = {{900, 400}, {260, 160}, {120, 90}};
    for (uint32_t index = 0; index < 3; index += 1) {
        begin_in_project("popups.txt", string_from_c_string(SAMPLE_TEXT), sizes[index][0], sizes[index][1]);
        CHECK(run("key Control+G\ntext 2\nwait") && strip()->is_line_popup_open);
        Rectangle field = {};
        CHECK(item_rectangle(ui_id(string_literal("go to line field"), 0), &field));
        Rectangle window = app.layout.window;
        CHECK(field.x >= window.x && field.y >= window.y && field.x + field.width <= window.x + window.width);
        CHECK(index == 2 || field.y + field.height <= window.y + window.height);
        CHECK(run("key Return\nwait") && selection_is(9, 9));
        app_end();
    }
}

struct LineModel {
    bool is_accepted;
    uint64_t line;     // from 1
    uint64_t column;   // from 1
};

static bool model_parse_number(String text, uint64_t *value) {
    if (text.size == 0) return false;
    uint64_t result = 0;
    for (uint64_t index = 0; index < text.size; index += 1) {
        uint8_t byte = text.data[index];
        if (byte < '0' || byte > '9') return false;
        uint64_t digit = byte - '0';
        result = result > (UINT64_MAX - digit) / 10 ? UINT64_MAX : result * 10 + digit;
    }
    *value = result;
    return true;
}

static String model_trim(String text) {
    while (text.size > 0 && text.data[0] == ' ') text = {text.data + 1, text.size - 1};
    while (text.size > 0 && text.data[text.size - 1] == ' ') text.size -= 1;
    return text;
}

// "line" or "line:column" in decimal digits, with spaces around each number; both above 0. A
// number of any size is a number: one that no document has lines for is behind the last line.
static LineModel model_parse_line(String text) {
    LineModel model = {false, 0, 1};
    text = model_trim(text);
    uint64_t separator = string_find_byte(text, ':', 0);
    if (separator != INVALID_OFFSET) {
        if (!model_parse_number(model_trim({text.data + separator + 1, text.size - separator - 1}), &model.column))
            return model;
        text = model_trim({text.data, separator});
    }
    model.is_accepted = model_parse_number(text, &model.line) && model.line > 0 && model.column > 0;
    return model;
}

// The offset of the caret after go to line: the model reads the whole line and counts clusters.
static uint64_t model_line_offset(const Document *document, const LineModel *model, Arena *arena) {
    uint64_t line = minimum(model->line, document_line_count(document)) - 1;
    LineRange range = document_line_range(document, line);
    uint64_t content_size = range.content_end_offset - range.start_offset;
    uint64_t counted_size = minimum<uint64_t>(content_size, SEGMENT_SIZE_LIMIT + 64);
    uint8_t *bytes = arena_allocate(arena, counted_size + 1, 1);
    document_read(document, range.start_offset, bytes, counted_size);
    uint64_t offset = 0;
    uint64_t column = 1;
    while (column < model->column && offset < content_size && offset < SEGMENT_SIZE_LIMIT) {
        offset += cluster_next(bytes + offset, counted_size - offset).size;
        column += 1;
    }
    if (column < model->column && offset < content_size) offset = maximum(offset, model->column - 1);
    return range.start_offset + minimum(offset, content_size);
}

static void go_to(String input) {
    CHECK(run("key Control+G\nwait") && strip()->is_line_popup_open);
    type_text(input);
    press_key(Key::Return, 0);
    wait_until_idle();
}

static bool status_says(uint64_t line, const char *unit, uint64_t number) {
    uint8_t bytes[96];
    StringBuilder text = {bytes, 0, sizeof(bytes), false};
    string_builder_append(&text, string_literal("line "));
    string_builder_append_uint64(&text, line);
    string_builder_append(&text, string_literal(", "));
    string_builder_append(&text, string_from_c_string(unit));
    string_builder_append(&text, string_literal(" "));
    string_builder_append_uint64(&text, number);
    string_builder_append_byte(&text, 0);
    return status_has_item((const char *)bytes);
}

// Go to line against the model, and against the status line, which is what tells the user where
// the caret went: wide clusters, combining marks, tab characters, escapes, "\r\n", an empty line.
static void test_go_to_line_inputs() {
    uint64_t used_size = files.arena.used_size;
    const char *text = "plain line\r\n"
                       "\twide \xE6\x97\xA5\xE6\x9C\xAC e\xCC\x81\xCC\x82 \xF0\x9F\x91\x8D\xF0\x9F\x8F\xBD tab\tend\n"
                       "\n"
                       "nul \x01 and bytes \xFF\xFE\xC3 that are no text \xE2\x82\r\n"
                       "last line without a terminator";
    begin_in_project("inputs.txt", string_from_c_string(text), 900, 400);
    const Document *document = &active_entry()->document;
    uint64_t line_count = document_line_count(document);
    CHECK(line_count == 5);

    const char *inputs[] = {"12",
                            "12:7",
                            "0",
                            "999999999999999999999",
                            "-1",
                            " 12 ",
                            "12:",
                            ":3",
                            "a",
                            "1",
                            "2:3",
                            " 2 : 3 ",
                            "2:0",
                            "0:1",
                            "1:1:1",
                            "",
                            "5:99",
                            "3:1",
                            "3:2",
                            "+1",
                            "1.0",
                            "0x10",
                            "1e3",
                            "2:-1",
                            "4:999999999999999999999",
                            "18446744073709551615",
                            "18446744073709551616",
                            "00002:0003",
                            "1 2",
                            "2 :",
                            "\xEF\xBC\x91"};
    for (const char *input : inputs) {
        CHECK(run("key Command+Up\nwait") && selection_is(0, 0));
        LineModel model = model_parse_line(string_from_c_string(input));
        uint64_t failure_count = test_failure_count;
        go_to(string_from_c_string(input));
        if (model.is_accepted) {
            uint64_t offset = model_line_offset(document, &model, &files.arena);
            CHECK(!strip()->is_line_popup_open && app.focus == Focus::EditorArea && selection_is(offset, offset));
        } else {
            CHECK(strip()->is_line_popup_open && strip()->is_line_refused && selection_is(0, 0));
            CHECK(run("key Escape\nwait") && !strip()->is_line_popup_open);
        }
        if (test_failure_count != failure_count) fprintf(stderr, "go to line \"%s\"\n", input);
    }

    // Every column of every line: the caret is where the status line then says it is.
    for (uint64_t line = 1; line <= line_count; line += 1) {
        LineRange range = document_line_range(document, line - 1);
        uint64_t previous_offset = range.start_offset;
        for (uint64_t column = 1; column <= 48; column += 1) {
            uint8_t bytes[64];
            StringBuilder input = {bytes, 0, sizeof(bytes), false};
            string_builder_append_uint64(&input, line);
            string_builder_append_byte(&input, ':');
            string_builder_append_uint64(&input, column);
            go_to(string_builder_string(&input));
            LineModel model = {true, line, column};
            uint64_t offset = model_line_offset(document, &model, &files.arena);
            uint64_t failure_count = test_failure_count;
            CHECK(selection_is(offset, offset) && offset >= previous_offset && offset <= range.content_end_offset);
            // Each column is one cluster further until the line ends.
            if (column > 1 && previous_offset < range.content_end_offset) {
                uint8_t cluster_bytes[CLUSTER_SIZE_LIMIT + 8];
                uint64_t size = minimum<uint64_t>(range.content_end_offset - previous_offset, sizeof(cluster_bytes));
                document_read(document, previous_offset, cluster_bytes, size);
                CHECK(offset == previous_offset + cluster_next(cluster_bytes, size).size);
            }
            if (offset < range.content_end_offset || column == 1 || previous_offset < offset) {
                CHECK(status_says(line, "column", column));
            }
            if (test_failure_count != failure_count)
                fprintf(stderr, "go to line %llu:%llu\n", (unsigned long long)line, (unsigned long long)column);
            previous_offset = offset;
        }
    }
    app_end();
    arena_rewind(&files.arena, used_size);
}

// A window too narrow for the strip: the count gives its cells up first, then the fields shrink
// to their minimum, and what still does not fit is cut off at the right, in the order of the row.
// The pattern field is never one of those, and the keys do what the cut controls did.
static void test_narrow_window() {
    const uint32_t widths[] = {900, 620, 500, 420, 330, 260};
    const char *names[] = {"find_strip_width_900", "find_strip_width_620", "find_strip_width_500",
                           "find_strip_width_420", "find_strip_width_330", "find_strip_width_260"};
    const char *first_row[] = {"find pattern",  "find match case", "find whole word",
                               "find previous", "find next",       "find close"};
    const char *second_row[] = {"find replacement", "find replace", "find replace all"};
    for (uint32_t index = 0; index < 6; index += 1) {
        begin_in_project("narrow.txt", string_from_c_string(SAMPLE_TEXT), widths[index], 300);
        CHECK(run("key Option+Command+F\ntext ni\nwait") && strip()->is_open && count_text_is("1 of 4"));
        Rectangle band = app.layout.find_strip;
        float minimum_width = 8.0f * app.ui.metrics.cell_width;
        for (uint32_t row = 0; row < 2; row += 1) {
            const char **controls = row == 0 ? first_row : second_row;
            uint32_t control_count = row == 0 ? 6 : 3;
            Rectangle previous = {};
            bool is_cut = false;
            for (uint32_t control = 0; control < control_count; control += 1) {
                Rectangle rectangle = {};
                bool is_drawn = item_rectangle(ui_id(string_from_c_string(controls[control]), 0), &rectangle);
                // Behind a control that is cut off nothing is drawn.
                CHECK(!is_drawn || !is_cut);
                is_cut = is_cut || !is_drawn || rectangle.x + rectangle.width > band.x + band.width;
                if (!is_drawn) continue;
                CHECK(rectangle.y >= band.y && rectangle.y + rectangle.height <= band.y + band.height);
                CHECK(rectangle.x >= band.x && rectangle.x >= previous.x + previous.width);
                if (control == 0)
                    CHECK(rectangle.width >= minimum_width && rectangle.x + rectangle.width <= band.x + band.width);
                previous = rectangle;
            }
            CHECK(widths[index] < 900 || !is_cut);
        }
        save_frame(names[index]);
        CHECK(run("key Return\nwait") && count_text_is("2 of 4") && run("key Escape\nwait") && !strip()->is_open);
        app_end();
    }
}

int main() {
    app_tests_begin();
    if (!find_tests_begin()) return 1;
    project_directory = test_path(&files, "project");
    CHECK(mkdir(test_c_string(project_directory), 0755) == 0);

    test_input_method();
    test_every_key();
    test_field_texts();
    test_popups();
    test_go_to_line_inputs();
    test_narrow_window();

    test_files_end(&files);
    return test_finish("app_find_strip_fields");
}
