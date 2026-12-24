#include <cstring>

#include "app/key_list.h"
#include "app/script.h"
#include "test_app_side_panel_fixture.h"

// The key list as its user meets it. Its rows are held against the key table: every command has
// one, with the keys of its bindings, and each key reads back as the binding. Its filter is held
// against strcasestr, and what it draws against the rows that remain. A row of a command that is
// chosen executes the command (tests/test_app_key_table.cpp chooses every one and compares with
// the key). Every hint is done once here, so that none tells of a key that does something else,
// and README.md names the keys of each.

constexpr uint32_t LINE_COUNT = 40;

static KeyListRow built_rows[KEY_LIST_ROW_LIMIT];
static uint8_t built_keys[KEY_LIST_KEYS_SIZE_LIMIT];
static uint32_t built_row_count;
// The hints that a test did (hint_done), by the index of their rows.
static bool is_hint_done[KEY_LIST_ROW_LIMIT];

static const KeyList *list() {
    return &app.key_list;
}

static const char *c_text(String text) {
    static char buffers[4][512];
    static uint32_t next_buffer;
    char *buffer = buffers[next_buffer++ % 4];
    snprintf(buffer, 512, "%.*s", (int)text.size, (const char *)text.data);
    return buffer;
}

static void send_text(const char *text) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::TextInput;
    event.text = string_from_c_string(text);
    CHECK(app_event_capacity(&app) > 0);
    app_run_frame(&app, &event, 1);
    app_run_until_idle(&app);
}

// Replaces the text of the field of the popup.
static void set_text(const char *text) {
    press_key(Key::A, MODIFIER_COMMAND);
    if (text[0] == 0) {
        press_key(Key::Backspace, 0);
    } else {
        send_text(text);
    }
}

static void send_pointer_with(PlatformEventKind kind, float x, float y, uint8_t press_count, uint8_t modifiers) {
    PlatformEvent event = {};
    event.kind = kind;
    event.x = x;
    event.y = y;
    event.button = PointerButton::Left;
    event.press_count = press_count;
    event.modifiers = modifiers;
    CHECK(app_event_capacity(&app) > 0);
    app_run_frame(&app, &event, 1);
}

static void press_at(float x, float y, uint8_t press_count, uint8_t modifiers) {
    send_pointer_with(PlatformEventKind::PointerMove, x, y, 1, modifiers);
    send_pointer_with(PlatformEventKind::PointerPress, x, y, press_count, modifiers);
    send_pointer_with(PlatformEventKind::PointerRelease, x, y, press_count, modifiers);
    app_run_until_idle(&app);
}

static bool item_rectangle(uint64_t id, Rectangle *rectangle) {
    for (uint64_t index = 0; index < app.ui.items.count; index += 1) {
        if (app.ui.items.items[index].id != id) continue;
        *rectangle = app.ui.items.items[index].rectangle;
        return true;
    }
    return false;
}

static uint64_t key_list_button_id() {
    return ui_id(string_literal("status key list"), 0);
}

static uint64_t row_id(uint32_t row_index) {
    return ui_id(string_literal("key list row"), row_index);
}

static uint32_t row_of_command(Command command) {
    for (uint32_t index = 0; index < built_row_count; index += 1) {
        if (built_rows[index].command == command) return index;
    }
    return INVALID_INDEX;
}

static uint32_t row_of_hint(KeyListGroup group, const char *keys) {
    for (uint32_t index = 0; index < built_row_count; index += 1) {
        const KeyListRow *row = &built_rows[index];
        if (row->command == Command::None && row->group == group && string_equals(row->keys, string_from_c_string(keys))) {
            return index;
        }
    }
    return INVALID_INDEX;
}

// The row of the popup that is selected, as an index into its rows.
static uint32_t selected_row() {
    return list()->selected_match_index < list()->match_count ? list()->matches[list()->selected_match_index]
                                                              : INVALID_INDEX;
}

static bool popup_is_open() {
    return list()->is_open && app.focus == Focus::KeyList;
}

static bool open_popup() {
    if (!list()->is_open) press_key(Key::F1, 0);
    return popup_is_open();
}

// Selects a row of the popup, which shows all of them, with the keys.
static bool select_row(uint32_t row_index) {
    set_text("");
    press_key(Key::Up, MODIFIER_COMMAND);
    for (uint32_t step = 0; step < row_index; step += 1) press_key(Key::Down, 0);
    return selected_row() == row_index;
}

static String main_text() {
    StringBuilder text = string_builder_create(LINE_COUNT * 32, &files.arena);
    for (uint32_t line = 0; line < LINE_COUNT; line += 1) {
        char bytes[32];
        snprintf(bytes, sizeof(bytes), "word_%02u alpha beta gamma\n", line);
        string_builder_append(&text, string_from_c_string(bytes));
    }
    CHECK(!text.is_truncated);
    return string_builder_string(&text);
}

static void make_repository() {
    project_directory = join(files.directory, "keys");
    CHECK(mkdir(test_c_string(project_directory), 0755) == 0);
    CHECK(test_file_write(join(project_directory, "main.cpp"), main_text()));
    StringBuilder notes = string_builder_create(1024, &files.arena);
    for (uint32_t line = 0; line < 20; line += 1) {
        char bytes[32];
        snprintf(bytes, sizeof(bytes), "note %02u of the notes\n", line);
        string_builder_append(&notes, string_from_c_string(bytes));
    }
    CHECK(test_file_write(join(project_directory, "notes.txt"), string_builder_string(&notes)));
    make_directory("sub");
    make_file("sub/inner.txt", "inner\n");
    make_directory("many");
    for (uint32_t index = 0; index < 30; index += 1) {
        char name[32];
        snprintf(name, sizeof(name), "many/part_%02u.txt", index);
        make_file(name, "a part\n");
    }
    run_in_project("git init -q -b main . && git add -A && git commit -q -m first && git branch other");
}

// The application with the repository as its project and main.cpp, as it was committed, in the
// active tab.
static void begin(uint32_t width, uint32_t height, float scale_factor) {
    CHECK(test_file_write(join(project_directory, "main.cpp"), main_text()));
    String paths[2] = {project_directory, join(project_directory, "main.cpp")};
    app_begin(width, height, scale_factor, paths, 2);
    CHECK(app.focus == Focus::EditorArea && active_file_is("main.cpp") && !list()->is_open);
}

static const View *shown_view() {
    return &app.tabs[app_active_tab(&app)].view;
}

static const Document *shown_document() {
    return &app.documents[active_document()].document;
}

static uint64_t line_start(uint32_t line) {
    return document_line_range(shown_document(), line).start_offset;
}

static bool selection_is(uint64_t anchor_offset, uint64_t caret_offset) {
    const View *view = shown_view();
    const Selection *selection = &view->selections.items[view->main_selection_index];
    bool is_expected = selection->anchor_offset == anchor_offset && selection->caret_offset == caret_offset;
    if (!is_expected) {
        printf("  the selection is %llu to %llu, not %llu to %llu\n", (unsigned long long)selection->anchor_offset,
               (unsigned long long)selection->caret_offset, (unsigned long long)anchor_offset,
               (unsigned long long)caret_offset);
    }
    return is_expected;
}

static bool document_has(const char *text) {
    uint64_t used_size = files.arena.used_size;
    String bytes = document_bytes(shown_document(), &files.arena);
    bool has_text_in_it = string_find(bytes, string_from_c_string(text), 0) != INVALID_OFFSET;
    arena_rewind(&files.arena, used_size);
    return has_text_in_it;
}

// Splits the keys of a row at ", " and reads each as a script does. A key that is the comma is
// followed by another comma or by the end.
static bool parse_keys(String keys, Key *parsed_keys, uint8_t *parsed_modifiers, uint32_t capacity, uint32_t *count) {
    *count = 0;
    for (uint64_t start = 0; start < keys.size;) {
        uint64_t end = start + 1;
        while (end < keys.size && !(keys.data[end] == ',' && end + 1 < keys.size && keys.data[end + 1] == ' ')) end += 1;
        if (*count == capacity) return false;
        if (!script_parse_key({keys.data + start, end - start}, &parsed_keys[*count], &parsed_modifiers[*count])) {
            return false;
        }
        *count += 1;
        start = end + 2;
    }
    return true;
}

// Every command has exactly one row, whose name is the command's and whose keys are its bindings
// that do not extend the selection, in the order of the key table; a binding that extends the
// selection is Shift with a binding that moves, which is what the hint of the moving keys says.
static void test_rows_follow_the_key_table() {
    built_row_count = key_list_build_rows(built_rows, KEY_LIST_ROW_LIMIT, built_keys, KEY_LIST_KEYS_SIZE_LIMIT);
    CHECK(built_row_count >= (uint32_t)Command::Count - 1 && built_row_count <= KEY_LIST_ROW_LIMIT);
    built_row_count = minimum(built_row_count, KEY_LIST_ROW_LIMIT);
    uint32_t binding_count = 0;
    const KeyBinding *bindings = command_key_bindings(&binding_count);

    uint32_t row_counts[(uint32_t)Command::Count] = {};
    uint32_t hint_count = 0;
    uint32_t keyless_count = 0;
    uint64_t keys_size = 0;
    for (uint32_t index = 0; index < built_row_count; index += 1) {
        const KeyListRow *row = &built_rows[index];
        printf("%-36s %-46s %s\n", c_text(row->keys), c_text(row->name), c_text(key_list_group_name(row->group)));
        CHECK(row->group < KeyListGroup::Count && row->name.size > 0 && row->command < Command::Count);
        if (row->command == Command::None) {
            hint_count += 1;
            CHECK(row->keys.size > 0);
            continue;
        }
        row_counts[(uint32_t)row->command] += 1;
        CHECK(string_equals(row->name, command_name(row->command)));
        // The keys of the commands stand in the buffer one behind the other.
        CHECK(row->keys.data == built_keys + keys_size);
        keys_size += row->keys.size;
        keyless_count += row->keys.size == 0 ? 1 : 0;

        Key keys[16];
        uint8_t modifiers[16];
        uint32_t key_count = 0;
        bool is_equal = parse_keys(row->keys, keys, modifiers, 16, &key_count);
        uint32_t key_index = 0;
        for (uint32_t binding_index = 0; binding_index < binding_count; binding_index += 1) {
            const KeyBinding *binding = &bindings[binding_index];
            if (binding->command != row->command || binding->should_extend_selection) continue;
            is_equal = is_equal && key_index < key_count && keys[key_index] == binding->key &&
                       modifiers[key_index] == binding->modifiers;
            key_index += 1;
        }
        is_equal = is_equal && key_index == key_count;
        CHECK(is_equal);
        if (!is_equal) printf("  the keys of '%s' are not its bindings: %s\n", c_text(row->name), c_text(row->keys));
    }
    for (uint32_t command = 1; command < (uint32_t)Command::Count; command += 1) {
        CHECK(row_counts[command] == 1);
        if (row_counts[command] != 1) {
            printf("  the command '%s' has %u rows\n", c_text(command_name((Command)command)), row_counts[command]);
        }
    }
    CHECK(row_counts[0] == 0 && hint_count > 20 && hint_count + (uint32_t)Command::Count - 1 == built_row_count);
    // No command is left without a key that the list could show.
    CHECK(keyless_count == 0);

    uint32_t extending_count = 0;
    for (uint32_t index = 0; index < binding_count; index += 1) {
        const KeyBinding *binding = &bindings[index];
        if (!binding->should_extend_selection) continue;
        extending_count += 1;
        bool has_plain_binding = false;
        for (uint32_t other_index = 0; other_index < binding_count; other_index += 1) {
            const KeyBinding *other = &bindings[other_index];
            has_plain_binding = has_plain_binding ||
                                (!other->should_extend_selection && other->command == binding->command &&
                                 other->key == binding->key && other->modifiers == (binding->modifiers & ~MODIFIER_SHIFT));
        }
        uint32_t row_index = row_of_command(binding->command);
        bool is_told = (binding->modifiers & MODIFIER_SHIFT) != 0 && has_plain_binding && row_index != INVALID_INDEX &&
                       built_rows[row_index].group == KeyListGroup::Moving;
        CHECK(is_told);
        if (!is_told) printf("  no row tells of the binding %u, which extends the selection\n", index);
    }
    CHECK(extending_count > 0 && row_of_hint(KeyListGroup::Moving, "Shift") != INVALID_INDEX);

    for (uint32_t group = 0; group < (uint32_t)KeyListGroup::Count; group += 1) {
        String name = key_list_group_name((KeyListGroup)group);
        CHECK(name.size > 0);
        for (uint32_t other = 0; other < group; other += 1) {
            CHECK(!string_equals(name, key_list_group_name((KeyListGroup)other)));
        }
    }
    printf("%u rows of at most %u: %u commands and %u hints; their keys take %llu bytes of %u\n", built_row_count,
           KEY_LIST_ROW_LIMIT, built_row_count - hint_count, hint_count, (unsigned long long)keys_size,
           KEY_LIST_KEYS_SIZE_LIMIT);

    // With less room: the same count, the rows and keys that fit, and nothing beyond either.
    constexpr uint32_t FEW_ROW_COUNT = 5;
    constexpr uint32_t FEW_KEYS_SIZE = 24;
    KeyListRow few_rows[FEW_ROW_COUNT + 2];
    uint8_t few_keys[FEW_KEYS_SIZE + 8];
    memset(few_rows, 0xEE, sizeof(few_rows));
    memset(few_keys, 0xA5, sizeof(few_keys));
    CHECK(key_list_build_rows(few_rows, FEW_ROW_COUNT, few_keys, FEW_KEYS_SIZE) == built_row_count);
    for (uint32_t index = 0; index < FEW_ROW_COUNT; index += 1) {
        const KeyListRow *row = &few_rows[index];
        const KeyListRow *whole = &built_rows[index];
        CHECK(row->command == whole->command && row->group == whole->group && string_equals(row->name, whole->name));
        CHECK(row->keys.size <= whole->keys.size && memcmp(row->keys.data, whole->keys.data, row->keys.size) == 0);
        if (row->command != Command::None) {
            CHECK(row->keys.data >= few_keys && row->keys.data + row->keys.size <= few_keys + FEW_KEYS_SIZE);
        }
    }
    for (uint64_t offset = 0; offset < 2 * sizeof(KeyListRow); offset += 1) {
        CHECK(((const uint8_t *)&few_rows[FEW_ROW_COUNT])[offset] == 0xEE);
    }
    for (uint32_t offset = FEW_KEYS_SIZE; offset < sizeof(few_keys); offset += 1) CHECK(few_keys[offset] == 0xA5);
    CHECK(key_list_build_rows(nullptr, 0, nullptr, 0) == built_row_count);
}

static String key_text(Key key, uint8_t modifiers) {
    static uint8_t bytes[64];
    StringBuilder text = {bytes, 0, sizeof(bytes), false};
    script_append_key(&text, key, modifiers);
    CHECK(!text.is_truncated);
    return string_builder_string(&text);
}

// A key is written as a script reads it: every key with every set of modifiers reads back as itself.
static void test_key_texts() {
    for (uint32_t key = 1; key < (uint32_t)Key::Count; key += 1) {
        for (uint32_t modifiers = 0; modifiers < 16; modifiers += 1) {
            String text = key_text((Key)key, (uint8_t)modifiers);
            Key parsed_key = Key::None;
            uint8_t parsed_modifiers = 0xFF;
            bool is_read_back = script_parse_key(text, &parsed_key, &parsed_modifiers) && parsed_key == (Key)key &&
                                parsed_modifiers == modifiers;
            CHECK(is_read_back);
            if (!is_read_back)
                printf("  '%s' does not read back as the key %u with the modifiers %u\n", c_text(text), key, modifiers);
        }
    }
    uint8_t all = MODIFIER_SHIFT | MODIFIER_CONTROL | MODIFIER_OPTION | MODIFIER_COMMAND;
    CHECK(string_equals(key_text(Key::G, all), string_literal("Control+Option+Shift+Command+G")));
    CHECK(string_equals(key_text(Key::Equal, MODIFIER_COMMAND), string_literal("Command+=")));
    CHECK(string_equals(key_text(Key::Digit1, MODIFIER_COMMAND), string_literal("Command+1")));
    CHECK(string_equals(key_text(Key::Plus, MODIFIER_COMMAND), string_literal("Command+Plus")));
    CHECK(string_equals(key_text(Key::Tab, MODIFIER_CONTROL | MODIFIER_SHIFT), string_literal("Control+Shift+Tab")));
    CHECK(string_equals(key_text(Key::F1, 0), string_literal("F1")));
    // What is no key is written as one name, and nothing is written beyond the room there is.
    CHECK(key_text((Key)250, 0).size > 0);
    uint8_t bytes[8];
    memset(bytes, 0xA5, sizeof(bytes));
    StringBuilder few = {bytes, 0, 4, false};
    script_append_key(&few, Key::PageDown, all);
    CHECK(few.is_truncated && few.size == 4 && bytes[4] == 0xA5);
}

static bool is_letter_or_digit(uint8_t byte) {
    return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || (byte >= '0' && byte <= '9');
}

// Whether `section` names `key` as a whole: "Tab" is not named by "Shift+Tab", nor ":12" by "name:12".
static bool section_names(String section, String key) {
    for (uint64_t offset = string_find(section, key, 0); offset != INVALID_OFFSET;
         offset = string_find(section, key, offset + 1)) {
        uint8_t before = offset > 0 ? section.data[offset - 1] : ' ';
        uint8_t behind = offset + key.size < section.size ? section.data[offset + key.size] : ' ';
        if (is_letter_or_digit(before) || before == '+' || before == ':') continue;
        if (is_letter_or_digit(behind) || behind == '+') continue;
        return true;
    }
    return false;
}

// The Keys section of README.md names the keys of every hint, the key of the key list, its button
// and the popup itself.
static void test_readme_names_the_hints() {
    // README.md lies beside the directory of this file.
    String path = string_from_c_string(__FILE__);
    for (uint32_t separator_count = 0; separator_count < 2 && path.size > 0;) {
        path.size -= 1;
        if (path.data[path.size] == '/') separator_count += 1;
    }
    String readme = {};
    test_file_read(path_join(path, string_literal("README.md"), &files.arena), &files.arena, &readme);
    CHECK(readme.data != nullptr);
    uint64_t start_offset = string_find(readme, string_literal("\n## Keys\n"), 0);
    uint64_t end_offset =
        start_offset == INVALID_OFFSET ? INVALID_OFFSET : string_find(readme, string_literal("\n## "), start_offset + 1);
    CHECK(end_offset != INVALID_OFFSET);
    if (end_offset == INVALID_OFFSET) return;
    String section = string_slice(readme, start_offset, end_offset);

    uint32_t named_count = 0;
    for (uint32_t index = 0; index < built_row_count; index += 1) {
        const KeyListRow *row = &built_rows[index];
        if (row->command != Command::None) continue;
        for (uint64_t start = 0; start < row->keys.size;) {
            uint64_t end = string_find(row->keys, string_literal(", "), start);
            if (end == INVALID_OFFSET) end = row->keys.size;
            String key = string_slice(row->keys, start, end);
            bool is_named = section_names(section, key);
            CHECK(is_named);
            if (!is_named) {
                printf("  README.md does not name '%s' (%s, %s)\n", c_text(key), c_text(row->name),
                       c_text(key_list_group_name(row->group)));
            }
            named_count += 1;
            start = end + 2;
        }
    }
    CHECK(named_count > 30);

    uint32_t binding_count = 0;
    const KeyBinding *bindings = command_key_bindings(&binding_count);
    uint32_t key_count = 0;
    for (uint32_t index = 0; index < binding_count; index += 1) {
        if (bindings[index].command != Command::ShowKeyList) continue;
        CHECK(section_names(section, key_text(bindings[index].key, bindings[index].modifiers)));
        key_count += 1;
    }
    CHECK(key_count > 0);
    CHECK(string_find(section, string_literal("key list"), 0) != INVALID_OFFSET);
    CHECK(string_find(section, string_literal("`?`"), 0) != INVALID_OFFSET);
}

// The model of the filter: the rows whose keys, name or group contain the text, by strcasestr.
static uint32_t model_matches(const char *text, uint32_t *matches) {
    uint32_t count = 0;
    for (uint32_t index = 0; index < built_row_count; index += 1) {
        const KeyListRow *row = &built_rows[index];
        if (strcasestr(c_text(row->keys), text) == nullptr && strcasestr(c_text(row->name), text) == nullptr &&
            strcasestr(c_text(key_list_group_name(row->group)), text) == nullptr) {
            continue;
        }
        matches[count] = index;
        count += 1;
    }
    return count;
}

static bool matches_are(const char *text) {
    uint32_t expected[KEY_LIST_ROW_LIMIT];
    uint32_t expected_count = model_matches(text, expected);
    bool is_equal = list()->match_count == expected_count;
    for (uint32_t index = 0; index < expected_count && is_equal; index += 1) {
        is_equal = list()->matches[index] == expected[index];
    }
    if (!is_equal) printf("  '%s' leaves %u rows, and the model %u\n", text, list()->match_count, expected_count);
    return is_equal;
}

// Whether `text` is drawn somewhere in the frame in `color`.
static bool frame_has_text(String text, ThemeColor color) {
    Color text_color = theme_color(color);
    Cluster first = cluster_next(text.data, text.size);
    AtlasGlyph glyph = glyph_of_color({text.data, first.size}, first.cell_count, FontStyle::Regular, text_color);
    for (uint64_t index = 0; index < app.draw_list.instances.count; index += 1) {
        const DrawInstance *instance = &app.draw_list.instances.items[index];
        if (instance->kind == DrawKind::Rectangle || !color_equals(instance->color, text_color)) continue;
        if (instance->atlas_x != (float)glyph.atlas_x || instance->atlas_y != (float)glyph.atlas_y) continue;
        if (has_text(instance->x - (float)glyph.offset_x, instance->y - (float)glyph.offset_y, text, FontStyle::Regular,
                     text_color)) {
            return true;
        }
    }
    return false;
}

// What the popup shows of its rows: the rows that remain, as many as fit and the selected one
// among them, each with its keys, its name and its group in their columns, the selected one
// marked; and below them how many remain and what the selected row is.
static bool popup_shows_its_rows() {
    run_idle();
    const KeyList *state = list();
    const UiMetrics *metrics = &app.ui.metrics;
    Rectangle rows_rectangle = {};
    if (!item_rectangle(ui_id(string_literal("key list rows"), 0), &rows_rectangle)) return false;
    uint32_t group_cell_count = 0;
    for (uint32_t group = 0; group < (uint32_t)KeyListGroup::Count; group += 1) {
        group_cell_count = maximum(group_cell_count, text_cell_count(key_list_group_name((KeyListGroup)group)));
    }
    uint32_t keys_cell_count = 0;
    for (uint32_t index = 0; index < built_row_count; index += 1) {
        keys_cell_count = maximum(keys_cell_count, text_cell_count(built_rows[index].keys));
    }
    bool is_shown = true;
    uint32_t drawn_count = 0;
    uint32_t first_drawn_match = INVALID_INDEX;
    bool is_selected_drawn = false;
    for (uint32_t match_index = 0; match_index < state->match_count; match_index += 1) {
        uint32_t row_index = state->matches[match_index];
        const KeyListRow *row = &built_rows[row_index];
        Rectangle rectangle = {};
        if (!item_rectangle(row_id(row_index), &rectangle) || rectangle.height < metrics->row_height) continue;
        if (first_drawn_match == INVALID_INDEX) first_drawn_match = match_index;
        // The rows that are drawn are neighbours.
        is_shown = is_shown && match_index == first_drawn_match + drawn_count;
        drawn_count += 1;
        float text_x = rectangle.x + metrics->cell_width;
        float text_y = rectangle.y + metrics->padding_y;
        uint32_t text_cell_limit = (uint32_t)(rectangle.width / metrics->cell_width) - 2;
        float name_x = text_x + (float)(keys_cell_count + 2) * metrics->cell_width;
        float group_x = text_x + (float)(text_cell_limit - group_cell_count) * metrics->cell_width;
        bool is_row_shown =
            has_text(text_x, text_y, row->keys, FontStyle::Regular, theme_color(ThemeColor::AccentText)) &&
            has_text(name_x, text_y, row->name, FontStyle::Regular, theme_color(ThemeColor::Text)) &&
            has_text(group_x, text_y, key_list_group_name(row->group), FontStyle::Regular, theme_color(ThemeColor::TextDim));
        bool is_selected = match_index == state->selected_match_index;
        bool is_marked = has_rectangle(rectangle, theme_color(ThemeColor::ListRowBackgroundSelected));
        is_row_shown = is_row_shown && is_marked == is_selected;
        if (is_selected) {
            is_selected_drawn = rectangle.y >= rows_rectangle.y &&
                                rectangle.y + rectangle.height <= rows_rectangle.y + rows_rectangle.height;
        }
        if (!is_row_shown) printf("  the row '%s' is not shown as it is\n", c_text(row->name));
        is_shown = is_shown && is_row_shown;
    }
    uint32_t fitting_count = (uint32_t)(rows_rectangle.height / metrics->row_height);
    uint32_t expected_count = minimum(state->match_count, fitting_count);
    if (drawn_count != expected_count) printf("  %u rows are drawn, not %u\n", drawn_count, expected_count);
    is_shown = is_shown && fitting_count <= KEY_LIST_VISIBLE_ROW_LIMIT;
    is_shown = is_shown && drawn_count == expected_count && (state->match_count == 0 || is_selected_drawn);
    // No row that the text does not leave is drawn.
    uint32_t item_count = 0;
    for (uint32_t row_index = 0; row_index < built_row_count; row_index += 1) {
        Rectangle rectangle = {};
        item_count += item_rectangle(row_id(row_index), &rectangle) ? 1 : 0;
    }
    is_shown = is_shown && item_count >= drawn_count && item_count <= drawn_count + 1;

    char note[64];
    snprintf(note, sizeof(note), "%u of %u", state->match_count, built_row_count);
    bool has_note = frame_has_text(string_from_c_string(note), ThemeColor::TextDim);
    if (!has_note) printf("  '%s' is not shown\n", note);
    const char *line = "no row contains the text";
    if (state->match_count > 0) {
        line = built_rows[selected_row()].command == Command::None ? "the selected row is a hint: nothing to execute"
                                                                   : "Return executes the selected command";
    }
    bool has_line = frame_has_text(string_from_c_string(line), ThemeColor::TextDim);
    if (!has_line) printf("  '%s' is not shown\n", line);
    return is_shown && has_note && has_line;
}

// The `?` button stands at the right end of the status line and opens the popup, as F1 does; the
// popup closes with Escape, with F1, with a press beside it and with a press on the button under
// it, and gives the focus back to who had it.
static void test_opening_and_closing() {
    begin(1600, 1000, 1.0f);
    run_idle();
    Rectangle button = {};
    Rectangle status_line = app.layout.status_line;
    CHECK(item_rectangle(key_list_button_id(), &button));
    CHECK(button.x + button.width == status_line.x + status_line.width && button.y >= status_line.y &&
          button.y + button.height == status_line.y + status_line.height && button.width >= app.ui.metrics.cell_width);
    CHECK(frame_has_text(string_literal("?"), ThemeColor::Text));

    press_item(key_list_button_id(), PointerButton::Left);
    CHECK(popup_is_open() && list()->row_count == built_row_count && list()->match_count == built_row_count);
    CHECK(list()->selected_match_index == 0 && ui_text_field_text(&list()->field).size == 0);
    for (uint32_t index = 0; index < built_row_count && index < list()->row_count; index += 1) {
        const KeyListRow *row = &list()->rows[index];
        const KeyListRow *built = &built_rows[index];
        CHECK(row->command == built->command && row->group == built->group && string_equals(row->keys, built->keys) &&
              string_equals(row->name, built->name));
    }
    CHECK(popup_shows_its_rows());
    save_frame("key_list");
    // In a window with room for them the popup shows KEY_LIST_VISIBLE_ROW_LIMIT rows, and every
    // row of the list whole: page by page to the last one.
    Rectangle rows = {};
    CHECK(item_rectangle(ui_id(string_literal("key list rows"), 0), &rows));
    CHECK((uint32_t)(rows.height / app.ui.metrics.row_height) == KEY_LIST_VISIBLE_ROW_LIMIT);
    for (uint32_t page = 0; page < built_row_count && list()->selected_match_index + 1 < built_row_count; page += 1) {
        press_key(Key::PageDown, 0);
        CHECK(popup_shows_its_rows());
    }
    CHECK(list()->selected_match_index + 1 == built_row_count);
    press_key(Key::Escape, 0);
    CHECK(!list()->is_open && app.focus == Focus::EditorArea);

    CHECK(open_popup());
    press_key(Key::F1, 0);
    CHECK(!list()->is_open && app.focus == Focus::EditorArea);

    // A press beside the popup closes it, and what lies there does not react: neither the x of
    // the tab nor the button that opened the popup.
    CHECK(open_popup());
    uint32_t tab_count = app.projects[app.active_project_index].tab_count;
    press_at(app.layout.tab_strip.x + 30.0f, app.layout.tab_strip.y + app.layout.tab_strip.height / 2.0f, 1, 0);
    CHECK(!list()->is_open && app.focus == Focus::EditorArea);
    CHECK(app.projects[app.active_project_index].tab_count == tab_count && active_file_is("main.cpp"));
    CHECK(open_popup());
    press_at(button.x + button.width / 2.0f, button.y + button.height / 2.0f, 1, 0);
    CHECK(!list()->is_open && app.focus == Focus::EditorArea);
    // The next press on the button opens it again.
    press_at(button.x + button.width / 2.0f, button.y + button.height / 2.0f, 1, 0);
    CHECK(popup_is_open());
    press_key(Key::Escape, 0);

    // From the side panel and from the find strip, by the key and by the button.
    CHECK(run("key Shift+Command+E\nwait") && app.focus == Focus::SidePanel);
    CHECK(open_popup() && list()->focus_before == Focus::SidePanel);
    press_key(Key::Escape, 0);
    CHECK(!list()->is_open && app.focus == Focus::SidePanel);
    press_item(key_list_button_id(), PointerButton::Left);
    CHECK(popup_is_open());
    press_key(Key::F1, 0);
    CHECK(!list()->is_open && app.focus == Focus::SidePanel);
    CHECK(run("key Escape\nkey Command+F\nwait") && app.focus == Focus::FindStrip);
    CHECK(open_popup() && list()->focus_before == Focus::FindStrip);
    press_key(Key::Escape, 0);
    CHECK(!list()->is_open && app.focus == Focus::FindStrip && app.find_strip.is_open);
    press_item(key_list_button_id(), PointerButton::Left);
    CHECK(popup_is_open());
    press_key(Key::Escape, 0);
    CHECK(app.focus == Focus::FindStrip && run("key Escape\nwait") && app.focus == Focus::EditorArea);

    // What the popup typed and where its rows stood is gone when it opens again.
    CHECK(open_popup());
    send_text("find");
    press_key(Key::Down, 0);
    press_key(Key::Down, 0);
    CHECK(list()->selected_match_index == 2 && list()->match_count < built_row_count);
    press_key(Key::Escape, 0);
    CHECK(open_popup() && list()->match_count == built_row_count && list()->selected_match_index == 0);
    CHECK(ui_text_field_text(&list()->field).size == 0 && list()->scroll_y == 0.0);
    press_key(Key::Escape, 0);
    CHECK(shown_document()->size == main_text().size && !app_document_is_unsaved(&app, active_document()));
    app_end();
}

// The popup opens over no other popup, closes when another part takes the focus, and stays under
// a question, which has the keys until it is answered.
static void test_other_popups() {
    begin(1600, 1000, 1.0f);
    const char *const opening[] = {"key Command+P\nwait", "key Shift+Command+B\nwait", "key Control+G\nwait",
                                   "text !\nkey Command+W\nwait"};
    const char *const closing[] = {"key Escape\nwait", "key Escape\nwait", "key Escape\nwait",
                                   "answer Cancel\nwait\nkey Command+Z\nwait"};
    const Focus focuses[] = {Focus::QuickOpen, Focus::BasePicker, Focus::FindStrip, Focus::Question};
    for (uint32_t popup = 0; popup < 4; popup += 1) {
        CHECK(run(opening[popup]) && app.focus == focuses[popup]);
        bool is_other_open = app.quick_open.is_open || app.git_tables.base_picker.is_open ||
                             app.find_strip.is_line_popup_open || app.question.is_open;
        CHECK(is_other_open);
        // Its key goes to the popup that is open, its button lies under that popup, and the
        // command itself is refused.
        press_key(Key::F1, 0);
        CHECK(!list()->is_open && app.focus == focuses[popup]);
        Rectangle button = {};
        CHECK(item_rectangle(key_list_button_id(), &button));
        send_pointer_with(PlatformEventKind::PointerMove, button.x + button.width / 2.0f, button.y + button.height / 2.0f, 1,
                          0);
        send_pointer_with(PlatformEventKind::PointerPress, button.x + button.width / 2.0f, button.y + button.height / 2.0f,
                          1, 0);
        app_run_until_idle(&app);
        CHECK(!list()->is_open);
        send_pointer_with(PlatformEventKind::PointerRelease, button.x + button.width / 2.0f, button.y + button.height / 2.0f,
                          1, 0);
        app_run_until_idle(&app);
        CHECK(!list()->is_open);
        // The press beside it closed a popup that closes so; a question stays.
        if (app.focus != focuses[popup]) CHECK(run(opening[popup]) && app.focus == focuses[popup]);
        CHECK(!key_list_handle_command(&app, Command::ShowKeyList) && !list()->is_open && app.focus == focuses[popup]);
        CHECK(run(closing[popup]) && app.focus == Focus::EditorArea);
    }
    CHECK(!key_list_handle_command(&app, Command::Save));

    // Another part takes the focus.
    CHECK(open_popup());
    app.focus = Focus::EditorArea;
    run_idle();
    CHECK(!list()->is_open && app.focus == Focus::EditorArea);

    // A question over it.
    CHECK(open_popup());
    press_key(Key::Down, 0);
    QuestionOptions options = {};
    options.owner = QuestionOwner::Session;
    options.topic = 0x7FFF;
    options.text = string_literal("A question over the key list?");
    options.button_labels[0] = string_literal("Yes");
    options.button_labels[1] = string_literal("Cancel");
    options.button_count = 2;
    CHECK(question_open(&app, &options));
    run_idle();
    CHECK(list()->is_open && app.focus == Focus::Question && list()->selected_match_index == 1);
    press_key(Key::Down, 0);
    press_key(Key::F1, 0);
    send_text("x");
    CHECK(list()->is_open && app.focus == Focus::Question && list()->selected_match_index == 1);
    CHECK(ui_text_field_text(&list()->field).size == 0);
    question_close(&app, QuestionOwner::Session);
    run_idle();
    CHECK(popup_is_open());
    press_key(Key::Down, 0);
    CHECK(list()->selected_match_index == 2 && popup_shows_its_rows());
    press_key(Key::Escape, 0);
    CHECK(!list()->is_open && app.focus == Focus::EditorArea);
    app_end();
}

// The text of the field leaves the rows that contain it, in their keys, their name or their
// group, whatever the case of its letters; the first of them is selected.
static void test_filter() {
    begin(3200, 2000, 2.0f);
    CHECK(open_popup());
    const char *const texts[] = {"wrap",
                                 "WRAP",
                                 "Command+S",
                                 "command+s",
                                 "in the find strip",
                                 "pointer",
                                 "find",
                                 "F1",
                                 "shift",
                                 ",",
                                 ", ",
                                 "+",
                                 " ",
                                 "12",
                                 ":12",
                                 "zzzz",
                                 "e",
                                 "Tab",
                                 "selected row",
                                 "view",
                                 "files and tabs",
                                 "\xC3\xA9",
                                 "name:12:5",
                                 "Control+Shift+Tab, Shift+Command+["};
    for (const char *text : texts) {
        press_key(Key::End, 0);
        set_text(text);
        CHECK(string_equals(ui_text_field_text(&list()->field), string_from_c_string(text)));
        CHECK(matches_are(text));
        CHECK(list()->selected_match_index == 0 && list()->scroll_y == 0.0);
        CHECK(popup_shows_its_rows());
    }
    CHECK(list()->match_count == 1 && built_rows[selected_row()].command == Command::PreviousTab);
    set_text("zzzz");
    CHECK(list()->match_count == 0 && selected_row() == INVALID_INDEX);
    // Nothing to move to and nothing to choose.
    const Key keys[] = {Key::Down, Key::Up, Key::PageDown, Key::PageUp, Key::Home, Key::End, Key::Return};
    for (Key key : keys) press_key(key, 0);
    CHECK(popup_is_open() && list()->match_count == 0 && list()->selected_match_index == 0);

    // The text grows and shrinks by a letter; the keys of the field are the field's.
    set_text("");
    const char *typed = "toggle";
    for (uint32_t size = 1; size <= strlen(typed); size += 1) {
        char letter[2] = {typed[size - 1], 0};
        send_text(letter);
        char prefix[16];
        snprintf(prefix, sizeof(prefix), "%.*s", (int)size, typed);
        CHECK(matches_are(prefix) && list()->selected_match_index == 0);
    }
    press_key(Key::Down, 0);
    CHECK(list()->selected_match_index == 1);
    press_key(Key::Backspace, 0);
    CHECK(matches_are("toggl") && list()->selected_match_index == 0);
    press_key(Key::Left, MODIFIER_SHIFT);
    press_key(Key::Left, MODIFIER_SHIFT);
    press_key(Key::Delete, 0);
    CHECK(matches_are("tog") && popup_shows_its_rows());

    // The clipboard of the field.
    press_key(Key::A, MODIFIER_COMMAND);
    press_key(Key::C, MODIFIER_COMMAND);
    String clipboard = {};
    CHECK(platform_read_clipboard_text(&files.arena, &clipboard) == ClipboardResult::Ok &&
          string_equals(clipboard, string_literal("tog")));
    press_key(Key::X, MODIFIER_COMMAND);
    CHECK(ui_text_field_text(&list()->field).size == 0 && list()->match_count == built_row_count);
    CHECK(platform_write_clipboard_text(string_literal("soft WRAP")) == ClipboardResult::Ok);
    press_key(Key::V, MODIFIER_COMMAND);
    CHECK(string_equals(ui_text_field_text(&list()->field), string_literal("soft WRAP")) && matches_are("soft wrap"));
    CHECK(list()->match_count == 1 && built_rows[selected_row()].command == Command::ToggleSoftWrap);
    // A megabyte in the clipboard: the field takes what a text field has room for, which no row
    // contains, and nothing is said.
    static uint8_t megabyte[1 << 20];
    memset(megabyte, 'e', sizeof(megabyte));
    CHECK(platform_write_clipboard_text({megabyte, sizeof(megabyte)}) == ClipboardResult::Ok);
    press_key(Key::A, MODIFIER_COMMAND);
    press_key(Key::V, MODIFIER_COMMAND);
    uint64_t field_size = ui_text_field_text(&list()->field).size;
    CHECK(field_size > 100 && field_size <= UI_TEXT_FIELD_SIZE_LIMIT && list()->match_count == 0 && popup_is_open());
    CHECK(app.status_line.message_size == 0 && app.frame_arena.used_size == 0 && popup_shows_its_rows());
    press_key(Key::Escape, 0);
    CHECK(shown_document()->size == main_text().size && !app.settings.should_wrap_lines);
    app_end();
}

// The keys that move the selected row, against a counter that stops at both ends, over all rows
// and over those that a text leaves; the selected row is in view after each.
static void test_selection_keys() {
    begin(1600, 1000, 1.0f);
    CHECK(open_popup());
    uint64_t seed = 0x4B4C;
    const char *const texts[] = {"", "e", "Command", "toggle", "wrap", "zzzz"};
    for (const char *text : texts) {
        set_text(text);
        int64_t match_count = list()->match_count;
        int64_t selected = 0;
        for (uint32_t step = 0; step < 400; step += 1) {
            uint32_t choice = (uint32_t)(random_next(&seed) % 10);
            int64_t page = KEY_LIST_VISIBLE_ROW_LIMIT - 1;
            switch (choice) {
            case 0:
            case 1: press_key(Key::Down, 0), selected += 1; break;
            case 2:
            case 3: press_key(Key::Up, 0), selected -= 1; break;
            case 4: press_key(Key::PageDown, 0), selected += page; break;
            case 5: press_key(Key::PageUp, 0), selected -= page; break;
            case 6: press_key(Key::Home, 0), selected = 0; break;
            case 7: press_key(Key::End, 0), selected = match_count - 1; break;
            case 8: press_key(Key::Up, MODIFIER_COMMAND), selected = 0; break;
            default: press_key(Key::Down, MODIFIER_COMMAND), selected = match_count - 1; break;
            }
            selected = maximum<int64_t>(minimum(selected, match_count - 1), 0);
            bool is_expected = list()->selected_match_index == (uint32_t)selected && popup_is_open();
            CHECK(is_expected);
            if (!is_expected) break;
            if (step % 8 == 0) CHECK(popup_shows_its_rows());
        }
        CHECK(popup_shows_its_rows());
    }
    // The wheel scrolls the rows and leaves the selected one where it is in the list.
    set_text("");
    press_key(Key::Up, MODIFIER_COMMAND);
    Rectangle rows = {};
    CHECK(item_rectangle(ui_id(string_literal("key list rows"), 0), &rows));
    PlatformEvent scroll = {};
    scroll.kind = PlatformEventKind::Scroll;
    scroll.x = rows.x + rows.width / 2.0f;
    scroll.y = rows.y + rows.height / 2.0f;
    scroll.delta_y = -5.0f * app.ui.metrics.row_height;
    send_pointer_with(PlatformEventKind::PointerMove, scroll.x, scroll.y, 1, 0);
    app_run_until_idle(&app);
    app_run_frame(&app, &scroll, 1);
    app_run_until_idle(&app);
    CHECK(list()->scroll_y == 5.0 * (double)app.ui.metrics.row_height && list()->selected_match_index == 0);
    Rectangle row = {};
    CHECK(!item_rectangle(row_id(0), &row) && item_rectangle(row_id(5), &row) && row.y == rows.y);
    // A key that moves the selected row brings it back into view.
    press_key(Key::Down, 0);
    CHECK(list()->selected_match_index == 1 && item_rectangle(row_id(1), &row) && row.y == rows.y);
    scroll.delta_y = -100000.0f;
    app_run_frame(&app, &scroll, 1);
    app_run_until_idle(&app);
    double scroll_limit = (double)built_row_count * (double)app.ui.metrics.row_height - (double)rows.height;
    CHECK(list()->scroll_y == scroll_limit && item_rectangle(row_id(built_row_count - 1), &row));
    press_key(Key::Escape, 0);
    app_end();
}

// Return and a press choose the row: a command is executed when the popup has closed, with the
// focus where it was or, for a command of the editor area, there; a hint stays.
static void test_choosing() {
    begin(1600, 1000, 1.0f);
    // Return on the row of a command.
    CHECK(open_popup() && select_row(row_of_command(Command::ToggleSoftWrap)));
    CHECK(!app.settings.should_wrap_lines);
    press_key(Key::Return, 0);
    CHECK(!list()->is_open && app.focus == Focus::EditorArea && app.settings.should_wrap_lines);
    // A press on one.
    CHECK(open_popup());
    set_text("soft wrap");
    CHECK(list()->match_count == 1);
    press_item(row_id(row_of_command(Command::ToggleSoftWrap)), PointerButton::Left);
    CHECK(!list()->is_open && app.focus == Focus::EditorArea && !app.settings.should_wrap_lines);
    // A command that opens a popup of its own opens it over the editor area.
    CHECK(open_popup() && select_row(row_of_command(Command::QuickOpen)));
    press_key(Key::Return, 0);
    CHECK(!list()->is_open && app.quick_open.is_open && app.focus == Focus::QuickOpen);
    press_key(Key::Escape, 0);
    CHECK(!app.quick_open.is_open && app.focus == Focus::EditorArea);
    // The row of the key list itself only closes it.
    CHECK(open_popup() && select_row(row_of_command(Command::ShowKeyList)));
    press_key(Key::Return, 0);
    CHECK(!list()->is_open && app.focus == Focus::EditorArea);

    // A hint: Return leaves everything as it is, a press selects the row.
    uint32_t hint = row_of_hint(KeyListGroup::FindStrip, "Option+Command+Return");
    uint32_t other_hint = row_of_hint(KeyListGroup::FindStrip, "Command+Return");
    CHECK(hint != INVALID_INDEX && other_hint + 1 == hint);
    CHECK(open_popup() && select_row(hint));
    press_key(Key::Return, 0);
    CHECK(popup_is_open() && selected_row() == hint && list()->match_count == built_row_count);
    CHECK(popup_shows_its_rows());
    press_item(row_id(other_hint), PointerButton::Left);
    CHECK(popup_is_open() && selected_row() == other_hint && popup_shows_its_rows());
    CHECK(!app.find_strip.is_open && !app.find_strip.options.is_case_sensitive);
    CHECK(shown_document()->size == main_text().size && document_has("alpha"));
    press_key(Key::Escape, 0);

    // From the side panel: a command of the editor area finds the focus there, another one finds
    // it where it was.
    CHECK(run("key Shift+Command+E\nwait") && app.focus == Focus::SidePanel);
    CHECK(open_popup() && select_row(row_of_command(Command::SelectAll)));
    press_key(Key::Return, 0);
    CHECK(!list()->is_open && app.focus == Focus::EditorArea && selection_is(0, shown_document()->size));
    CHECK(run("key Shift+Command+E\nwait") && app.focus == Focus::SidePanel);
    CHECK(open_popup() && select_row(row_of_command(Command::ToggleSoftWrap)));
    press_key(Key::Return, 0);
    CHECK(!list()->is_open && app.focus == Focus::SidePanel && app.settings.should_wrap_lines);
    // The command that hides the side panel takes the focus from it.
    CHECK(open_popup() && select_row(row_of_command(Command::ToggleSidePanel)));
    press_key(Key::Return, 0);
    CHECK(!list()->is_open && !app.is_side_panel_visible && app.focus == Focus::EditorArea);

    // From the find strip: the next match, with the focus still in the strip.
    CHECK(run("key Command+Up\nkey Command+F\ntext beta\nwait") && app.focus == Focus::FindStrip);
    uint64_t first_match = line_start(0) + 14;
    CHECK(selection_is(first_match, first_match + 4));
    CHECK(open_popup() && select_row(row_of_command(Command::FindNext)));
    press_key(Key::Return, 0);
    CHECK(!list()->is_open && app.focus == Focus::FindStrip && selection_is(line_start(1) + 14, line_start(1) + 18));
    CHECK(run("key Escape\nwait") && app.focus == Focus::EditorArea);
    CHECK(shown_document()->size == main_text().size && !app_document_is_unsaved(&app, active_document()));
    app_end();
}

static void hint_done(KeyListGroup group, const char *keys) {
    uint32_t row_index = row_of_hint(group, keys);
    CHECK(row_index != INVALID_INDEX);
    if (row_index == INVALID_INDEX) {
        printf("  there is no hint '%s' (%s)\n", keys, c_text(key_list_group_name(group)));
        return;
    }
    is_hint_done[row_index] = true;
}

// The place in the editor area of the cell `cell` of the row `row`, a fifth into the cell.
static void cell_place(uint32_t row, uint32_t cell, float *x, float *y) {
    EditorAreaGeometry geometry =
        editor_area_geometry(&app.ui.metrics, app.layout.editor_area, document_line_count(shown_document()), &app.settings);
    *x = geometry.viewport.x + ((float)cell + 0.2f) * app.ui.metrics.cell_width;
    *y = geometry.viewport.y + ((float)row + 0.5f) * app.ui.metrics.cell_height;
}

static void test_hints_of_quick_open() {
    begin(1600, 1000, 1.0f);
    CHECK(run("key Command+P\ntext notes.txt:12\nwait\nkey Return\nwait"));
    CHECK(active_file_is("notes.txt") && selection_is(line_start(11), line_start(11)));
    hint_done(KeyListGroup::QuickOpen, "name:12");
    CHECK(run("key Command+P\ntext main.cpp:12:5\nwait\nkey Return\nwait"));
    CHECK(active_file_is("main.cpp") && selection_is(line_start(11) + 4, line_start(11) + 4));
    hint_done(KeyListGroup::QuickOpen, "name:12:5");
    CHECK(run("key Command+Up\nkey Command+P\ntext :12\nwait\nkey Return\nwait"));
    CHECK(active_file_is("main.cpp") && selection_is(line_start(11), line_start(11)));
    hint_done(KeyListGroup::QuickOpen, ":12");

    // The keys of a popup, in quick open: its rows are the tabs while its field is empty.
    CHECK(run("key Command+P\nwait") && app.quick_open.is_open && app.quick_open.selected_row == 0);
    CHECK(run("text part\nwait") && app.quick_open.selected_row == 0);
    press_key(Key::Down, 0);
    CHECK(app.quick_open.selected_row == 1);
    press_key(Key::Up, 0);
    CHECK(app.quick_open.selected_row == 0);
    press_key(Key::PageDown, 0);
    uint32_t page_row = app.quick_open.selected_row;
    CHECK(page_row > 1 && page_row < 29);
    press_key(Key::PageUp, 0);
    CHECK(app.quick_open.selected_row == 0);
    hint_done(KeyListGroup::Popup, "Up, Down, PageUp, PageDown");
    press_key(Key::Down, MODIFIER_COMMAND);
    CHECK(app.quick_open.selected_row == 29);
    press_key(Key::Up, MODIFIER_COMMAND);
    CHECK(app.quick_open.selected_row == 0);
    hint_done(KeyListGroup::Popup, "Command+Up, Command+Down");
    press_key(Key::Escape, 0);
    CHECK(!app.quick_open.is_open && app.focus == Focus::EditorArea && active_file_is("main.cpp"));
    hint_done(KeyListGroup::Popup, "Escape");
    CHECK(run("key Command+P\ntext inner\nwait\nkey Return\nwait") && active_file_is("inner.txt"));
    hint_done(KeyListGroup::Popup, "Return");
    app_end();
}

static uint32_t panel_row_of(const char *path) {
    uint32_t row_count = 0;
    SidePanelTreeKind kind = panel()->shown_tree;
    side_panel_rows(&app, app.active_project_index, kind, &row_count);
    static uint8_t bytes[4096];
    for (uint32_t row_index = 0; row_index < row_count; row_index += 1) {
        uint64_t size = 0;
        bool has_path = side_panel_row_path(&app, app.active_project_index, kind, row_index, bytes, sizeof(bytes), &size);
        if (has_path && string_equals({bytes, size}, string_from_c_string(path))) return row_index;
    }
    return INVALID_INDEX;
}

static void test_hints_of_the_side_panel() {
    begin(1600, 1000, 1.0f);
    CHECK(run("key Shift+Command+E\nwait") && app.focus == Focus::SidePanel);
    press_key(Key::Home, 0);
    uint32_t directory_row = panel_row_of("sub");
    CHECK(shown_tree()->selected_row == 0 && directory_row == 1 && panel_row_of("sub/inner.txt") == INVALID_INDEX);
    uint32_t notes_row = panel_row_of("notes.txt");
    CHECK(notes_row == 3 && panel_row_of("main.cpp") == 2);
    for (uint32_t step = 0; step < notes_row; step += 1) press_key(Key::Down, 0);
    CHECK(shown_tree()->selected_row == notes_row && active_file_is("notes.txt") && app.focus == Focus::SidePanel);
    press_key(Key::Up, 0);
    CHECK(shown_tree()->selected_row == 2 && active_file_is("main.cpp") && app.focus == Focus::SidePanel);
    press_key(Key::Up, 0);
    CHECK(shown_tree()->selected_row == directory_row && active_file_is("main.cpp") && selection_is(0, 0));
    hint_done(KeyListGroup::SidePanel, "Up, Down");
    uint32_t row_count = panel_row_count();
    press_key(Key::Right, 0);
    CHECK(panel_row_count() == row_count + 1 && panel_row_of("sub/inner.txt") == directory_row + 1);
    press_key(Key::Left, 0);
    CHECK(panel_row_count() == row_count && panel_row_of("sub/inner.txt") == INVALID_INDEX);
    hint_done(KeyListGroup::SidePanel, "Left, Right");
    for (uint32_t step = directory_row; step < notes_row; step += 1) press_key(Key::Down, 0);
    CHECK(active_file_is("notes.txt") && app.focus == Focus::SidePanel);
    press_key(Key::Return, 0);
    CHECK(active_file_is("notes.txt") && app.focus == Focus::EditorArea);
    hint_done(KeyListGroup::SidePanel, "Return");
    CHECK(run("key Shift+Command+E\nwait") && app.focus == Focus::SidePanel);
    press_key(Key::Escape, 0);
    CHECK(app.focus == Focus::EditorArea && app.is_side_panel_visible);
    hint_done(KeyListGroup::SidePanel, "Escape");

    // A press on the row of a file shows it and leaves the keys with the panel, until the pointer
    // is over the panel no more.
    uint32_t main_row = panel_row_of("main.cpp");
    CHECK(main_row != INVALID_INDEX && main_row + 1 == notes_row);
    press_row(main_row);
    CHECK(active_file_is("main.cpp") && app.focus == Focus::SidePanel && shown_tree()->selected_row == main_row);
    press_key(Key::Down, 0);
    CHECK(shown_tree()->selected_row == notes_row && active_file_is("notes.txt") && selection_is(0, 0));
    hint_done(KeyListGroup::Pointer, "press in the side panel");
    Rectangle editor_area = app.layout.editor_area;
    send_pointer(PlatformEventKind::PointerMove, editor_area.x + editor_area.width / 2.0f,
                 editor_area.y + editor_area.height / 2.0f);
    app_run_until_idle(&app);
    CHECK(app.focus == Focus::EditorArea);
    press_key(Key::Down, 0);
    CHECK(shown_tree()->selected_row == notes_row && active_file_is("notes.txt"));
    CHECK(line_start(1) > 0 && selection_is(line_start(1), line_start(1)));
    hint_done(KeyListGroup::Pointer, "pointer out of the side panel");

    // A file that a press only showed is in the preview tab, and the next one takes its place. A
    // double press on the row opens the file, which keeps the tab, and so does one on the tab.
    CHECK(panel_row_of("many") == 0 && panel_row_of("many/part_00.txt") == INVALID_INDEX);
    press_row(0);
    uint32_t first_row = panel_row_of("many/part_00.txt");
    uint32_t second_row = panel_row_of("many/part_01.txt");
    CHECK(first_row == 1 && second_row == 2);
    uint32_t tab_count = app.projects[app.active_project_index].tab_count;
    press_row(first_row);
    CHECK(active_file_is("part_00.txt") && app.tabs[app_active_tab(&app)].is_preview);
    press_row(second_row);
    uint32_t second_tab = app_active_tab(&app);
    CHECK(active_file_is("part_01.txt") && app.tabs[second_tab].is_preview);
    CHECK(app.projects[app.active_project_index].tab_count == tab_count + 1);
    float x = 0.0f;
    float y = 0.0f;
    CHECK(item_center(ui_id(string_literal("tab"), second_tab), &x, &y));
    press_at(x, y, 1, 0);
    CHECK(app.tabs[second_tab].is_preview && app.focus == Focus::EditorArea);
    press_at(x, y, 2, 0);
    CHECK(active_file_is("part_01.txt") && !app.tabs[second_tab].is_preview);
    hint_done(KeyListGroup::Pointer, "double press on a tab");
    press_row(first_row);
    uint32_t first_tab = app_active_tab(&app);
    CHECK(active_file_is("part_00.txt") && app.tabs[first_tab].is_preview);
    ListView view = list_view(panel_row_count());
    x = view.rows.x + view.rows.width / 2.0f;
    y = row_y(&view, first_row) + view.row_height / 2.0f;
    press_at(x, y, 2, 0);
    CHECK(app_active_tab(&app) == first_tab && !app.tabs[first_tab].is_preview && app.focus == Focus::SidePanel);
    CHECK(app.projects[app.active_project_index].tab_count == tab_count + 2);
    hint_done(KeyListGroup::Pointer, "double press in the side panel");
    send_pointer(PlatformEventKind::PointerMove, editor_area.x + editor_area.width / 2.0f,
                 editor_area.y + editor_area.height / 2.0f);
    app_run_until_idle(&app);
    CHECK(app.focus == Focus::EditorArea);

    // The base picker.
    CHECK(run("key Shift+Command+B\nwait") && app.git_tables.base_picker.is_open);
    bool is_merge_base = app.git_tables.base_picker.ref_base_kind == ProjectGitBaseKind::MergeBase;
    press_key(Key::Tab, 0);
    CHECK((app.git_tables.base_picker.ref_base_kind == ProjectGitBaseKind::MergeBase) != is_merge_base);
    press_key(Key::Tab, 0);
    CHECK((app.git_tables.base_picker.ref_base_kind == ProjectGitBaseKind::MergeBase) == is_merge_base);
    hint_done(KeyListGroup::BasePicker, "Tab");
    press_key(Key::Escape, 0);
    CHECK(!app.git_tables.base_picker.is_open && app.focus == Focus::EditorArea);
    app_end();
}

static void test_hints_of_the_find_strip() {
    begin(1600, 1000, 1.0f);
    CHECK(run("key Command+Up\nkey Option+Command+F\ntext beta\nwait") && app.focus == Focus::FindStrip);
    CHECK(app.find_strip.has_replacement_row && app.find_strip.focused_field == FindStripField::Pattern);
    CHECK(selection_is(line_start(0) + 14, line_start(0) + 18));
    press_key(Key::Return, 0);
    CHECK(selection_is(line_start(1) + 14, line_start(1) + 18));
    press_key(Key::Return, MODIFIER_SHIFT);
    CHECK(selection_is(line_start(0) + 14, line_start(0) + 18));
    hint_done(KeyListGroup::FindStrip, "Return, Shift+Return");

    CHECK(!app.find_strip.options.is_case_sensitive && !app.find_strip.options.is_whole_word);
    press_key(Key::C, MODIFIER_OPTION | MODIFIER_COMMAND);
    CHECK(app.find_strip.options.is_case_sensitive && !app.find_strip.options.is_whole_word);
    press_key(Key::C, MODIFIER_OPTION | MODIFIER_COMMAND);
    CHECK(!app.find_strip.options.is_case_sensitive);
    hint_done(KeyListGroup::FindStrip, "Option+Command+C");
    press_key(Key::W, MODIFIER_OPTION | MODIFIER_COMMAND);
    CHECK(app.find_strip.options.is_whole_word && !app.find_strip.options.is_case_sensitive);
    press_key(Key::W, MODIFIER_OPTION | MODIFIER_COMMAND);
    CHECK(!app.find_strip.options.is_whole_word);
    hint_done(KeyListGroup::FindStrip, "Option+Command+W");

    press_key(Key::Tab, 0);
    CHECK(app.find_strip.focused_field == FindStripField::Replacement && app.focus == Focus::FindStrip);
    send_text("BETA");
    press_key(Key::Tab, 0);
    CHECK(app.find_strip.focused_field == FindStripField::Pattern);
    hint_done(KeyListGroup::FindStrip, "Tab");

    app_run_until_idle(&app);
    CHECK(selection_is(line_start(0) + 14, line_start(0) + 18));
    press_key(Key::Return, MODIFIER_COMMAND);
    CHECK(document_has("word_00 alpha BETA gamma\nword_01 alpha beta gamma\n"));
    CHECK(selection_is(line_start(1) + 14, line_start(1) + 18));
    hint_done(KeyListGroup::FindStrip, "Command+Return");
    press_key(Key::Return, MODIFIER_OPTION | MODIFIER_COMMAND);
    CHECK(run("wait") && !document_has("beta") && document_has("word_39 alpha BETA gamma\n"));
    hint_done(KeyListGroup::FindStrip, "Option+Command+Return");
    press_key(Key::Escape, 0);
    CHECK(!app.find_strip.is_open && app.focus == Focus::EditorArea);
    hint_done(KeyListGroup::FindStrip, "Escape");

    // Shift with a key that moves.
    CHECK(run("key Command+Up\nwait") && selection_is(0, 0));
    press_key(Key::Right, MODIFIER_SHIFT);
    press_key(Key::Down, MODIFIER_SHIFT);
    CHECK(selection_is(0, line_start(1) + 1));
    hint_done(KeyListGroup::Moving, "Shift");
    app_end();
}

// The question that asks before an unsaved document is closed.
static bool ask() {
    begin(1600, 1000, 1.0f);
    bool is_asked = run("text unsaved\nwait\nkey Command+W\nwait") && app.question.is_open && app.focus == Focus::Question &&
                    app.question.button_count == 3 && app.question.default_button_index != app.question.button_count - 1;
    CHECK(is_asked);
    return is_asked;
}

static void test_hints_of_a_question() {
    if (ask()) {
        uint32_t default_button = app.question.default_button_index;
        press_key(Key::Return, 0);
        CHECK(!app.question.is_open && app.question.answer_button_index == default_button);
        hint_done(KeyListGroup::Question, "Return");
    }
    app_end();
    if (ask()) {
        uint32_t last_button = app.question.button_count - 1;
        press_key(Key::Escape, 0);
        CHECK(!app.question.is_open && app.question.answer_button_index == last_button);
        CHECK(active_file_is("main.cpp") && app_document_is_unsaved(&app, active_document()));
    }
    app_end();
    bool are_all_answered = true;
    for (uint32_t button = 0; button < 3; button += 1) {
        if (ask()) {
            char letter[2] = {(char)(app.question.button_labels[button][0] | 0x20), 0};
            send_text(letter);
            are_all_answered = are_all_answered && !app.question.is_open && app.question.answer_button_index == button;
        } else {
            are_all_answered = false;
        }
        app_end();
    }
    CHECK(are_all_answered);
    if (are_all_answered) {
        hint_done(KeyListGroup::Question, "Escape");
        hint_done(KeyListGroup::Question, "first letter");
    }
}

static void test_hints_of_the_pointer() {
    begin(1600, 1000, 1.0f);
    float x = 0.0f;
    float y = 0.0f;
    cell_place(2, 3, &x, &y);
    press_at(x, y, 1, 0);
    CHECK(selection_is(line_start(2) + 3, line_start(2) + 3) && shown_view()->selections.count == 1);
    hint_done(KeyListGroup::Pointer, "press");
    cell_place(2, 9, &x, &y);
    press_at(x, y, 1, MODIFIER_SHIFT);
    CHECK(selection_is(line_start(2) + 3, line_start(2) + 9) && shown_view()->selections.count == 1);
    hint_done(KeyListGroup::Pointer, "Shift+press");
    cell_place(4, 1, &x, &y);
    press_at(x, y, 1, MODIFIER_OPTION);
    CHECK(shown_view()->selections.count == 2);
    hint_done(KeyListGroup::Pointer, "Option+press");

    cell_place(5, 10, &x, &y);
    press_at(x, y, 1, 0);
    press_at(x, y, 2, 0);
    CHECK(shown_view()->selections.count == 1 && selection_is(line_start(5) + 8, line_start(5) + 13));
    hint_done(KeyListGroup::Pointer, "double press");
    press_at(x, y, 3, 0);
    CHECK(selection_is(line_start(5), line_start(6)));
    hint_done(KeyListGroup::Pointer, "triple press");

    float end_x = 0.0f;
    float end_y = 0.0f;
    cell_place(7, 2, &x, &y);
    cell_place(8, 9, &end_x, &end_y);
    send_pointer_with(PlatformEventKind::PointerMove, x, y, 1, 0);
    send_pointer_with(PlatformEventKind::PointerPress, x, y, 1, 0);
    send_pointer_with(PlatformEventKind::PointerMove, end_x, end_y, 1, 0);
    send_pointer_with(PlatformEventKind::PointerRelease, end_x, end_y, 1, 0);
    app_run_until_idle(&app);
    CHECK(selection_is(line_start(7) + 2, line_start(8) + 9));
    hint_done(KeyListGroup::Pointer, "drag");

    EditorAreaGeometry geometry =
        editor_area_geometry(&app.ui.metrics, app.layout.editor_area, document_line_count(shown_document()), &app.settings);
    float gutter_x = geometry.gutter.x + geometry.gutter.width / 2.0f;
    cell_place(10, 0, &x, &y);
    press_at(gutter_x, y, 1, 0);
    CHECK(selection_is(line_start(10), line_start(11)));
    cell_place(12, 0, &end_x, &end_y);
    send_pointer_with(PlatformEventKind::PointerMove, gutter_x, y, 1, 0);
    send_pointer_with(PlatformEventKind::PointerPress, gutter_x, y, 1, 0);
    send_pointer_with(PlatformEventKind::PointerMove, gutter_x, end_y, 1, 0);
    send_pointer_with(PlatformEventKind::PointerRelease, gutter_x, end_y, 1, 0);
    app_run_until_idle(&app);
    CHECK(selection_is(line_start(10), line_start(13)));
    hint_done(KeyListGroup::Pointer, "press in the gutter");
    CHECK(shown_document()->size == main_text().size && !app_document_is_unsaved(&app, active_document()));
    app_end();
}

// Every hint was done by one of the tests above.
static void test_every_hint_was_done() {
    for (uint32_t index = 0; index < built_row_count; index += 1) {
        const KeyListRow *row = &built_rows[index];
        if (row->command != Command::None) continue;
        CHECK(is_hint_done[index]);
        if (!is_hint_done[index]) {
            printf("  no test does the hint '%s' (%s, %s)\n", c_text(row->keys), c_text(row->name),
                   c_text(key_list_group_name(row->group)));
        }
    }
}

// A window too small for the popup: fewer rows and cells, no group where the names would have no
// room, and every key still works.
static void test_small_windows() {
    const uint32_t sizes[][2] = {{900, 500}, {560, 420}, {320, 240}, {200, 120}, {90, 60}};
    for (const uint32_t *size : sizes) {
        begin(size[0], size[1], 1.0f);
        press_key(Key::F1, 0);
        CHECK(popup_is_open() && list()->match_count == built_row_count);
        Rectangle window = app.layout.window;
        Rectangle field = {};
        if (item_rectangle(ui_id(string_literal("key list field"), 0), &field)) {
            CHECK(field.x >= window.x && field.x + field.width <= window.x + window.width);
        }
        bool has_group = frame_has_text(string_literal("files and tabs"), ThemeColor::TextDim);
        CHECK(has_group == (size[0] >= 900));
        press_key(Key::Down, MODIFIER_COMMAND);
        CHECK(list()->selected_match_index == built_row_count - 1);
        Rectangle rows = {};
        Rectangle row = {};
        bool has_rows =
            item_rectangle(ui_id(string_literal("key list rows"), 0), &rows) && rows.height >= app.ui.metrics.row_height;
        // The selected row is in view wherever a row fits.
        if (has_rows) {
            CHECK(item_rectangle(row_id(built_row_count - 1), &row) && row.y + row.height <= rows.y + rows.height + 0.5f);
        }
        press_key(Key::Up, MODIFIER_COMMAND);
        send_text("soft wrap");
        CHECK(list()->match_count == 1);
        press_key(Key::Return, 0);
        CHECK(!list()->is_open && app.settings.should_wrap_lines && app.focus == Focus::EditorArea);
        app_end();
    }
}

// The jobs that were started so far.
static uint64_t started_job_count() {
    pthread_mutex_lock(&app.jobs.queue.mutex);
    uint64_t count = app.jobs.queue.next_sequence;
    pthread_mutex_unlock(&app.jobs.queue.mutex);
    return count;
}

// The popup starts no job, and a frame that opens it, filters its rows, moves through all of them
// or closes it stays far below a frame at 120 Hz.
static void test_cost() {
    begin(1600, 1000, 2.0f);
    uint64_t jobs_before = started_job_count();
    uint64_t start = test_thread_time_nanoseconds();
    constexpr uint32_t ROUND_COUNT = 200;
    for (uint32_t round = 0; round < ROUND_COUNT; round += 1) {
        PlatformEvent event = key_event(Key::F1, 0);
        app_run_frame(&app, &event, 1);
        PlatformEvent text = {};
        text.kind = PlatformEventKind::TextInput;
        text.text = string_literal("e");
        app_run_frame(&app, &text, 1);
        event = key_event(Key::Down, MODIFIER_COMMAND);
        app_run_frame(&app, &event, 1);
        event = key_event(Key::Escape, 0);
        app_run_frame(&app, &event, 1);
    }
    double milliseconds = (double)(test_thread_time_nanoseconds() - start) / 1.0e6 / (double)(ROUND_COUNT * 4);
    printf("a frame that opens, filters, moves through or closes the key list: %.3f ms on average\n", milliseconds);
    CHECK(!list()->is_open && started_job_count() == jobs_before);
    if (test_is_time_judged()) CHECK(milliseconds < 4.0);
    app_end();
}

int main() {
    app_tests_begin();
    test_git_environment_set(files.user_directory);
    platform_test_silence_watches(true);
    make_repository();

    test_rows_follow_the_key_table();
    test_key_texts();
    test_readme_names_the_hints();
    test_opening_and_closing();
    test_other_popups();
    test_filter();
    test_selection_keys();
    test_choosing();
    test_hints_of_quick_open();
    test_hints_of_the_side_panel();
    test_hints_of_the_find_strip();
    test_hints_of_a_question();
    test_hints_of_the_pointer();
    test_every_hint_was_done();
    test_small_windows();
    test_cost();

    test_files_end(&files);
    return test_finish("app_key_list");
}
