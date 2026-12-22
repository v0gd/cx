#pragma once

#include "base/base.h"
#include "base/job_control.h"
#include "base/memory.h"

// A document is a sequence of bytes that changes only through document_apply_edits and the undo and
// redo built on it. The bytes live in two stores that never move and never change once written:
// `original` (the text the document was created from) and `added` (everything inserted since; its
// full pages are made read-only). The document itself is an ordered list of pieces kept in a B+
// tree whose nodes carry byte and newline totals.
//
// Cost: reading and line lookup are O(log pieces) plus scans that add up to at most
// 5 * NEWLINE_BLOCK_SIZE bytes per call, however large the document or its lines are. An edit costs
// in addition O(inserted.size) for the copy and its newline count, and O(pieces it removes), which
// move to the undo history.
//
// Memory: a Document reserves about 4.3 GB of address space (DOCUMENT_ADDED_SIZE_LIMIT for `added`,
// 270 MB for the tree, the undo history, the change log and the tables at their limits) plus 1/512
// of the size of `original` for its newline table. Physical memory is committed page by page as it
// is used: a small document that has been edited costs about 210 KB beside its text, an unedited
// one about 55 KB.
//
// Lines are separated by '\n'. A '\r' directly before a '\n' is part of the line terminator.
// A document with n '\n' bytes has n + 1 lines; the last line has no terminator and may be empty.
//
// A Document is used by one thread at a time. document_create and document_destroy are O(size) and
// may run in a job; the Document is then handed to the thread that uses it. Other threads read a
// document only through a DocumentSnapshot.

constexpr uint64_t NEWLINE_BLOCK_SIZE = 4096;
constexpr uint32_t PIECE_NODE_CAPACITY = 32;

// Hard limits. Edits that might exceed one are refused and leave the document unchanged.
constexpr uint64_t DOCUMENT_ADDED_SIZE_LIMIT = 4ull << 30;
constexpr uint64_t DOCUMENT_PIECE_LIMIT = 1ull << 20;
constexpr uint64_t DOCUMENT_EDITS_PER_CALL_LIMIT = 1ull << 16;
// The undo history holds at most this many edits and pieces. When an edit needs room, whole undo
// groups are forgotten, oldest first, until the history is at most half full. The undo group an
// edit belongs to is never forgotten, so that a group is undone completely or not at all; edits
// that do not fit even then are refused.
constexpr uint64_t DOCUMENT_UNDO_EDIT_LIMIT = 1ull << 20;
constexpr uint64_t DOCUMENT_UNDO_PIECE_LIMIT = 4ull << 20;
// When the change log is full its oldest half is dropped in one step, so it always holds at least
// the changes of the last two document_apply_edits calls.
constexpr uint64_t DOCUMENT_CHANGE_LIMIT = 1ull << 18;

struct TextStore {
    const uint8_t *data;
    uint64_t size;
    // newlines_before_block.items[i] is the number of '\n' bytes in data[0, i * NEWLINE_BLOCK_SIZE),
    // for every block that starts below `size`.
    Array<uint64_t> newlines_before_block;
};

struct Piece {
    uint64_t store_offset : 63;
    uint64_t is_added : 1;   // 0: bytes are in the original store, 1: in the added store
    uint64_t size;
    uint64_t newline_count;
};

struct PieceLeaf {
    Piece pieces[PIECE_NODE_CAPACITY];
    uint32_t piece_count;
    uint32_t next_free_leaf;
};

struct PieceBranch {
    uint32_t children[PIECE_NODE_CAPACITY];   // leaves when the branch is at height 1, else branches
    uint64_t child_sizes[PIECE_NODE_CAPACITY];
    uint64_t child_newline_counts[PIECE_NODE_CAPACITY];
    uint32_t child_count;
    uint32_t next_free_branch;
};

// One edit: `removed_size` bytes at `offset` are replaced by `inserted`. Either may be empty.
struct DocumentEdit {
    uint64_t offset;
    uint64_t removed_size;
    String inserted;
};

// An applied edit as the undo history keeps it: the whole pieces the edit replaced and the whole
// pieces that took their place, both in Document.undo_pieces, the replacing ones directly after the
// replaced ones. No text is copied; pieces keep pointing into the stores. Reverting puts the
// replaced pieces back exactly, so undo and redo never add pieces.
struct DocumentUndoRecord {
    uint64_t offset;
    uint64_t removed_size;
    uint64_t inserted_size;
    uint64_t removed_newline_count;
    uint64_t inserted_newline_count;
    uint64_t piece_run_offset;       // document offset at which both piece runs start
    uint64_t first_undo_piece;
    uint32_t replaced_piece_count;
    uint32_t replacing_piece_count;
    uint64_t undo_group;
    uint64_t state_id_before;
    uint64_t state_id_after;
};

// What the change log records for an edit that was applied, reverted or reapplied: one replaced
// range, described in the offsets and lines of the document right after that change.
struct DocumentChange {
    uint64_t change_sequence;          // Document.change_sequence once this change was made
    uint64_t offset;
    uint64_t removed_size;
    uint64_t inserted_size;
    // The line that contains `offset`. Lines [first_line, first_line + removed_newline_count] of
    // the document before the change became lines [first_line, first_line + inserted_newline_count];
    // no other line changed its content.
    uint64_t first_line;
    uint64_t removed_newline_count;
    uint64_t inserted_newline_count;
};

// One distinct `inserted` of the document_apply_edits call that is running, and its copy in `added`.
struct DocumentInsertedCopy {
    const uint8_t *data;
    uint64_t size;
    uint64_t added_offset;
    uint64_t newline_count;
};

struct Document {
    TextStore original;
    TextStore added;
    uint64_t size;
    uint64_t newline_count;

    // Incremented by one for every change. Sequences are unique across the Documents that hold one
    // file's text over time, because a reloaded file gets a new Document that starts above the
    // last sequence of the one it replaces.
    uint64_t change_sequence;
    uint64_t first_change_sequence;
    // Identifies the content along the undo history: every edit gives it a new value, and undo and
    // redo bring back the value the content had before. Equal values mean equal content, which is
    // how "unsaved" is decided. Never 0.
    uint64_t state_id;
    uint64_t next_state_id;

    // The piece tree. All leaves are at depth `tree_height`; at height 0 the root is a leaf.
    Array<PieceLeaf> leaves;
    Array<PieceBranch> branches;
    uint32_t root;
    uint32_t tree_height;
    uint32_t first_free_leaf;
    uint32_t first_free_branch;
    uint64_t piece_count;

    // Records [0, applied_undo_record_count) are part of the content; the rest can be redone.
    Array<DocumentUndoRecord> undo_records;
    Array<Piece> undo_pieces;
    uint64_t applied_undo_record_count;
    // Set between a document_undo or document_redo call that returned Unfinished and the call that
    // finishes the group.
    bool is_undo_unfinished;
    bool is_redo_unfinished;

    // The most recent changes, oldest first.
    Array<DocumentChange> changes;

    // Scratch of document_apply_edits, empty between calls: an open-addressing table keyed by the
    // data pointer and size of `inserted`, which is how edits find the copy they share.
    Array<DocumentInsertedCopy> inserted_copies;
};

// `original` must stay valid and unchanged until document_destroy and until no snapshot of the
// document is read any more. Scans `original` once to index its newlines: O(original.size), about
// 0.05 s per GB once the bytes are in memory. `control` may be null; the bytes scanned are added to
// its done_size. Returns false, leaving `document` zero-filled, when the job was cancelled.
bool document_create(Document *document, String original, uint64_t first_change_sequence, JobControl *control);
void document_destroy(Document *document);

inline uint64_t document_line_count(const Document *document) {
    return document->newline_count + 1;
}

struct LineRange {
    uint64_t start_offset;
    uint64_t content_end_offset;   // start of the line terminator, or the document size for the last line
    uint64_t end_offset;           // start of the next line, or the document size for the last line
};

// `line` is below document_line_count.
LineRange document_line_range(const Document *document, uint64_t line);
// The line that contains the byte at `offset`; `offset` may equal the document size.
uint64_t document_line_at_offset(const Document *document, uint64_t offset);

// Fills `bytes`, a buffer of `size` bytes, with bytes [offset, offset + size) of the document, which
// must lie inside it.
void document_read(const Document *document, uint64_t offset, uint8_t *bytes, uint64_t size);
// The longest run of document bytes starting at `offset` that is contiguous in memory (the rest of
// one piece). Empty at the end of the document. Valid until the next change.
String document_contiguous_bytes(const Document *document, uint64_t offset);
// The largest offset <= `offset` at which utf8_decode, applied repeatedly from the start of the
// document, begins a step. `offset` may equal the document size.
uint64_t document_utf8_step_start(const Document *document, uint64_t offset);

// Applies all edits or none. The edits ascend: each starts at or after the end of the range the one
// before it removes, and all offsets refer to the document before the call. `edit_count` is at most
// DOCUMENT_EDITS_PER_CALL_LIMIT; at that count a call takes about 25 ms.
//
// Returns false, leaving the document unchanged, when a limit might be exceeded (the check before
// the first edit assumes two more pieces per edit, one more for an edit that removes one whole
// piece and none for an edit that removes several, and in the undo history four more pieces per
// edit than the edit replaces), when the edits do not ascend or reach past the end of the document,
// or while an undo or redo is unfinished. At DOCUMENT_PIECE_LIMIT an edit that removes two or more
// whole pieces is therefore still accepted, which is the way back from the limit beside undo.
//
// An edit that removes nothing and inserts nothing is left out, so that no state_id stands for a
// content that another one stands for already and a document does not become unsaved without a
// changed byte. A call in which no edit is left changes nothing and returns true. Otherwise the call
// appends one DocumentUndoRecord and one DocumentChange per edit that is left and discards the
// records that could have been redone. The changes are ordered from the last edit to the first,
// which is the order that keeps every change in the offsets of the document right after it.
//
// A call that forgets undo groups moves what stays of the history to the front: at most half of
// it, 100 MB (about 10 ms), or, where the undo group of the edits itself is larger than that, at
// most all of it, 190 MB. This happens at most once per DOCUMENT_UNDO_EDIT_LIMIT / 2 edits or
// DOCUMENT_UNDO_PIECE_LIMIT / 2 pieces of history.
//
// Edits whose `inserted` has the same data pointer and size share one copy in `added`. An
// insertion whose bytes directly follow, in `added`, the bytes of the piece in front of it extends
// that piece. Together they keep typing at many carets at one piece per caret for a run of typing
// instead of one per caret and key.
//
// Edits that are neighbours in the history and carry the same `undo_group` are undone and redone
// together; the caller chooses the values (for example one group per run of typing).
bool document_apply_edits(Document *document, const DocumentEdit *edits, uint64_t edit_count, uint64_t undo_group);

enum struct DocumentUndoResult : uint8_t {
    NothingToDo,
    Unfinished,
    Finished,
};

// document_undo reverts edits of the most recent applied undo group, document_redo reapplies edits
// of the most recently reverted one: at most `edit_limit` (at least 1) per call, one DocumentChange
// each. `undo_group` receives the group's value. After Unfinished the document is between two
// states of its history and the caller repeats the same call until it returns Finished; until then
// the other of the two functions returns NothingToDo. One edit is reverted or reapplied in
// O(log pieces) plus O(the pieces it removed and the pieces it put in their place), which no
// `edit_limit` divides: about 20 ms for the one edit that replaced DOCUMENT_PIECE_LIMIT pieces.
DocumentUndoResult document_undo(Document *document, uint64_t edit_limit, uint64_t *undo_group);
DocumentUndoResult document_redo(Document *document, uint64_t edit_limit, uint64_t *undo_group);
// Discards the records that could be redone, as the next edit would: for a caller that took its
// own edits back with document_undo because they must not come again. Does nothing while an undo
// or redo is unfinished. O(1).
void document_discard_redo(Document *document);

// The changes with change_sequence > `after_change_sequence`, oldest first, valid until the next
// change. Returns false when some of them have left the log or `after_change_sequence` is not
// between first_change_sequence and change_sequence; the caller then rebuilds whatever it derives
// from the document. This is how everything that follows a document (line start states, hunks,
// other views) stays current: each consumer remembers the last change_sequence it has processed
// and catches up when it runs.
bool document_changes_since(const Document *document, uint64_t after_change_sequence, const DocumentChange **changes,
                            uint64_t *change_count);

// The content of a document at one change_sequence. It stays readable, also from another thread,
// while the document keeps changing, until the document is destroyed.
struct DocumentSnapshot {
    const Piece *pieces;
    uint64_t piece_count;
    const uint8_t *original_data;
    const uint8_t *added_data;
    uint64_t size;
    uint64_t newline_count;
    uint64_t change_sequence;
    uint64_t state_id;
};

// Copies the piece list into `arena`: O(pieces), at DOCUMENT_PIECE_LIMIT 24 MB and about 4 ms, 7 ms
// where the arena's memory is touched for the first time (measured for the frame of Command+S at
// 1,048,575 pieces, tests/test_app_huge_files.cpp).
// Returns false when the arena is too small.
bool document_snapshot_create(DocumentSnapshot *snapshot, const Document *document, Arena *arena);

inline String document_snapshot_piece_bytes(const DocumentSnapshot *snapshot, uint64_t piece_index) {
    const Piece *piece = &snapshot->pieces[piece_index];
    const uint8_t *store_data = piece->is_added ? snapshot->added_data : snapshot->original_data;
    return {store_data + piece->store_offset, piece->size};
}
