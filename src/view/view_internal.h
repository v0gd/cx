#pragma once

#include "base/string.h"
#include "text/unicode.h"
#include "view/view.h"

// What the parts of the view share; nothing here is for other modules.

// One segment of a document line as view/layout.h cuts it, which does not depend on soft wrap.
struct ViewSegment {
    uint64_t start_offset;
    uint64_t end_offset;
    uint64_t line;
    LineRange line_range;
    bool is_line_start;
    bool is_line_end;
    String text;   // in the document or in the buffer it was loaded with; valid until the next change
};

// The segment that contains `offset` (clamped to the document). An offset where two segments of a
// line meet belongs to the later one, or to the earlier one when `should_prefer_end`; an offset
// inside a line terminator belongs to the last segment of its line. `buffer` has room for
// SEGMENT_SIZE_LIMIT bytes. O(log pieces + SEGMENT_SIZE_LIMIT) plus the scans of document_line_range.
void view_segment_load(const Document *document, uint64_t offset, bool should_prefer_end, uint8_t *buffer,
                       ViewSegment *segment);
// The segment before or behind `segment` in the same line; false when there is none.
bool view_segment_load_previous(const Document *document, const ViewSegment *segment, uint8_t *buffer,
                                ViewSegment *previous);
bool view_segment_load_next(const Document *document, const ViewSegment *segment, uint8_t *buffer, ViewSegment *next);

// Where a caret may stand: a cluster boundary of its segment that is not inside a line terminator.
// The nearest such offset at or before `offset`, and at or behind it. `offset` is any number.
// O(SEGMENT_SIZE_LIMIT).
uint64_t view_boundary_at_or_before(const Document *document, uint64_t offset);
uint64_t view_boundary_at_or_behind(const Document *document, uint64_t offset);
// Whether the bytes close in front of `offset` tell where a cluster starts, as they do in ordinary
// text: finding the boundary at or before `offset` then costs a few bytes and not a segment.
// O(log pieces).
bool view_offset_is_near_certain_start(const Document *document, uint64_t offset);
// The word at the boundary `offset`: the one that starts there or contains it, otherwise the one
// that ends there, otherwise the empty range at `offset`. It is followed no further than the
// segment before and the segment behind the one of `offset`.
void view_word_range(const Document *document, uint64_t offset, uint64_t *start_offset, uint64_t *end_offset);

inline uint64_t selection_start_offset(const Selection *selection) {
    return minimum(selection->anchor_offset, selection->caret_offset);
}

inline uint64_t selection_end_offset(const Selection *selection) {
    return maximum(selection->anchor_offset, selection->caret_offset);
}

void view_drop_preferred_cells(View *view);
// Moves the selection at `index` in front of the selections before it that start behind it; the
// main selection index follows. O(1) when it is in order already.
void view_order_selection(View *view, uint64_t index);
// Joins selections that overlap or touch; the main selection index follows. The selections ascend
// by start. Returns true when it joined any. O(selections).
bool view_join_selections(View *view);

// Where a caret goes: an offset, and whether it is shown at the end of the earlier row there.
struct CaretPlace {
    uint64_t offset;
    bool is_at_row_end;
};

// The work a call may still do on document bytes to find rows, cells and words, in the units of
// VIEW_WORK_LIMIT. A command that would need more than it starts with stops and changes nothing;
// that is what bounds a command whatever the document and the selections are.
struct ViewWork {
    uint64_t units_left;
    bool is_exhausted;
};

// What laying out a byte costs when a byte of printable ASCII costs 1: another ASCII byte, and a
// byte of a UTF-8 sequence. Measured 3.6 to 4.3 ns and 2.1 to 5.5 ns; a byte that is not valid
// UTF-8 takes 9.2 ns, which the limits allow for. A walk over clusters costs 2.8 to 3.5 ns for a
// byte of printable ASCII and 2 to 4.2 ns for other bytes, 6.8 ns for invalid ones.
constexpr uint64_t VIEW_WORK_PER_LAID_OUT_CONTROL_BYTE = 3;
constexpr uint64_t VIEW_WORK_PER_LAID_OUT_HIGH_BYTE = 4;
constexpr uint64_t VIEW_WORK_PER_WALKED_BYTE = 2;
constexpr uint64_t VIEW_WORK_PER_WALKED_OTHER_BYTE = 4;

inline void view_work_spend(ViewWork *work, uint64_t units) {
    if (units > work->units_left) work->is_exhausted = true;
    work->units_left -= minimum(units, work->units_left);
}

// Spends the work of walking over a cluster.
inline void view_work_spend_cluster(ViewWork *work, Cluster cluster) {
    bool is_printable_ascii = cluster.size == 1 && cluster.kind == ClusterKind::Text;
    view_work_spend(work, is_printable_ascii ? VIEW_WORK_PER_WALKED_BYTE : cluster.size * VIEW_WORK_PER_WALKED_OTHER_BYTE);
}

// Spends the work of laying out the segment the iterator has moved into; nothing without soft
// wrap, where a segment is one row and is not laid out.
void view_work_spend_segment(ViewWork *work, const RowIterator *iterator);

// The runs of clusters of one class in the first bytes of a text.
struct RunScan {
    bool has_word;                   // a run that is not whitespace
    uint64_t word_start_offset;      // of the last such run
    CodePointClass word_class;
    bool has_cluster;
    uint64_t last_run_start_offset;
    CodePointClass last_run_class;
};

// One segment and what was found in it, kept from offset to offset: offsets that are asked in
// ascending order share one read of their segment, one walk over its clusters and one over its
// words, so that many carets in one segment cost the segment once. Valid until the document
// changes. Only is_set has to be false before the first call.
struct SegmentScan {
    bool is_set;
    ViewSegment segment;
    uint64_t boundary_offset;              // in the segment: a cluster boundary a call has found
    uint64_t runs_size;                    // the first bytes of the segment that `runs` is of
    RunScan runs;
    bool has_previous_runs;
    uint64_t previous_start_offset;        // of the segment before this one
    RunScan previous_runs;                 // of that whole segment
    bool has_word_end;
    uint64_t word_end_from_offset;         // where the last walk to the end of a word began,
    uint64_t word_end_word_start_offset;   // where its word started
    uint64_t word_end_offset;              // and where it ended
    uint8_t buffer[SEGMENT_SIZE_LIMIT];
};

// Makes the segment view_segment_load gives the segment of the scan; nothing is read when it is
// that already.
void segment_scan_load(SegmentScan *scan, const Document *document, uint64_t offset, bool should_prefer_end);
// view_boundary_at_or_before and view_boundary_at_or_behind with a scan. Every function that
// takes a ViewWork spends the clusters it walks over from it, stops when it is exhausted and then
// returns an offset that means nothing.
uint64_t segment_scan_boundary_at_or_before(SegmentScan *scan, const Document *document, uint64_t offset, ViewWork *work);
uint64_t segment_scan_boundary_at_or_behind(SegmentScan *scan, const Document *document, uint64_t offset, ViewWork *work);
// The boundary before or behind the boundary `offset`, across line terminators; `offset` itself at
// the start or end of the document.
uint64_t segment_scan_boundary_before(SegmentScan *scan, const Document *document, uint64_t offset, ViewWork *work);
uint64_t segment_scan_boundary_behind(SegmentScan *scan, const Document *document, uint64_t offset, ViewWork *work);
// The previous start and the next end of a word, as ViewCommand::MoveWordLeft and MoveWordRight
// define them. `offset` is a boundary.
uint64_t segment_scan_word_start_before(SegmentScan *scan, const Document *document, uint64_t offset, ViewWork *work);
uint64_t segment_scan_word_end_behind(SegmentScan *scan, const Document *document, uint64_t offset, ViewWork *work);
// view_word_range with a scan.
void segment_scan_word_range(SegmentScan *scan, const Document *document, uint64_t offset, ViewWork *work,
                             uint64_t *start_offset, uint64_t *end_offset);

// The text of one row and a walk over its clusters, kept from caret to caret: carets that are
// visited in ascending order share one read of their row and one walk over it.
struct RowScan {
    bool is_set;
    uint64_t row_start_offset;
    uint64_t row_end_offset;
    bool is_ghost;
    String text;
    uint32_t offset;                 // the cluster boundary of the row the walk has come to
    uint32_t cell;                   // the cell at which the cluster there starts
    bool has_content_start;
    uint32_t content_start_offset;   // of the first cluster of the row that is not whitespace
    uint8_t buffer[SEGMENT_SIZE_LIMIT];
};

// Makes `row` the row of the scan; nothing is read when it is that already.
void row_scan_open(RowScan *scan, const Layout *layout, const Row *row);
// What layout_cell_at_offset and layout_offset_at_cell give for the row of the scan. The walk goes
// on from where the call before left it when that lies in front of the place asked for; the
// clusters it walks over are spent from `work`.
uint32_t row_scan_cell_at_offset(RowScan *scan, const Layout *layout, uint32_t offset_in_row, ViewWork *work);
uint32_t row_scan_offset_at_cell(RowScan *scan, const Layout *layout, float cell, ViewWork *work);

// What a command keeps from caret to caret while it visits them in ascending order: the segment a
// caret is in and the segment of the row it goes to, each laid out once for all carets in it.
// Zero-filled before the first caret.
struct CaretRows {
    RowIterator source;
    RowIterator target;
    bool is_source_set;
    bool is_target_set;
    RowScan source_scan;
    RowScan target_scan;
    SegmentScan segments;
};

// What a function has in view->scratch besides its own arrays: the scan of view_apply_edits or of
// view_snap_selections, and the padding in front of at most 16 allocations. Next to every
// function that allocates there a static_assert adds up what it needs at worst.
constexpr uint64_t VIEW_SCRATCH_SHARED_SIZE = sizeof(SegmentScan) + 16 * 16;
static_assert(alignof(CaretRows) <= 16 && alignof(SegmentScan) <= 16);

// Zero-filled, in view->scratch.
CaretRows *view_allocate_caret_rows(View *view);
// Positions `iterator` on the row that shows the caret of `selection`. `is_set` tells whether the
// iterator stands on a row of `layout` already and is true afterwards: the segment it is in is
// then not laid out again. A segment that was laid out is spent from `work`.
void view_caret_row(const Layout *layout, const Selection *selection, RowIterator *iterator, bool *is_set, ViewWork *work);
// Moves `iterator`, which stands on a row of the document, to the document row above or below it,
// over ghost rows however many there are. False, leaving it where it is, at the first or last one.
bool view_row_iterator_move_document_row(RowIterator *iterator, bool is_down, ViewWork *work);
// The preferred cell of the caret, or without one the cell it has in the row rows->source stands on.
uint32_t caret_rows_caret_cell(CaretRows *rows, const Layout *layout, const Selection *selection, ViewWork *work);
// The document row above or below the row rows->source stands on, over ghost rows; false at the
// first or last row of the document.
bool caret_rows_find_target(CaretRows *rows, const Layout *layout, bool is_down, ViewWork *work, Row *target_row);
// The cluster boundary of a row of the document nearest to the horizontal position `cell`.
CaretPlace caret_rows_place_at_cell(CaretRows *rows, const Layout *layout, const Row *row, float cell, ViewWork *work);

inline bool row_position_equals(RowPosition a, RowPosition b) {
    return a.line == b.line && a.segment == b.segment && a.row == b.row && a.is_ghost == b.is_ghost;
}

// The movement commands. `moved_page_row_count` receives the rows a page command moved the carets
// by, which is what the view then scrolls by, and 0 for any other command.
ViewResult view_move_carets(View *view, const Document *document, const Layout *layout, ViewCommand command,
                            bool should_extend_selection, uint32_t page_row_count, uint32_t *moved_page_row_count);

// A copy of the selections in view->scratch, and whether the selections or the main selection
// index differ from such a copy in more than preferred cells.
Selection *view_save_selections(View *view);
bool view_selections_differ(const View *view, const Selection *saved, uint64_t saved_count, uint32_t saved_main_index);

// Moves every selection end to a cluster boundary, the start of a selection back and its end on;
// an empty selection goes on when `should_snap_carets_behind`, otherwise back. Selections that
// touch afterwards are joined, and no caret keeps a preferred cell or its place at a row end.
// It cannot refuse, so above VIEW_WORK_LIMIT it drops the selections it has not come to, never
// the main one, and counts them in view->dropped_selection_count.
void view_snap_selections(View *view, const Document *document, bool should_snap_carets_behind);
// Whether snapping the selections of the view takes at most half of VIEW_WORK_LIMIT: what a
// command asks before it changes the document, so that it is Refused where the snap after its
// edits would have to drop selections. In ordinary text that is known from a few bytes at each
// selection end.
bool view_can_snap_selections(View *view, const Document *document);
// The one document_apply_edits call of a command, in the undo group that `kind` continues or
// begins. On success the view has the selections `selections_after`, whose offsets refer to the
// document after the edits and are then snapped, the undo record of the group is up to date, and
// scroll position and pointer anchors have moved with the text. Refused, with nothing changed,
// when the document refuses the edits or !view_can_snap_selections. The caller rewinds view->scratch.
ViewResult view_apply_edits(View *view, Document *document, const DocumentEdit *edits, uint64_t edit_count,
                            ViewEditKind kind, const Selection *selections_after, uint64_t selection_count_after,
                            uint32_t main_selection_index_after, bool should_snap_carets_behind);

ViewResult view_delete(View *view, Document *document, const Layout *layout, ViewCommand command);
ViewResult view_insert_line_terminator(View *view, Document *document, const ViewOptions *options);
// Writes one level of indentation to `unit` (room for VIEW_INDENT_WIDTH_LIMIT bytes); returns its size.
uint32_t view_indentation_unit(const ViewOptions *options, uint8_t *unit);
// One step of ViewCommand::Undo or Redo.
ViewResult view_undo(View *view, Document *document, bool is_redo);
// Where `offset` is after a change of the change log, by the rule of view_follow_document.
uint64_t view_offset_after_change(const DocumentChange *change, uint64_t offset);
// Indent, Outdent and ToggleLineComment.
ViewResult view_change_line_starts(View *view, Document *document, const Layout *layout, const ViewOptions *options,
                                   ViewCommand command);
// MoveLinesUp, MoveLinesDown and DuplicateLines.
ViewResult view_move_lines(View *view, Document *document, const ViewOptions *options, ViewCommand command);
// SelectAll, SelectLines, SelectWord, AddCaretAbove, AddCaretBelow and KeepMainSelection.
ViewResult view_change_selections(View *view, const Document *document, const Layout *layout, ViewCommand command);
// options->line_terminator when it is "\r\n", otherwise "\n".
String view_options_line_terminator(const ViewOptions *options);
// Positions `iterator` on the row at the top of the viewport.
void view_top_row_iterator(const View *view, const Layout *layout, RowIterator *iterator);
// Scrolls by rows within the limits of view_scroll_by.
void view_scroll_rows(View *view, const Layout *layout, double row_delta, uint32_t viewport_row_count);
// The document line a ghost row stands above; the line count for lines removed at the end. O(log hunks).
uint64_t view_document_line_below_ghost_row(const Layout *layout, const Row *row);
// Carries the scroll position and the anchor of the pointer press across the changes after
// `after_change_sequence`, and onto places of the document where they can be. O(changes).
void view_move_scroll_and_pointer(View *view, const Document *document, uint64_t after_change_sequence);
