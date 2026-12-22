#include "app/theme.h"

#include <math.h>

#include "base/string.h"

static const char DARK_THEME_TEXT[] = R"(# The built-in dark theme of cx.
# A theme file of your own needs only the keys it changes; `inherits` names the built-in theme
# ("dark" or "light") that supplies the rest.
is_dark = true

# Font size in points. The font family is chosen in the settings.
font_size = 13

# Surfaces and text.
editor_background = #1E1F22
panel_background = #2B2D30
border = #4E5157
text = #DFE1E5
text_dim = #B0B3BB
text_disabled = #6F737A
accent = #4A9EFF
accent_text = #7DB9FF

# Controls: everything that reacts to a press.
control_background = #393B40
control_background_hovered = #46484E
control_background_pressed = #5C5F68
control_background_active = #2E436E
control_background_active_hovered = #385389
control_background_active_pressed = #4160A0
control_border = #6B6F77
control_text = #DFE1E5
input_background = #1E1F22

# Lists: files, changed files, branches, quick open.
list_row_background_hovered = #35373B
list_row_background_selected = #2E436E

# The editor.
caret = #F0F0F0
selection_background = #1D3A75
selection_background_unfocused = #383B3F
current_line_background = #26282E
line_number = #84888F
line_number_current = #C4C7CE
escape_text = #F0A45D
escape_background = #4A3423
search_match_background = #473C10
search_match_current_background = #5A3000
search_match_current_border = #FFC83D
scrollbar_track = #26282B
scrollbar_thumb = #5A5D63
scrollbar_thumb_hovered = #7A7E85
popup_veil = #00000073
popup_border = #7F838A

# Differences from the base.
diff_added_background = #1A2F21
diff_added_emphasis = #19442A
diff_removed_background = #3A2226
diff_removed_emphasis = #662834
diff_added_marker = #57A64A
diff_modified_marker = #4A88C7
diff_removed_marker = #D0554E
diff_added_text = #7FCB73
diff_modified_text = #86BAF3
diff_removed_text = #F99A92

error_text = #FF9494
warning_text = #E0B341

# Syntax tokens: a color, optionally followed by `bold` and `italic`.
token_comment = #A6A9AD italic
token_string = #7DB685
token_string_escape = #D59C7F
token_number = #2DB9C5
token_keyword = #D59C7F bold
token_type = #BA97F6
token_constant = #D195C8
token_function = #61AEF6
token_preprocessor = #B3AE60
token_variable = #D39E6C
token_operator = #DFE1E5
)";

static const char LIGHT_THEME_TEXT[] = R"(# The built-in light theme of cx.
# A theme file of your own needs only the keys it changes; `inherits` names the built-in theme
# ("dark" or "light") that supplies the rest.
is_dark = false

# Font size in points. The font family is chosen in the settings.
font_size = 13

# Surfaces and text.
editor_background = #FFFFFF
panel_background = #F2F3F5
border = #B9BDC6
text = #1F2328
text_dim = #575E6A
text_disabled = #9AA0AB
accent = #1A6FE0
accent_text = #1257C2

# Controls: everything that reacts to a press.
control_background = #E6E8EC
control_background_hovered = #D9DCE2
control_background_pressed = #C9CDD5
control_background_active = #C5DAFA
control_background_active_hovered = #AFCBF7
control_background_active_pressed = #94B8F2
control_border = #8D939F
control_text = #1F2328
input_background = #FFFFFF

# Lists: files, changed files, branches, quick open.
list_row_background_hovered = #E6E8EC
list_row_background_selected = #C5DAFA

# The editor.
caret = #000000
selection_background = #B9D3FB
selection_background_unfocused = #DDDFE4
current_line_background = #F5F7FA
line_number = #6D7583
line_number_current = #3B4048
escape_text = #8A4500
escape_background = #FBE8D3
search_match_background = #FFE9A6
search_match_current_background = #FFCB47
search_match_current_border = #8A4500
scrollbar_track = #F2F3F5
scrollbar_thumb = #A3A9B5
scrollbar_thumb_hovered = #7F8693
popup_veil = #0000003D
popup_border = #343A47

# Differences from the base.
diff_added_background = #E0F5E3
diff_added_emphasis = #A6E3B0
diff_removed_background = #FBE4E4
diff_removed_emphasis = #F8C2C2
diff_added_marker = #2E9E44
diff_modified_marker = #2F6FD0
diff_removed_marker = #D0342C
diff_added_text = #196A2C
diff_modified_text = #2054B5
diff_removed_text = #AE251D

error_text = #B3211F
warning_text = #7D5300

# Syntax tokens: a color, optionally followed by `bold` and `italic`.
token_comment = #53585F italic
token_string = #08652A
token_string_escape = #8F4100
token_number = #095C8B
token_keyword = #0033B3 bold
token_type = #773D99
token_constant = #871094
token_function = #005F76
token_preprocessor = #645700
token_variable = #874526
token_operator = #1F2328
)";

String theme_built_in_name(uint32_t built_in_index) {
    ASSERT(built_in_index < THEME_BUILT_IN_COUNT);
    return built_in_index == 0 ? string_literal("dark") : string_literal("light");
}

String theme_built_in_text(uint32_t built_in_index) {
    ASSERT(built_in_index < THEME_BUILT_IN_COUNT);
    return built_in_index == 0 ? string_literal(DARK_THEME_TEXT) : string_literal(LIGHT_THEME_TEXT);
}

String theme_color_key(ThemeColor color) {
    switch (color) {
    case ThemeColor::EditorBackground: return string_literal("editor_background");
    case ThemeColor::PanelBackground: return string_literal("panel_background");
    case ThemeColor::Border: return string_literal("border");
    case ThemeColor::Text: return string_literal("text");
    case ThemeColor::TextDim: return string_literal("text_dim");
    case ThemeColor::TextDisabled: return string_literal("text_disabled");
    case ThemeColor::Accent: return string_literal("accent");
    case ThemeColor::AccentText: return string_literal("accent_text");
    case ThemeColor::ControlBackground: return string_literal("control_background");
    case ThemeColor::ControlBackgroundHovered: return string_literal("control_background_hovered");
    case ThemeColor::ControlBackgroundPressed: return string_literal("control_background_pressed");
    case ThemeColor::ControlBackgroundActive: return string_literal("control_background_active");
    case ThemeColor::ControlBackgroundActiveHovered: return string_literal("control_background_active_hovered");
    case ThemeColor::ControlBackgroundActivePressed: return string_literal("control_background_active_pressed");
    case ThemeColor::ControlBorder: return string_literal("control_border");
    case ThemeColor::ControlText: return string_literal("control_text");
    case ThemeColor::InputBackground: return string_literal("input_background");
    case ThemeColor::ListRowBackgroundHovered: return string_literal("list_row_background_hovered");
    case ThemeColor::ListRowBackgroundSelected: return string_literal("list_row_background_selected");
    case ThemeColor::Caret: return string_literal("caret");
    case ThemeColor::SelectionBackground: return string_literal("selection_background");
    case ThemeColor::SelectionBackgroundUnfocused: return string_literal("selection_background_unfocused");
    case ThemeColor::CurrentLineBackground: return string_literal("current_line_background");
    case ThemeColor::LineNumber: return string_literal("line_number");
    case ThemeColor::LineNumberCurrent: return string_literal("line_number_current");
    case ThemeColor::EscapeText: return string_literal("escape_text");
    case ThemeColor::EscapeBackground: return string_literal("escape_background");
    case ThemeColor::SearchMatchBackground: return string_literal("search_match_background");
    case ThemeColor::SearchMatchCurrentBackground: return string_literal("search_match_current_background");
    case ThemeColor::SearchMatchCurrentBorder: return string_literal("search_match_current_border");
    case ThemeColor::ScrollbarTrack: return string_literal("scrollbar_track");
    case ThemeColor::ScrollbarThumb: return string_literal("scrollbar_thumb");
    case ThemeColor::ScrollbarThumbHovered: return string_literal("scrollbar_thumb_hovered");
    case ThemeColor::PopupVeil: return string_literal("popup_veil");
    case ThemeColor::PopupBorder: return string_literal("popup_border");
    case ThemeColor::DiffAddedBackground: return string_literal("diff_added_background");
    case ThemeColor::DiffAddedEmphasis: return string_literal("diff_added_emphasis");
    case ThemeColor::DiffRemovedBackground: return string_literal("diff_removed_background");
    case ThemeColor::DiffRemovedEmphasis: return string_literal("diff_removed_emphasis");
    case ThemeColor::DiffAddedMarker: return string_literal("diff_added_marker");
    case ThemeColor::DiffModifiedMarker: return string_literal("diff_modified_marker");
    case ThemeColor::DiffRemovedMarker: return string_literal("diff_removed_marker");
    case ThemeColor::DiffAddedText: return string_literal("diff_added_text");
    case ThemeColor::DiffModifiedText: return string_literal("diff_modified_text");
    case ThemeColor::DiffRemovedText: return string_literal("diff_removed_text");
    case ThemeColor::ErrorText: return string_literal("error_text");
    case ThemeColor::WarningText: return string_literal("warning_text");
    case ThemeColor::Count: break;
    }
    return {};
}

static String token_kind_key(TokenKind kind) {
    switch (kind) {
    case TokenKind::Comment: return string_literal("token_comment");
    case TokenKind::String: return string_literal("token_string");
    case TokenKind::StringEscape: return string_literal("token_string_escape");
    case TokenKind::Number: return string_literal("token_number");
    case TokenKind::Keyword: return string_literal("token_keyword");
    case TokenKind::Type: return string_literal("token_type");
    case TokenKind::Constant: return string_literal("token_constant");
    case TokenKind::Function: return string_literal("token_function");
    case TokenKind::Preprocessor: return string_literal("token_preprocessor");
    case TokenKind::Variable: return string_literal("token_variable");
    case TokenKind::Operator: return string_literal("token_operator");
    case TokenKind::Text:
    case TokenKind::Count: break;
    }
    return {};
}

bool color_parse(String text, Color *color) {
    if ((text.size != 7 && text.size != 9) || text.data[0] != '#') return false;
    uint64_t value = 0;
    if (!string_parse_hexadecimal_uint64(string_slice(text, 1, text.size), &value)) return false;
    if (text.size == 7) value = (value << 8) | 0xFF;
    *color = {(uint8_t)(value >> 24), (uint8_t)(value >> 16), (uint8_t)(value >> 8), (uint8_t)value};
    return true;
}

static double color_channel_linear(uint8_t value) {
    double encoded = (double)value / 255.0;
    return encoded <= 0.04045 ? encoded / 12.92 : pow((encoded + 0.055) / 1.055, 2.4);
}

static double color_relative_luminance(Color color) {
    return 0.2126 * color_channel_linear(color.red) + 0.7152 * color_channel_linear(color.green) +
           0.0722 * color_channel_linear(color.blue);
}

double color_contrast(Color a, Color b) {
    double luminance_a = color_relative_luminance(a);
    double luminance_b = color_relative_luminance(b);
    return (maximum(luminance_a, luminance_b) + 0.05) / (minimum(luminance_a, luminance_b) + 0.05);
}

// The next run of bytes that are not spaces or tab characters, starting the search at *offset.
static String next_word(String text, uint64_t *offset) {
    while (*offset < text.size && (text.data[*offset] == ' ' || text.data[*offset] == '\t')) *offset += 1;
    uint64_t start_offset = *offset;
    while (*offset < text.size && text.data[*offset] != ' ' && text.data[*offset] != '\t') *offset += 1;
    return string_slice(text, start_offset, *offset);
}

static bool token_style_parse(String text, Color *color, FontStyle *style) {
    uint64_t offset = 0;
    Color parsed_color = {};
    if (!color_parse(next_word(text, &offset), &parsed_color)) return false;
    bool is_bold = false;
    bool is_italic = false;
    for (String word = next_word(text, &offset); word.size > 0; word = next_word(text, &offset)) {
        if (string_equals(word, string_literal("bold"))) {
            is_bold = true;
        } else if (string_equals(word, string_literal("italic"))) {
            is_italic = true;
        } else {
            return false;
        }
    }
    *color = parsed_color;
    *style = is_bold ? (is_italic ? FontStyle::BoldItalic : FontStyle::Bold)
                     : (is_italic ? FontStyle::Italic : FontStyle::Regular);
    return true;
}

static void theme_apply_text(Theme *theme, String text, Arena *arena, KeyValueProblems *problems) {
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
        if (string_equals(entry.key, string_literal("inherits"))) continue;
        if (string_equals(entry.key, string_literal("font_size"))) {
            double font_size = 0;
            if (!string_parse_double(entry.value, &font_size)) {
                key_value_problems_add(problems, entry.line_number, string_literal("expected a number, found"), entry.value,
                                       arena);
                continue;
            }
            if (font_size < (double)FONT_SIZE_MINIMUM || font_size > (double)FONT_SIZE_MAXIMUM) {
                key_value_problems_add(problems, entry.line_number,
                                       string_literal("out of range, using the nearest allowed value for"), entry.key,
                                       arena);
            }
            theme->font_size = (float)clamp(font_size, (double)FONT_SIZE_MINIMUM, (double)FONT_SIZE_MAXIMUM);
            continue;
        }
        if (string_equals(entry.key, string_literal("is_dark"))) {
            if (!key_value_parse_bool(entry.value, &theme->is_dark)) {
                key_value_problems_add(problems, entry.line_number, string_literal("expected true or false, found"),
                                       entry.value, arena);
            }
            continue;
        }

        bool is_known_key = false;
        for (uint32_t index = 0; index < (uint32_t)ThemeColor::Count && !is_known_key; index += 1) {
            if (!string_equals(entry.key, theme_color_key((ThemeColor)index))) continue;
            is_known_key = true;
            if (!color_parse(entry.value, &theme->colors[index])) {
                key_value_problems_add(problems, entry.line_number,
                                       string_literal("expected a color such as #1E1F22, found"), entry.value, arena);
            }
        }
        for (uint32_t index = 0; index < (uint32_t)TokenKind::Count && !is_known_key; index += 1) {
            String key = token_kind_key((TokenKind)index);
            if (key.size == 0 || !string_equals(entry.key, key)) continue;
            is_known_key = true;
            if (!token_style_parse(entry.value, &theme->token_colors[index], &theme->token_styles[index])) {
                key_value_problems_add(problems, entry.line_number,
                                       string_literal("expected a color and optionally bold, italic; found"), entry.value,
                                       arena);
            }
        }
        if (!is_known_key) {
            key_value_problems_add(problems, entry.line_number, string_literal("unknown key"), entry.key, arena);
        }
    }
    theme->token_colors[(uint32_t)TokenKind::Text] = theme->colors[(uint32_t)ThemeColor::Text];
    theme->token_styles[(uint32_t)TokenKind::Text] = FontStyle::Regular;
}

bool theme_set_built_in(Theme *theme, String name) {
    for (uint32_t index = 0; index < THEME_BUILT_IN_COUNT; index += 1) {
        if (!string_equals(name, theme_built_in_name(index))) continue;
        *theme = {};
        theme->name = theme_built_in_name(index);
        theme_apply_text(theme, theme_built_in_text(index), nullptr, nullptr);
        return true;
    }
    return false;
}

void theme_parse(Theme *theme, String name, String text, Arena *arena, KeyValueProblems *problems) {
    String inherited_name = theme_built_in_name(0);
    KeyValueReader reader = {text, 0, 0};
    KeyValueEntry entry = {};
    for (KeyValueLineKind line = key_value_reader_next(&reader, &entry); line != KeyValueLineKind::End;
         line = key_value_reader_next(&reader, &entry)) {
        if (line != KeyValueLineKind::Entry || !string_equals(entry.key, string_literal("inherits"))) continue;
        Theme probe = {};
        if (theme_set_built_in(&probe, entry.value)) {
            inherited_name = probe.name;
        } else {
            key_value_problems_add(problems, entry.line_number, string_literal("unknown built-in theme"), entry.value,
                                   arena);
        }
    }
    theme_set_built_in(theme, inherited_name);
    theme->name = string_copy(name, arena);
    theme_apply_text(theme, text, arena, problems);
}
