#pragma once

#include "base/base.h"
#include "base/memory.h"

// A document is a sequence of bytes that changes only through document_replace and the undo and redo
// built on it. The bytes live in two stores that never move and never change once written:
// `original` (the file as loaded) and `added` (everything inserted since). The document itself is an
// ordered list of pieces kept in a B+ tree whose nodes carry byte and newline totals, so reading,
// editing and line lookup cost O(log pieces) plus a scan of at most NEWLINE_BLOCK_SIZE bytes,
// however large the file or its lines are.
//
// Lines are separated by '\n'. A '\r' directly before a '\n' is part of the line terminator.
// A document with n '\n' bytes has n + 1 lines; the last line has no terminator and may be empty.
//
// A Document is used from one thread. Other threads read through a DocumentSnapshot.

constexpr uint64_t NEWLINE_BLOCK_SIZE = 4096;
constexpr uint32_t PIECE_NODE_CAPACITY = 32;

// Hard limits. An edit that would exceed one is refused and leaves the document unchanged.
constexpr uint64_t DOCUMENT_ADDED_SIZE_LIMIT = 4ull << 30;
constexpr uint64_t DOCUMENT_PIECE_LIMIT = 32ull << 20;
// When the undo history exceeds these, its oldest undo groups are forgotten.
constexpr uint64_t DOCUMENT_UNDO_EDIT_LIMIT = 4ull << 20;
constexpr uint64_t DOCUMENT_UNDO_PIECE_LIMIT = 32ull << 20;
constexpr uint64_t DOCUMENT_CHANGE_LOG_LIMIT = 64ull << 10;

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

// One document_replace as recorded for undo: the pieces that were removed and the pieces that took
// their place, both stored in Document.undo_pieces. No text is copied; pieces keep pointing into the stores.
struct UndoEdit {
    uint64_t offset;
    uint64_t removed_size;
    uint64_t inserted_size;
    uint64_t first_removed_piece;
    uint64_t removed_piece_count;
    uint64_t first_inserted_piece;
    uint64_t inserted_piece_count;
    uint64_t undo_group;
    uint64_t state_id_before;
    uint64_t state_id_after;
};

// One replaced range, described in the coordinates of the document right after the change.
struct DocumentChange {
    uint64_t edit_sequence;            // Document.edit_sequence once this change was applied
    uint64_t offset;
    uint64_t removed_size;
    uint64_t inserted_size;
    uint64_t first_line;               // the line that contains `offset`
    uint64_t removed_newline_count;
    uint64_t inserted_newline_count;
};

struct Document {
    TextStore original;
    TextStore added;
    uint64_t size;
    uint64_t newline_count;

    // Incremented by one for every change (each edit, and each edit reverted or reapplied by undo and redo).
    uint64_t edit_sequence;
    // Identifies the content along the undo history: every edit gives it a new value, and undo and
    // redo bring back the value the content had before. Equal values mean equal content, which is
    // how "modified since the last save" is decided.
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

    // Edits [0, applied_undo_edit_count) are part of the content; the rest can be redone.
    Array<UndoEdit> undo_edits;
    Array<Piece> undo_pieces;
    uint64_t applied_undo_edit_count;

    // The most recent changes, oldest first; changes.items[0].edit_sequence is the oldest one kept.
    Array<DocumentChange> changes;
};

// `original` must stay valid and unchanged until document_destroy and until no snapshot of the
// document is read any more. Scans `original` once to index its newlines: O(original.size).
void document_create(Document *document, String original);
void document_destroy(Document *document);

inline uint64_t document_line_count(const Document *document) {
    return document->newline_count + 1;
}

struct LineRange {
    uint64_t start_offset;
    uint64_t content_end_offset;   // start of the terminator, or the document size for the last line
    uint64_t end_offset;           // start of the next line, or the document size for the last line
};

// `line` is below document_line_count.
LineRange document_line_range(const Document *document, uint64_t line);
// The line that contains the byte at `offset`; `offset` may equal the document size.
uint64_t document_line_at_offset(const Document *document, uint64_t offset);

// Copies bytes [offset, offset + size), which must lie inside the document, to `bytes`.
void document_read(const Document *document, uint64_t offset, uint64_t size, uint8_t *bytes);
// The longest run of document bytes starting at `offset` that is contiguous in memory (the rest of
// one piece). Empty at the end of the document. Valid until the next edit.
String document_contiguous_bytes(const Document *document, uint64_t offset);

// Replaces `removed_size` bytes at `offset` with `inserted`; either may be empty. The range must lie
// inside the document. Returns false, leaving the document unchanged, when a hard limit would be
// exceeded. Otherwise appends one DocumentChange and one UndoEdit and discards the edits that could
// have been redone.
//
// Edits that are neighbours in the history and carry the same `undo_group` are undone and redone
// together; the caller chooses the values (for example one group per burst of typing).
bool document_replace(Document *document, uint64_t offset, uint64_t removed_size, String inserted, uint64_t undo_group);

// Reverts the most recent applied undo group, or reapplies the most recently reverted one, and
// reports its `undo_group`. Appends one DocumentChange per edit involved. Returns false when there
// is nothing to undo or redo.
bool document_undo(Document *document, uint64_t *undo_group);
bool document_redo(Document *document, uint64_t *undo_group);

// The changes with edit_sequence > `after_edit_sequence`, oldest first. Returns false when some of
// them have already left the log; the caller then rebuilds whatever it derives from the document.
// This is how everything that follows a document (line states, diff, other views) stays current:
// each consumer remembers the last edit_sequence it has processed and catches up when it runs.
bool document_changes_since(const Document *document, uint64_t after_edit_sequence, const DocumentChange **changes,
                            uint64_t *change_count);

// The content of a document at one edit_sequence. It stays readable, also from another thread,
// while the document keeps being edited, until the document is destroyed.
struct DocumentSnapshot {
    const Piece *pieces;
    uint64_t piece_count;
    const uint8_t *original_data;
    const uint8_t *added_data;
    uint64_t size;
    uint64_t newline_count;
    uint64_t edit_sequence;
};

// Copies the piece list into `arena`: O(pieces). Returns false when the arena is too small.
bool document_snapshot(const Document *document, Arena *arena, DocumentSnapshot *snapshot);

inline String snapshot_piece_bytes(const DocumentSnapshot *snapshot, uint64_t piece_index) {
    const Piece *piece = &snapshot->pieces[piece_index];
    const uint8_t *store_data = piece->is_added ? snapshot->added_data : snapshot->original_data;
    return {store_data + piece->store_offset, piece->size};
}
