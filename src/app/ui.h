#pragma once

#include "app/theme.h"
#include "base/base.h"
#include "base/memory.h"
#include "platform/platform.h"
#include "render/draw.h"
#include "render/glyph_atlas.h"

// The controls every part of the window is built from: buttons, text fields, list rows,
// scrollbars, popups. Immediate mode: nothing is created or kept per control. Each frame the
// application calls one function per control it wants on screen; the function draws the control
// and reports what the user did to it.
//
//     ui_begin_frame(&ui, &draw_list, &atlas, &theme);
//     for each event: ui_handle_event(&ui, &event);      // pointer, scroll and focus events
//     if (ui_button(&ui, ui_id(string_literal("save"), 0), rectangle, string_literal("Save"), {})) { ... }
//     ...
//     ui_end_frame(&ui);
//
// Looks: a boxy grid. Everything that reacts to a press is a rectangle with a border and one of the
// control backgrounds of the theme; it changes background while the pointer is over it and while
// it is pressed, so that it is always visible what can be pressed. A control that is active (a
// toggle that is on, the tab that is shown, the default button) has backgrounds of its own for
// the three states, so that it differs from its neighbours whatever the pointer does
// (ui_control_background). All text is in the one monospace font, and every size is a whole
// number of pixels derived from the cell.
//
// Input: a control is an item, an id with a rectangle. Pointer events are matched against the items
// of the previous frame, because that is what the user saw and aimed at; the topmost item under
// the pointer (the one registered last) gets the event. While a button is held, moves and the
// release go to the item that was pressed. Nothing is lost when several events arrive in one
// frame: they are kept in order and each control looks at the ones addressed to it.
//
// Keys are not routed here: the application knows which text field has the focus and passes keys
// and text to it.
//
// Cost: ui_handle_event looks through the items of the previous frame for the one under the
// pointer, and every control looks through the pointer events of the frame for its own, so a frame
// costs O(items x events) on top of what it draws. With ordinary content that is nothing: a window
// of 230 controls takes 40 us to build, with or without events. At the limits it is bounded:
// UI_ITEM_LIMIT items take 0.1 ms to register (1.3 ms as buttons with labels), and
// UI_POINTER_EVENT_LIMIT presses and releases in that frame add 5 ms, 3.5 ms of it in
// ui_handle_event. (M3 Max, optimized build; tests/test_app_ui.cpp prints the numbers.)

struct UiMetrics {
    float cell_width;
    float cell_height;
    float border;        // thickness of borders and separators (GlyphAtlas.stroke_thickness)
    float padding_x;     // between the border of a control and its text: one cell
    float padding_y;     // above and below the text of a control or list row
    float row_height;    // height of every control, strip and list row: cell_height + 2 * padding_y
};

UiMetrics ui_metrics(const GlyphAtlas *atlas);

// An id is any value that is the same for the same control in consecutive frames and differs
// between controls on screen. 0 is no item.
uint64_t ui_id(String name, uint64_t index);

// Items of one frame. A control registered beyond the limit is drawn and reacts to nothing, and
// neither does the last one within the limit nor anything else inside the smallest rectangle
// around these controls: a press there reaches no control rather than one that is covered.
constexpr uint32_t UI_ITEM_LIMIT = 1u << 14;
constexpr uint32_t UI_POINTER_EVENT_LIMIT = 256;
// Items scrolled in one frame; the scrolling of a further item in the same frame is dropped.
constexpr uint32_t UI_SCROLL_TARGET_LIMIT = 16;
// Points (GlyphAtlas.scale_factor pixels each) that a scroll gesture moves along one of the two
// axes before its axis is decided (ui_handle_event).
constexpr float UI_SCROLL_AXIS_DISTANCE = 4.0f;

struct UiItem {
    uint64_t id;           // 0: nobody's, in place of the controls beyond UI_ITEM_LIMIT
    Rectangle rectangle;   // the part inside the clip at the time it was registered
    bool is_scrollable;    // scroll events go to the topmost scrollable item under the pointer
};

enum struct UiPointerEventKind : uint8_t {
    Press,
    Release,
    Move,
};

struct UiPointerEvent {
    UiPointerEventKind kind;
    PointerButton button;
    uint8_t press_count;
    uint8_t modifiers;
    uint64_t item_id;   // the item the event is addressed to; 0 when there is none
    // The item is the topmost one under the pointer. False for an event that goes to the item
    // only because the left button is held on it.
    bool is_over_item;
    float x;
    float y;
};

struct UiScrollTarget {
    uint64_t item_id;
    float delta_x;   // pixels, summed over the frame; deltas in rows are converted with the cell size
    float delta_y;
};

enum struct UiScrollAxis : uint8_t {
    Undecided,
    Horizontal,
    Vertical,
};

struct Ui {
    DrawList *draw_list;
    GlyphAtlas *atlas;
    const Theme *theme;
    UiMetrics metrics;

    Array<UiItem> items;            // registered this frame, in drawing order
    Array<UiItem> previous_items;   // of the frame before: what events are matched against

    float pointer_x;
    float pointer_y;
    bool is_pointer_inside;         // false after PointerLeave until the next pointer event
    uint64_t hovered_item_id;       // topmost previous item under the pointer; 0 while another item is pressed
    uint64_t pressed_item_id;       // the item the left button was pressed on and is still held on
    uint8_t pressed_press_count;    // the press count of that press
    // While a scrollbar is pressed: where the pointer was at the press along the track, and the
    // scroll fraction that belongs to that place (outside [0, 1] for a press on the track near one
    // of its ends). The fraction is not a number from the end of the frame of a press that its
    // scrollbar did not see.
    float pressed_pointer_position;
    double pressed_scroll_fraction;
    bool has_pressed_scroll_fraction;   // the scrollbar that is pressed has seen the press and set the two
    // For the caller of the scrollbar that is pressed, which alone writes and reads it: the extent
    // of the content its fractions refer to, where that can change under a drag (ui_scrollbar_is_dragged).
    double pressed_scroll_extent;
    uint64_t scroll_gesture_item_id;   // the item a scroll gesture began on, until its momentum ends
    UiScrollAxis scroll_gesture_axis;   // the axis that gesture keeps to
    // What the deltas of that gesture add up to, up to the event that decided its axis, in pixels.
    float scroll_gesture_delta_x;
    float scroll_gesture_delta_y;

    // At the limit a Move replaces the last event when that is a Move and otherwise takes the place
    // of the oldest Move, as a Press or Release does; a Press or Release is never dropped (see
    // ui_handle_event).
    UiPointerEvent pointer_events[UI_POINTER_EVENT_LIMIT];
    uint32_t pointer_event_count;
    UiScrollTarget scroll_targets[UI_SCROLL_TARGET_LIMIT];
    uint32_t scroll_target_count;

    // The shape the controls under the pointer ask for; Arrow at the start of each frame. The
    // application passes it to the platform when it changed.
    PointerShape pointer_shape;
    // Where the text field that has the focus puts text in: the cell at its caret, in front of a
    // composition, as ui_text_field drew it. Zero size at the start of each frame and while no
    // focused text field is drawn. The application passes it to the platform, so that every text
    // field has the candidates of an input method beside it.
    Rectangle text_input_rectangle;
    // Set by the application before it draws the controls: the carets of focused text fields are
    // drawn only while it is true, which is how they blink in step with the caret of the editor.
    bool is_caret_visible;
    // Set by ui_end_frame when the item under the pointer is not the one the frame was drawn for
    // (the content moved under a resting pointer): the application draws again without waiting
    // for an event, so that the right control shows as hovered.
    bool needs_another_frame;
};

void ui_create(Ui *ui);
void ui_destroy(Ui *ui);

// The items of the last frame become the previous items; events and scroll targets are emptied.
// Every control below is called between ui_begin_frame and ui_end_frame.
void ui_begin_frame(Ui *ui, DrawList *draw_list, GlyphAtlas *atlas, const Theme *theme);
// PointerPress, PointerRelease, PointerMove, PointerLeave, Scroll and WindowFocus; other kinds are
// ignored. The left button captures: from its press to its release every pointer event goes to the
// item it was pressed on, and its release goes nowhere when it was pressed on no item. The other
// buttons do not capture. When the window loses the focus, a held item is let go without being
// activated: it gets a Release that is not over it, at the place of the pointer. Its real release
// may never arrive (a system panel or another window took it), and one that does arrive goes
// nowhere. A press of the left button that arrives while it is held all the same begins anew on
// the item under the pointer; the item held before gets no Release.
//
// A scroll gesture (the events from a Begin up to the next Begin, so with its momentum) goes to
// the scrollable item it began on and keeps to one axis, so that fingers that move down a
// trackpad do not move the content sideways as well. The axis is decided by the first event with
// which the deltas of the gesture add up to UI_SCROLL_AXIS_DISTANCE points or more along one of
// the axes, in either direction: it is the axis along which they add up to more, the vertical
// axis when they add up to the same along both. Until then an event scrolls by its vertical delta
// alone, so that the common gesture is not held up. The event that decides for the horizontal
// axis scrolls by what the horizontal deltas add up to with its own, and from the decision on
// each event scrolls by its delta along the axis alone. A Scroll that belongs to no gesture
// (ScrollPhase::Single) scrolls by both of its deltas.
//
// Returns false, having changed nothing, only for a Press, a Release or a loss of the focus with
// an item held, when the frame already holds UI_POINTER_EVENT_LIMIT presses and releases: the
// application ends the frame and passes the event to the next one, so that none is lost.
// O(previous items).
bool ui_handle_event(Ui *ui, const PlatformEvent *event);
// O(items).
void ui_end_frame(Ui *ui);

struct UiItemState {
    bool is_hovered;
    bool is_pressed;       // the left button is held on it
    bool was_pressed;      // the left button was pressed on it in this frame
    // The left button was pressed on it and released over it, in this frame or begun earlier: the
    // control was chosen.
    bool was_activated;
    uint8_t press_count;   // of the press that set was_pressed or was_activated
    uint8_t modifiers;     // of that press when was_pressed, and otherwise of the release that set was_activated
};

// Registers an item for this frame and reports what happened to it. For controls drawn by the
// caller: tabs, tree rows, the editor area. An item whose rectangle lies outside the clip is not
// registered. O(pointer events of the frame).
UiItemState ui_item(Ui *ui, uint64_t id, Rectangle rectangle, bool is_scrollable);
// The pointer events of this frame addressed to `id`, in order: for controls that follow the
// pointer (text selection, dragging a divider). Returns the number written, at most `event_capacity`.
uint32_t ui_item_pointer_events(const Ui *ui, uint64_t id, UiPointerEvent *events, uint32_t event_capacity);
// The scrolling addressed to the scrollable item `id` in this frame, in pixels. False when there was none.
// Each delta is a number within 1e9 either way, whatever the events held: a delta that is not a
// number counts as 0, and a larger one or a larger sum is cut to that.
bool ui_item_scroll(const Ui *ui, uint64_t id, float *delta_x, float *delta_y);

// Text in one row of cells, clipped to `cell_limit` cells; escapes in the theme's escape color.
// Returns the cells used.
uint32_t ui_text(Ui *ui, float x, float y, String text, ThemeColor color, FontStyle style, uint32_t cell_limit);
// A filled rectangle with a border along its inside.
void ui_box(Ui *ui, Rectangle rectangle, ThemeColor background, ThemeColor border);

struct UiButtonOptions {
    bool is_active;     // a toggle that is on, the choice that is in effect
    bool is_disabled;   // drawn dim, reacts to nothing; a press on it does not reach what it covers
};

// The background of a control in each of its states; pressed counts before hovered.
ThemeColor ui_control_background(bool is_active, bool is_hovered, bool is_pressed);
// The color of text on that background: `color_at_rest` (dim text, a mark in a color of its own)
// on a control at rest, and ThemeColor::ControlText on one that is under the pointer, pressed or
// active, where no other color of text has the contrast that app/theme.h promises.
ThemeColor ui_control_text_color(ThemeColor color_at_rest, bool is_active, bool is_hovered, bool is_pressed);

// A bordered button with its label centered. A label that does not fit inside the border is cut
// to the cells that leave the padding free and ends in "…". An active button also has its border
// in the accent color. Returns true when it was activated. O(cells of the button).
bool ui_button(Ui *ui, uint64_t id, Rectangle rectangle, String label, UiButtonOptions options);
// The width a button needs for `label`: its cells, padding and borders. O(label.size).
float ui_button_width(const Ui *ui, String label);

// One row of a list: hovered and selected backgrounds, no border. The caller draws the content
// with ui_text afterwards.
UiItemState ui_list_row(Ui *ui, uint64_t id, Rectangle rectangle, bool is_selected);

struct UiListLayout {
    uint64_t first_row;   // first row that is at least partly visible
    uint32_t row_count;   // rows to draw
    float first_row_y;    // y of first_row; rows follow at metrics.row_height
};

// Which rows of a list of `total_row_count` rows are visible in `rectangle` when it is scrolled
// down by `*scroll_y` pixels. Clamps `*scroll_y` so that the list never scrolls past its end; a
// value that is not a number becomes 0. Rows lie on whole pixels: a fraction of a pixel in
// `*scroll_y` is kept for the caller to add to and does not move them. Exact while the list is
// at most 2^52 pixels high. O(1): a list is drawn in time proportional to what is visible.
//
// `scroll_y` is a double because a float holds whole pixels only up to 2^24: beyond 350 thousand
// rows a list would move in steps of several pixels and swallow smaller scroll deltas.
UiListLayout ui_list_layout(const Ui *ui, Rectangle rectangle, uint64_t total_row_count, double *scroll_y);

// A vertical scrollbar in `track`. `visible_fraction` is the part of the content that is visible,
// which sets the size of the thumb (never smaller than one row height, never larger than the
// track); `*scroll_fraction` in [0, 1] is where the visible part starts within what can be
// scrolled. Dragging the thumb moves it with the pointer; a press on the track puts the middle of
// the thumb there, and the drag goes on from that. A press on the thumb alone changes nothing.
// Returns true when it changed `*scroll_fraction`. With visible_fraction >= 1, or one that is not
// a number, only the track is drawn; it still takes the presses on it. A `*scroll_fraction` outside
// [0, 1] is shown as the nearer end and one that is not a number as 0; it is left as it is until a
// drag changes it, and what the scrollbar writes is always within [0, 1]. A scrollbar that is not
// drawn in the frame of its press has no place to drag from: it stays where it is until the release.
//
// The track has an edge one border wide in ThemeColor::Border along the side that faces the
// content it scrolls, its left side, so that it reads as a track where its color is close to
// that of the content; the thumb fills the track beside the edge.
bool ui_scrollbar(Ui *ui, uint64_t id, Rectangle track, double visible_fraction, double *scroll_fraction);
// The same along the x axis, for content above the track: the thumb is at least one row height
// wide, and the edge is along the top of the track.
bool ui_scrollbar_horizontal(Ui *ui, uint64_t id, Rectangle track, double visible_fraction, double *scroll_fraction);
// True in the frames in which the scrollbar `id` applies a drag that began in an earlier frame:
// from the frame after the one that drew it with its press through the one with the release. A
// caller whose content changes its extent under a drag keeps the extent of the frame of the press
// in Ui.pressed_scroll_extent and passes fractions of that extent while this is true. Call it
// before the scrollbar is drawn. O(pointer events of the frame).
bool ui_scrollbar_is_dragged(const Ui *ui, uint64_t id);

// A single-line text field: the find pattern, the filter of a list, a line number. The text is
// valid UTF-8 without control codes: what is inserted is cleaned up (invalid bytes dropped, line
// terminators and tab characters turned into spaces) and cut to what fits.
//
// Cleaning up: "\r\n", "\n", "\r" and a tab character become one space each; every other C0
// control, DEL and the C1 controls are dropped like invalid bytes. Cut to what fits: the cleaned
// text ends at the last of its cluster boundaries within the room there is. After every change of
// the text an offset that the change left inside a cluster moves to the start of that cluster
// (cluster_start_at_or_before). Every function costs O(UI_TEXT_FIELD_SIZE_LIMIT) at worst, plus
// the bytes of the text it is given, of which it looks at no more than
// UI_TEXT_FIELD_INSERT_SIZE_LIMIT; ui_text_field costs that much to draw and once more for every
// pointer event of the frame that is addressed to it.
constexpr uint32_t UI_TEXT_FIELD_SIZE_LIMIT = 1024;
constexpr uint32_t UI_TEXT_FIELD_COMPOSITION_SIZE_LIMIT = 256;
constexpr uint64_t UI_TEXT_FIELD_INSERT_SIZE_LIMIT = 64 * 1024;

struct UiTextField {
    uint8_t bytes[UI_TEXT_FIELD_SIZE_LIMIT];
    uint32_t size;
    uint32_t anchor_offset;   // cluster boundaries, like the selection of a view
    uint32_t caret_offset;
    uint32_t first_cell;      // cells scrolled out at the left so that the caret stays visible
    // Uncommitted text of an input method, shown underlined at the caret; not part of `bytes`.
    uint8_t composition[UI_TEXT_FIELD_COMPOSITION_SIZE_LIMIT];
    uint32_t composition_size;
    // The part of it the input method works on, underlined twice as thick; the caret stands behind
    // that part.
    uint32_t composition_selection_offset;
    uint32_t composition_selection_size;
    // Incremented whenever `bytes` changes, so that the caller notices a new pattern or filter.
    uint64_t text_generation;
};

String ui_text_field_text(const UiTextField *field);
String ui_text_field_selected_text(const UiTextField *field);
// Replaces the whole text and puts the caret at its end. A composition stays: the input method
// still holds it.
void ui_text_field_set_text(UiTextField *field, String text);
void ui_text_field_select_all(UiTextField *field);
// Replaces the selection, as typed, pasted or committed by an input method, and ends a composition.
void ui_text_field_insert_text(UiTextField *field, String text);
// The uncommitted text of an input method, cleaned up and cut like inserted text; empty text ends
// the composition. A composition that begins removes the selected text, as it does everywhere on
// macOS. The input method works at the end of the text.
void ui_text_field_set_composition(UiTextField *field, String text);
// The same for a TextComposition event, which also says what part of the text the input method
// works on: that part is kept, clamped into the text, while cleaning up and cutting left the text
// as it was, and is the end of the text otherwise.
void ui_text_field_set_composition_of_event(UiTextField *field, const PlatformEvent *event);
// Editing keys of a text field: Left, Right, Home, End (with Shift extending the selection, with
// Option by word, with Command to the ends), Backspace and Delete (with Option by word, Backspace
// with Command to the start, Delete with Command to the end), Command+A. Without Shift, Left and
// Right put the caret at that end of a selection. Returns false for every other key and for every
// key with Control, which the caller then handles itself (Return, Escape, Up, Down, cut, copy,
// paste).
bool ui_text_field_handle_key(UiTextField *field, Key key, uint8_t modifiers);

// Draws the field (input background, border in the accent color and a caret while focused,
// `placeholder` in dim text while it holds neither text nor a composition; a composition
// underlined at the caret, as the editor area shows one) and lets the pointer
// place the caret and select: a press places it (with Shift it extends the selection), a double
// press selects a word, a triple press everything, a drag after a single press extends. Returns
// true when it was pressed, which is when the caller gives it the focus. Asks for the TextBeam
// pointer shape while the pointer is over it.
bool ui_text_field(Ui *ui, uint64_t id, Rectangle rectangle, UiTextField *field, bool is_focused, String placeholder);

// A popup is drawn after everything it covers. ui_popup_begin registers an item over the whole
// frame, so that nothing underneath reacts while the popup is open, dims what was drawn before it
// (ThemeColor::PopupVeil over the whole frame), draws the popup's box and clips to its inside.
// The box is the panel background with an edge in ThemeColor::PopupBorder that is two borders
// wide: one along the inside of `rectangle`, where a box has its border, and one around it. The
// veil leaves the box the brightest part of the frame in a dark theme and the only part that is
// not grayed in a light one, and the edge tells it from the page where their colors are close.
// Returns true when a press landed outside `rectangle`, which is when the caller closes the popup.
//
// Nothing underneath reacts: it is neither hovered nor pressed nor scrolled, from the frame after
// the one that first shows the popup, since events are matched against the previous frame. An item
// that is held when the popup appears stays held until the release, which does not activate it
// under the popup, and a scroll gesture in progress stays with its item until it ends. The press
// that returns true is a press of any button on what the popup covers; a press on a control that
// is drawn after ui_popup_end, over the popup, is not one. Call both outside every clip.
bool ui_popup_begin(Ui *ui, uint64_t id, Rectangle rectangle);
void ui_popup_end(Ui *ui);
