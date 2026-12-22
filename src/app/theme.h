#pragma once

#include "app/key_value.h"
#include "base/base.h"
#include "base/memory.h"
#include "render/draw.h"
#include "render/glyph_atlas.h"
#include "syntax/syntax.h"

// A theme is every color the editor draws with, the font style of each kind of syntax token, and
// the font size. The font family belongs to the settings.
//
// In the built-in themes every color of text in the editor area (text, escapes, every token) has a
// contrast of at least THEME_TEXT_CONTRAST_MINIMUM (the WCAG contrast ratio) on every background
// the editor area puts under it: the editor background, the current line, both selections, both
// search matches, the diff backgrounds and their emphasis; the escape text also on the escape
// background, and the line numbers on the editor background. Outside the editor area every color
// of text (text, dim text, the text of a control, accent text, the text of each kind of change,
// of an error and of a warning) has it on the panel and editor backgrounds, in a text field, on
// both list row backgrounds and on a control at rest, and the text of a control has it on each of
// the control backgrounds: a control that is under the pointer, pressed or active draws all its
// text in that color (ui_control_text_color). Disabled text has it nowhere. The edge of a popup
// has a contrast of 3, as WCAG asks of a line, against the box of the popup and against every
// background of the page as the veil shows it: those above, the backgrounds of controls that are
// not pressed, of list rows and of scrollbar tracks. A theme file may choose otherwise.
//
// A theme file uses the key = value format of app/key_value.h. The keys are the names below in
// lower case with underscores: `editor_background = #1E1F22`. A color is "#RRGGBB" or "#RRGGBBAA",
// digits of either case. Token keys are `token_<kind>` and take a color followed by any of the
// words `bold` and `italic`: `token_keyword = #CF8E6D bold`. `font_size` is in points. The key
// `inherits` names the built-in theme whose values are used for every key the file leaves out
// ("dark" when there is no such key).

enum struct ThemeColor : uint8_t {
    EditorBackground,
    PanelBackground,              // side panel, strips, status line, popups
    Border,                       // lines between panels and around popups
    Text,
    TextDim,                      // secondary text: inactive tab titles, hints, counts
    TextDisabled,
    Accent,                       // outline of the focused field, marker of the active tab
    AccentText, // text that stands out: the matched parts of a quick open row, the mark of an unsaved tab

    // Everything that reacts to a press has a border and one of these backgrounds.
    ControlBackground,
    ControlBackgroundHovered,
    ControlBackgroundPressed,
    ControlBackgroundActive, // a toggle that is on, the tab that is shown, the default button
    ControlBackgroundActiveHovered,
    ControlBackgroundActivePressed,
    ControlBorder,
    ControlText,
    InputBackground, // text fields

    ListRowBackgroundHovered,
    ListRowBackgroundSelected,

    Caret,
    SelectionBackground,
    SelectionBackgroundUnfocused,
    CurrentLineBackground,
    LineNumber,
    LineNumberCurrent,
    EscapeText,
    EscapeBackground,
    SearchMatchBackground,
    SearchMatchCurrentBackground,
    SearchMatchCurrentBorder, // the outline that tells the current match from the others at a glance
    ScrollbarTrack,
    ScrollbarThumb,
    ScrollbarThumbHovered,
    PopupVeil, // over everything behind an open popup; its alpha is how much it dims
    PopupBorder, // the edge of a popup's box

    DiffAddedBackground, // a whole document line that is not in the base
    DiffAddedEmphasis, // the bytes of such a line that its paired base line does not have
    DiffRemovedBackground, // a whole ghost row
    DiffRemovedEmphasis, // the bytes of a ghost line that its paired document line does not have
    DiffAddedMarker, // gutter and scrollbar marks, the mark of a directory that holds changed files
    DiffModifiedMarker,
    DiffRemovedMarker,
    DiffAddedText, // the name of a changed file, a count of changed lines
    DiffModifiedText,
    DiffRemovedText,

    ErrorText,
    WarningText,
    Count,
};

struct Theme {
    String name;
    bool is_dark; // selects the system appearance of the window buttons and system panels
    float font_size; // points, FONT_SIZE_MINIMUM to FONT_SIZE_MAXIMUM; the settings may override it
    Color colors[(uint32_t)ThemeColor::Count];
    // TokenKind::Text is not configurable: it is ThemeColor::Text in FontStyle::Regular.
    Color token_colors[(uint32_t)TokenKind::Count];
    FontStyle token_styles[(uint32_t)TokenKind::Count];
};

constexpr uint32_t THEME_BUILT_IN_COUNT = 2; // "dark" and "light"
constexpr double THEME_TEXT_CONTRAST_MINIMUM = 4.5;
constexpr uint64_t THEME_FILE_SIZE_LIMIT = 256 * 1024;

String theme_built_in_name(uint32_t built_in_index);
// The built-in theme as a complete theme file, which also documents every key.
String theme_built_in_text(uint32_t built_in_index);
// The key of a color, for messages and for writing a theme file.
String theme_color_key(ThemeColor color);

// Sets `theme` to the built-in theme called `name`; false (theme unchanged) when there is none.
bool theme_set_built_in(Theme *theme, String name);

// Applies a theme file: starts from the built-in theme it inherits and then sets every key that is
// present and valid. A line that cannot be used is reported in `problems` (texts in `arena`) and
// skipped, so a theme with mistakes is still a complete theme. `name` is stored as the theme's name.
void theme_parse(Theme *theme, String name, String text, Arena *arena, KeyValueProblems *problems);

bool color_parse(String text, Color *color);
// The WCAG contrast ratio of two colors, 1 to 21, whichever is the lighter; alpha is ignored.
double color_contrast(Color a, Color b);
