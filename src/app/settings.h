#pragma once

#include "app/key_value.h"
#include "base/base.h"
#include "base/memory.h"

// User preferences that are not part of a theme. The settings file is `settings` in the user's settings
// directory, in the key = value format of app/key_value.h; the keys are listed beside the members.
// The file is read at start and again whenever it changes on disk. cx never writes it, except to
// create it from settings_default_text when the user asks to edit settings and it does not exist.

constexpr uint32_t TAB_WIDTH_LIMIT = 16;
constexpr float ROW_HEIGHT_FACTOR_MINIMUM = 1.0f;
constexpr float ROW_HEIGHT_FACTOR_MAXIMUM = 3.0f;
constexpr uint64_t SETTINGS_FILE_SIZE_LIMIT = 256 * 1024;

struct Settings {
    String theme_name;                // theme: a built-in theme, or <name>.theme in the "themes" directory beside the settings file
    String font_family;               // font_family: empty for the system monospaced font
    float font_size;                  // font_size: points, FONT_SIZE_MINIMUM to FONT_SIZE_MAXIMUM; 0 for the size of the theme
    float row_height_factor;          // row_height: multiple of the font's natural line height
    uint32_t tab_width;               // tab_width: cells between tab stops, 1 to TAB_WIDTH_LIMIT
    uint32_t indent_width;            // indent_width: cells per indentation level, 1 to TAB_WIDTH_LIMIT
    bool should_indent_with_spaces;   // indent_with_spaces
    // detect_indentation: a document that already has indented lines keeps its own style (tab
    // characters, or spaces of the width it uses) instead of indent_with_spaces and indent_width.
    bool should_detect_indentation;
    bool should_wrap_lines;           // wrap_lines: soft line wrap at the edge of the viewport
    bool should_show_line_numbers;    // show_line_numbers
    bool should_show_ghost_rows;      // show_ghost_rows: when off, removed lines are only marked in the gutter
    bool should_blink_caret;          // blink_caret
    bool should_restore_session;      // restore_session: started without arguments, reopen the projects and tabs of the last run
};

void settings_set_defaults(Settings *settings);

// The default settings as a settings file with a comment on every key. Parsing it yields exactly
// what settings_set_defaults sets.
String settings_default_text();

// Sets every key that is present and valid in `text`, leaving the other members as they are.
// Numbers outside their range are clamped and reported. A line that cannot be used is reported in
// `problems` and skipped. Strings and problem texts are copied into `arena`.
void settings_parse(Settings *settings, String text, Arena *arena, KeyValueProblems *problems);
