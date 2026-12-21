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
// Offsets held by a view are cluster boundaries of the segment they are in. Every function keeps
// them so, and view_follow_document restores that after changes made elsewhere.
//
// Cost. A command reads at most the segment before, the segment of and the segment after each
// caret: O(selections * SEGMENT_SIZE_LIMIT) at worst, and a few bytes per caret for ordinary text.
// A command that edits makes at most DOCUMENT_EDITS_PER_CALL_LIMIT edits and is Refused when it
// would need more, so no command is proportional to the document.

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
    float first_cell;         // cells scrolled out at the left; always 0 with soft wrap
};

constexpr uint32_t VIEW_SELECTION_LIMIT = 10000;
constexpr uint32_t VIEW_UNDO_RECORD_LIMIT = 1u << 16;
constexpr uint32_t VIEW_UNDO_SELECTION_LIMIT = 1u << 20;
// Edits one step of Undo or Redo reverts or reapplies, about 2 ms.
constexpr uint64_t VIEW_UNDO_STEP_EDIT_LIMIT = 4096;
// Bytes of indentation InsertLineTerminator copies to the new line.
constexpr uint32_t VIEW_INDENTATION_SIZE_LIMIT = 1024;

// The selections as they were before the first edit of an undo group, so that undo can bring them back.
struct ViewUndoRecord {
    uint64_t undo_group;
    uint32_t first_selection;   // index in View.undo_selections
    uint32_t selection_count;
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
    uint64_t last_edit_nanoseconds;
    // When either array is full, the oldest half of the records is forgotten; undo of a group
    // without a record leaves one caret at the end of the text it restored.
    Array<ViewUndoRecord> undo_records;
    Array<Selection> undo_selections;

    // What a pointer press began, for the pointer moves that follow it.
    uint64_t pointer_anchor_start_offset;
    uint64_t pointer_anchor_end_offset;
    uint8_t pointer_press_count;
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

// Carries selections and scroll position across the document changes the view has not seen yet:
// offsets behind a change move with the text, offsets inside removed text go to where it was.
// When the changes are no longer in the change log, everything is clamped into the document
// instead. Call before using the view whenever the document may have changed elsewhere: other
// views, replace-all, a reload. O(changes * log selections + selections).
void view_follow_document(View *view, const Document *document);

// A word is a maximal run of clusters of class Word, or of class Punctuation (cluster_class). It
// is followed no further than the segment before and the segment behind the one the caret is in.
enum struct ViewCommand : uint8_t {
    // Movement. Each caret moves; the anchor follows it unless the selection is being extended.
    MoveLeft,              // one cluster; a selection that is not being extended collapses to its start instead
    MoveRight,
    MoveWordLeft,          // to the previous start of a word
    MoveWordRight,         // to the next end of a word
    MoveUp,                // one row, keeping the preferred cell; ghost rows are skipped
    MoveDown,
    MovePageUp,            // `page_row_count` rows, scrolling by the same amount
    MovePageDown,
    MoveRowStart,          // to the first cluster of the row that is not whitespace; if already there, to the row start
    MoveRowEnd,
    MoveLineStart,
    MoveLineEnd,
    MoveDocumentStart,
    MoveDocumentEnd,

    // Selections.
    SelectAll,
    SelectLines,           // extends every selection to whole lines, line terminators included
    SelectWord,            // every empty selection becomes the word at its caret
    AddCaretAbove,         // a further caret on the previous document row at the main caret's cell
    AddCaretBelow,
    KeepMainSelection,     // drops every other selection; if there is only one, collapses it to its caret

    // Edits. Each applies to every selection, is one document_apply_edits call and forms one undo
    // group, except that consecutive DeleteLeft or DeleteRight commands share one.
    DeleteLeft,            // the selection, or one cluster when it is empty
    DeleteRight,
    DeleteWordLeft,
    DeleteWordRight,
    DeleteToRowStart,
    DeleteToLineEnd,
    // The new line starts with the indentation of the line it was broken from, of which at most
    // VIEW_INDENTATION_SIZE_LIMIT bytes are copied.
    InsertLineTerminator,
    // With an empty selection on one line: inserts a tab character, or spaces up to the next
    // indentation level. Otherwise adds one level to every line the selection touches.
    Indent,
    Outdent,               // removes up to one level from every line the selections touch
    ToggleLineComment,     // comments the touched lines out, or in when all of them are commented out
    MoveLinesUp,           // swaps the touched lines with the line above
    MoveLinesDown,
    DuplicateLines,

    // One step: at most VIEW_UNDO_STEP_EDIT_LIMIT edits. After Unfinished the application executes
    // the same command again, once per frame, until it returns Ok; every other command and edit
    // is Refused until then.
    Undo,
    Redo,
    Count,
};

enum struct ViewResult : uint8_t {
    Ok,
    NothingToDo,   // the command had no effect: undo without history, movement at the end, no line comment
    // A limit of the document or VIEW_SELECTION_LIMIT might be exceeded, the command would need
    // more than DOCUMENT_EDITS_PER_CALL_LIMIT edits, or an undo is unfinished. Nothing changed: a
    // command is applied to all selections or to none.
    Refused,
    Unfinished,
};

// `page_row_count` is the number of whole rows in the viewport; only the page commands use it.
ViewResult view_execute_command(View *view, Document *document, const Layout *layout, const ViewOptions *options,
                                ViewCommand command, bool should_extend_selection, uint32_t page_row_count);

// Replaces every selection with `text`, as typed or committed by an input method.
ViewResult view_insert_text(View *view, Document *document, const ViewOptions *options, String text);

// Replaces every selection with clipboard text. Line terminators in it become
// options->line_terminator. When the text has exactly as many lines as there are selections, each
// selection receives one line. Refused as well when the converted text does not fit into `scratch`.
ViewResult view_paste_text(View *view, Document *document, const ViewOptions *options, String text, Arena *scratch);

// The selected text for the clipboard, in `arena`; several selections are joined with
// options->line_terminator. An empty selection contributes its whole line, line terminator
// included, when every selection is empty. Returns false when the text does not fit into `arena`,
// which is how the application bounds a copy. O(selected size).
bool view_copy_text(const View *view, const Document *document, const ViewOptions *options, Arena *arena, String *text);

// Makes [start_offset, end_offset) the only selection, caret at the end, moved to cluster boundaries.
void view_select_range(View *view, const Document *document, uint64_t start_offset, uint64_t end_offset);
// Adds [start_offset, end_offset) to the selections and makes it the main one; selections it
// overlaps or touches are joined with it. Refused at VIEW_SELECTION_LIMIT. How the application
// adds the next occurrence it found by searching in steps.
ViewResult view_add_selection(View *view, const Document *document, uint64_t start_offset, uint64_t end_offset);

// An undo group value that no earlier edit of the document carries; also ends the view's current
// run of typing. For edits the application applies itself, such as replace-all.
uint64_t view_begin_undo_group(View *view, const Document *document);

// A pointer press on `row` at the horizontal position `cell` (in cells from the start of the row,
// fractional). press_count 1 places the caret, 2 selects the word there, 3 the line.
// `should_extend_selection` moves the main caret there instead and keeps its anchor.
// `should_add_selection` keeps the existing selections and adds one.
// A press on a ghost row acts on the first document row below it.
void view_press_pointer(View *view, const Document *document, const Layout *layout, RowPosition row, float cell,
                        uint8_t press_count, bool should_extend_selection, bool should_add_selection);
// The pointer moved with the button held: the selection begun by the press now reaches to this
// place, in whole words or lines when the press selected a word or a line.
void view_move_pointer(View *view, const Document *document, const Layout *layout, RowPosition row, float cell);

// Scrolling. `viewport_row_count` and `viewport_cell_count` are the whole rows and cells that fit
// into the viewport. The first row cannot be scrolled below the top of the viewport, and the last
// row cannot be scrolled above its middle.
void view_scroll_by(View *view, const Layout *layout, float row_delta, float cell_delta, uint32_t viewport_row_count,
                    uint32_t viewport_cell_count);
void view_scroll_to_fraction(View *view, const Layout *layout, double scroll_fraction);
// Scrolls as little as needed to bring the main caret into the viewport with a margin of rows
// above and below; when it is further away than one viewport, centers it instead.
void view_scroll_to_caret(View *view, const Layout *layout, uint32_t viewport_row_count, uint32_t viewport_cell_count);
// The row at the top of the viewport.
RowPosition view_top_row(const View *view, const Layout *layout);
