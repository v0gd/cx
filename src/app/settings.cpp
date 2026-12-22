#include "app/settings.h"

#include "base/string.h"
#include "render/glyph_atlas.h"

static const char DEFAULT_SETTINGS_TEXT[] = R"(# Settings of cx. This file is read at start and again whenever it changes.

# The colors: "dark", "light", or <name> for the file <name>.theme in the "themes" directory beside this file.
theme = dark

# The font of the editor and of the whole interface. It must be monospaced.
# Empty: the system monospaced font.
font_family =

# Font size in points. 0: the size the theme sets.
font_size = 0

# Row height as a multiple of the font's natural line height.
row_height = 1.1

# Cells between tab stops.
tab_width = 4

# Cells per indentation level, and whether indentation is typed as spaces or as tab characters.
indent_width = 4
indent_with_spaces = true

# A document that already has indented lines keeps its own indentation style, and a Go document
# without indented lines is indented with tab characters.
detect_indentation = true

# Soft line wrap at the edge of the editor.
wrap_lines = false

show_line_numbers = true

# Show the removed lines of a changed region above it. When off, they are only marked in the gutter.
show_ghost_rows = true

blink_caret = true

# Started without arguments, open the projects and tabs of the last run.
restore_session = true
)";

String settings_default_text() {
    return string_literal(DEFAULT_SETTINGS_TEXT);
}

void settings_set_defaults(Settings *settings) {
    *settings = {};
    settings->theme_name = string_literal("dark");
    settings->row_height_factor = 1.1f;
    settings->tab_width = 4;
    settings->indent_width = 4;
    settings->should_indent_with_spaces = true;
    settings->should_detect_indentation = true;
    settings->should_wrap_lines = false;
    settings->should_show_line_numbers = true;
    settings->should_show_ghost_rows = true;
    settings->should_blink_caret = true;
    settings->should_restore_session = true;
}

static void apply_bool(bool *member, const KeyValueEntry *entry, Arena *arena, KeyValueProblems *problems) {
    if (!key_value_parse_bool(entry->value, member)) {
        key_value_problems_add(problems, entry->line_number, string_literal("expected true or false, found"), entry->value,
                               arena);
    }
}

static void apply_number(float *member, float low, float high, const KeyValueEntry *entry, Arena *arena,
                         KeyValueProblems *problems) {
    double value = 0;
    if (!string_parse_double(entry->value, &value)) {
        key_value_problems_add(problems, entry->line_number, string_literal("expected a number, found"), entry->value,
                               arena);
        return;
    }
    if (value < (double)low || value > (double)high) {
        key_value_problems_add(problems, entry->line_number,
                               string_literal("out of range, using the nearest allowed value for"), entry->key, arena);
    }
    *member = (float)clamp(value, (double)low, (double)high);
}

static void apply_count(uint32_t *member, uint32_t low, uint32_t high, const KeyValueEntry *entry, Arena *arena,
                        KeyValueProblems *problems) {
    uint64_t value = 0;
    if (!string_parse_uint64(entry->value, &value)) {
        key_value_problems_add(problems, entry->line_number, string_literal("expected a whole number, found"), entry->value,
                               arena);
        return;
    }
    if (value < low || value > high) {
        key_value_problems_add(problems, entry->line_number,
                               string_literal("out of range, using the nearest allowed value for"), entry->key, arena);
    }
    *member = (uint32_t)clamp<uint64_t>(value, low, high);
}

static void apply_string(String *member, const KeyValueEntry *entry, Arena *arena, KeyValueProblems *problems) {
    String copy = string_copy(entry->value, arena);
    if (copy.data == nullptr) {
        key_value_problems_add(problems, entry->line_number, string_literal("value too long for"), entry->key, arena);
        return;
    }
    *member = copy;
}

void settings_parse(Settings *settings, String text, Arena *arena, KeyValueProblems *problems) {
    KeyValueReader reader = {text, 0, 0};
    KeyValueEntry entry = {};
    for (;;) {
        KeyValueLineKind line = key_value_reader_next(&reader, &entry);
        if (line == KeyValueLineKind::End) break;
        if (line == KeyValueLineKind::Invalid) {
            key_value_problems_add(problems, entry.line_number, string_literal("expected key = value, found"), entry.key,
                                   arena);
            continue;
        }
        String key = entry.key;
        if (string_equals(key, string_literal("theme"))) {
            apply_string(&settings->theme_name, &entry, arena, problems);
        } else if (string_equals(key, string_literal("font_family"))) {
            apply_string(&settings->font_family, &entry, arena, problems);
        } else if (string_equals(key, string_literal("font_size"))) {
            if (string_equals(entry.value, string_literal("0"))) {
                settings->font_size = 0;
            } else {
                apply_number(&settings->font_size, FONT_SIZE_MINIMUM, FONT_SIZE_MAXIMUM, &entry, arena, problems);
            }
        } else if (string_equals(key, string_literal("row_height"))) {
            apply_number(&settings->row_height_factor, ROW_HEIGHT_FACTOR_MINIMUM, ROW_HEIGHT_FACTOR_MAXIMUM, &entry, arena,
                         problems);
        } else if (string_equals(key, string_literal("tab_width"))) {
            apply_count(&settings->tab_width, 1, TAB_WIDTH_LIMIT, &entry, arena, problems);
        } else if (string_equals(key, string_literal("indent_width"))) {
            apply_count(&settings->indent_width, 1, TAB_WIDTH_LIMIT, &entry, arena, problems);
        } else if (string_equals(key, string_literal("indent_with_spaces"))) {
            apply_bool(&settings->should_indent_with_spaces, &entry, arena, problems);
        } else if (string_equals(key, string_literal("detect_indentation"))) {
            apply_bool(&settings->should_detect_indentation, &entry, arena, problems);
        } else if (string_equals(key, string_literal("wrap_lines"))) {
            apply_bool(&settings->should_wrap_lines, &entry, arena, problems);
        } else if (string_equals(key, string_literal("show_line_numbers"))) {
            apply_bool(&settings->should_show_line_numbers, &entry, arena, problems);
        } else if (string_equals(key, string_literal("show_ghost_rows"))) {
            apply_bool(&settings->should_show_ghost_rows, &entry, arena, problems);
        } else if (string_equals(key, string_literal("blink_caret"))) {
            apply_bool(&settings->should_blink_caret, &entry, arena, problems);
        } else if (string_equals(key, string_literal("restore_session"))) {
            apply_bool(&settings->should_restore_session, &entry, arena, problems);
        } else {
            key_value_problems_add(problems, entry.line_number, string_literal("unknown key"), key, arena);
        }
    }
}
