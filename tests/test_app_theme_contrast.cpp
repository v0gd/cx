#include <cstdio>
#include <cstdlib>

#include "app/theme.h"
#include "test.h"

// The built-in themes by numbers: text in the editor area is readable on every background the
// editor area puts under it (the rule of app/theme.h), and the current match can be told from the
// other matches.

static void test_contrast_function() {
    Color black = {0, 0, 0, 255};
    Color white = {255, 255, 255, 255};
    Color grey = {119, 119, 119, 255};
    CHECK(color_contrast(black, white) > 20.99 && color_contrast(black, white) < 21.01);
    CHECK(color_contrast(white, black) == color_contrast(black, white));
    CHECK(color_contrast(white, white) == 1.0);
    // #777777 on white is the well-known 4.48.
    CHECK(color_contrast(grey, white) > 4.47 && color_contrast(grey, white) < 4.49);
}

static bool pair_is_readable(const Theme *theme, const char *text_name, Color text, ThemeColor background, double minimum) {
    Color background_color = theme->colors[(uint32_t)background];
    double contrast = color_contrast(text, background_color);
    bool is_readable = contrast >= minimum && text.alpha == 255 && background_color.alpha == 255;
    if (!is_readable) {
        String key = theme_color_key(background);
        fprintf(stderr, "theme %.*s: %s #%02X%02X%02X on %.*s #%02X%02X%02X has contrast %.2f, below %.1f\n",
                (int)theme->name.size, (const char *)theme->name.data, text_name, text.red, text.green, text.blue,
                (int)key.size, (const char *)key.data, background_color.red, background_color.green, background_color.blue,
                contrast, minimum);
    }
    return is_readable;
}

static void test_text_on_editor_backgrounds() {
    const ThemeColor backgrounds[] = {
        ThemeColor::EditorBackground,      ThemeColor::CurrentLineBackground,
        ThemeColor::SelectionBackground,   ThemeColor::SelectionBackgroundUnfocused,
        ThemeColor::SearchMatchBackground, ThemeColor::SearchMatchCurrentBackground,
        ThemeColor::DiffAddedBackground,   ThemeColor::DiffAddedEmphasis,
        ThemeColor::DiffRemovedBackground, ThemeColor::DiffRemovedEmphasis,
    };
    const char *token_names[(uint32_t)TokenKind::Count] = {};
    token_names[(uint32_t)TokenKind::Text] = "text";
    token_names[(uint32_t)TokenKind::Comment] = "token_comment";
    token_names[(uint32_t)TokenKind::String] = "token_string";
    token_names[(uint32_t)TokenKind::StringEscape] = "token_string_escape";
    token_names[(uint32_t)TokenKind::Number] = "token_number";
    token_names[(uint32_t)TokenKind::Keyword] = "token_keyword";
    token_names[(uint32_t)TokenKind::Type] = "token_type";
    token_names[(uint32_t)TokenKind::Constant] = "token_constant";
    token_names[(uint32_t)TokenKind::Function] = "token_function";
    token_names[(uint32_t)TokenKind::Preprocessor] = "token_preprocessor";
    token_names[(uint32_t)TokenKind::Variable] = "token_variable";
    token_names[(uint32_t)TokenKind::Operator] = "token_operator";
    for (uint32_t theme_index = 0; theme_index < THEME_BUILT_IN_COUNT; theme_index += 1) {
        Theme theme = {};
        CHECK(theme_set_built_in(&theme, theme_built_in_name(theme_index)));
        for (uint32_t background = 0; background < sizeof(backgrounds) / sizeof(backgrounds[0]); background += 1) {
            for (uint32_t kind = 0; kind < (uint32_t)TokenKind::Count; kind += 1) {
                CHECK(token_names[kind] != nullptr);
                CHECK(pair_is_readable(&theme, token_names[kind] != nullptr ? token_names[kind] : "token",
                                       theme.token_colors[kind], backgrounds[background], THEME_TEXT_CONTRAST_MINIMUM));
            }
            CHECK(pair_is_readable(&theme, "escape_text", theme.colors[(uint32_t)ThemeColor::EscapeText],
                                   backgrounds[background], THEME_TEXT_CONTRAST_MINIMUM));
        }
        CHECK(pair_is_readable(&theme, "escape_text", theme.colors[(uint32_t)ThemeColor::EscapeText],
                               ThemeColor::EscapeBackground, THEME_TEXT_CONTRAST_MINIMUM));
        CHECK(pair_is_readable(&theme, "line_number", theme.colors[(uint32_t)ThemeColor::LineNumber],
                               ThemeColor::EditorBackground, THEME_TEXT_CONTRAST_MINIMUM));
        CHECK(pair_is_readable(&theme, "line_number_current", theme.colors[(uint32_t)ThemeColor::LineNumberCurrent],
                               ThemeColor::EditorBackground, THEME_TEXT_CONTRAST_MINIMUM));
        // The number of the caret's line stands out among the others.
        CHECK(color_contrast(theme.colors[(uint32_t)ThemeColor::LineNumberCurrent],
                             theme.colors[(uint32_t)ThemeColor::EditorBackground]) >
              1.5 * color_contrast(theme.colors[(uint32_t)ThemeColor::LineNumber],
                                   theme.colors[(uint32_t)ThemeColor::EditorBackground]));
    }
}

// What the user reads outside the editor area, as app/theme.h states it: every color of text on
// every background that a panel, a text field, a list row and a control at rest can put under it,
// and the text of a control on each background of a control. Disabled text is the exception.
static void test_text_of_controls_and_panels() {
    const ThemeColor control_backgrounds[] = {
        ThemeColor::ControlBackground,
        ThemeColor::ControlBackgroundHovered,
        ThemeColor::ControlBackgroundPressed,
        ThemeColor::ControlBackgroundActive,
        ThemeColor::ControlBackgroundActiveHovered,
        ThemeColor::ControlBackgroundActivePressed,
    };
    const ThemeColor texts[] = {
        ThemeColor::Text,          ThemeColor::TextDim,          ThemeColor::ControlText,     ThemeColor::AccentText,
        ThemeColor::DiffAddedText, ThemeColor::DiffModifiedText, ThemeColor::DiffRemovedText, ThemeColor::ErrorText,
        ThemeColor::WarningText,
    };
    const char *text_names[] = {"text",
                                "text_dim",
                                "control_text",
                                "accent_text",
                                "diff_added_text",
                                "diff_modified_text",
                                "diff_removed_text",
                                "error_text",
                                "warning_text"};
    const ThemeColor text_backgrounds[] = {
        ThemeColor::PanelBackground,          ThemeColor::EditorBackground,          ThemeColor::InputBackground,
        ThemeColor::ListRowBackgroundHovered, ThemeColor::ListRowBackgroundSelected, ThemeColor::ControlBackground,
    };
    for (uint32_t theme_index = 0; theme_index < THEME_BUILT_IN_COUNT; theme_index += 1) {
        Theme theme = {};
        CHECK(theme_set_built_in(&theme, theme_built_in_name(theme_index)));
        for (uint32_t index = 0; index < sizeof(control_backgrounds) / sizeof(control_backgrounds[0]); index += 1) {
            CHECK(pair_is_readable(&theme, "control_text", theme.colors[(uint32_t)ThemeColor::ControlText],
                                   control_backgrounds[index], THEME_TEXT_CONTRAST_MINIMUM));
        }
        for (uint32_t text = 0; text < sizeof(texts) / sizeof(texts[0]); text += 1) {
            for (uint32_t index = 0; index < sizeof(text_backgrounds) / sizeof(text_backgrounds[0]); index += 1) {
                CHECK(pair_is_readable(&theme, text_names[text], theme.colors[(uint32_t)texts[text]],
                                       text_backgrounds[index], THEME_TEXT_CONTRAST_MINIMUM));
            }
        }
        // Dim text is dimmer than text, and each kind of change has a color of its own.
        Color panel = theme.colors[(uint32_t)ThemeColor::PanelBackground];
        CHECK(color_contrast(theme.colors[(uint32_t)ThemeColor::TextDim], panel) <
              0.75 * color_contrast(theme.colors[(uint32_t)ThemeColor::Text], panel));
        const ThemeColor change_texts[] = {ThemeColor::DiffAddedText, ThemeColor::DiffModifiedText,
                                           ThemeColor::DiffRemovedText};
        for (uint32_t a = 0; a < 3; a += 1) {
            Color first = theme.colors[(uint32_t)change_texts[a]];
            Color second = theme.colors[(uint32_t)change_texts[(a + 1) % 3]];
            int32_t distance = abs((int32_t)first.red - (int32_t)second.red) +
                               abs((int32_t)first.green - (int32_t)second.green) +
                               abs((int32_t)first.blue - (int32_t)second.blue);
            CHECK(distance >= 120);
        }
        // Disabled text is the one color of text that is not readable, and is not meant to be.
        Color disabled = theme.colors[(uint32_t)ThemeColor::TextDisabled];
        CHECK(color_contrast(disabled, panel) < THEME_TEXT_CONTRAST_MINIMUM);
        CHECK(color_contrast(disabled, theme.colors[(uint32_t)ThemeColor::ControlBackground]) < THEME_TEXT_CONTRAST_MINIMUM);
    }
}

// The outline of the current match is a line, not text: 3 is what WCAG asks of one, against what
// it encloses and against everything it can stand beside.
static void test_current_match_stands_out() {
    const ThemeColor neighbours[] = {
        ThemeColor::SearchMatchCurrentBackground, ThemeColor::SearchMatchBackground, ThemeColor::EditorBackground,
        ThemeColor::CurrentLineBackground,        ThemeColor::DiffAddedBackground,   ThemeColor::DiffAddedEmphasis,
    };
    for (uint32_t theme_index = 0; theme_index < THEME_BUILT_IN_COUNT; theme_index += 1) {
        Theme theme = {};
        CHECK(theme_set_built_in(&theme, theme_built_in_name(theme_index)));
        Color border = theme.colors[(uint32_t)ThemeColor::SearchMatchCurrentBorder];
        for (uint32_t index = 0; index < sizeof(neighbours) / sizeof(neighbours[0]); index += 1) {
            CHECK(pair_is_readable(&theme, "search_match_current_border", border, neighbours[index], 3.0));
        }
        Color match = theme.colors[(uint32_t)ThemeColor::SearchMatchBackground];
        Color current = theme.colors[(uint32_t)ThemeColor::SearchMatchCurrentBackground];
        Color editor = theme.colors[(uint32_t)ThemeColor::EditorBackground];
        CHECK(match.red != current.red || match.green != current.green || match.blue != current.blue);
        // A match is a patch of its own on the page.
        CHECK(color_contrast(match, editor) >= 1.2 && color_contrast(current, editor) >= 1.2);
    }
}

static Color color_under_veil(Color color, Color veil) {
    Color result = color;
    result.red = (uint8_t)((veil.red * veil.alpha + color.red * (255 - veil.alpha)) / 255);
    result.green = (uint8_t)((veil.green * veil.alpha + color.green * (255 - veil.alpha)) / 255);
    result.blue = (uint8_t)((veil.blue * veil.alpha + color.blue * (255 - veil.alpha)) / 255);
    return result;
}

// A popup over a page: its edge is a line with the 3 that WCAG asks of one, against the box it
// surrounds and against the page under the veil; the veil leaves the box a patch of its own; and
// the outline of the focused field has that 3 against the field and against the box.
static void test_popup_stands_out() {
    const ThemeColor pages[] = {ThemeColor::EditorBackground, ThemeColor::PanelBackground,
                                ThemeColor::CurrentLineBackground};
    for (uint32_t theme_index = 0; theme_index < THEME_BUILT_IN_COUNT; theme_index += 1) {
        Theme theme = {};
        CHECK(theme_set_built_in(&theme, theme_built_in_name(theme_index)));
        Color veil = theme.colors[(uint32_t)ThemeColor::PopupVeil];
        Color edge = theme.colors[(uint32_t)ThemeColor::PopupBorder];
        Color box = theme.colors[(uint32_t)ThemeColor::PanelBackground];
        CHECK(veil.alpha > 0 && veil.alpha < 255 && edge.alpha == 255);
        CHECK(pair_is_readable(&theme, "popup_border", edge, ThemeColor::PanelBackground, 3.0));
        for (uint32_t index = 0; index < sizeof(pages) / sizeof(pages[0]); index += 1) {
            Color page = color_under_veil(theme.colors[(uint32_t)pages[index]], veil);
            double edge_contrast = color_contrast(edge, page);
            double box_contrast = color_contrast(box, page);
            if (edge_contrast < 3.0 || box_contrast < 1.25) {
                String key = theme_color_key(pages[index]);
                fprintf(stderr,
                        "theme %.*s: under the veil %.*s is #%02X%02X%02X: contrast %.2f with the edge, %.2f with the box\n",
                        (int)theme.name.size, (const char *)theme.name.data, (int)key.size, (const char *)key.data, page.red,
                        page.green, page.blue, edge_contrast, box_contrast);
            }
            CHECK(edge_contrast >= 3.0 && box_contrast >= 1.25);
        }
        // Text of the page stays legible enough to keep its place, and is plainly not the popup's.
        Color text = theme.colors[(uint32_t)ThemeColor::Text];
        Color editor = theme.colors[(uint32_t)ThemeColor::EditorBackground];
        double veiled_text = color_contrast(color_under_veil(text, veil), color_under_veil(editor, veil));
        CHECK(veiled_text >= 3.0 && veiled_text < color_contrast(text, editor));
        Color accent = theme.colors[(uint32_t)ThemeColor::Accent];
        CHECK(pair_is_readable(&theme, "accent", accent, ThemeColor::InputBackground, 3.0));
        CHECK(pair_is_readable(&theme, "accent", accent, ThemeColor::PanelBackground, 3.0));
    }
}

int main() {
    test_contrast_function();
    test_text_on_editor_backgrounds();
    test_text_of_controls_and_panels();
    test_current_match_stands_out();
    test_popup_stands_out();
    return test_finish("app_theme_contrast");
}
