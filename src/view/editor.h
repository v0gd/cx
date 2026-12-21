#pragma once

#include "base/base.h"
#include "base/memory.h"
#include "text/document.h"
#include "view/layout.h"

// A view is one document as shown in an editor area: selections and a scroll position. Editing
// happens here, as commands that turn the selections into document_replace calls. Nothing in this
// file draws, measures pixels or knows about keys: the application maps input to these functions.
//
// Offsets held by a view are cluster boundaries of the segment they are in. Every function keeps
// them so, and view_follow_document restores that after changes made elsewhere.

struct Selection {
    uint64_t anchor_offset;   // where the selection began; equal to caret_offset when nothing is selected
    uint64_t caret_offset;
    // The cell the caret returns to while it moves up and down through shorter rows; INVALID_INDEX
    // when the caret's own cell is to be used. Reset by every command that is not vertical movement.
    uint32_t preferred_cell;
    // Matters only when caret_offset is the end of one row and the start of the next row of the
    // same line: true shows the caret at the end of the earlier row.
    bool is_caret_at_row_end;
};

struct ScrollPosition {
    // The row at the top of the viewport is the row that shows this document offset...
    uint64_t top_offset;
    // ...unless this is not INVALID_OFFSET: then it is the ghost row that shows this offset of the
    // base document, and top_offset names the document row to fall back to when that ghost row is
    // not shown any more.
    uint64_t top_ghost_offset;
    float top_row_fraction;   // the part of the top row that is scrolled out above the viewport, in [0, 1)
    float first_cell;         // cells scrolled out at the left; always 0 with soft wrap
};

constexpr uint32_t VIEW_SELECTION_LIMIT = 10000;
constexpr uint32_t VIEW_UNDO_RECORD_LIMIT = 1u << 16;
constexpr uint32_t VIEW_UNDO_SELECTION_LIMIT = 1u << 20;

// The selections as they were before the first edit of an undo group, so that undo can bring them back.
struct UndoRecord {
    uint64_t undo_group;
    uint32_t first_selection;   // index in View.undo_selections
    uint32_t selection_count;
};

enum struct EditKind : uint8_t {
    None,
    Typing,          // text inserted through editor_insert_text
    DeletingLeft,
    DeletingRight,
    Other,
};

struct View {
    // Ascending by offset, never overlapping or touching, at least one once the view is created.
    Array<Selection> selections;
    // The selection that scrolling follows and that survives EditorCommand::KeepMainSelection.
    uint32_t main_selection_index;
    ScrollPosition scroll;
    // The document changes up to here are reflected in the selections and the scroll position.
    uint64_t followed_edit_sequence;

    // Consecutive edits of the same kind share an undo group until something else happens in between.
    uint64_t undo_group;
    EditKind last_edit_kind;
    uint64_t last_edit_nanoseconds;
    // When either array is full, the oldest half of the records is forgotten; undo of a group
    // without a record leaves one caret at the end of the text it restored.
    Array<UndoRecord> undo_records;
    Array<Selection> undo_selections;

    // What a pointer press began, for the pointer moves that follow it.
    uint64_t pointer_anchor_start_offset;
    uint64_t pointer_anchor_end_offset;
    uint8_t pointer_press_count;
};

// Per-document choices the commands need. The application fills them from the settings, from the
// loaded file and from the language.
struct EditorOptions {
    uint32_t indent_width;             // cells per indentation level
    bool should_indent_with_spaces;
    String line_terminator;            // "\n" or "\r\n": what InsertLineBreak inserts and what pasted line breaks become
    String line_comment_prefix;        // empty when the language has no line comment
    // A line break typed after one of these ASCII characters (ignoring spaces after it) starts the
    // new line one level deeper, for example "{[(" or "{[(:".
    String indent_increasing_characters;
};

void view_create(View *view);
void view_destroy(View *view);

// Carries selections and scroll position across the document changes the view has not seen yet:
// offsets after a change move with the text, offsets inside removed text go to where it was.
// When the changes are no longer in the log, everything is clamped into the document instead.
// Call before using the view whenever the document may have changed elsewhere: other views, undo,
// replace-all, reloading.
void view_follow_document(View *view, const Document *document);

enum struct EditorCommand : uint8_t {
    // Movement. Each caret moves; the anchor follows it unless the selection is being extended.
    MoveLeft,              // one cluster; a selection that is not being extended collapses to its start instead
    MoveRight,
    MoveWordLeft,          // to the previous start of a run of Word or Punctuation characters
    MoveWordRight,         // to the next end of such a run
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
    SelectLines,           // extends every selection to whole lines, terminators included
    AddCaretAbove,         // a further caret on the previous document row at the main caret's cell
    AddCaretBelow,
    // With an empty main selection: selects the word at the caret. Otherwise adds a selection at
    // the next occurrence of the main selection's text, searching on from the last selection and
    // wrapping around once.
    AddNextOccurrence,
    KeepMainSelection,     // drops every other selection; if there is only one, collapses it to its caret

    // Edits. Each applies to every selection and forms one undo group.
    DeleteLeft,            // the selection, or one cluster when it is empty
    DeleteRight,
    DeleteWordLeft,
    DeleteWordRight,
    DeleteToRowStart,
    DeleteToLineEnd,
    InsertLineBreak,       // the new line starts with the indentation of the line it was broken from
    // With an empty selection on one line: inserts a tab, or spaces up to the next indentation
    // level. Otherwise adds one level to every line the selection touches.
    Indent,
    Outdent,               // removes up to one level from every line the selections touch
    ToggleLineComment,     // comments the touched lines out, or in when all of them are commented out
    MoveLinesUp,           // swaps the touched lines with the line above
    MoveLinesDown,
    DuplicateLines,

    Undo,
    Redo,
    Count,
};

enum struct EditorResult : uint8_t {
    Done,
    NothingToDo,   // the command had no effect: undo without history, movement at the end, no line comment
    // A hard limit of the document or VIEW_SELECTION_LIMIT would be exceeded. Nothing changed:
    // a command is applied to all selections or to none.
    Refused,
};

// `page_row_count` is the number of whole rows in the viewport; only the page commands use it.
EditorResult editor_execute(View *view, Document *document, const ViewContent *content, const EditorOptions *options,
                            EditorCommand command, bool should_extend_selection, uint32_t page_row_count);

// Replaces every selection with `text`, as typed or committed by an input method.
EditorResult editor_insert_text(View *view, Document *document, const EditorOptions *options, String text);

constexpr uint64_t EDITOR_CLIPBOARD_SIZE_LIMIT = 256ull << 20;

// Replaces every selection with clipboard text. Line breaks in it become options->line_terminator.
// When the text has exactly as many lines as there are selections, each selection receives one line.
// Refused when the text is larger than EDITOR_CLIPBOARD_SIZE_LIMIT.
EditorResult editor_paste_text(View *view, Document *document, const EditorOptions *options, String text, Arena *scratch);

// The selected text for the clipboard, in `arena`; several selections are joined with
// options->line_terminator. An empty selection contributes its whole line, terminator included,
// when every selection is empty. Returns false when the text exceeds EDITOR_CLIPBOARD_SIZE_LIMIT or
// does not fit into `arena`.
bool editor_copy_text(const View *view, const Document *document, const EditorOptions *options, Arena *arena, String *text);

// Makes [start_offset, end_offset) the only selection, caret at the end, snapped to cluster boundaries.
void editor_select_range(View *view, const Document *document, uint64_t start_offset, uint64_t end_offset);

// Replaces a range that need not be selected, for replace and replace-all; `undo_group` lets the
// caller put many replacements into one group. Views follow through view_follow_document.
EditorResult editor_replace_range(Document *document, uint64_t offset, uint64_t removed_size, String inserted,
                                  uint64_t undo_group);
// A group number that no earlier edit of the document carries; also ends the view's current run of typing.
uint64_t editor_begin_undo_group(View *view, const Document *document);

// A pointer press on `row` at the horizontal position `cell` (in cells from the start of the row,
// fractional). press_count 1 places the caret, 2 selects the word there, 3 the line.
// `should_extend_selection` moves the main caret there instead and keeps its anchor.
// `should_add_selection` keeps the existing selections and adds one.
// A press on a ghost row acts on the first document row below it.
void editor_pointer_press(View *view, const Document *document, const ViewContent *content, RowPosition row, float cell,
                          uint8_t press_count, bool should_extend_selection, bool should_add_selection);
// The pointer moved with the button held: the selection begun by the press now reaches to this
// place, in whole words or lines when the press selected a word or a line.
void editor_pointer_move(View *view, const Document *document, const ViewContent *content, RowPosition row, float cell);

// Scrolling. `viewport_row_count` and `viewport_cell_count` are the whole rows and cells that fit
// into the viewport. The first row cannot be scrolled below the top of the viewport, and the last
// row cannot be scrolled above its middle.
void view_scroll_by(View *view, const ViewContent *content, float row_delta, float cell_delta, uint32_t viewport_row_count,
                    uint32_t viewport_cell_count);
void view_scroll_to_fraction(View *view, const ViewContent *content, double scroll_fraction);
// Scrolls as little as needed to bring the main caret into the viewport with a margin of rows
// above and below; when it is further away than one viewport, centers it instead.
void view_scroll_to_caret(View *view, const ViewContent *content, uint32_t viewport_row_count, uint32_t viewport_cell_count);
// The row at the top of the viewport.
RowPosition view_top_row(const View *view, const ViewContent *content);
