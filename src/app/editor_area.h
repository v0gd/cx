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
//     the escape colors; a tab character as empty cells; ghost rows in their own token colors too;
//   - the composition of an input method at the main caret, underlined, covering what is under it;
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

// Hunks visited for the marks on the scrollbar; with more hunks every k-th is drawn.
constexpr uint32_t EDITOR_AREA_SCROLLBAR_MARK_LIMIT = 4096;
// Search matches highlighted in the viewport per frame.
constexpr uint32_t EDITOR_AREA_SEARCH_MATCH_LIMIT = 4096;
constexpr uint64_t HUNK_DETAILS_ARENA_SIZE = 64ull << 20;
constexpr uint32_t HUNK_DETAIL_LIMIT = 4096;

// The pairing and the intraline ranges of one hunk, computed when the hunk first comes into view.
struct HunkDetail {
    DiffHunk hunk;
    DiffLinePair *pairs;
    IntralineDiff *pair_diffs;   // one per pair; no ranges for a pair that was not compared
    uint32_t pair_count;
};

// What was computed for the hunks seen since the hunks last changed. Everything is dropped when
// DocumentDiff.hunks_generation moves on, when the arena is full and when HUNK_DETAIL_LIMIT is
// reached; the hunks in view are then computed again.
//
// Hunks with more than DIFF_PAIRING_LINE_LIMIT lines on a side are not paired and lines longer
// than DIFF_INTRALINE_SIZE_LIMIT are not compared: their rows show the whole-line backgrounds
// only. Computing a hunk costs at most a few milliseconds at those limits, so a frame computes
// details only until `detail_budget_nanoseconds` of it are used and asks for another frame.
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
    uint32_t viewport_row_count;    // whole rows that fit into the viewport
    uint32_t viewport_cell_count;   // whole cells that fit into the viewport
};

// Divides `rectangle`. The gutter is as wide as the digits of `line_count` need, at least three,
// and has no line numbers when the settings turn them off.
EditorAreaGeometry editor_area_geometry(const UiMetrics *metrics, Rectangle rectangle, uint64_t line_count,
                                        const Settings *settings);

// The layout the area uses for this frame: soft wrap at the width of the viewport when the
// settings ask for it, hunks and base document when there is a diff with hunks.
Layout editor_area_layout(const EditorArea *area, const EditorAreaGeometry *geometry);

struct EditorAreaResult {
    bool was_pressed;              // the caller gives the area the focus
    bool did_scroll;
    // Draw again without waiting for an event: hunk details are outstanding, or a drag is held
    // outside the viewport and keeps scrolling.
    bool needs_another_frame;
    // Where the main caret is drawn, for the candidate window of an input method; zero size when
    // it is outside the viewport.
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
EditorAreaResult editor_area_update(Ui *ui, uint64_t id, EditorArea *area, const EditorAreaGeometry *geometry);
