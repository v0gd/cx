#pragma once

#include "app/document_diff.h"
#include "app/settings.h"
#include "app/theme.h"
#include "app/ui.h"
#include "base/base.h"
#include "base/memory.h"
#include "syntax/syntax.h"
#include "text/search.h"
#include "view/layout.h"
#include "view/view.h"

// The editor area shows one view: a gutter, the rows of the viewport, a scrollbar and, where
// lines are not wrapped, a horizontal scrollbar. It draws only the rows that are visible and maps
// the pointer onto them. It owns nothing: the application lends it a view and everything the view
// shows for the duration of a frame.
//
//     +--------+-------------------------------------------+--+
//     | gutter | viewport                                  |sb|
//     | m 1234 | text rows                                 |  |
//     |        +-------------------------------------------+  |
//     |        | horizontal scrollbar                      |  |
//     +--------+-------------------------------------------+--+
//
// Gutter: one cell for the hunk marker, the line number right-aligned, one empty cell. The first
// row of a line carries its number; further rows of the line and ghost rows carry none. It shows
// its rows as far down as the viewport reaches.
//
// What a row looks like, from back to front:
//   - background: the removed background on ghost rows; the added background on rows of document
//     lines inside a hunk; the current line background on the rows of the main caret's line when
//     it has no selection and lies in no hunk;
//   - emphasis: on a document line and a ghost line that are paired (HunkDetail), the bytes
//     diff_intraline reports, widened to whole clusters, in the two emphasis colors;
//   - search matches, then selections. The match the application stands at is its main selection
//     (is_main_selection_match), drawn in ThemeColor::SearchMatchCurrentBackground with an
//     outline in ThemeColor::SearchMatchCurrentBorder along the inside of its cells in each row,
//     whoever has the keyboard focus, so that it stands out among the other matches;
//   - the text: each cluster in the color and font style of its token; escapes as their digits in
//     the escape colors; a tab character as empty cells; ghost rows in their own token colors too
//     (see "Ghost lines" below). Bytes of a line behind SYNTAX_LINE_SIZE_LIMIT are plain text;
//   - behind a last line that has no newline and lies in a hunk, of the document or of the base
//     (a ghost row), the words "no newline" in the escape colors, one cell behind the end of the
//     line: what git says of such a line, and what tells a line from its base line when the two
//     differ by the final newline alone (diff/diff.h). The words are no text of the line: no caret
//     goes there, and the viewport cuts them off where the line leaves no room for them. Behind a
//     line wider than the viewport that leaves the few cells the view scrolls to behind the end of
//     a line, and behind a last row that soft wrap has filled it leaves none: there only the
//     marker in the gutter and the counts tell of the hunk;
//   - the composition of an input method at the main caret, underlined, covering what is under it
//     and moved left where it would not fit in front of the last cell of the viewport; the part the
//     input method works on is underlined twice as thick, and the caret stands behind that part;
//   - carets, while the area has the focus and the caret is in its visible phase.
// All rectangles of a row are drawn before its glyphs (render/glyph_atlas.h).
//
// Hunk markers in the gutter: the added marker color beside document lines of a hunk without base
// lines, the modified marker color beside those of a hunk with both, and the removed marker color
// beside ghost rows, or as a short bar between two rows where lines were removed and ghost rows
// are not shown. The scrollbar track carries the same colors at the places of the hunks. The empty
// last line of the document is in no hunk (diff/diff.h) and has neither background nor marker,
// whatever the two texts end with; lines removed at the end of the document are ghost rows above it.
//
// Scrollbar. The track stands for the places (view/layout.h) from 0 to the place of the last row
// that the view lets come to the top of the viewport, and behind that for the part of the content
// the viewport shows from there on. The thumb is as tall as that part, at least one row height,
// whatever the scroll position. Its top is the place of the top of the viewport: the place of the
// top row, moved on towards that of the row below it by the part of the top row that is scrolled
// out. The mark of a hunk reaches from the place of its first document line to the place of the
// line behind its last one, at least two border widths, by the same mapping: the mark of a hunk at
// the top of the viewport begins at the top of the thumb. Where nothing scrolls there is no thumb,
// and the lines take the part of the track in front of where the middle row of the viewport would
// stand. A thumb that is dragged moves with the pointer by whole pixels and the view follows it
// by parts of a row, so that the thumb stands still while the pointer does, and the ends of the
// track are the ends of the scrolling. Ghost rows share the place of the line they stand above
// (view/layout.h): the thumb does not move while the view scrolls through them, and dragging the
// thumb passes over them.
//
// Horizontal scrollbar. Without soft wrap the viewport ends one and a half cell widths above the
// bottom of the area, and that strip below it is the track (EditorAreaGeometry.horizontal_scrollbar):
// the room is taken from the viewport whether the scrollbar is shown or not, so that it never
// covers a row and no row moves when it comes and goes. It is shown, and takes presses, only
// while the view is scrolled sideways or a row of the frame has more cells than the viewport;
// otherwise the strip is editor background and belongs to the item of the area. The track stands
// for the cells that are known: from 0 to the cell behind the end of the widest row of the frame
// (measured for the rows within EDITOR_AREA_WIDEST_ROW_WORK_LIMIT), or to the right edge of the
// viewport where the view is scrolled further than that. The thumb is the part the viewport
// shows. A thumb that is dragged moves with the pointer and the view follows it by parts of a
// cell; the track keeps the extent it had at the press until the release, whatever rows come
// into view meanwhile. With soft wrap there is no strip.
//
// Ghost lines. A base line has no stored start state, so the ghost lines of a hunk are lexed in
// sequence: the first one from the start state `syntax_states` holds for the document line the hunk
// stands at (hunk.document_first_line), each further one from the state the ghost line above it
// left. The first one starts from the all-zero state instead when there are no `syntax_states` or
// the hunk stands behind the last line they hold, which is where lines were removed at the end of
// the document. Above the first ghost line a frame lexes (the first one of which the viewport shows
// bytes in front of SYNTAX_LINE_SIZE_LIMIT), the ghost lines of its hunk are lexed for their state
// alone, but no more than EDITOR_AREA_GHOST_LEXED_LINE_LIMIT lines and
// EDITOR_AREA_GHOST_LEXED_SIZE_LIMIT bytes of them (a line counts with what is lexed of it, at most
// SYNTAX_LINE_SIZE_LIMIT): the lexing begins at the first line of the hunk when all of them are
// within both, and otherwise with the all-zero state at the nearest line from which they are.
// A ghost line is therefore colored as the base colors it when the document leaves the same
// constructs open in front of the hunk as the base does (and the application has lexed that far),
// and when either the hunk begins within those limits above the viewport or nothing that spans
// lines is open in the base at the line where the lexing begins.
//
// Cost per frame: O(visible rows * bytes per row), where a row has at most SEGMENT_SIZE_LIMIT
// bytes, plus the lexing of the visible lines (at most SYNTAX_LINE_SIZE_LIMIT bytes each) and of
// the ghost lines above the viewport within their limits (0.2 ms at worst), plus O(log) lookups
// for hunks and selections. Nothing depends on the size of the document, on the
// number of selections or on the number of hunks beyond EDITOR_AREA_SCROLLBAR_MARK_LIMIT.
// The steps of a frame and the worst case of each:
//   - the rows of the viewport are walked once, and once more after each of scroll input, a drag
//     that scrolls and a moved scrollbar: a row costs O(1), and O(SEGMENT_SIZE_LIMIT) for each
//     segment entered with soft wrap;
//   - pointer events: each press, and the last of the moves between two presses, costs one
//     view_press_pointer or view_move_pointer, at most UI_POINTER_EVENT_LIMIT of them;
//   - scrolling walks the rows scrolled over, at most VIEW_ROW_COUNT_LIMIT; a drag that scrolls
//     to the right reads the row under the pointer once more, O(SEGMENT_SIZE_LIMIT), and a moved
//     scrollbar looks up the rows around the place of its thumb, O(log pieces + log hunks) and
//     O(SEGMENT_SIZE_LIMIT) with soft wrap, plus half the rows of the viewport at the end of the
//     track;
//   - the horizontal scrollbar: the rows of the frame are read and measured to their ends once,
//     O(SEGMENT_SIZE_LIMIT) each and EDITOR_AREA_WIDEST_ROW_WORK_LIMIT in all, except in the
//     frames of a drag of its thumb, and once more in a frame with scroll input to the right;
//   - the scrollbar: for the end of its track half the rows of the viewport are walked back from
//     the last row of the document, at the cost of rows as above. Not in a document with more
//     lines than the track has pixels times two more than the viewport has rows: there that end
//     is less than half a pixel from the end of the track. The marks visit
//     EDITOR_AREA_SCROLLBAR_MARK_LIMIT hunks at most;
//   - search: the bytes from the first visible row to the last once, at the speed text/search.h
//     states, plus the pattern once per match;
//   - hunk details within `detail_budget_nanoseconds`, exceeded by at most one pairing (about a
//     millisecond at the limits, with reading its lines) or one diff_intraline call (0.4 ms);
//   - drawing: every cluster of a visible row up to the right edge of the viewport is looked at,
//     those scrolled out at the left without being drawn (a run of printable ASCII at one
//     comparison per byte), and every selection, caret, match and emphasis range that reaches the
//     visible cells of a row is one rectangle.
// A frame shows at most EDITOR_AREA_ROW_LIMIT rows and EDITOR_AREA_CELL_LIMIT cells per row, so
// that an absurd rectangle is bounded too; what lies beyond is not drawn. A row is drawn whole or
// not at all: where the draw list has no room left for a whole row in front of the
// EDITOR_AREA_INSTANCE_RESERVE instances that the area leaves to what is drawn after it, that row
// and the rows below it stay empty. That takes more than 900,000 cells of text or 600,000 cells of
// escapes: a viewport of 7680 x 4320 pixels at the smallest font, whose frame is also the slowest
// there is, 20 to 30 ms.

// Hunks visited for the marks on the scrollbar; with more hunks every k-th is drawn. Marks that
// fall on the same pixels as the mark before them are left out.
constexpr uint32_t EDITOR_AREA_SCROLLBAR_MARK_LIMIT = 4096;
// The work a frame does to measure its rows for the widest one: 1 for each byte that is a cluster
// of printable ASCII and 8 for each other byte, 0.4 ms at worst. The rows below those that use it
// up are not measured, so that the track of the horizontal scrollbar can end in front of their
// ends; scroll input is not held to the rows then (editor_area_update). That takes 64 rows of
// SEGMENT_SIZE_LIMIT letters each, or 8 such rows of other bytes.
constexpr uint64_t EDITOR_AREA_WIDEST_ROW_WORK_LIMIT = 1 << 19;
constexpr uint32_t EDITOR_AREA_ROW_LIMIT = VIEW_ROW_COUNT_LIMIT;
constexpr uint32_t EDITOR_AREA_CELL_LIMIT = 4096;
// Instances of the draw list (DRAW_INSTANCE_LIMIT) that the area does not use, so that the strips,
// panels and popups drawn after it are drawn whatever the area shows.
constexpr uint32_t EDITOR_AREA_INSTANCE_RESERVE = 1 << 16;
// Ghost lines above the viewport that a frame lexes for the start state of the first one it shows.
constexpr uint32_t EDITOR_AREA_GHOST_LEXED_LINE_LIMIT = 256;
constexpr uint64_t EDITOR_AREA_GHOST_LEXED_SIZE_LIMIT = 32 * 1024;
// Free bytes of EditorArea.scratch that are always enough for one frame. With less the frame
// degrades visibly instead of failing: no token colors, no emphasis, and with less than the rows
// of the viewport need, no rows.
constexpr uint64_t EDITOR_AREA_SCRATCH_SIZE = 8ull << 20;
// Search matches highlighted in the viewport per frame, counted from the top row; a match counts
// once for every row it shows in.
constexpr uint32_t EDITOR_AREA_SEARCH_MATCH_LIMIT = 4096;
constexpr uint64_t HUNK_DETAILS_ARENA_SIZE = 64ull << 20;
constexpr uint32_t HUNK_DETAIL_LIMIT = 4096;
// A pair whose lines differ in more places than this on either side counts as not compared: so
// many marks would say nothing, and without them the hunks of one frame always fit into the arena.
constexpr uint32_t HUNK_DETAIL_RANGE_LIMIT = 256;

// The pairing and the intraline ranges of one hunk, computed when the hunk first comes into view.
// A hunk of one base line and one document line is a pair also when diff_pair_lines does not find
// that the two resemble each other: one line was written over the other, and the pair has ranges
// when diff_intraline finds enough in common to mark less than the whole of both lines.
struct HunkDetail {
    DiffHunk hunk;
    DiffLinePair *pairs;
    IntralineDiff *pair_diffs;   // one per pair; no ranges for a pair that was not compared
    uint32_t pair_count;
    // Pairs [0, compared_pair_count) have been looked at; the rest are outstanding and are
    // compared in a later frame.
    uint32_t compared_pair_count;
};

// What was computed for the hunks seen since the hunks last changed. Everything is dropped when
// DocumentDiff.hunks_generation moves on, when the arena is full and when HUNK_DETAIL_LIMIT is
// reached; the hunks in view are then computed again. A hunk that does not fit even then keeps
// what was compared of it, and the rest of its pairs count as not compared until the next drop.
// One HunkDetails belongs to one DocumentDiff: the generation is all that tells its hunks apart.
//
// Hunks with more than DIFF_PAIRING_LINE_LIMIT lines on a side are not paired and lines longer
// than DIFF_INTRALINE_SIZE_LIMIT are not compared: their rows show the whole-line backgrounds
// only. Pairing a hunk at the limits takes about a millisecond and comparing one pair up to
// 0.4 ms, 256 of which a hunk can have, so a frame computes details pair by pair only until
// `detail_budget_nanoseconds` of it are used and asks for another frame. The first pairing or
// comparison of a frame is made whatever the budget, so that repeating a frame always gets further.
struct HunkDetails {
    Arena arena;
    Array<HunkDetail> details;   // ascending by hunk.document_first_line, then hunk.base_first_line
    uint64_t hunks_generation;
};

void hunk_details_create(HunkDetails *details);
void hunk_details_destroy(HunkDetails *details);

// Everything the area shows in one frame.
struct EditorArea {
    View *view;
    Document *document;
    const DiffBase *diff_base;     // null when nothing is compared or the file is not in the base
    const DocumentDiff *diff;      // null when nothing is compared
    HunkDetails *hunk_details;     // null when `diff` is null
    // Start states as far as the application has lexed; lines behind are drawn from the best guess
    // and corrected in a later frame.
    const SyntaxStates *syntax_states;
    Language language;
    const Settings *settings;      // wrap, ghost rows, line numbers, tab width
    bool is_focused;
    bool is_caret_visible;         // the visible phase of the blinking caret
    // Uncommitted text of an input method and the part of it the input method works on.
    String composition;
    uint32_t composition_selection_offset;
    uint32_t composition_selection_size;
    // Matches of this pattern are highlighted where they reach into the visible cells of a document
    // row; empty for none. They are the matches of a search that starts in front of the visible
    // bytes of the top row and goes on behind each match it finds, and that starts anew in front
    // of the visible bytes of a row when it has passed bytes that are scrolled out at the left or
    // right. Where occurrences of the pattern overlap each other, as those of "aa" do in "aaa",
    // which of them are highlighted therefore depends on the scroll position, and they need not be
    // the ones a search from the start of the document counts.
    String search_pattern;
    SearchOptions search_options;
    // The main selection is the match the application stands at.
    bool is_main_selection_match;
    Arena *scratch;                // rewound by the caller after the frame
    uint64_t detail_budget_nanoseconds;
    // The time since the previous frame of this area, by which a drag held outside the viewport
    // scrolls; 0 when the caller does not know it, which counts as 1/120 s.
    uint64_t nanoseconds_since_previous_frame;
};

struct EditorAreaGeometry {
    Rectangle rectangle;
    Rectangle gutter;
    Rectangle viewport;
    Rectangle scrollbar;
    Rectangle horizontal_scrollbar;   // below the viewport; without size with soft wrap
    uint32_t line_number_cell_count;
    uint32_t viewport_row_count;    // whole rows that fit into the viewport, at most EDITOR_AREA_ROW_LIMIT
    uint32_t viewport_cell_count;   // whole cells that fit into the viewport, at most EDITOR_AREA_CELL_LIMIT
};

// Divides `rectangle`. The gutter is as wide as the digits of `line_count` need, at least three,
// and has no line numbers when the settings turn them off. The scrollbar is one and a half cells
// wide. In a rectangle too narrow for all three the gutter comes first, then the scrollbar. The
// horizontal scrollbar is as high as the scrollbar is wide and takes its room from the bottom of
// the viewport ("Horizontal scrollbar" above); a rectangle too low for it and one row has none.
// A width or height that is negative or not a number counts as 0.
EditorAreaGeometry editor_area_geometry(const UiMetrics *metrics, Rectangle rectangle, uint64_t line_count,
                                        const Settings *settings);

// The layout the area uses for this frame, and the one place where the application gets the
// layout of a view for the view commands between two frames: soft wrap when the settings ask for
// it, hunks and base document when there is a diff with hunks. Rows wrap one cell short of the
// width of the viewport, so that the caret at the end of a full row and the cell that stands for a
// selected line terminator are visible.
//
// The hunks are handed out only while they describe the document as it is now: has_hunks is set,
// DocumentDiff.followed_change_sequence equals the document's change sequence, and the last hunk
// ends inside the document and inside the base document. Otherwise the layout has no hunks and no
// base document. Between a change of the document and the next document_diff_follow a hunk can
// reach behind the last line of the document, which view/layout.h does not check; a layout made
// in between therefore costs one use without ghost rows and hunk markers instead of a stop.
//
// The layout refers to the hunks of `area->diff` and is valid until the document, the hunks, the
// base or the settings change: the application gets a new one for every view command, not one for
// all the commands of a frame. O(1).
Layout editor_area_layout(const EditorArea *area, const EditorAreaGeometry *geometry);

struct EditorAreaResult {
    bool was_pressed;              // the caller gives the area the focus
    bool did_scroll;
    // Draw again without waiting for an event: hunk details are outstanding, or a drag is held
    // outside the viewport and keeps scrolling.
    bool needs_another_frame;
    // Where the main caret is drawn, for the candidate window of an input method: with a
    // composition the place of its first cell. Zero size when it is outside the viewport.
    Rectangle main_caret_rectangle;
};

// Applies this frame's pointer and scroll input to the view, then draws the area. Call after
// view_follow_document, document_diff_follow and document_diff_refine, so that view, document and
// hunks agree.
//
// Pointer: a press in the viewport places the caret (view_press_pointer: Shift extends, Option
// adds a selection, the press count selects a word or a line), a move with the button held
// extends the selection and scrolls when the pointer is outside the viewport; a press in the
// gutter selects the line and a drag there selects lines. The scrollbar moves the view to the
// place of its thumb ("Scrollbar" above) and the horizontal scrollbar to the cell of its thumb.
// The pointer is a text beam over the viewport.
//
// Scrolling moves the view by pixels (view_scroll_by). To the right it ends where the track of the
// horizontal scrollbar ends: where the cell behind the end of the widest row of the frame, the
// cell the caret stands in there, is the last whole cell in view. The rows are those the frame
// has before the input scrolls it. A view that stands further right than that goes back only, so
// that rows which all fit do not move sideways at all. A frame that could not measure all of its
// rows (EDITOR_AREA_WIDEST_ROW_WORK_LIMIT) scrolls as far as the view goes.
//
// A drag held above or below the viewport scrolls by 15 rows per second for every row height
// between the pointer and the viewport. One held left or right of the viewport scrolls by 15 cells
// per second for every cell width, when lines are not wrapped and the press did not select lines;
// to the right only until the end of the row under the pointer, with the cell behind it where the
// caret stands, is the last whole cell in view. A frame scrolls by the time since the previous one
// (EditorArea.nanoseconds_since_previous_frame; the area keeps no clock), counting at most 1/30 s
// so that a frame that comes late does not jump, and by at most one viewport. The selection is
// extended to what came under the pointer, and needs_another_frame is set as long as the view
// scrolls.
//
// `id` names the item of gutter and viewport; the scrollbar is the item ui_id("editor area
// scrollbar", id) and the horizontal scrollbar, while it is shown, ui_id("editor area horizontal
// scrollbar", id). Draws inside geometry->rectangle only.
EditorAreaResult editor_area_update(Ui *ui, uint64_t id, EditorArea *area, const EditorAreaGeometry *geometry);
