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

constexpr uint32_t STRIP_BUTTON_LABEL_CELL_LIMIT = 32;

struct StripButtonOptions {
    bool is_active;
    bool is_dim;      // the label in the dim text color: a document that is still loading
    bool has_mark;    // the unsaved mark
};

struct StripButtonResult {
    bool was_pressed;           // the left button went down on it, outside the close button
    // Where the last such press stands among the pointer events of the frame, so that the caller
    // can tell which of several buttons was pressed last.
    uint32_t press_event_index;
    bool was_close_requested;   // the close button was activated, or the middle button went down on it
};

// The width of a button whose label has room for all of its cells, at most
// STRIP_BUTTON_LABEL_CELL_LIMIT; a longer label is cut and ends in "…". O(label.size).
float strip_button_width(const App *app, String label);
// Draws the button and reports what the pointer did to it. A label that does not fit into
// `rectangle` is cut. O(cells of the button).
StripButtonResult strip_button_draw(App *app, uint64_t id, Rectangle rectangle, String label, StripButtonOptions options);
