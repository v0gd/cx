#pragma once

#include "base/base.h"
#include "render/draw.h"

struct App;

// The button of the title strip (a project) and of the tab strip (a tab): a bordered box with a
// label, room for a mark and a small close button at its right end.
//
//     | label ● × |
//
// The active one has the active control background and a bar in the accent color along its top.
// At rest the label and the close button are dim text and the mark is accent text; on a button that
// is active, under the pointer or pressed all three are the text of a control (ui_control_text_color).

constexpr uint32_t STRIP_BUTTON_LABEL_CELL_LIMIT = 32;

struct StripButtonOptions {
    bool is_active;
    bool is_italic;   // the label in italics: a document that is still loading, the preview tab
    bool has_mark;    // the unsaved mark
};

struct StripButtonResult {
    bool was_pressed;           // the left button went down on it, outside the close button
    uint8_t press_count;        // of the last such press: 2 for a double press
    // Where the last such press stands among the pointer events of the frame, so that the caller
    // can tell which of several buttons was pressed last.
    uint32_t press_event_index;
    bool was_close_requested;   // the close button was activated, or the middle button went down on it
};

// A row of two or more of these buttons that does not fit into its rectangle scrolls sideways, no
// further than to the start of its last button, and says so: it has a scroll button at either
// end, "<" and ">", each of them dim while the row cannot scroll further to its end. A press on
// ">" scrolls a page: the first button that is not whole in view at the right then begins the
// row. A press on "<" scrolls a page back: the last button that is not whole in view at the left
// then ends the row, or begins it when it is wider than the row. So every press on a scroll button
// that is not dim shows something else, and no button is passed over. A button of the row that is
// only partly inside is drawn as wide as its visible part, with its label cut and ending in "…",
// and not at all when that leaves fewer than STRIP_BUTTON_LABEL_CELL_MINIMUM cells for the label,
// so that nothing is cut inside a glyph. Only the active button is drawn in whatever room there
// is. A rectangle too narrow for the two scroll buttons and one button with such a label has no
// scroll buttons: its row scrolls with scroll events and with the active button only, and where
// it is narrower than that button too it shows no button but the active one.
constexpr uint32_t STRIP_BUTTON_LABEL_CELL_MINIMUM = 3;

struct StripRow {
    Rectangle buttons;    // where the buttons are drawn: the rectangle, less the scroll buttons while the row scrolls
    float scroll_x;       // whole pixels of the row that are scrolled out at the left
    bool is_scrolling;    // the buttons do not fit into the rectangle
};

// Begins a row in `rectangle` of the buttons that are `button_widths` wide, each sharing a border
// with the next. `*scroll_x` is what the caller keeps between frames; it is held within what can
// be scrolled, moved so that the button at `active_position` (INVALID_INDEX for none) is in view
// when `should_show_active` is set, and changed by a press on a scroll button, which this draws.
// `id` names the row. O(button_count).
StripRow strip_row_begin(App *app, uint64_t id, Rectangle rectangle, const float *button_widths, uint32_t button_count,
                         uint32_t active_position, bool should_show_active, float *scroll_x);
// The rectangle of the button that occupies [start_x, start_x + width) of the row; false when the
// button is not drawn.
bool strip_row_button_rectangle(const App *app, const StripRow *row, float start_x, float width, bool is_active,
                                Rectangle *rectangle);

// The width of a button whose label has room for all of its cells, at most
// STRIP_BUTTON_LABEL_CELL_LIMIT; a longer label is cut and ends in "…". O(label.size).
float strip_button_width(const App *app, String label);
// Draws the button and reports what the pointer did to it. A label that does not fit into
// `rectangle` is cut. O(cells of the button).
StripButtonResult strip_button_draw(App *app, uint64_t id, Rectangle rectangle, String label, StripButtonOptions options);
