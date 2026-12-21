#pragma once

#include "text/document.h"

// Private to src/text: walking the pieces of a document in order.

// A tree whose nodes are at least half full, except the root, is 4 branch levels high at
// DOCUMENT_PIECE_LIMIT.
constexpr uint32_t PIECE_TREE_HEIGHT_LIMIT = 8;

// One piece of a document and the path from the root to it. Valid until the next change.
struct PiecePosition {
    uint32_t nodes[PIECE_TREE_HEIGHT_LIMIT + 1];           // nodes[0] is the root, nodes[tree_height] the leaf
    uint32_t child_indices[PIECE_TREE_HEIGHT_LIMIT + 1];   // the child taken in each branch; in the leaf, the piece
    uint64_t piece_offset;                                 // document offset at which the piece starts
    uint64_t newline_count_before;                         // '\n' bytes in front of the piece
};

// The piece that contains the byte at `offset`, which is at most the document size; at the document
// size the position is behind the last piece. O(log pieces).
void piece_position_seek(const Document *document, uint64_t offset, PiecePosition *position);
// Null behind the last piece.
const Piece *piece_position_piece(const Document *document, const PiecePosition *position);
// Moves to the piece behind the current one. Returns false, with the position behind the last piece,
// when there is none. O(1) amortized over a walk.
bool piece_position_next(const Document *document, PiecePosition *position);

String piece_bytes(const Document *document, const Piece *piece);
