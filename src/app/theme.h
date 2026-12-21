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

    // Everything that reacts to a press has a border and one of these backgrounds.
    ControlBackground,
    ControlBackgroundHovered,
    ControlBackgroundPressed,
    ControlBackgroundActive,      // a toggle that is on, the tab that is shown
    ControlBorder,
    ControlText,
    InputBackground,              // text fields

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
    ScrollbarTrack,
    ScrollbarThumb,
    ScrollbarThumbHovered,

    DiffAddedBackground,          // a whole document line that is not in the base
    DiffAddedEmphasis,            // the bytes of such a line that its paired base line does not have
    DiffRemovedBackground,        // a whole ghost row
    DiffRemovedEmphasis,          // the bytes of a ghost line that its paired document line does not have
    DiffAddedMarker,              // gutter and scrollbar marks; added files in the changed file list
    DiffModifiedMarker,
    DiffRemovedMarker,

    ErrorText,
    WarningText,
    Count,
};

struct Theme {
    String name;
    bool is_dark;    // selects the system appearance of the window buttons and system panels
    float font_size; // points, FONT_SIZE_MINIMUM to FONT_SIZE_MAXIMUM; the settings may override it
    Color colors[(uint32_t)ThemeColor::Count];
    // TokenKind::Text is not configurable: it is ThemeColor::Text in FontStyle::Regular.
    Color token_colors[(uint32_t)TokenKind::Count];
    FontStyle token_styles[(uint32_t)TokenKind::Count];
};

constexpr uint32_t THEME_BUILT_IN_COUNT = 2;   // "dark" and "light"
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
