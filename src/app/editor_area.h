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

// The editor area shows one view: a gutter, the rows of the viewport and a scrollbar. It draws
// only the rows that are visible and maps the pointer onto them. It owns nothing: the application
// lends it a view and everything the view shows for the duration of a frame.
//
//     +--------+-------------------------------------------+--+
//     | gutter | viewport                                  |sb|
//     | m 1234 | text rows                                 |  |
//
// Gutter: one cell for the hunk marker, the line number right-aligned, one empty cell. The first
// row of a line carries its number; further rows of the line and ghost rows carry none.
//
// What a row looks like, from back to front:
//   - background: the removed background on ghost rows; the added background on rows of document
//     lines inside a hunk; the current line background on the rows of the main caret's line when
//     it has no selection and lies in no hunk;
//   - emphasis: on a document line and a ghost line that are paired (diff_pair_lines), the bytes
//     diff_intraline reports, widened to whole clusters, in the two emphasis colors;
//   - search matches, then selections;
//   - the text: each cluster in the color and font style of its token; escapes as their digits in
//     the escape colors; a tab character as empty cells; ghost rows in their own token colors too.
//     A base line has no stored start state: every ghost line is lexed from the all-zero state, so
//     one inside a block comment or a multi-line string of the base is colored as code. Bytes of a
//     line behind SYNTAX_LINE_SIZE_LIMIT are plain text;
//   - the composition of an input method at the main caret, underlined, covering what is under it
//     and moved left where it would not fit in front of the last cell of the viewport; the part the
//     input method works on is underlined twice as thick, and the caret stands behind that part;
//   - carets, while the area has the focus and the caret is in its visible phase.
// All rectangles of a row are drawn before its glyphs (render/glyph_atlas.h).
//
// Hunk markers in the gutter: the added marker color beside document lines of a hunk without base
// lines, the modified marker color beside those of a hunk with both, and the removed marker color
// beside ghost rows, or as a short bar between two rows where lines were removed and ghost rows
// are not shown. The scrollbar track carries the same colors at the places of the hunks.
//
// Cost per frame: O(visible rows * bytes per row), where a row has at most SEGMENT_SIZE_LIMIT
// bytes, plus the lexing of the visible lines (at most SYNTAX_LINE_SIZE_LIMIT bytes each), plus
// O(log) lookups for hunks and selections. Nothing depends on the size of the document, on the
// number of selections or on the number of hunks beyond EDITOR_AREA_SCROLLBAR_MARK_LIMIT.
// The steps of a frame and the worst case of each:
//   - the rows of the viewport are walked once, and once more after each of scroll input, a drag
//     that scrolls and a moved scrollbar: a row costs O(1), and O(SEGMENT_SIZE_LIMIT) for each
//     segment entered with soft wrap;
//   - pointer events: each press, and the last of the moves between two presses, costs one
//     view_press_pointer or view_move_pointer, at most UI_POINTER_EVENT_LIMIT of them;
//   - scrolling walks the rows scrolled over, at most VIEW_ROW_COUNT_LIMIT;
//   - search: the bytes of the visible rows once, at the speed text/search.h states, plus the
//     pattern once per match;
//   - hunk details within `detail_budget_nanoseconds`, exceeded by at most one pairing (about a
//     millisecond at the limits, with reading its lines) or one diff_intraline call (0.4 ms);
//   - drawing: every cluster of a visible row up to the right edge of the viewport is looked at,
//     those scrolled out at the left without being drawn (a run of printable ASCII at one
//     comparison per byte), and every selection, caret, match and emphasis range that reaches the
//     visible cells of a row is one rectangle.
// A frame shows at most EDITOR_AREA_ROW_LIMIT rows and EDITOR_AREA_CELL_LIMIT cells per row, so
// that an absurd rectangle is bounded too; what lies beyond is not drawn.

// Hunks visited for the marks on the scrollbar; with more hunks every k-th is drawn. Marks that
// fall on the same pixels as the mark before them are left out.
constexpr uint32_t EDITOR_AREA_SCROLLBAR_MARK_LIMIT = 4096;
constexpr uint32_t EDITOR_AREA_ROW_LIMIT = VIEW_ROW_COUNT_LIMIT;
constexpr uint32_t EDITOR_AREA_CELL_LIMIT = 4096;
// Free bytes of EditorArea.scratch that are always enough for one frame. With less the frame
// degrades visibly instead of failing: no token colors, no emphasis, no search matches, and with
// less than the rows of the viewport need, no rows.
constexpr uint64_t EDITOR_AREA_SCRATCH_SIZE = 8ull << 20;
// Search matches highlighted in the viewport per frame.
constexpr uint32_t EDITOR_AREA_SEARCH_MATCH_LIMIT = 4096;
constexpr uint64_t HUNK_DETAILS_ARENA_SIZE = 64ull << 20;
constexpr uint32_t HUNK_DETAIL_LIMIT = 4096;
// A pair whose lines differ in more places than this on either side counts as not compared: so
// many marks would say nothing, and without them the hunks of one frame always fit into the arena.
constexpr uint32_t HUNK_DETAIL_RANGE_LIMIT = 256;

// The pairing and the intraline ranges of one hunk, computed when the hunk first comes into view.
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
    // Matches of this pattern are highlighted in the viewport; empty for none.
    String search_pattern;
    SearchOptions search_options;
    Arena *scratch;                // rewound by the caller after the frame
    uint64_t detail_budget_nanoseconds;
};

struct EditorAreaGeometry {
    Rectangle rectangle;
    Rectangle gutter;
    Rectangle viewport;
    Rectangle scrollbar;
    uint32_t line_number_cell_count;
    uint32_t viewport_row_count;    // whole rows that fit into the viewport, at most EDITOR_AREA_ROW_LIMIT
    uint32_t viewport_cell_count;   // whole cells that fit into the viewport, at most EDITOR_AREA_CELL_LIMIT
};

// Divides `rectangle`. The gutter is as wide as the digits of `line_count` need, at least three,
// and has no line numbers when the settings turn them off. The scrollbar is one and a half cells
// wide. In a rectangle too narrow for all three the gutter comes first, then the scrollbar. A
// width or height that is negative or not a number counts as 0.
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
// in between therefore costs one use without ghost rows and hunk markers instead of a stop. O(1).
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
// extends the selection and scrolls when the pointer is above or below the viewport; a press in
// the gutter selects the line and a drag there selects lines. Scrolling moves the view by pixels
// (view_scroll_by); the scrollbar moves it by fraction (view_scroll_to_fraction). The pointer is
// a text beam over the viewport.
//
// A drag held above or below the viewport scrolls by an eighth of a row per frame for every row
// height of distance, at most one viewport per frame, and extends the selection to the row that
// came into view. The area keeps no clock: the speed is per frame, and frames follow the display.
//
// `id` names the item of gutter and viewport; the scrollbar is the item ui_id("editor area
// scrollbar", id). Draws inside geometry->rectangle only.
EditorAreaResult editor_area_update(Ui *ui, uint64_t id, EditorArea *area, const EditorAreaGeometry *geometry);
