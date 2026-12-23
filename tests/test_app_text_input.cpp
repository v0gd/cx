#include "test_app_project_git_fixture.h"

// Text as the platform delivers it, built here as the window builds it (platform/platform.h): the
// marked text of an input method (TextComposition, then TextInput or an empty TextComposition),
// dead keys, which are a composition of one accent, held keys, keys under modifiers that the key
// table does not name, text that arrives in parts of a cluster, and pasted line terminators. And
// the six text fields, which behave as one: where each tells the input method to put its
// candidates, when the caret begins to blink anew, and what each shows of a composition.

static void send_event(const PlatformEvent *event) {
    CHECK(app_event_capacity(&app) > 0);
    app_run_frame(&app, event, 1);
}

static void send_key(Key key, uint8_t modifiers) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::KeyPress;
    event.key = key;
    event.modifiers = modifiers;
    send_event(&event);
}

static void send_repeated_key(Key key, uint8_t modifiers) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::KeyPress;
    event.key = key;
    event.modifiers = modifiers;
    event.is_repeat = true;
    send_event(&event);
}

static void send_text(const char *text) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::TextInput;
    event.text = string_from_c_string(text);
    send_event(&event);
}

static void send_composition(const char *text, uint32_t selection_offset, uint32_t selection_size) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::TextComposition;
    event.text = string_from_c_string(text);
    event.composition_selection_offset = selection_offset;
    event.composition_selection_size = selection_size;
    send_event(&event);
}

static void send_window_focus() {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::WindowFocus;
    event.is_focused = true;
    send_event(&event);
}

static void run_frames(uint32_t frame_count) {
    for (uint32_t frame = 0; frame < frame_count; frame += 1) app_run_frame(&app, nullptr, 0);
}

static AppDocument *active_entry() {
    return &app.documents[active_document()];
}

static bool document_is(const char *expected) {
    uint64_t used_size = files.arena.used_size;
    bool is_equal = string_equals(document_bytes(&active_entry()->document, &files.arena), string_from_c_string(expected));
    arena_rewind(&files.arena, used_size);
    return is_equal;
}

static const View *shown_view() {
    return &app.tabs[app_active_tab(&app)].view;
}

static bool caret_is_at(uint64_t offset) {
    const View *view = shown_view();
    return view->selections.count == 1 && view->selections.items[0].caret_offset == offset &&
           view->selections.items[0].anchor_offset == offset;
}

static bool item_rectangle(const char *name, Rectangle *rectangle) {
    uint64_t id = ui_id(string_from_c_string(name), 0);
    for (uint64_t index = 0; index < app.ui.items.count; index += 1) {
        if (app.ui.items.items[index].id != id) continue;
        *rectangle = app.ui.items.items[index].rectangle;
        return true;
    }
    return false;
}

static bool rectangles_are_equal(Rectangle a, Rectangle b) {
    return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
}

static String begin_with_file(const char *name, const char *content) {
    String path = test_path(&files, name);
    CHECK(test_file_write(path, string_from_c_string(content)));
    app_begin(1200, 700, 1.0f, &path, 1);
    CHECK(active_file_is(name) && app.focus == Focus::EditorArea);
    return path;
}

enum struct FieldKind : uint8_t {
    FindPattern,
    FindReplacement,
    GoToLine,
    QuickOpen,
    BasePicker,
    KeyList,
    Count,
};

struct FieldCase {
    const char *name;
    const char *item_name;
    Key key;
    uint8_t modifiers;
    Focus focus;
};

static const FieldCase FIELD_CASES[] = {
    {"the pattern of the find strip", "find pattern", Key::F, MODIFIER_COMMAND, Focus::FindStrip},
    {"the replacement of the find strip", "find replacement", Key::F, MODIFIER_OPTION | MODIFIER_COMMAND, Focus::FindStrip},
    {"go to line", "go to line field", Key::G, MODIFIER_CONTROL, Focus::FindStrip},
    {"quick open", "quick open field", Key::P, MODIFIER_COMMAND, Focus::QuickOpen},
    {"the base picker", "base picker field", Key::B, MODIFIER_SHIFT | MODIFIER_COMMAND, Focus::BasePicker},
    {"the key list", "key list field", Key::F1, 0, Focus::KeyList},
};

static UiTextField *field_of(FieldKind kind) {
    switch (kind) {
    case FieldKind::FindPattern: return &app.find_strip.pattern_field;
    case FieldKind::FindReplacement: return &app.find_strip.replacement_field;
    case FieldKind::GoToLine: return &app.find_strip.line_field;
    case FieldKind::QuickOpen: return &app.quick_open.field;
    case FieldKind::KeyList: return &app.key_list.field;
    default: return &app.git_tables.base_picker.field;
    }
}

static bool blink_has_begun_anew() {
    return app.caret_blink_start_nanoseconds == app_time_nanoseconds(&app);
}

// Every text field tells the input method where its caret is, in front of a composition; lets the
// caret blink anew with every key, text, composition and press; shows the part of a composition
// that the input method works on; and gives the place back to the editor area when it closes.
static void test_text_fields() {
    String directory = repository_create("fields", "");
    write_file(directory, "notes.txt", "one\ntwo\nthree\n");
    commit_all(directory, "first");
    for (uint32_t index = 0; index < (uint32_t)FieldKind::Count; index += 1) {
        const FieldCase *field_case = &FIELD_CASES[index];
        FieldKind kind = (FieldKind)index;
        app_begin(1400, 900, index % 2 == 0 ? 1.0f : 2.0f, &directory, 1);
        open_file(directory, "notes.txt");
        send_key(Key::Right, 0);
        app_run_until_idle(&app);
        const UiMetrics *metrics = &app.ui.metrics;
        Rectangle editor_caret = app.text_input_rectangle;
        Rectangle editor_area = app.layout.editor_area;
        CHECK(editor_caret.height == metrics->cell_height && editor_caret.x > editor_area.x &&
              editor_caret.y >= editor_area.y && editor_caret.y < editor_area.y + editor_area.height);

        send_key(field_case->key, field_case->modifiers);
        app_run_until_idle(&app);
        if (kind == FieldKind::FindReplacement) {
            send_key(Key::Tab, 0);
            app_run_until_idle(&app);
            CHECK(app.find_strip.focused_field == FindStripField::Replacement);
        }
        UiTextField *field = field_of(kind);
        Rectangle rectangle = {};
        bool is_open = app.focus == field_case->focus && item_rectangle(field_case->item_name, &rectangle);
        CHECK(is_open);
        if (!is_open) {
            printf("  %s did not open\n", field_case->name);
            app_end();
            continue;
        }
        float text_x = floorf(rectangle.x + metrics->border + metrics->padding_x);
        bool is_told = true;
        bool is_blinking_anew = true;

        // Typed text: the place follows the caret of the field.
        run_frames(30);
        send_text("1");
        is_blinking_anew = is_blinking_anew && blink_has_begun_anew();
        send_text("2");
        app_run_until_idle(&app);
        CHECK(string_equals(ui_text_field_text(field), string_literal("12")));
        Rectangle told = app.text_input_rectangle;
        is_told = is_told && told.x == text_x + 2.0f * metrics->cell_width && told.height == metrics->cell_height &&
                  told.y >= rectangle.y && told.y + told.height <= rectangle.y + rectangle.height;
        run_frames(30);
        send_key(Key::Left, 0);
        is_blinking_anew = is_blinking_anew && blink_has_begun_anew();
        app_run_until_idle(&app);
        is_told = is_told && app.text_input_rectangle.x == text_x + metrics->cell_width;

        // A composition stands at the caret: the place is where it begins, and the part the input
        // method works on is kept for drawing.
        run_frames(30);
        send_composition("\xE3\x81\xAB\xE3\x81\xBB\xE3\x82\x93", 3, 3);
        is_blinking_anew = is_blinking_anew && blink_has_begun_anew();
        app_run_until_idle(&app);
        CHECK(field->composition_size == 9 && string_equals(ui_text_field_text(field), string_literal("12")));
        CHECK(field->composition_selection_offset == 3 && field->composition_selection_size == 3);
        char frame_name[64];
        snprintf(frame_name, sizeof(frame_name), "composition_%s", field_case->item_name);
        for (char *character = frame_name; *character != 0; character += 1)
            *character = *character == ' ' ? '_' : *character;
        save_frame(frame_name);
        is_told = is_told && app.text_input_rectangle.x == text_x + metrics->cell_width;
        // Beyond the text it is the end of the text; cancelled, nothing is left of it.
        send_composition("\xE3\x81\xAB", 9, 9);
        CHECK(field->composition_size == 3 && field->composition_selection_offset == 3 &&
              field->composition_selection_size == 0);
        send_composition("", 0, 0);
        CHECK(field->composition_size == 0 && string_equals(ui_text_field_text(field), string_literal("12")));
        // A dead key is a composition of its accent, and the letter with the accent is committed.
        send_composition("\xC2\xB4", 0, 2);
        CHECK(field->composition_size == 2);
        send_text("\xC3\xA9");
        CHECK(field->composition_size == 0 && string_equals(ui_text_field_text(field), string_literal("1\xC3\xA9"
                                                                                                      "2")));
        app_run_until_idle(&app);
        is_told = is_told && app.text_input_rectangle.x == text_x + 2.0f * metrics->cell_width;

        // A press in the field.
        run_frames(30);
        PlatformEvent press = {};
        press.kind = PlatformEventKind::PointerPress;
        press.x = text_x + 0.2f * metrics->cell_width;
        press.y = rectangle.y + rectangle.height / 2.0f;
        press.press_count = 1;
        send_event(&press);
        is_blinking_anew = is_blinking_anew && blink_has_begun_anew();
        press.kind = PlatformEventKind::PointerRelease;
        send_event(&press);
        app_run_until_idle(&app);
        CHECK(field->caret_offset == 0 && app.focus == field_case->focus);
        is_told = is_told && app.text_input_rectangle.x == text_x;

        // Closed with a composition in progress: the place is the caret of the editor area again.
        send_composition("\xE3\x81\xAB", 3, 0);
        send_key(Key::Escape, 0);
        app_run_until_idle(&app);
        CHECK(app.focus == Focus::EditorArea && field->composition_size == 0);
        is_told = is_told && rectangles_are_equal(app.text_input_rectangle, editor_caret);
        CHECK(is_told);
        CHECK(is_blinking_anew);
        if (!is_told) printf("  %s does not tell the input method where its caret is\n", field_case->name);
        if (!is_blinking_anew) printf("  %s does not let the caret blink anew with all input\n", field_case->name);
        CHECK(document_is("one\ntwo\nthree\n"));
        app_end();
    }
}

// A composition in the editor area: at many carets, over a selection, and while the file changes
// on disk.
static void test_compositions() {
    String path = begin_with_file("composed.txt", "one\ntwo\nthree\n");
    const Editing *editing = &app.editing;
    // Many carets: the composition is not part of the document; committed, it goes to every caret
    // as one undo group.
    send_key(Key::Down, MODIFIER_OPTION | MODIFIER_COMMAND);
    send_key(Key::Down, MODIFIER_OPTION | MODIFIER_COMMAND);
    CHECK(shown_view()->selections.count == 3);
    send_composition("\xE3\x81\xAB", 3, 0);
    send_composition("\xE3\x81\xAB\xE3\x81\xBB", 6, 0);
    send_composition("\xE3\x81\xAB\xE3\x81\xBB\xE3\x82\x93", 0, 9);
    CHECK(editing->composition_size == 9 && editing->composition_selection_size == 9);
    CHECK(document_is("one\ntwo\nthree\n") && !app_document_is_unsaved(&app, active_document()));
    CHECK(shown_view()->selections.count == 3 && status_has_item("3 selections"));
    save_frame("composition_many_carets");
    send_composition("\xE3\x81\xAB\xE3\x81\xBB\xE3\x82\x93", 3, 3);
    save_frame("composition_part");
    send_text("\xE6\x97\xA5\xE6\x9C\xAC");
    CHECK(editing->composition_size == 0 && document_is("\xE6\x97\xA5\xE6\x9C\xACone\n\xE6\x97\xA5\xE6\x9C\xACtwo\n"
                                                        "\xE6\x97\xA5\xE6\x9C\xACthree\n"));
    CHECK(shown_view()->selections.count == 3 && shown_view()->selections.items[2].caret_offset == 26);
    send_key(Key::Z, MODIFIER_COMMAND);
    CHECK(document_is("one\ntwo\nthree\n") && shown_view()->selections.count == 3);
    // Cancelled: nothing was typed.
    send_composition("x", 1, 0);
    send_composition("", 0, 0);
    CHECK(editing->composition_size == 0 && document_is("one\ntwo\nthree\n") &&
          !app_document_is_unsaved(&app, active_document()));

    // Over a selection: the selected text stays until text is committed, which replaces it.
    send_key(Key::Escape, 0);
    send_key(Key::Up, 0);
    send_key(Key::D, MODIFIER_COMMAND);
    const Selection *selection = &shown_view()->selections.items[0];
    CHECK(shown_view()->selections.count == 1 && selection->anchor_offset == 4 && selection->caret_offset == 7);
    send_composition("\xE3\x81\xAB", 3, 0);
    CHECK(editing->composition_size == 3 && document_is("one\ntwo\nthree\n"));
    CHECK(selection->anchor_offset == 4 && selection->caret_offset == 7 && status_has_item("3 bytes selected"));
    save_frame("composition_over_selection");
    send_composition("", 0, 0);
    CHECK(selection->anchor_offset == 4 && selection->caret_offset == 7 && document_is("one\ntwo\nthree\n"));
    send_composition("\xE3\x81\xAB", 3, 0);
    send_text("\xE4\xBA\x8C");
    CHECK(document_is("one\n\xE4\xBA\x8C\nthree\n") && caret_is_at(7) && editing->composition_size == 0);

    // The file changes on disk while a composition is in progress: the composition ends with the
    // document it stood in, and text committed after the reload is typed into the new document.
    send_key(Key::S, MODIFIER_COMMAND);
    app_run_until_idle(&app);
    CHECK(!app_document_is_unsaved(&app, active_document()));
    send_composition("\xE3\x81\xAB\xE3\x81\xBB", 6, 0);
    CHECK(editing->composition_size == 6);
    CHECK(test_file_write(path, string_literal("written by another program\n")));
    send_window_focus();
    app_run_until_idle(&app);
    CHECK(document_is("written by another program\n") && editing->composition_size == 0);
    uint64_t caret_offset = shown_view()->selections.items[0].caret_offset;
    send_text("!");
    CHECK(shown_view()->selections.items[0].caret_offset == caret_offset + 1 && active_entry()->document.size == 28);
    app_end();
}

// A dead key arrives as a composition of its accent; the next key commits the letter with the
// accent, the accent and the letter, or nothing.
static void test_dead_keys() {
    begin_with_file("dead.txt", "ab\n");
    send_key(Key::Right, 0);
    send_composition("\xC2\xB4", 0, 2);
    CHECK(app.editing.composition_size == 2 && document_is("ab\n"));
    send_text("\xC3\xA9");
    CHECK(app.editing.composition_size == 0 &&
          document_is("a\xC3\xA9"
                      "b\n") &&
          caret_is_at(3));
    // A letter that takes no accent: both are committed.
    send_composition("\xC2\xB4", 0, 2);
    send_text("\xC2\xB4x");
    CHECK(document_is("a\xC3\xA9\xC2\xB4xb\n") && caret_is_at(6));
    // Escape drops the accent: the input method reports an empty composition.
    send_composition("\xCB\x86", 0, 2);
    send_composition("", 0, 0);
    CHECK(app.editing.composition_size == 0 && document_is("a\xC3\xA9\xC2\xB4xb\n") && caret_is_at(6));
    // All of it was typed without a pause: one undo group.
    send_key(Key::Z, MODIFIER_COMMAND);
    CHECK(document_is("ab\n") && caret_is_at(1));
    app_end();
}

// A held key: the events after the first say that they repeat, and do what the first did.
static void test_held_keys() {
    begin_with_file("held.txt", "0123456789\nsecond line\n");
    for (uint32_t count = 0; count < 5; count += 1) send_repeated_key(Key::Right, 0);
    CHECK(caret_is_at(5));
    for (uint32_t count = 0; count < 3; count += 1) send_repeated_key(Key::Right, MODIFIER_SHIFT);
    CHECK(shown_view()->selections.items[0].anchor_offset == 5 && shown_view()->selections.items[0].caret_offset == 8);
    send_key(Key::Right, 0);
    // Backspace held: one undo group.
    send_key(Key::Backspace, 0);
    for (uint32_t count = 0; count < 3; count += 1) send_repeated_key(Key::Backspace, 0);
    CHECK(document_is("012389\nsecond line\n") && caret_is_at(4));
    send_key(Key::Z, MODIFIER_COMMAND);
    CHECK(document_is("0123456789\nsecond line\n") && caret_is_at(8));
    // A letter held: the accent menu is off, so the letter repeats as text.
    for (uint32_t count = 0; count < 6; count += 1) send_text("e");
    CHECK(document_is("01234567eeeeee89\nsecond line\n") && caret_is_at(14));
    send_key(Key::Z, MODIFIER_COMMAND);
    CHECK(document_is("0123456789\nsecond line\n"));
    // Return held, then undone at once.
    send_key(Key::Return, 0);
    for (uint32_t count = 0; count < 3; count += 1) send_repeated_key(Key::Return, 0);
    CHECK(document_is("01234567\n\n\n\n89\nsecond line\n"));
    for (uint32_t count = 0; count < 4; count += 1) send_repeated_key(Key::Z, MODIFIER_COMMAND);
    CHECK(document_is("0123456789\nsecond line\n") && !app_document_is_unsaved(&app, active_document()));
    app_end();
}

struct AppSnapshot {
    uint64_t change_sequence;
    uint64_t document_size;
    uint64_t anchor_offset;
    uint64_t caret_offset;
    uint64_t selection_count;
    Focus focus;
    uint32_t tab_index;
    uint32_t tab_count;
    uint32_t project_count;
    uint32_t message_sequence;
    bool is_wrapped;
    float font_size;
};

static AppSnapshot snapshot() {
    AppSnapshot result = {};
    const Document *document = &active_entry()->document;
    const View *view = shown_view();
    result.change_sequence = document->change_sequence;
    result.document_size = document->size;
    result.anchor_offset = view->selections.items[view->main_selection_index].anchor_offset;
    result.caret_offset = view->selections.items[view->main_selection_index].caret_offset;
    result.selection_count = view->selections.count;
    result.focus = app.focus;
    result.tab_index = app_active_tab(&app);
    result.tab_count = app.projects[app.active_project_index].tab_count;
    result.project_count = app.project_count;
    result.message_sequence = app.status_line.message_sequence;
    result.is_wrapped = app.settings.should_wrap_lines;
    result.font_size = app.settings.font_size;
    return result;
}

// Every key under every combination of modifiers that the key table does not name: nothing
// happens and nothing is typed, in the editor area and in a text field.
static void test_keys_without_binding() {
    begin_with_file("keys.txt", "some text\nmore text\n");
    send_key(Key::Right, 0);
    app_run_until_idle(&app);
    uint32_t unbound_count = 0;
    uint32_t changed_count = 0;
    for (uint32_t key_index = 1; key_index < (uint32_t)Key::Count; key_index += 1) {
        for (uint8_t modifiers = 0; modifiers < 16; modifiers += 1) {
            Key key = (Key)key_index;
            if (command_find_key_binding(key, modifiers) != nullptr) continue;
            AppSnapshot before = snapshot();
            send_key(key, modifiers);
            send_repeated_key(key, modifiers);
            app_run_until_idle(&app);
            AppSnapshot after = snapshot();
            unbound_count += 1;
            if (memcmp(&before, &after, sizeof(AppSnapshot)) == 0 && document_is("some text\nmore text\n")) continue;
            changed_count += 1;
            printf("  key %u with modifiers %u has no binding and does something\n", key_index, modifiers);
        }
    }
    CHECK(unbound_count > 500 && changed_count == 0);

    // In a text field a key is an editing key of the field or nothing: no key types.
    uint32_t typed_count = 0;
    for (uint32_t key_index = 1; key_index < (uint32_t)Key::Count; key_index += 1) {
        for (uint8_t modifiers = 0; modifiers < 16; modifiers += 1) {
            Key key = (Key)key_index;
            if (key == Key::V && modifiers == MODIFIER_COMMAND) continue;
            if (!app.quick_open.is_open) {
                send_key(Key::P, MODIFIER_COMMAND);
                app_run_until_idle(&app);
                send_text("zq");
                app_run_until_idle(&app);
                CHECK(app.quick_open.is_open && app.quick_open.field.size == 2);
            }
            send_key(key, modifiers);
            app_run_until_idle(&app);
            bool is_typed = app.quick_open.is_open && app.quick_open.field.size > 2;
            typed_count += is_typed;
            if (is_typed) printf("  key %u with modifiers %u types into a text field\n", key_index, modifiers);
            if (app.quick_open.is_open && app.quick_open.field.size != 2) {
                send_key(Key::Escape, 0);
                app_run_until_idle(&app);
            }
        }
    }
    CHECK(typed_count == 0);
    if (app.quick_open.is_open) send_key(Key::Escape, 0);
    app_run_until_idle(&app);
    app_end();
}

// Text that arrives in parts of a cluster: the caret is behind the whole cluster after each part.
static void test_text_in_parts() {
    struct Parts {
        const char *name;
        const char *parts[4];
    };
    const Parts cases[] = {
        {"a letter and a combining mark", {"e", "\xCC\x81", "\xCC\x88", nullptr}},
        {"a flag", {"\xF0\x9F\x87\xA9", "\xF0\x9F\x87\xAA", nullptr, nullptr}},
        {"joined pictographs", {"\xF0\x9F\x91\xA9", "\xE2\x80\x8D", "\xF0\x9F\x92\xBB", nullptr}},
        {"a pictograph and its modifier", {"\xF0\x9F\x91\x8D", "\xF0\x9F\x8F\xBD", nullptr, nullptr}},
        {"a keycap", {"1", "\xEF\xB8\x8F", "\xE2\x83\xA3", nullptr}},
        {"a Hangul syllable of jamo", {"\xE1\x84\x92", "\xE1\x85\xA1", "\xE1\x86\xAB", nullptr}},
        {"a Devanagari conjunct", {"\xE0\xA4\x95", "\xE0\xA5\x8D", "\xE0\xA4\xB7", nullptr}},
        {"a line terminator of two bytes", {"\r", "\n", nullptr, nullptr}},
    };
    begin_with_file("parts.txt", "");
    for (uint32_t index = 0; index < sizeof(cases) / sizeof(cases[0]); index += 1) {
        const Parts *parts = &cases[index];
        uint64_t size = 0;
        for (uint32_t part = 0; part < 4 && parts->parts[part] != nullptr; part += 1) {
            send_text(parts->parts[part]);
            size += strlen(parts->parts[part]);
            CHECK(caret_is_at(size) && active_entry()->document.size == size);
        }
        // One cluster: one step back, one column in the status line, one Backspace.
        send_key(Key::Left, 0);
        bool is_one_cluster = caret_is_at(0);
        send_key(Key::Right, 0);
        app_run_until_idle(&app);
        bool is_line_terminator = parts->parts[0][0] == '\r';
        is_one_cluster = is_one_cluster && caret_is_at(size) &&
                         status_has_item(is_line_terminator ? "line 2, column 1" : "line 1, column 2");
        send_key(Key::Backspace, 0);
        is_one_cluster = is_one_cluster && active_entry()->document.size == 0;
        CHECK(is_one_cluster);
        if (!is_one_cluster) printf("  %s typed in parts is not one cluster\n", parts->name);
        send_key(Key::A, MODIFIER_COMMAND);
        send_key(Key::Backspace, 0);
        CHECK(active_entry()->document.size == 0);
    }
    // Parts typed without a pause are one undo group; a part typed after a pause is its own.
    send_text("e");
    send_text("\xCC\x81");
    send_key(Key::Z, MODIFIER_COMMAND);
    CHECK(active_entry()->document.size == 0);
    send_text("e");
    run_frames((uint32_t)(EDITING_TYPING_PAUSE_NANOSECONDS / APP_HEADLESS_FRAME_NANOSECONDS) + 2);
    send_text("\xCC\x81");
    CHECK(caret_is_at(3));
    send_key(Key::Z, MODIFIER_COMMAND);
    CHECK(document_is("e") && caret_is_at(1));
    app_end();
}

static void paste(const char *text) {
    CHECK(platform_write_clipboard_text(string_from_c_string(text)) == ClipboardResult::Ok);
    send_key(Key::V, MODIFIER_COMMAND);
    app_run_until_idle(&app);
}

// Pasted text takes the line terminator of the document, whatever it had; the status line names
// that line terminator, and says so when the file had both.
static void test_line_terminators() {
    begin_with_file("unix.txt", "one\ntwo\n");
    CHECK(status_has_item("LF"));
    paste("a\r\nb\rc\nd");
    CHECK(document_is("a\nb\nc\ndone\ntwo\n") && status_has_item("LF"));
    send_key(Key::Return, 0);
    CHECK(document_is("a\nb\nc\nd\none\ntwo\n"));
    app_end();

    begin_with_file("dos.txt", "one\r\ntwo\r\n");
    CHECK(status_has_item("CRLF"));
    paste("a\nb\rc\r\nd");
    CHECK(document_is("a\r\nb\r\nc\r\ndone\r\ntwo\r\n") && status_has_item("CRLF"));
    send_key(Key::Return, 0);
    CHECK(document_is("a\r\nb\r\nc\r\nd\r\none\r\ntwo\r\n"));
    // A copy of whole lines and a cut keep the line terminators of the document.
    send_key(Key::A, MODIFIER_COMMAND);
    send_key(Key::C, MODIFIER_COMMAND);
    String copied = {};
    CHECK(platform_read_clipboard_text(&files.arena, &copied) == ClipboardResult::Ok &&
          string_equals(copied, string_literal("a\r\nb\r\nc\r\nd\r\none\r\ntwo\r\n")));
    app_end();

    // A file with both: the more frequent one is the document's, and the status line names both.
    begin_with_file("both.txt", "one\r\ntwo\r\nthree\nfour\r\n");
    CHECK(status_has_item("CRLF and LF") && !status_has_item("CRLF"));
    send_key(Key::Return, 0);
    CHECK(document_is("\r\none\r\ntwo\r\nthree\nfour\r\n"));
    app_end();
    begin_with_file("both_unix.txt", "one\ntwo\r\nthree\nfour\n");
    CHECK(status_has_item("LF and CRLF") && !status_has_item("LF"));
    app_end();
}

static bool clipboard_is(String expected) {
    uint64_t used_size = files.arena.used_size;
    String text = {};
    bool is_equal =
        platform_read_clipboard_text(&files.arena, &text) == ClipboardResult::Ok && string_equals(text, expected);
    arena_rewind(&files.arena, used_size);
    return is_equal;
}

// The clipboard: a line for each caret, bytes that are no text, the size limit and one byte more,
// and the limit at many carets.
static void test_clipboard() {
    begin_with_file("carets.txt", "one\ntwo\nthree\n");
    send_key(Key::Down, MODIFIER_OPTION | MODIFIER_COMMAND);
    send_key(Key::Down, MODIFIER_OPTION | MODIFIER_COMMAND);
    // Nothing selected: the lines of the carets are copied, and pasted they go one to each caret.
    send_key(Key::C, MODIFIER_COMMAND);
    CHECK(clipboard_is(string_literal("one\ntwo\nthree\n")));
    send_key(Key::V, MODIFIER_COMMAND);
    CHECK(document_is("oneone\ntwotwo\nthreethree\n") && shown_view()->selections.count == 3);
    paste("A\r\nB\r\nC");
    CHECK(document_is("oneAone\ntwoBtwo\nthreeCthree\n"));
    // Another number of lines: the whole text at each caret.
    paste("x\ny");
    CHECK(document_is("oneAx\nyone\ntwoBx\nytwo\nthreeCx\nythree\n") && shown_view()->selections.count == 3);
    // A cut without a selection takes the lines of the carets, each once.
    send_key(Key::X, MODIFIER_COMMAND);
    CHECK(clipboard_is(string_literal("yone\nytwo\nythree\n")) && document_is("oneAx\ntwoBx\nthreeCx\n"));
    // Selections: their texts, one a line.
    send_key(Key::Up, 0);
    send_key(Key::Left, MODIFIER_COMMAND);
    send_key(Key::Right, MODIFIER_SHIFT | MODIFIER_OPTION);
    send_key(Key::C, MODIFIER_COMMAND);
    CHECK(clipboard_is(string_literal("oneAx\ntwoBx\nthreeCx")));
    app_end();

    // Bytes that are no text arrive in the document as they are and are copied as they are.
    begin_with_file("bytes.txt", "");
    const uint8_t bytes[] = {'a', 0xFF, 0x00, 0xC0, 0x80, 0xED, 0xA0, 0x80, 0x01, 0xF4, 0x90, 0x80, 0x80, 'z'};
    CHECK(platform_write_clipboard_text({bytes, sizeof(bytes)}) == ClipboardResult::Ok);
    send_key(Key::V, MODIFIER_COMMAND);
    app_run_until_idle(&app);
    uint64_t used_size = files.arena.used_size;
    CHECK(string_equals(document_bytes(&active_entry()->document, &files.arena), {bytes, sizeof(bytes)}));
    arena_rewind(&files.arena, used_size);
    CHECK(platform_write_clipboard_text(string_literal("other")) == ClipboardResult::Ok);
    send_key(Key::A, MODIFIER_COMMAND);
    send_key(Key::X, MODIFIER_COMMAND);
    CHECK(clipboard_is({bytes, sizeof(bytes)}) && active_entry()->document.size == 0);
    app_end();

    // One byte more than the limit is neither copied nor pasted, and the status line says so; one
    // byte less is the limit, which is.
    uint64_t large_size = EDITING_CLIPBOARD_SIZE_LIMIT + 1;
    uint8_t *large = memory_reserve(large_size);
    for (uint64_t offset = 0; offset < large_size; offset += 1) large[offset] = offset % 64 == 63 ? '\n' : 'a';
    String path = test_path(&files, "limit.txt");
    CHECK(test_file_write(path, {large, large_size}));
    app_begin(1200, 700, 1.0f, &path, 1);
    CHECK(platform_write_clipboard_text(string_literal("kept")) == ClipboardResult::Ok);
    send_key(Key::A, MODIFIER_COMMAND);
    send_key(Key::C, MODIFIER_COMMAND);
    CHECK(message_is("more than 8 MB are selected: nothing was copied") && clipboard_is(string_literal("kept")));
    CHECK(app.status_line.message_kind == MessageKind::Warning);
    send_key(Key::Left, MODIFIER_SHIFT);
    send_key(Key::C, MODIFIER_COMMAND);
    CHECK(message_is("") && clipboard_is({large, large_size - 1}));
    send_key(Key::Down, MODIFIER_COMMAND);
    CHECK(platform_write_clipboard_text({large, large_size}) == ClipboardResult::Ok);
    send_key(Key::V, MODIFIER_COMMAND);
    CHECK(message_is("the clipboard holds more than 8 MB: nothing was pasted") &&
          active_entry()->document.size == large_size);
    CHECK(!app_document_is_unsaved(&app, active_document()));
    app_end();

    // The limit at many carets: every caret gets the text, or none does and the status line says why.
    StringBuilder lines = string_builder_create(4096, &files.arena);
    constexpr uint32_t CARET_COUNT = 600;
    for (uint32_t line = 0; line < CARET_COUNT; line += 1) string_builder_append(&lines, string_literal("x\n"));
    path = test_path(&files, "many.txt");
    CHECK(test_file_write(path, string_builder_string(&lines)));
    app_begin(1200, 700, 1.0f, &path, 1);
    for (uint32_t caret = 1; caret < CARET_COUNT; caret += 1) send_key(Key::Down, MODIFIER_OPTION | MODIFIER_COMMAND);
    CHECK(shown_view()->selections.count == CARET_COUNT);
    memset(large, 'b', large_size);
    uint64_t caret_counts[] = {CARET_COUNT, 16};
    for (uint64_t caret_count : caret_counts) {
        if (caret_count < CARET_COUNT) {
            send_key(Key::Escape, 0);
            send_key(Key::Up, MODIFIER_COMMAND);
            for (uint32_t caret = 1; caret < caret_count; caret += 1)
                send_key(Key::Down, MODIFIER_OPTION | MODIFIER_COMMAND);
        }
        CHECK(platform_write_clipboard_text({large, EDITING_CLIPBOARD_SIZE_LIMIT}) == ClipboardResult::Ok);
        uint64_t size_before = active_entry()->document.size;
        uint64_t paste_start = test_thread_time_nanoseconds();
        send_key(Key::V, MODIFIER_COMMAND);
        uint64_t paste_nanoseconds = test_thread_time_nanoseconds() - paste_start;
        uint64_t size_after = active_entry()->document.size;
        bool is_pasted = size_after == size_before + caret_count * EDITING_CLIPBOARD_SIZE_LIMIT;
        bool is_refused = size_after == size_before && status_line_message(&app).size > 0;
        CHECK(is_pasted || is_refused);
        String message = status_line_message(&app);
        printf("  8 MB pasted at %llu carets: %s in %.1f ms of the main loop thread%s%.*s\n",
               (unsigned long long)caret_count, is_pasted ? "pasted" : "not pasted", (double)paste_nanoseconds / 1.0e6,
               message.size > 0 ? "; " : "", (int)message.size, (const char *)message.data);
        if (is_pasted) {
            send_key(Key::Z, MODIFIER_COMMAND);
            app_run_until_idle(&app);
            CHECK(active_entry()->document.size == size_before);
        }
    }
    app_end();
    memory_release(large, large_size);
}

int32_t main() {
    project_git_tests_begin();
    test_text_fields();
    end_test("text_fields");
    test_compositions();
    end_test("compositions");
    test_dead_keys();
    end_test("dead_keys");
    test_held_keys();
    end_test("held_keys");
    test_keys_without_binding();
    end_test("keys_without_binding");
    test_text_in_parts();
    end_test("text_in_parts");
    test_line_terminators();
    end_test("line_terminators");
    test_clipboard();
    end_test("clipboard");
    project_git_tests_end();
    return test_finish("app text input");
}
