#pragma once

#include <math.h>

#include "app_test_helpers.h"

// What the tests of the find strip share. The application runs headless; keys, text and the
// pointer arrive as events.

static inline FindStrip *strip() {
    return &app.find_strip;
}

static inline AppDocument *active_entry() {
    return &app.documents[active_document()];
}

static inline View *active_view() {
    return &app.tabs[app_active_tab(&app)].view;
}

static inline const Selection *main_selection() {
    const View *view = active_view();
    return &view->selections.items[view->main_selection_index];
}

static inline bool selection_is(uint64_t start_offset, uint64_t end_offset) {
    const Selection *selection = main_selection();
    uint64_t start = minimum(selection->anchor_offset, selection->caret_offset);
    uint64_t end = maximum(selection->anchor_offset, selection->caret_offset);
    if (start != start_offset || end != end_offset)
        fprintf(stderr, "the selection is [%llu, %llu)\n", (unsigned long long)start, (unsigned long long)end);
    return start == start_offset && end == end_offset;
}

static inline bool document_is(String expected) {
    uint64_t used_size = files.arena.used_size;
    String bytes = document_bytes(&active_entry()->document, &files.arena);
    bool is_expected = string_equals(bytes, expected);
    if (!is_expected && bytes.size < 300)
        fprintf(stderr, "the document holds: %.*s\n", (int)bytes.size, (const char *)bytes.data);
    arena_rewind(&files.arena, used_size);
    return is_expected;
}

static inline bool count_text_is(const char *expected) {
    uint8_t buffer[64];
    String text = find_strip_count_text(&app, buffer, sizeof(buffer));
    bool is_expected = string_equals(text, string_from_c_string(expected));
    if (!is_expected) fprintf(stderr, "the strip says: %.*s\n", (int)text.size, (const char *)text.data);
    return is_expected;
}

static String settings_path;

static inline void write_settings(const char *text) {
    CHECK(file_write_all(settings_path, string_from_c_string(text)) == FileResult::Ok);
}

static inline void begin_with_file(const char *name, String content, uint32_t width, uint32_t height, float scale_factor) {
    String path = test_path(&files, name);
    CHECK(test_file_write(path, content));
    app_begin(width, height, scale_factor, &path, 1);
    CHECK(active_document() != INVALID_INDEX && active_entry()->is_loaded);
}

static inline String pattern_text() {
    return ui_text_field_text(&strip()->pattern_field);
}

// A TextInput with any bytes, which a script step cannot carry (leading spaces, an empty text).
static inline void type_text(String text) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::TextInput;
    event.text = text;
    CHECK(app_event_capacity(&app) > 0);
    app_run_frame(&app, &event, 1);
}

static inline void press_key(Key key, uint8_t modifiers) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::KeyPress;
    event.key = key;
    event.modifiers = modifiers;
    CHECK(app_event_capacity(&app) > 0);
    app_run_frame(&app, &event, 1);
}

static inline void wait_until_idle() {
    app_run_until_idle(&app);
}

// Replaces the text of the field that has the keyboard focus.
static inline void set_field_text(String text) {
    press_key(Key::A, MODIFIER_COMMAND);
    if (text.size > 0) {
        type_text(text);
    } else {
        press_key(Key::Backspace, 0);
    }
}

// Call first in main, after app_tests_begin.
static inline bool find_tests_begin() {
    String settings_directory = {};
    CHECK(user_directory_path(UserDirectory::Settings, &files.arena, &settings_directory) == FileResult::Ok);
    // The settings are written there, so it must be the directory of this test and nothing else.
    if (!string_starts_with(settings_directory, files.user_directory)) {
        fprintf(stderr, "the settings directory is not inside the test directory\n");
        return false;
    }
    settings_path = join(settings_directory, "settings");
    return true;
}
