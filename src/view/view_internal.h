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
uint64_t view_boundary_at_or_before(const Document *document, uint64_t offset);
uint64_t view_boundary_at_or_behind(const Document *document, uint64_t offset);
// The boundary before or behind the boundary `offset`, across line terminators; `offset` itself at
// the start or end of the document.
uint64_t view_boundary_before(const Document *document, uint64_t offset);
uint64_t view_boundary_behind(const Document *document, uint64_t offset);

// The previous start and the next end of a word, as ViewCommand::MoveWordLeft and MoveWordRight
// define them. `offset` is a boundary.
uint64_t view_word_start_before(const Document *document, uint64_t offset);
uint64_t view_word_end_behind(const Document *document, uint64_t offset);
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

// Positions `iterator` on the row that shows the caret of `selection`.
void view_caret_row(const Layout *layout, const Selection *selection, RowIterator *iterator);
// Moves `iterator`, which stands on a row of the document, to the document row above or below it,
// over ghost rows however many there are. False, leaving it where it is, at the first or last one.
bool view_row_iterator_move_document_row(RowIterator *iterator, bool is_down);
// The preferred cell of the caret, or without one the cell it has in `row`, the row that shows it.
uint32_t view_caret_cell(const Layout *layout, const Selection *selection, const Row *row);
// The cluster boundary of a row of the document nearest to the horizontal position `cell`.
CaretPlace view_caret_place_at_cell(const Layout *layout, const Row *row, float cell);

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
void view_snap_selections(View *view, const Document *document, bool should_snap_carets_behind);
// The one document_apply_edits call of a command, in the undo group that `kind` continues or
// begins. On success the view has the selections `selections_after`, whose offsets refer to the
// document after the edits and are then snapped, the undo record of the group is up to date, and
// scroll position and pointer anchors have moved with the text. Refused, with nothing changed,
// when the document refuses the edits. The caller rewinds view->scratch.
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
