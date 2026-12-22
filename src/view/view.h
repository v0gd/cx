#pragma once

#include "base/base.h"
#include "base/memory.h"
#include "text/document.h"
#include "view/layout.h"

// A view is one document as shown in an editor area: selections and a scroll position. Editing
// happens here, as commands that turn the selections into one document_apply_edits call each.
// Nothing in this file draws, measures pixels or knows about keys: the application maps input to
// these functions.
//
// Offsets held by a view are cluster boundaries of the segment they are in and never lie inside a
// line terminator. Every function keeps them so, and view_follow_document restores that after
// changes made elsewhere. Every function that changes the view follows the document first
// (view_follow_document); view_copy_text and view_top_row read a view that has followed it.
//
// Cost. Nothing here is proportional to the document, and three limits keep one call near 20 ms
// on the main loop thread whatever the document and the selections are:
//   - VIEW_WORK_LIMIT. The document bytes a command lays out or walks over to find rows, cells,
//     clusters and words are counted while it computes. Carets in one segment share the layout of
//     the segment and carets in one row the walk over its cells, so the count grows with the
//     segments the selections are spread over and not with the selections. A command that reaches
//     the limit is Refused before it has changed anything. With ordinary lines that needs more
//     selections than a view can have; it takes a hundred carets or more that each have a
//     segment of their own in a line of that many segments.
//   - A command that edits makes at most DOCUMENT_EDITS_PER_CALL_LIMIT edits and is Refused when
//     it would need more; the line commands read at most VIEW_INDENTATION_SIZE_LIMIT bytes of
//     each line and copy at most VIEW_COPIED_SIZE_LIMIT bytes.
//   - The page commands walk at most VIEW_PAGE_WORK_LIMIT rows for all carets together.
// Measured as processor time with the optimized build on an Apple M3 Max by
// tests/test_view_cost.cpp, which fails when a call takes ten times 20 ms and prints its table
// with CX_TEST_MEASURE=1: every call of this file at 1 caret, at VIEW_SELECTION_LIMIT carets side
// by side, at as many carets and selections that each have a segment of their own, and at
// selections of 3 segments; in documents of 100 MB of source code, of empty lines, of lines of
// SEGMENT_SIZE_LIMIT bytes in turns with short ones, and of one line of letters, spaces, tab
// characters, wide clusters, invalid bytes, control characters, combining marks, regional
// indicators or joined pictographs; without soft wrap and with rows of 100 and 500 cells. The
// slowest call of each group, Refused or not, while the machine ran other builds and tests; with
// the machine to itself a call takes about a quarter less:
//   MoveLeft, MoveRight, to the start or end of a line or of the document,
//   SelectAll, KeepMainSelection, view_select_range, view_add_selection, the pointer     9 ms
//   MoveWordLeft, MoveWordRight, SelectWord, SelectLines                                16 ms
//   MoveUp, MoveDown, MoveRowStart, MoveRowEnd, the page commands, AddCaret             19 ms
//   a page of VIEW_ROW_COUNT_LIMIT rows in a line of invalid bytes                      26 ms
//   the Delete commands, InsertLineTerminator, view_insert_text, view_paste_text        28 ms
//   Indent, Outdent, ToggleLineComment, MoveLinesUp, MoveLinesDown, DuplicateLines      35 ms
//   one step of Undo or Redo                                                            11 ms
//   view_follow_document 13 ms, view_scroll_to_caret 13 ms, view_scroll_by 9 ms,
//   view_scroll_to_fraction 5 ms, view_copy_text 9 ms besides the bytes it copies
// What is above 20 ms is not the view's own work: VIEW_SELECTION_LIMIT selections that each have
// a line of SEGMENT_SIZE_LIMIT bytes to themselves cost the document three to six line lookups
// each (document_line_at_offset, document_line_range: 0.3 us in such lines) and up to two edits.
// In lines of source code one typed character takes 0.5 us at one caret and 3.5 ms at
// VIEW_SELECTION_LIMIT carets; the slowest commands at that many carets are the page commands and
// MoveLinesUp, 10 ms.

struct Selection {
    uint64_t anchor_offset;   // where the selection began; equal to caret_offset when nothing is selected
    uint64_t caret_offset;
    // The cell the caret returns to while it moves up and down through shorter rows. Without it
    // the caret's own cell is used. Dropped by every command that is not vertical movement.
    uint32_t preferred_cell;
    bool has_preferred_cell;
    // Matters only when caret_offset is the end of one row and the start of the next row of the
    // same line: true shows the caret at the end of the earlier row.
    bool is_caret_at_row_end;
};

struct ScrollPosition {
    // The row at the top of the viewport is the row that shows this document offset, unless
    // is_top_ghost: then it is the ghost row that shows top_ghost_offset of the base document, and
    // top_offset names the document row to fall back to when that ghost row is not shown any more.
    uint64_t top_offset;
    uint64_t top_ghost_offset;
    bool is_top_ghost;
    float top_row_fraction;   // the part of the top row that is scrolled out above the viewport, in [0, 1)
    float first_cell;         // cells scrolled out at the left; ignored with soft wrap, where scrolling sets it to 0
};

constexpr uint32_t VIEW_SELECTION_LIMIT = 10000;
constexpr uint32_t VIEW_UNDO_RECORD_LIMIT = 1u << 16;
constexpr uint32_t VIEW_UNDO_SELECTION_LIMIT = 1u << 20;
// Edits one step of Undo or Redo reverts or reapplies, about 2 ms.
constexpr uint64_t VIEW_UNDO_STEP_EDIT_LIMIT = 4096;
// Bytes of indentation InsertLineTerminator copies to the new line. Also the leading bytes of a
// line that Indent, Outdent and ToggleLineComment look at.
constexpr uint32_t VIEW_INDENTATION_SIZE_LIMIT = 1024;
// A larger ViewOptions.indent_width counts as this, and 0 counts as 1.
constexpr uint32_t VIEW_INDENT_WIDTH_LIMIT = 64;
// A longer ViewOptions.line_comment_prefix counts as none.
constexpr uint32_t VIEW_LINE_COMMENT_PREFIX_SIZE_LIMIT = 16;
// A larger page_row_count, viewport_row_count or row_delta counts as this.
constexpr uint32_t VIEW_ROW_COUNT_LIMIT = 4096;
// Document rows that one MovePageUp or MovePageDown walks for all carets together; with more
// carets than it has room for, the page is shortened (see the two commands). Walking all of them
// takes 3 ms in lines of source code and 11 ms in a line of 100 MB with soft wrap; where the
// segments under the rows cost more to lay out than VIEW_WORK_LIMIT allows, the command is Refused.
constexpr uint32_t VIEW_PAGE_WORK_LIMIT = 1u << 16;
// The work one command does on document bytes to find rows, cells, clusters and words; a command
// that would do more is Refused. The unit is what laying out one byte of printable ASCII costs,
// about 1.4 ns. A segment is laid out only with soft wrap and counts 1 for each of its bytes of
// printable ASCII, 3 for each other byte below 0x80 and 4 for each byte from 0x80 on; a cluster
// that is walked over (to find a cell, a cluster boundary or a word) counts 2 when it is one byte
// of printable ASCII and else 4 for each of its bytes. The limit is 9 ms of ASCII and 18 ms of
// the slowest bytes there are, invalid ones.
constexpr uint64_t VIEW_WORK_LIMIT = 6ull << 20;
// The same for each of the up to four walks over rows that a scroll function makes; a walk that
// would do more ends where it is.
constexpr uint64_t VIEW_SCROLL_WORK_LIMIT = VIEW_WORK_LIMIT / 4;
// Document bytes one MoveLinesUp, MoveLinesDown or DuplicateLines copies; with more it is Refused.
constexpr uint64_t VIEW_COPIED_SIZE_LIMIT = 16ull << 20;
// Rows and cells view_scroll_to_caret keeps between the caret and the edges of the viewport, where
// the viewport has room for them.
constexpr uint32_t VIEW_CARET_MARGIN_ROW_COUNT = 3;
constexpr uint32_t VIEW_CARET_MARGIN_CELL_COUNT = 4;
// ScrollPosition.first_cell is at most this: the cells a row can have. The view does not know the
// widest row of a document, so this is the only limit of scrolling to the right.
constexpr uint32_t VIEW_FIRST_CELL_LIMIT = SEGMENT_SIZE_LIMIT * LAYOUT_TAB_WIDTH_LIMIT;
constexpr uint64_t VIEW_SCRATCH_SIZE = 48ull << 20;

// The selections as they were before the first edit of an undo group, so that undo can bring them
// back, and directly behind them in View.undo_selections the selections as they were after its last
// edit, for redo.
struct ViewUndoRecord {
    uint64_t undo_group;
    uint32_t first_selection;   // index in View.undo_selections
    uint32_t selection_count;
    uint32_t main_selection_index;
    uint32_t selection_count_after;
    uint32_t main_selection_index_after;
};

enum struct ViewEditKind : uint8_t {
    None,
    Typing,          // text inserted through view_insert_text
    DeletingLeft,
    DeletingRight,
    Other,
};

struct View {
    // Ascending by offset, never overlapping or touching, at least one once the view is created.
    Array<Selection> selections;
    // The selection that scrolling follows and that survives ViewCommand::KeepMainSelection.
    uint32_t main_selection_index;
    ScrollPosition scroll;
    // The document changes up to here are reflected in the selections and the scroll position.
    uint64_t followed_change_sequence;

    // Consecutive edits of the same kind share an undo group until something else happens in
    // between or the group holds DOCUMENT_EDITS_PER_CALL_LIMIT edits.
    uint64_t undo_group;
    uint64_t undo_group_edit_count;
    ViewEditKind last_edit_kind;
    // time_now_nanoseconds of the view's last edit. The view does not act on it: an application
    // that wants a pause to end a run of typing calls view_begin_undo_group.
    uint64_t last_edit_nanoseconds;
    // One record for each undo group the view made, ascending by group. Before a record is added
    // that would not fit, or with fewer than 2 * VIEW_SELECTION_LIMIT selections of room, the
    // oldest half of the records is forgotten. Undo or redo of a group without a record, which
    // is also every group another view made, leaves one caret: behind the text it brought back,
    // the hindmost when there are several, or where the text was that it took away.
    Array<ViewUndoRecord> undo_records;
    Array<Selection> undo_selections;

    // What a pointer press began, for the pointer moves that follow it.
    uint64_t pointer_anchor_start_offset;
    uint64_t pointer_anchor_end_offset;
    uint8_t pointer_press_count;

    // Selections view_follow_document gave up since the application last set this to 0, which it
    // does when it has told the user.
    uint64_t dropped_selection_count;

    // Temporary memory of the function that is running (VIEW_SCRATCH_SIZE), empty between calls.
    Arena scratch;
};

// Per-document choices the commands need. The application fills them from the settings, from the
// loaded file and from the language.
struct ViewOptions {
    uint32_t indent_width;             // cells per indentation level
    bool should_indent_with_spaces;
    String line_terminator;            // "\n" or "\r\n": what InsertLineTerminator inserts and what pasted line terminators become
    String line_comment_prefix;        // empty when the language has no line comment
    // A line terminator inserted after one of these ASCII characters (ignoring spaces after it)
    // starts the new line one level deeper, for example "{[(" or "{[(:".
    String indent_increasing_characters;
};

void view_create(View *view);
void view_destroy(View *view);

// Carries selections, scroll position and the anchor of a pointer press across the document
// changes the view has not seen yet. An offset in front of a change or at its start stays, so text
// inserted at a caret ends up behind the caret; an offset inside removed text goes to where that
// was; an offset behind a change moves with the text. When the changes are no longer in the
// change log, every offset is clamped into the document instead. Then every offset is moved to a
// cluster boundary (an empty selection and the start of a selection back, the end of a selection
// on), selections that overlap or touch are joined, and carets lose preferred cell and
// is_caret_at_row_end. A run of typing or deleting ends. Does nothing when there is no change.
// Call before using the view whenever the document may have changed elsewhere: other views,
// replace-all, a reload.
// O(changes * log selections), plus for each selection the bytes in front of it up to a place
// where a cluster certainly starts: a few bytes in every text but a long run of combining marks,
// regional indicators or joined pictographs, where it is the segment from its start. When these
// runs add up to more than VIEW_WORK_LIMIT, the selections not yet moved to a cluster boundary
// are given up and counted in dropped_selection_count; the main selection always stays. A
// command of this view is Refused instead where the text it finds would cause that; text it
// inserts in such runs at many selections still can. 65536 changes and 10000
// selections take 9 ms, and 13 ms when every selection has a line of its own to look up.
void view_follow_document(View *view, const Document *document);

// A word is a maximal run of clusters of class Word, or of class Punctuation (cluster_class). It
// is followed no further than the segment before and the segment behind the one the caret is in,
// and never across a line terminator.
//
// A command that moves carets by rows, words or clusters, selects words or deletes up to such a
// place is Refused when finding the places for all selections would take more than
// VIEW_WORK_LIMIT; so is every command that edits, and view_insert_text and view_paste_text, when
// moving the selections to cluster boundaries afterwards would.
//
// A selection touches the line of its start and every later line that starts in front of its end;
// a line that the selection only reaches the start of is not touched. A block is a run of touched
// lines with no other line between them. Indent with a selection, Outdent and ToggleLineComment
// are Refused when more than DOCUMENT_EDITS_PER_CALL_LIMIT lines are touched, whether or not
// every one of them would change: that is what bounds the lines they read.
enum struct ViewCommand : uint8_t {
    // Movement. Each caret moves; the anchor follows it unless the selection is being extended.
    // Selections that overlap or touch afterwards are joined. NothingToDo when no selection changed.
    MoveLeft,              // one cluster; a selection that is not being extended collapses to its start instead
    MoveRight,
    MoveWordLeft,          // to the previous start of a word, in an earlier line if need be
    MoveWordRight,         // to the next end of a word
    // One row of the document, keeping the preferred cell; ghost rows are skipped. From the first
    // row the caret goes to the start of the document and from the last row to its end, and
    // keeps no preferred cell.
    MoveUp,
    MoveDown,
    // `page_row_count` rows, like that many MoveUp or MoveDown; the view scrolls by as many rows.
    // Carets that are closer together than the page share the walk over their rows, so a column
    // of carets keeps its page. Beyond that the page is shortened, for all carets and for the
    // scrolling alike, so that the rows walked stay within VIEW_PAGE_WORK_LIMIT, of which each of
    // two passes has one half:
    //   - The first finds the distance of every caret from the caret before it, in document rows.
    //     For one caret it walks at most page_row_count rows and at most its share of what is
    //     left of its half: that divided by the number of carets not yet done. A caret it does
    //     not reach within these, a caret that is as many lines as these or more behind the
    //     caret before it (for which it does not walk) and the first caret have the distance
    //     page_row_count.
    //   - The page is the largest row count from 1 to page_row_count for which the smaller of
    //     distance and row count, added up over the carets, is within the second half; else 1.
    MovePageUp,
    MovePageDown,
    MoveRowStart,          // to the first cluster of the row that is not whitespace; if already there, to the row start
    MoveRowEnd,
    MoveLineStart,
    MoveLineEnd,           // in front of the line terminator
    MoveDocumentStart,
    MoveDocumentEnd,

    // Selections.
    SelectAll,
    SelectLines,           // extends every selection to the lines it touches, line terminators included
    SelectWord,            // every empty selection becomes the word at its caret, if there is one
    // A further caret on the previous or next document row at the main caret's cell. It becomes
    // the main selection and keeps that cell as its preferred cell, so that repeating the command
    // makes a column of carets. NothingToDo at the first or last row.
    AddCaretAbove,
    AddCaretBelow,
    KeepMainSelection,     // drops every other selection; if there is only one, collapses it to its caret

    // Edits. Each applies to every selection, is one document_apply_edits call and forms one undo
    // group, except that consecutive DeleteLeft or consecutive DeleteRight commands share one.
    // NothingToDo when there is nothing to remove or to change.
    DeleteLeft,            // the selection, or one cluster when it is empty; a line terminator counts as one
    DeleteRight,
    DeleteWordLeft,        // the selection, or from the caret to where MoveWordLeft would take it
    DeleteWordRight,
    DeleteToRowStart,      // the selection, or back to the start of the caret's row; at a row start like DeleteLeft
    DeleteToLineEnd,       // the selection, or up to the line terminator; at the end of a line, the line terminator
    // Replaces every selection with options->line_terminator and the indentation in front of the
    // caret in its line, of which at most VIEW_INDENTATION_SIZE_LIMIT bytes are copied, and one
    // level more behind one of options->indent_increasing_characters. A level is a tab character
    // or options->indent_width spaces, as the options say.
    //
    // Directly between "{" and "}", "(" and ")" or "[" and "]", where the opening bracket is one
    // of options->indent_increasing_characters, the closing bracket gets a line of its own behind
    // the caret's new line, with the indentation of the line of the opening bracket: "f() {|}"
    // becomes "f() {", a line with one level more that holds the caret, and "}". The selection
    // counts as the caret: the brackets are the bytes in front of and behind what is replaced.
    //
    // Only the bytes next to the caret decide, in a string or a comment as anywhere else: the
    // command knows nothing of tokens.
    InsertLineTerminator,
    // When every selection is empty: inserts a tab character at each caret, or spaces up to the
    // next indentation level. Otherwise adds one level in front of every touched line that is not
    // empty: a tab character, or options->indent_width spaces.
    Indent,
    // Removes one level from the start of every touched line: one tab character, or else up to
    // options->indent_width spaces.
    Outdent,
    // Comments the touched lines out by inserting options->line_comment_prefix and a space in
    // front of the first byte that is not a space or a tab character, or in again, removing the
    // prefix and one space behind it, when every touched line that is not blank starts with the
    // prefix. Blank lines are left alone unless all touched lines are blank. NothingToDo without a
    // prefix. Only the first VIEW_INDENTATION_SIZE_LIMIT bytes of a line count as indentation.
    ToggleLineComment,
    // Moves every block one line up or down by moving the line above or below it, with its line
    // terminator, to its other side; a block at the first or last line stays. A last line without
    // a line terminator exchanges that state with the line it trades places with. The selections
    // move with their text.
    MoveLinesUp,
    MoveLinesDown,
    // Inserts a copy of every block below it; the selections move to the copies. A block that ends
    // in a last line without a line terminator is separated from its copy by options->line_terminator.
    DuplicateLines,

    // One step: at most VIEW_UNDO_STEP_EDIT_LIMIT edits. After Unfinished the application executes
    // the same command again, once per frame, until it returns Ok; every other command and edit
    // is Refused until then, and the selections are valid but in between. Undo brings back the
    // selections from before the first edit of the group, redo the ones from after its last edit.
    Undo,
    Redo,
    Count,
};

enum struct ViewResult : uint8_t {
    Ok,
    NothingToDo,   // the command had no effect: undo without history, movement at the end, no line comment
    // A limit of the document or VIEW_SELECTION_LIMIT would be exceeded, the command would need
    // more than DOCUMENT_EDITS_PER_CALL_LIMIT edits, would copy more than VIEW_COPIED_SIZE_LIMIT
    // bytes or would do more work than VIEW_WORK_LIMIT, or an undo or redo is unfinished. Neither
    // the document nor the view has changed: a command is applied to all selections or to none.
    Refused,
    Unfinished,
};

// `page_row_count` is the number of whole rows in the viewport; only the page commands use it.
// ViewCommand::Count is NothingToDo.
ViewResult view_execute_command(View *view, Document *document, const Layout *layout, const ViewOptions *options,
                                ViewCommand command, bool should_extend_selection, uint32_t page_row_count);

// Replaces every selection with `text`, as typed or committed by an input method; the bytes go in
// as they are. Consecutive calls share an undo group until something else happens in between
// (another command, a selection made, a pointer press, view_begin_undo_group, a change the view
// had to follow) or the group holds DOCUMENT_EDITS_PER_CALL_LIMIT edits. NothingToDo when `text`
// and every selection are empty. A caret ends behind what it inserted, on a cluster boundary:
// behind a combining mark that follows it there.
//
// One exception to "as they are": when `text` is "}", ")" or "]" and its opening bracket is one of
// options->indent_increasing_characters, a selection that has only indentation between the start
// of its line and its start (at most VIEW_INDENTATION_SIZE_LIMIT bytes of it) loses one level of
// that indentation with the same edit: the tab character directly in front of it, or else the
// spaces directly in front of it, at most options->indent_width. What stands behind the selection
// in its line does not matter, and neither does a string or a comment around it: the function
// knows nothing of tokens. Of two carets in one indentation each takes what the one in front left.
ViewResult view_insert_text(View *view, Document *document, const ViewOptions *options, String text);

// Replaces every selection with clipboard text. Each "\r\n", "\r" and "\n" in it becomes
// options->line_terminator. When there are several selections and the text has exactly as many
// lines, each selection receives one line without its line terminator; a line terminator at the
// end of the text does not begin a further line. `scratch` holds the converted text during the
// call and is left as it was found; Refused as well when the converted text does not fit into it.
// O(text.size) besides the edit: 50 ms for 40 MB. A text of more than twice the room of `scratch`
// is Refused without being read, so the room is what bounds a paste.
ViewResult view_paste_text(View *view, Document *document, const ViewOptions *options, String text, Arena *scratch);

// The selected text for the clipboard, in `arena`: the selections that are not empty, joined with
// options->line_terminator. When every selection is empty, the lines of the carets instead, each
// line once and with a line terminator, which is options->line_terminator for a last line that
// has none. Returns false, with `text` empty and `arena` as it was, when the text does not fit
// into `arena`, which is how the application bounds a copy. O(selections + selected size).
bool view_copy_text(const View *view, const Document *document, const ViewOptions *options, Arena *arena, String *text);

// Makes [start_offset, end_offset) the only selection, caret at the end, moved outward to cluster
// boundaries. The offsets are any numbers, in either order.
void view_select_range(View *view, const Document *document, uint64_t start_offset, uint64_t end_offset);
// Adds [start_offset, end_offset) to the selections and makes it the main one; selections it
// overlaps or touches are joined with it. Refused at VIEW_SELECTION_LIMIT. How the application
// adds the next occurrence it found by searching in steps. O(selections).
ViewResult view_add_selection(View *view, const Document *document, uint64_t start_offset, uint64_t end_offset);

// An undo group value that no earlier edit of the document carries; also ends the view's current
// run of typing. For edits the application applies itself, such as replace-all: the view has no
// record of such a group.
uint64_t view_begin_undo_group(View *view, const Document *document);

// A pointer press on `row` at the horizontal position `cell` (in cells from the start of the row,
// fractional; layout_offset_at_cell says where the caret goes). press_count 1 places the caret, 2
// selects the word of the cluster under the pointer, 3 the line with its line terminator; 0
// counts as 1 and more as 3. A pointer behind the end of the row is on the row's last cluster.
// `should_extend_selection` moves the main caret there instead and keeps its anchor.
// `should_add_selection` keeps the existing selections and adds one, which becomes the main one;
// it has no effect together with should_extend_selection. Selections that the pressed one
// overlaps or touches are removed, not joined, so that it is what the pointer selected. A press
// that would add a selection beyond VIEW_SELECTION_LIMIT is ignored, and so are the pointer
// moves that follow it.
// A press on a ghost row acts on the first document row below it, and on the last row of the
// document when there is none. A `row` that does not exist is moved as row_iterator_set moves it.
// O(selections + SEGMENT_SIZE_LIMIT).
void view_press_pointer(View *view, const Document *document, const Layout *layout, RowPosition row, float cell,
                        uint8_t press_count, bool should_extend_selection, bool should_add_selection);
// The pointer moved with the button held: the main selection now reaches from what the press
// selected to this place, in whole words or lines when the press selected a word or a line.
// Does nothing before the first press. O(selections + SEGMENT_SIZE_LIMIT).
void view_move_pointer(View *view, const Document *document, const Layout *layout, RowPosition row, float cell);

// Scrolling. `viewport_row_count` and `viewport_cell_count` are the whole rows and cells that fit
// into the viewport; 0 counts as 1. The first row cannot be scrolled below the top of the
// viewport, and the last row cannot be scrolled above the row viewport_row_count / 2 of the
// viewport. The top row is kept as a document offset, so it stays with its text when the document
// changes, the layout is wrapped differently or ghost rows come and go.
// Every walk over rows that these functions make ends at VIEW_SCROLL_WORK_LIMIT. That is felt only
// where a segment has only a few rows, in a wrapped line of clusters as long as segments: there a
// function may do less than it says below, and the last row may come to stand above the middle
// of a viewport of more rows than a walk passes.
//
// Scrolls by rows (down is positive) and cells; a delta that is not a number counts as 0.
// first_cell stays within [0, VIEW_FIRST_CELL_LIMIT] and is 0 with soft wrap. Walks the rows it
// scrolls over, at most VIEW_ROW_COUNT_LIMIT, and near the end of the document viewport_row_count
// rows more: 0.03 us per row in lines of source code and 2 us per row in rows of 500 cells of a
// long line. Where a walk ends early, the view scrolls by fewer rows than asked, and the next call
// goes on from there.
void view_scroll_by(View *view, const Layout *layout, float row_delta, float cell_delta, uint32_t viewport_row_count,
                    uint32_t viewport_cell_count);
// Puts the row layout_row_at_scroll_fraction gives at the top, wholly visible. For a scrollbar.
void view_scroll_to_fraction(View *view, const Layout *layout, double scroll_fraction, uint32_t viewport_row_count);
// Scrolls as far down as the view goes: the last row stands in the row viewport_row_count / 2 of
// the viewport, however many rows share its place (ghost rows above the last line). Walks that many
// rows up from the last row. For the end of a scrollbar.
void view_scroll_to_end(View *view, const Layout *layout, uint32_t viewport_row_count);
// Scrolls as little as needed to bring the main caret into the viewport with
// VIEW_CARET_MARGIN_ROW_COUNT rows above and below it and VIEW_CARET_MARGIN_CELL_COUNT cells left
// and right of it, or as many as half the viewport has; when the caret's row is further away than
// one viewport, it goes to the middle instead. Walks at most 4 * viewport_row_count rows. A caret
// that a walk does not reach counts as further away than one viewport, and when the walk up from
// it ends early, it stands above the middle.
void view_scroll_to_caret(View *view, const Layout *layout, uint32_t viewport_row_count, uint32_t viewport_cell_count);
// The row at the top of the viewport. O(log pieces + log hunks), plus O(SEGMENT_SIZE_LIMIT) with soft wrap.
RowPosition view_top_row(const View *view, const Layout *layout);
