#include "text/document.h"

#include "text/document_pieces.h"
#include "text/utf8.h"

constexpr uint32_t PIECE_NODE_FILL_MINIMUM = PIECE_NODE_CAPACITY / 2;
// Every leaf but a root holds at least PIECE_NODE_FILL_MINIMUM pieces, and every branch but a root
// that many children, which bounds both arrays.
constexpr uint64_t DOCUMENT_LEAF_LIMIT = DOCUMENT_PIECE_LIMIT / PIECE_NODE_FILL_MINIMUM;
constexpr uint64_t DOCUMENT_BRANCH_LIMIT = DOCUMENT_LEAF_LIMIT / (PIECE_NODE_FILL_MINIMUM - 1) + 1;
constexpr uint64_t DOCUMENT_INSERTED_COPY_SLOT_LIMIT = DOCUMENT_EDITS_PER_CALL_LIMIT * 2;
// Above this size the table of inserted copies is handed back to the OS after a call instead of kept.
constexpr uint64_t DOCUMENT_INSERTED_COPY_KEPT_SIZE = 1ull << 20;
constexpr uint64_t DOCUMENT_CREATE_STEP_BLOCK_COUNT = 1024;
// How far document_line_range looks for the end of a line right behind its start before it asks the tree.
constexpr uint64_t LINE_END_SCAN_SIZE = 512;

static uint64_t read_word(const uint8_t *data) {
    uint64_t word;
    memcpy(&word, data, sizeof(word));
    return word;
}

// The high bit of every byte of `word` that is '\n'; exact, so the bits can be counted.
static uint64_t word_newline_bits(uint64_t word) {
    constexpr uint64_t LOW_BITS = 0x7f7f7f7f7f7f7f7full;
    uint64_t difference = word ^ 0x0a0a0a0a0a0a0a0aull;
    return ~(((difference & LOW_BITS) + LOW_BITS) | difference | LOW_BITS);
}

static uint64_t bit_count(uint64_t bits) {
    return (uint64_t)__builtin_popcountll(bits);
}

static uint64_t bytes_count_newlines(const uint8_t *data, uint64_t size) {
    uint64_t count = 0;
    uint64_t offset = 0;
    while (size - offset >= 32) {
        count += bit_count(word_newline_bits(read_word(data + offset))) +
                 bit_count(word_newline_bits(read_word(data + offset + 8))) +
                 bit_count(word_newline_bits(read_word(data + offset + 16))) +
                 bit_count(word_newline_bits(read_word(data + offset + 24)));
        offset += 32;
    }
    while (size - offset >= 8) {
        count += bit_count(word_newline_bits(read_word(data + offset)));
        offset += 8;
    }
    for (; offset < size; offset += 1) {
        if (data[offset] == '\n') count += 1;
    }
    return count;
}

// The offset of the '\n' that has `skipped_count` others in front of it, or INVALID_OFFSET.
static uint64_t bytes_find_newline(const uint8_t *data, uint64_t size, uint64_t skipped_count) {
    uint64_t offset = 0;
    while (size - offset >= 8) {
        uint64_t bits = word_newline_bits(read_word(data + offset));
        uint64_t word_count = bit_count(bits);
        if (skipped_count < word_count) {
            for (; skipped_count > 0; skipped_count -= 1) bits &= bits - 1;
            // Little-endian: the lowest bit that is set belongs to the first of the remaining bytes.
            return offset + (uint64_t)__builtin_ctzll(bits) / 8;
        }
        skipped_count -= word_count;
        offset += 8;
    }
    for (; offset < size; offset += 1) {
        if (data[offset] != '\n') continue;
        if (skipped_count == 0) return offset;
        skipped_count -= 1;
    }
    return INVALID_OFFSET;
}

// The '\n' bytes in data[0, offset); `offset` is at most the store size. Scans at most one block.
static uint64_t store_count_newlines_before(const TextStore *store, uint64_t offset) {
    const uint64_t *counts = store->newlines_before_block.items;
    uint64_t block_count = store->newlines_before_block.count;
    uint64_t block = offset / NEWLINE_BLOCK_SIZE;
    uint64_t block_offset = block * NEWLINE_BLOCK_SIZE;
    if (offset == block_offset) {
        if (block < block_count) return counts[block];
        if (block == 0) return 0;
        return counts[block - 1] + bytes_count_newlines(store->data + block_offset - NEWLINE_BLOCK_SIZE, NEWLINE_BLOCK_SIZE);
    }
    uint64_t size_in_block = offset - block_offset;
    if (block + 1 < block_count && size_in_block > NEWLINE_BLOCK_SIZE / 2) {
        return counts[block + 1] - bytes_count_newlines(store->data + offset, NEWLINE_BLOCK_SIZE - size_in_block);
    }
    return counts[block] + bytes_count_newlines(store->data + block_offset, size_in_block);
}

static uint64_t store_count_newlines(const TextStore *store, uint64_t start_offset, uint64_t end_offset) {
    if (end_offset - start_offset <= NEWLINE_BLOCK_SIZE) {
        return bytes_count_newlines(store->data + start_offset, end_offset - start_offset);
    }
    return store_count_newlines_before(store, end_offset) - store_count_newlines_before(store, start_offset);
}

static const TextStore *piece_store(const Document *document, const Piece *piece) {
    return piece->is_added ? &document->added : &document->original;
}

String piece_bytes(const Document *document, const Piece *piece) {
    return {piece_store(document, piece)->data + piece->store_offset, piece->size};
}

// The '\n' bytes in the first `prefix_size` bytes of the piece, counted on whichever side of the
// cut is shorter.
static uint64_t piece_count_newlines_in_prefix(const Document *document, const Piece *piece, uint64_t prefix_size) {
    if (piece->newline_count == 0 || prefix_size == 0) return 0;
    if (prefix_size == piece->size) return piece->newline_count;
    const TextStore *store = piece_store(document, piece);
    uint64_t cut_offset = piece->store_offset + prefix_size;
    if (prefix_size <= piece->size - prefix_size) return store_count_newlines(store, piece->store_offset, cut_offset);
    return piece->newline_count - store_count_newlines(store, cut_offset, piece->store_offset + piece->size);
}

// The store offset of the '\n' of the piece that has `skipped_count` others of the piece in front
// of it; `skipped_count` is below the piece's newline count.
static uint64_t piece_find_newline(const Document *document, const Piece *piece, uint64_t skipped_count) {
    const TextStore *store = piece_store(document, piece);
    uint64_t piece_start = piece->store_offset;
    uint64_t piece_end = piece_start + piece->size;
    uint64_t scan_start = piece_start;
    uint64_t scan_end = piece_end;
    if (piece->size > NEWLINE_BLOCK_SIZE) {
        const uint64_t *counts = store->newlines_before_block.items;
        uint64_t store_index = store_count_newlines_before(store, piece_start) + skipped_count;
        uint64_t low = piece_start / NEWLINE_BLOCK_SIZE;
        uint64_t high = (piece_end - 1) / NEWLINE_BLOCK_SIZE;
        while (low < high) {
            uint64_t middle = low + (high - low + 1) / 2;
            if (counts[middle] <= store_index) {
                low = middle;
            } else {
                high = middle - 1;
            }
        }
        // The scan covers the whole block, also where the block begins in front of the piece.
        scan_start = low * NEWLINE_BLOCK_SIZE;
        skipped_count = store_index - counts[low];
        scan_end = minimum(piece_end, (low + 1) * NEWLINE_BLOCK_SIZE);
    }
    uint64_t found = bytes_find_newline(store->data + scan_start, scan_end - scan_start, skipped_count);
    ASSERT(found != INVALID_OFFSET);
    return scan_start + found;
}

static PieceLeaf *tree_leaf(const Document *document, uint32_t leaf_index) {
    return &document->leaves.items[leaf_index];
}

static PieceBranch *tree_branch(const Document *document, uint32_t branch_index) {
    return &document->branches.items[branch_index];
}

void piece_position_seek(const Document *document, uint64_t offset, PiecePosition *position) {
    ASSERT(offset <= document->size);
    uint64_t remaining_size = offset;
    uint64_t newline_count = 0;
    uint32_t node = document->root;
    for (uint32_t level = 0; level < document->tree_height; level += 1) {
        const PieceBranch *branch = tree_branch(document, node);
        uint32_t child = 0;
        while (child + 1 < branch->child_count && remaining_size >= branch->child_sizes[child]) {
            remaining_size -= branch->child_sizes[child];
            newline_count += branch->child_newline_counts[child];
            child += 1;
        }
        position->nodes[level] = node;
        position->child_indices[level] = child;
        node = branch->children[child];
    }
    const PieceLeaf *leaf = tree_leaf(document, node);
    uint32_t piece_index = 0;
    while (piece_index < leaf->piece_count && remaining_size >= leaf->pieces[piece_index].size) {
        remaining_size -= leaf->pieces[piece_index].size;
        newline_count += leaf->pieces[piece_index].newline_count;
        piece_index += 1;
    }
    position->nodes[document->tree_height] = node;
    position->child_indices[document->tree_height] = piece_index;
    position->piece_offset = offset - remaining_size;
    position->newline_count_before = newline_count;
}

const Piece *piece_position_piece(const Document *document, const PiecePosition *position) {
    const PieceLeaf *leaf = tree_leaf(document, position->nodes[document->tree_height]);
    uint32_t piece_index = position->child_indices[document->tree_height];
    return piece_index < leaf->piece_count ? &leaf->pieces[piece_index] : nullptr;
}

// Moves the path of the position to the first piece of the next leaf; false when there is none.
static bool tree_position_next_leaf(const Document *document, PiecePosition *position) {
    uint32_t level = document->tree_height;
    while (level > 0 &&
           position->child_indices[level - 1] + 1 == tree_branch(document, position->nodes[level - 1])->child_count) {
        level -= 1;
    }
    if (level == 0) return false;
    position->child_indices[level - 1] += 1;
    for (; level <= document->tree_height; level += 1) {
        position->nodes[level] =
            tree_branch(document, position->nodes[level - 1])->children[position->child_indices[level - 1]];
        position->child_indices[level] = 0;
    }
    return true;
}

bool piece_position_next(const Document *document, PiecePosition *position) {
    const PieceLeaf *leaf = tree_leaf(document, position->nodes[document->tree_height]);
    uint32_t piece_index = position->child_indices[document->tree_height];
    if (piece_index == leaf->piece_count) return false;
    position->piece_offset += leaf->pieces[piece_index].size;
    position->newline_count_before += leaf->pieces[piece_index].newline_count;
    if (piece_index + 1 < leaf->piece_count) {
        position->child_indices[document->tree_height] = piece_index + 1;
        return true;
    }
    if (tree_position_next_leaf(document, position)) return true;
    position->child_indices[document->tree_height] = leaf->piece_count;
    return false;
}

static uint32_t tree_allocate_leaf(Document *document) {
    uint32_t leaf_index = document->first_free_leaf;
    PieceLeaf *leaf;
    if (leaf_index != INVALID_INDEX) {
        leaf = tree_leaf(document, leaf_index);
        document->first_free_leaf = leaf->next_free_leaf;
    } else {
        leaf_index = (uint32_t)document->leaves.count;
        leaf = array_append(&document->leaves);
        ASSERT(leaf != nullptr);
    }
    leaf->piece_count = 0;
    leaf->next_free_leaf = INVALID_INDEX;
    return leaf_index;
}

static void tree_free_leaf(Document *document, uint32_t leaf_index) {
    PieceLeaf *leaf = tree_leaf(document, leaf_index);
    leaf->piece_count = 0;
    leaf->next_free_leaf = document->first_free_leaf;
    document->first_free_leaf = leaf_index;
}

static uint32_t tree_allocate_branch(Document *document) {
    uint32_t branch_index = document->first_free_branch;
    PieceBranch *branch;
    if (branch_index != INVALID_INDEX) {
        branch = tree_branch(document, branch_index);
        document->first_free_branch = branch->next_free_branch;
    } else {
        branch_index = (uint32_t)document->branches.count;
        branch = array_append(&document->branches);
        ASSERT(branch != nullptr);
    }
    branch->child_count = 0;
    branch->next_free_branch = INVALID_INDEX;
    return branch_index;
}

static void tree_free_branch(Document *document, uint32_t branch_index) {
    PieceBranch *branch = tree_branch(document, branch_index);
    branch->child_count = 0;
    branch->next_free_branch = document->first_free_branch;
    document->first_free_branch = branch_index;
}

static void branch_copy_children(PieceBranch *target, uint32_t target_index, const PieceBranch *source,
                                 uint32_t source_index, uint32_t count) {
    memmove(target->children + target_index, source->children + source_index, count * sizeof(uint32_t));
    memmove(target->child_sizes + target_index, source->child_sizes + source_index, count * sizeof(uint64_t));
    memmove(target->child_newline_counts + target_index, source->child_newline_counts + source_index,
            count * sizeof(uint64_t));
}

// Opens a gap of `count` children before `index`.
static void branch_insert_children(PieceBranch *branch, uint32_t index, uint32_t count) {
    branch_copy_children(branch, index + count, branch, index, branch->child_count - index);
    branch->child_count += count;
}

static void branch_remove_children(PieceBranch *branch, uint32_t index, uint32_t count) {
    branch_copy_children(branch, index, branch, index + count, branch->child_count - index - count);
    branch->child_count -= count;
}

struct PieceTotals {
    uint64_t size;
    uint64_t newline_count;
};

static PieceTotals pieces_totals(const Piece *pieces, uint64_t piece_count) {
    PieceTotals totals = {};
    for (uint64_t index = 0; index < piece_count; index += 1) {
        totals.size += pieces[index].size;
        totals.newline_count += pieces[index].newline_count;
    }
    return totals;
}

static PieceTotals branch_children_totals(const PieceBranch *branch, uint32_t index, uint32_t count) {
    PieceTotals totals = {};
    for (uint32_t child = index; child < index + count; child += 1) {
        totals.size += branch->child_sizes[child];
        totals.newline_count += branch->child_newline_counts[child];
    }
    return totals;
}

// Corrects the totals that the branches on the path keep for the leaf of the position.
static void tree_path_adjust(Document *document, const PiecePosition *position, PieceTotals removed, PieceTotals inserted) {
    for (uint32_t level = 0; level < document->tree_height; level += 1) {
        PieceBranch *branch = tree_branch(document, position->nodes[level]);
        uint32_t child = position->child_indices[level];
        branch->child_sizes[child] = branch->child_sizes[child] + inserted.size - removed.size;
        branch->child_newline_counts[child] =
            branch->child_newline_counts[child] + inserted.newline_count - removed.newline_count;
    }
}

// Splits the full leaf of the position and every full branch above it, under a new root when the
// root is full too, so that the leaf's pieces are spread over two leaves. The position follows the
// piece it was at but its offsets are not kept.
static void tree_split_leaf(Document *document, PiecePosition *position) {
    uint32_t height = document->tree_height;
    uint32_t top_level = height;
    while (top_level > 0 && tree_branch(document, position->nodes[top_level - 1])->child_count == PIECE_NODE_CAPACITY) {
        top_level -= 1;
    }
    if (top_level == 0) {
        ASSERT(height < PIECE_TREE_HEIGHT_LIMIT);
        uint32_t root_index = tree_allocate_branch(document);
        PieceBranch *root = tree_branch(document, root_index);
        root->children[0] = document->root;
        root->child_sizes[0] = document->size;
        root->child_newline_counts[0] = document->newline_count;
        root->child_count = 1;
        for (uint32_t level = height + 1; level > 0; level -= 1) {
            position->nodes[level] = position->nodes[level - 1];
            position->child_indices[level] = position->child_indices[level - 1];
        }
        position->nodes[0] = root_index;
        position->child_indices[0] = 0;
        document->root = root_index;
        height += 1;
        document->tree_height = height;
        top_level = 1;
    }
    for (uint32_t level = top_level; level <= height; level += 1) {
        uint32_t new_index;
        PieceTotals moved;
        if (level == height) {
            new_index = tree_allocate_leaf(document);
            PieceLeaf *left = tree_leaf(document, position->nodes[level]);
            PieceLeaf *right = tree_leaf(document, new_index);
            memcpy(right->pieces, left->pieces + PIECE_NODE_FILL_MINIMUM, PIECE_NODE_FILL_MINIMUM * sizeof(Piece));
            right->piece_count = PIECE_NODE_FILL_MINIMUM;
            left->piece_count = PIECE_NODE_FILL_MINIMUM;
            moved = pieces_totals(right->pieces, PIECE_NODE_FILL_MINIMUM);
        } else {
            new_index = tree_allocate_branch(document);
            PieceBranch *left = tree_branch(document, position->nodes[level]);
            PieceBranch *right = tree_branch(document, new_index);
            branch_copy_children(right, 0, left, PIECE_NODE_FILL_MINIMUM, PIECE_NODE_FILL_MINIMUM);
            right->child_count = PIECE_NODE_FILL_MINIMUM;
            left->child_count = PIECE_NODE_FILL_MINIMUM;
            moved = branch_children_totals(right, 0, PIECE_NODE_FILL_MINIMUM);
        }
        PieceBranch *parent = tree_branch(document, position->nodes[level - 1]);
        uint32_t child = position->child_indices[level - 1];
        branch_insert_children(parent, child + 1, 1);
        parent->children[child + 1] = new_index;
        parent->child_sizes[child + 1] = moved.size;
        parent->child_newline_counts[child + 1] = moved.newline_count;
        parent->child_sizes[child] -= moved.size;
        parent->child_newline_counts[child] -= moved.newline_count;
        if (position->child_indices[level] >= PIECE_NODE_FILL_MINIMUM) {
            position->nodes[level] = new_index;
            position->child_indices[level] -= PIECE_NODE_FILL_MINIMUM;
            position->child_indices[level - 1] += 1;
        }
    }
}

// Restores the minimum fill after pieces were removed from the leaf of the position: a node that is
// too empty takes entries from a sibling or merges with it, level by level up to the root, and a
// root branch left with one child gives way to that child. The position is stale afterwards.
static void tree_rebalance(Document *document, const PiecePosition *position) {
    uint32_t height = document->tree_height;
    for (uint32_t level = height; level > 0; level -= 1) {
        bool is_leaf_level = level == height;
        uint32_t node_index = position->nodes[level];
        uint32_t entry_count =
            is_leaf_level ? tree_leaf(document, node_index)->piece_count : tree_branch(document, node_index)->child_count;
        if (entry_count >= PIECE_NODE_FILL_MINIMUM) break;

        PieceBranch *parent = tree_branch(document, position->nodes[level - 1]);
        ASSERT(parent->child_count >= 2);
        uint32_t left_child = position->child_indices[level - 1] > 0 ? position->child_indices[level - 1] - 1 : 0;
        uint32_t right_child = left_child + 1;
        uint32_t left_index = parent->children[left_child];
        uint32_t right_index = parent->children[right_child];
        uint32_t left_count;
        uint32_t right_count;
        if (is_leaf_level) {
            left_count = tree_leaf(document, left_index)->piece_count;
            right_count = tree_leaf(document, right_index)->piece_count;
        } else {
            left_count = tree_branch(document, left_index)->child_count;
            right_count = tree_branch(document, right_index)->child_count;
        }
        uint32_t total_count = left_count + right_count;

        if (total_count <= PIECE_NODE_CAPACITY) {
            if (is_leaf_level) {
                PieceLeaf *left = tree_leaf(document, left_index);
                memcpy(left->pieces + left_count, tree_leaf(document, right_index)->pieces, right_count * sizeof(Piece));
                left->piece_count = total_count;
                tree_free_leaf(document, right_index);
            } else {
                PieceBranch *left = tree_branch(document, left_index);
                branch_copy_children(left, left_count, tree_branch(document, right_index), 0, right_count);
                left->child_count = total_count;
                tree_free_branch(document, right_index);
            }
            parent->child_sizes[left_child] += parent->child_sizes[right_child];
            parent->child_newline_counts[left_child] += parent->child_newline_counts[right_child];
            branch_remove_children(parent, right_child, 1);
            continue;
        }

        // Too many entries for one node: both get half, which is at least the minimum.
        uint32_t left_target_count = total_count / 2;
        PieceTotals moved;
        if (left_count < left_target_count) {
            uint32_t moved_count = left_target_count - left_count;
            if (is_leaf_level) {
                PieceLeaf *left = tree_leaf(document, left_index);
                PieceLeaf *right = tree_leaf(document, right_index);
                moved = pieces_totals(right->pieces, moved_count);
                memcpy(left->pieces + left_count, right->pieces, moved_count * sizeof(Piece));
                memmove(right->pieces, right->pieces + moved_count, (right_count - moved_count) * sizeof(Piece));
                left->piece_count = left_target_count;
                right->piece_count = right_count - moved_count;
            } else {
                PieceBranch *left = tree_branch(document, left_index);
                PieceBranch *right = tree_branch(document, right_index);
                moved = branch_children_totals(right, 0, moved_count);
                branch_copy_children(left, left_count, right, 0, moved_count);
                left->child_count = left_target_count;
                branch_remove_children(right, 0, moved_count);
            }
            parent->child_sizes[left_child] += moved.size;
            parent->child_newline_counts[left_child] += moved.newline_count;
            parent->child_sizes[right_child] -= moved.size;
            parent->child_newline_counts[right_child] -= moved.newline_count;
        } else {
            uint32_t moved_count = left_count - left_target_count;
            if (is_leaf_level) {
                PieceLeaf *left = tree_leaf(document, left_index);
                PieceLeaf *right = tree_leaf(document, right_index);
                moved = pieces_totals(left->pieces + left_target_count, moved_count);
                memmove(right->pieces + moved_count, right->pieces, right_count * sizeof(Piece));
                memcpy(right->pieces, left->pieces + left_target_count, moved_count * sizeof(Piece));
                left->piece_count = left_target_count;
                right->piece_count = right_count + moved_count;
            } else {
                PieceBranch *left = tree_branch(document, left_index);
                PieceBranch *right = tree_branch(document, right_index);
                moved = branch_children_totals(left, left_target_count, moved_count);
                branch_insert_children(right, 0, moved_count);
                branch_copy_children(right, 0, left, left_target_count, moved_count);
                left->child_count = left_target_count;
            }
            parent->child_sizes[left_child] -= moved.size;
            parent->child_newline_counts[left_child] -= moved.newline_count;
            parent->child_sizes[right_child] += moved.size;
            parent->child_newline_counts[right_child] += moved.newline_count;
        }
        break;
    }
    while (document->tree_height > 0 && tree_branch(document, document->root)->child_count == 1) {
        uint32_t old_root = document->root;
        document->root = tree_branch(document, old_root)->children[0];
        document->tree_height -= 1;
        tree_free_branch(document, old_root);
    }
}

// The pieces of the position's leaf from the position on that lie wholly inside the next `size` bytes.
struct LeafRun {
    uint32_t piece_count;
    PieceTotals totals;
};

static LeafRun tree_measure_leaf_run(const Document *document, const PiecePosition *position, uint64_t size) {
    const PieceLeaf *leaf = tree_leaf(document, position->nodes[document->tree_height]);
    LeafRun run = {};
    for (uint32_t piece_index = position->child_indices[document->tree_height]; piece_index < leaf->piece_count;
         piece_index += 1) {
        const Piece *piece = &leaf->pieces[piece_index];
        if (piece->size > size - run.totals.size) break;
        run.totals.size += piece->size;
        run.totals.newline_count += piece->newline_count;
        run.piece_count += 1;
    }
    return run;
}

// Replaces `run` at the position with `pieces` inside the position's leaf, which has room for the result.
static void tree_replace_leaf_run(Document *document, const PiecePosition *position, LeafRun run, const Piece *pieces,
                                  uint32_t piece_count, Array<Piece> *removed_pieces) {
    PieceLeaf *leaf = tree_leaf(document, position->nodes[document->tree_height]);
    uint32_t first = position->child_indices[document->tree_height];
    if (removed_pieces != nullptr && run.piece_count > 0) {
        Piece *removed = array_append(removed_pieces, run.piece_count);
        ASSERT(removed != nullptr);
        memcpy(removed, leaf->pieces + first, run.piece_count * sizeof(Piece));
    }
    memmove(leaf->pieces + first + piece_count, leaf->pieces + first + run.piece_count,
            (leaf->piece_count - first - run.piece_count) * sizeof(Piece));
    if (piece_count > 0) memcpy(leaf->pieces + first, pieces, piece_count * sizeof(Piece));
    leaf->piece_count = leaf->piece_count - run.piece_count + piece_count;

    PieceTotals inserted = pieces_totals(pieces, piece_count);
    tree_path_adjust(document, position, run.totals, inserted);
    document->size = document->size + inserted.size - run.totals.size;
    document->newline_count = document->newline_count + inserted.newline_count - run.totals.newline_count;
    document->piece_count = document->piece_count + piece_count - run.piece_count;
}

// Removes the pieces that make up document bytes [start_offset, end_offset), both piece
// boundaries, one leaf at a time, and appends them to `removed_pieces` unless that is null.
static void tree_remove_pieces(Document *document, uint64_t start_offset, uint64_t end_offset,
                               Array<Piece> *removed_pieces) {
    uint64_t remaining_size = end_offset - start_offset;
    while (remaining_size > 0) {
        PiecePosition position;
        piece_position_seek(document, start_offset, &position);
        ASSERT(position.piece_offset == start_offset);
        LeafRun run = tree_measure_leaf_run(document, &position, remaining_size);
        ASSERT(run.piece_count > 0);
        tree_replace_leaf_run(document, &position, run, nullptr, 0, removed_pieces);
        remaining_size -= run.totals.size;
        tree_rebalance(document, &position);
    }
}

// Inserts pieces in front of the piece that starts at `offset`, filling one leaf at a time.
static void tree_insert_pieces(Document *document, uint64_t offset, const Piece *pieces, uint64_t piece_count) {
    uint64_t inserted_count = 0;
    while (inserted_count < piece_count) {
        PiecePosition position;
        piece_position_seek(document, offset, &position);
        ASSERT(position.piece_offset == offset);
        const PieceLeaf *leaf = tree_leaf(document, position.nodes[document->tree_height]);
        if (leaf->piece_count == PIECE_NODE_CAPACITY) {
            tree_split_leaf(document, &position);
            continue;
        }
        uint32_t count = (uint32_t)minimum<uint64_t>(PIECE_NODE_CAPACITY - leaf->piece_count, piece_count - inserted_count);
        tree_replace_leaf_run(document, &position, LeafRun{}, pieces + inserted_count, count, nullptr);
        offset += pieces_totals(pieces + inserted_count, count).size;
        inserted_count += count;
    }
}

// Replaces the pieces that make up document bytes [start_offset, end_offset), both piece
// boundaries, with `pieces`; the replaced ones are appended to `removed_pieces` unless that is null.
// O(log pieces) when the replaced pieces lie in one leaf that can hold the result, which is the
// case for typing; otherwise O(log pieces) per leaf that is emptied or filled.
static void tree_replace_pieces(Document *document, uint64_t start_offset, uint64_t end_offset, const Piece *pieces,
                                uint64_t piece_count, Array<Piece> *removed_pieces) {
    PiecePosition position;
    piece_position_seek(document, start_offset, &position);
    ASSERT(position.piece_offset == start_offset);
    LeafRun run = tree_measure_leaf_run(document, &position, end_offset - start_offset);
    if (run.totals.size == end_offset - start_offset) {
        uint64_t leaf_piece_count =
            tree_leaf(document, position.nodes[document->tree_height])->piece_count - run.piece_count + piece_count;
        bool is_fill_allowed = leaf_piece_count >= PIECE_NODE_FILL_MINIMUM || document->tree_height == 0;
        if (leaf_piece_count <= PIECE_NODE_CAPACITY && is_fill_allowed) {
            tree_replace_leaf_run(document, &position, run, pieces, (uint32_t)piece_count, removed_pieces);
            return;
        }
    }
    tree_remove_pieces(document, start_offset, end_offset, removed_pieces);
    tree_insert_pieces(document, start_offset, pieces, piece_count);
}

bool document_create(Document *document, String original, uint64_t first_change_sequence, JobControl *control) {
    *document = {};

    uint64_t block_count = original.size / NEWLINE_BLOCK_SIZE + (original.size % NEWLINE_BLOCK_SIZE != 0 ? 1 : 0);
    Array<uint64_t> newlines_before_block = {};
    uint64_t newline_count = 0;
    uint64_t reported_size = 0;
    if (block_count > 0) {
        newlines_before_block = array_create<uint64_t>(block_count);
        uint64_t *counts = array_append(&newlines_before_block, block_count);
        for (uint64_t block = 0; block < block_count; block += 1) {
            if (block % DOCUMENT_CREATE_STEP_BLOCK_COUNT == 0 && block > 0) {
                job_control_add_done_size(control, DOCUMENT_CREATE_STEP_BLOCK_COUNT * NEWLINE_BLOCK_SIZE);
                reported_size += DOCUMENT_CREATE_STEP_BLOCK_COUNT * NEWLINE_BLOCK_SIZE;
                if (job_control_is_cancel_requested(control)) {
                    array_destroy(&newlines_before_block);
                    return false;
                }
            }
            uint64_t block_offset = block * NEWLINE_BLOCK_SIZE;
            counts[block] = newline_count;
            newline_count += bytes_count_newlines(original.data + block_offset,
                                                  minimum(NEWLINE_BLOCK_SIZE, original.size - block_offset));
        }
    }

    document->original.data = original.data;
    document->original.size = original.size;
    document->original.newlines_before_block = newlines_before_block;
    document->added.data = memory_reserve(DOCUMENT_ADDED_SIZE_LIMIT);
    document->added.newlines_before_block = array_create<uint64_t>(DOCUMENT_ADDED_SIZE_LIMIT / NEWLINE_BLOCK_SIZE);
    document->size = original.size;
    document->newline_count = newline_count;
    document->change_sequence = first_change_sequence;
    document->first_change_sequence = first_change_sequence;
    document->state_id = 1;
    document->next_state_id = 2;

    document->leaves = array_create<PieceLeaf>(DOCUMENT_LEAF_LIMIT);
    document->branches = array_create<PieceBranch>(DOCUMENT_BRANCH_LIMIT);
    document->first_free_leaf = INVALID_INDEX;
    document->first_free_branch = INVALID_INDEX;
    document->root = tree_allocate_leaf(document);
    if (original.size > 0) {
        PieceLeaf *leaf = tree_leaf(document, document->root);
        leaf->pieces[0].store_offset = 0;
        leaf->pieces[0].is_added = 0;
        leaf->pieces[0].size = original.size;
        leaf->pieces[0].newline_count = newline_count;
        leaf->piece_count = 1;
        document->piece_count = 1;
    }

    document->undo_records = array_create<DocumentUndoRecord>(DOCUMENT_UNDO_EDIT_LIMIT);
    document->undo_pieces = array_create<Piece>(DOCUMENT_UNDO_PIECE_LIMIT);
    document->changes = array_create<DocumentChange>(DOCUMENT_CHANGE_LIMIT);
    document->inserted_copies = array_create<DocumentInsertedCopy>(DOCUMENT_INSERTED_COPY_SLOT_LIMIT);
    job_control_add_done_size(control, original.size - reported_size);
    return true;
}

void document_destroy(Document *document) {
    array_destroy(&document->original.newlines_before_block);
    array_destroy(&document->added.newlines_before_block);
    memory_release((uint8_t *)document->added.data, DOCUMENT_ADDED_SIZE_LIMIT);
    array_destroy(&document->leaves);
    array_destroy(&document->branches);
    array_destroy(&document->undo_records);
    array_destroy(&document->undo_pieces);
    array_destroy(&document->changes);
    array_destroy(&document->inserted_copies);
    *document = {};
}

void document_read(const Document *document, uint64_t offset, uint8_t *bytes, uint64_t size) {
    ASSERT(offset <= document->size && size <= document->size - offset);
    if (size == 0) return;
    PiecePosition position;
    piece_position_seek(document, offset, &position);
    uint64_t offset_in_piece = offset - position.piece_offset;
    uint64_t copied_size = 0;
    for (;;) {
        const Piece *piece = piece_position_piece(document, &position);
        ASSERT(piece != nullptr);
        uint64_t run_size = minimum(piece->size - offset_in_piece, size - copied_size);
        memcpy(bytes + copied_size, piece_bytes(document, piece).data + offset_in_piece, run_size);
        copied_size += run_size;
        if (copied_size == size) return;
        offset_in_piece = 0;
        piece_position_next(document, &position);
    }
}

String document_contiguous_bytes(const Document *document, uint64_t offset) {
    PiecePosition position;
    piece_position_seek(document, offset, &position);
    const Piece *piece = piece_position_piece(document, &position);
    if (piece == nullptr) return {};
    uint64_t offset_in_piece = offset - position.piece_offset;
    return {piece_bytes(document, piece).data + offset_in_piece, piece->size - offset_in_piece};
}

uint64_t document_utf8_step_start(const Document *document, uint64_t offset) {
    ASSERT(offset <= document->size);
    String bytes_at_offset = document_contiguous_bytes(document, offset);
    if (bytes_at_offset.size == 0 || (bytes_at_offset.data[0] & 0xC0) != 0x80) return offset;
    // A step is at most 4 bytes long, so whether one that starts in front of `offset` reaches over
    // it is decided by the 3 bytes on either side.
    uint8_t window[6];
    uint64_t window_start = offset - minimum<uint64_t>(offset, 3);
    uint64_t window_end = offset + minimum<uint64_t>(document->size - offset, 3);
    document_read(document, window_start, window, window_end - window_start);
    return window_start + utf8_step_start({window, window_end - window_start}, offset - window_start);
}

uint64_t document_line_at_offset(const Document *document, uint64_t offset) {
    PiecePosition position;
    piece_position_seek(document, offset, &position);
    const Piece *piece = piece_position_piece(document, &position);
    if (piece == nullptr) return position.newline_count_before;
    return position.newline_count_before + piece_count_newlines_in_prefix(document, piece, offset - position.piece_offset);
}

// Where one '\n' of the document is: its piece, and its offset in the store and in the document.
struct NewlinePosition {
    PiecePosition piece_position;
    uint64_t index_in_piece;
    uint64_t store_offset;
    uint64_t offset;
};

// `newline_index` is below the document's newline count.
static void document_find_newline(const Document *document, uint64_t newline_index, NewlinePosition *position) {
    uint64_t remaining_count = newline_index;
    uint64_t piece_offset = 0;
    uint32_t node = document->root;
    for (uint32_t level = 0; level < document->tree_height; level += 1) {
        const PieceBranch *branch = tree_branch(document, node);
        uint32_t child = 0;
        while (child + 1 < branch->child_count && remaining_count >= branch->child_newline_counts[child]) {
            remaining_count -= branch->child_newline_counts[child];
            piece_offset += branch->child_sizes[child];
            child += 1;
        }
        position->piece_position.nodes[level] = node;
        position->piece_position.child_indices[level] = child;
        node = branch->children[child];
    }
    const PieceLeaf *leaf = tree_leaf(document, node);
    uint32_t piece_index = 0;
    while (piece_index + 1 < leaf->piece_count && remaining_count >= leaf->pieces[piece_index].newline_count) {
        remaining_count -= leaf->pieces[piece_index].newline_count;
        piece_offset += leaf->pieces[piece_index].size;
        piece_index += 1;
    }
    const Piece *piece = &leaf->pieces[piece_index];
    ASSERT(piece_index < leaf->piece_count && remaining_count < piece->newline_count);
    position->piece_position.nodes[document->tree_height] = node;
    position->piece_position.child_indices[document->tree_height] = piece_index;
    position->piece_position.piece_offset = piece_offset;
    position->piece_position.newline_count_before = newline_index - remaining_count;
    position->index_in_piece = remaining_count;
    position->store_offset = piece_find_newline(document, piece, remaining_count);
    position->offset = piece_offset + (position->store_offset - piece->store_offset);
}

// Whether the byte in front of the '\n' at `position` is a '\r'; the '\n' is not at offset 0.
static bool document_has_carriage_return_before(const Document *document, const NewlinePosition *position) {
    const Piece *piece = piece_position_piece(document, &position->piece_position);
    if (position->store_offset > piece->store_offset) {
        return piece_store(document, piece)->data[position->store_offset - 1] == '\r';
    }
    uint32_t piece_index = position->piece_position.child_indices[document->tree_height];
    if (piece_index > 0) {
        String previous_bytes = piece_bytes(document, piece - 1);
        return previous_bytes.data[previous_bytes.size - 1] == '\r';
    }
    return document_contiguous_bytes(document, position->offset - 1).data[0] == '\r';
}

LineRange document_line_range(const Document *document, uint64_t line) {
    ASSERT(line <= document->newline_count);
    LineRange range = {};
    NewlinePosition position;
    bool is_end_found = false;
    if (line > 0) {
        document_find_newline(document, line - 1, &position);
        range.start_offset = position.offset + 1;
        const Piece *piece = piece_position_piece(document, &position.piece_position);
        if (position.index_in_piece + 1 < piece->newline_count) {
            // The next '\n' is in the same piece and, for ordinary lines, a few bytes on.
            const uint8_t *data = piece_store(document, piece)->data;
            uint64_t scan_start = position.store_offset + 1;
            uint64_t scan_size = minimum(piece->store_offset + piece->size - scan_start, LINE_END_SCAN_SIZE);
            const uint8_t *found = (const uint8_t *)memchr(data + scan_start, '\n', scan_size);
            if (found != nullptr) {
                position.store_offset = (uint64_t)(found - data);
                position.offset = position.piece_position.piece_offset + (position.store_offset - piece->store_offset);
                is_end_found = true;
            }
        }
    }
    if (line == document->newline_count) {
        range.content_end_offset = document->size;
        range.end_offset = document->size;
        return range;
    }
    if (!is_end_found) document_find_newline(document, line, &position);
    range.end_offset = position.offset + 1;
    range.content_end_offset = position.offset;
    if (position.offset > range.start_offset && document_has_carriage_return_before(document, &position)) {
        range.content_end_offset = position.offset - 1;
    }
    return range;
}

// Appends `bytes` to the added store, which has room for them, and returns their '\n' count.
static uint64_t added_store_append(Document *document, String bytes) {
    TextStore *added = &document->added;
    uint8_t *data = (uint8_t *)added->data;
    uint64_t old_size = added->size;
    uint64_t new_size = old_size + bytes.size;
    memcpy(data + old_size, bytes.data, bytes.size);

    for (uint64_t block = added->newlines_before_block.count; block * NEWLINE_BLOCK_SIZE < new_size; block += 1) {
        uint64_t *count = array_append(&added->newlines_before_block);
        ASSERT(count != nullptr);
        if (block > 0)
            *count = count[-1] + bytes_count_newlines(data + (block - 1) * NEWLINE_BLOCK_SIZE, NEWLINE_BLOCK_SIZE);
    }
    added->size = new_size;

    uint64_t page_size = memory_round_up_to_page(1);
    uint64_t old_full_size = old_size / page_size * page_size;
    uint64_t new_full_size = new_size / page_size * page_size;
    if (new_full_size > old_full_size) memory_set_writable(data + old_full_size, new_full_size - old_full_size, false);
    return bytes_count_newlines(data + old_size, bytes.size);
}

static void document_append_change(Document *document, uint64_t offset, uint64_t removed_size, uint64_t inserted_size,
                                   uint64_t first_line, uint64_t removed_newline_count, uint64_t inserted_newline_count) {
    if (document->changes.count == document->changes.capacity)
        array_remove(&document->changes, 0, document->changes.capacity / 2);
    DocumentChange *change = array_append(&document->changes);
    ASSERT(change != nullptr);
    document->change_sequence += 1;
    change->change_sequence = document->change_sequence;
    change->offset = offset;
    change->removed_size = removed_size;
    change->inserted_size = inserted_size;
    change->first_line = first_line;
    change->removed_newline_count = removed_newline_count;
    change->inserted_newline_count = inserted_newline_count;
}

// The slot of `inserted` in the table of the running call: the one that holds it, or the free one
// (size 0) where it belongs. `inserted` is not empty and the table is at most half full.
static DocumentInsertedCopy *inserted_copy_slot(DocumentInsertedCopy *copies, uint64_t slot_count, String inserted) {
    uint64_t slot = hash_uint64((uint64_t)inserted.data ^ hash_uint64(inserted.size)) & (slot_count - 1);
    while (copies[slot].size != 0 && (copies[slot].data != inserted.data || copies[slot].size != inserted.size)) {
        slot = (slot + 1) & (slot_count - 1);
    }
    return &copies[slot];
}

struct RangePieceCounts {
    uint64_t touched_count;   // pieces that hold bytes of the range
    uint64_t whole_count;     // those of them that lie wholly inside it
};

// `start_offset` is below `end_offset`.
static RangePieceCounts document_count_pieces(const Document *document, uint64_t start_offset, uint64_t end_offset) {
    PiecePosition position;
    piece_position_seek(document, start_offset, &position);
    RangePieceCounts counts = {};
    bool is_inside = position.piece_offset == start_offset;
    for (;;) {
        uint64_t piece_end_offset = position.piece_offset + piece_position_piece(document, &position)->size;
        counts.touched_count += 1;
        if (is_inside && piece_end_offset <= end_offset) counts.whole_count += 1;
        if (piece_end_offset >= end_offset) return counts;
        piece_position_next(document, &position);
        is_inside = true;
    }
}

static bool edit_is_empty(const DocumentEdit *edit) {
    return edit->removed_size == 0 && edit->inserted.size == 0;
}

struct EditPlan {
    uint64_t applied_edit_count;           // the edits that are not empty
    uint64_t kept_undo_piece_count;        // what is left of the undo pieces without the records that could be redone
    uint64_t forgotten_record_count;
    uint64_t forgotten_undo_piece_count;
};

// Decides, without changing the document, whether the edits can be applied, and fills the table of
// inserted copies with the place each distinct `inserted` will have in the added store.
static bool document_plan_edits(const Document *document, const DocumentEdit *edits, uint64_t edit_count,
                                uint64_t undo_group, DocumentInsertedCopy *copies, uint64_t copy_slot_count,
                                EditPlan *plan) {
    uint64_t previous_end_offset = 0;
    uint64_t needed_piece_count = 0;
    uint64_t needed_undo_piece_count = 0;
    uint64_t added_size = document->added.size;
    for (uint64_t index = 0; index < edit_count; index += 1) {
        const DocumentEdit *edit = &edits[index];
        if (edit->offset < previous_end_offset || edit->offset > document->size ||
            edit->removed_size > document->size - edit->offset) {
            return false;
        }
        previous_end_offset = edit->offset + edit->removed_size;
        if (edit_is_empty(edit)) continue;
        plan->applied_edit_count += 1;
        RangePieceCounts counts = {};
        if (edit->removed_size > 0) counts = document_count_pieces(document, edit->offset, previous_end_offset);
        needed_piece_count += 2 - minimum<uint64_t>(counts.whole_count, 2);
        needed_undo_piece_count += 4 + counts.touched_count;
        if (edit->inserted.size == 0) continue;
        DocumentInsertedCopy *copy = inserted_copy_slot(copies, copy_slot_count, edit->inserted);
        if (copy->size != 0) continue;
        if (edit->inserted.size > DOCUMENT_ADDED_SIZE_LIMIT - added_size) return false;
        copy->data = edit->inserted.data;
        copy->size = edit->inserted.size;
        copy->added_offset = added_size;
        added_size += edit->inserted.size;
    }
    if (needed_piece_count > DOCUMENT_PIECE_LIMIT - document->piece_count) return false;

    const DocumentUndoRecord *records = document->undo_records.items;
    uint64_t kept_record_count = document->applied_undo_record_count;
    uint64_t kept_piece_count = kept_record_count < document->undo_records.count
                                    ? records[kept_record_count].first_undo_piece
                                    : document->undo_pieces.count;
    uint64_t forgotten_record_count = 0;
    uint64_t forgotten_piece_count = 0;
    if (kept_record_count + plan->applied_edit_count > DOCUMENT_UNDO_EDIT_LIMIT ||
        kept_piece_count + needed_undo_piece_count > DOCUMENT_UNDO_PIECE_LIMIT) {
        while (forgotten_record_count < kept_record_count &&
               (kept_record_count - forgotten_record_count > DOCUMENT_UNDO_EDIT_LIMIT / 2 ||
                kept_piece_count - forgotten_piece_count > DOCUMENT_UNDO_PIECE_LIMIT / 2)) {
            uint64_t group = records[forgotten_record_count].undo_group;
            uint64_t group_end = forgotten_record_count + 1;
            while (group_end < kept_record_count && records[group_end].undo_group == group) group_end += 1;
            if (group_end == kept_record_count && group == undo_group) break;
            forgotten_record_count = group_end;
            forgotten_piece_count = group_end < kept_record_count ? records[group_end].first_undo_piece : kept_piece_count;
        }
        if (kept_record_count - forgotten_record_count + plan->applied_edit_count > DOCUMENT_UNDO_EDIT_LIMIT ||
            kept_piece_count - forgotten_piece_count + needed_undo_piece_count > DOCUMENT_UNDO_PIECE_LIMIT) {
            return false;
        }
    }
    plan->kept_undo_piece_count = kept_piece_count;
    plan->forgotten_record_count = forgotten_record_count;
    plan->forgotten_undo_piece_count = forgotten_piece_count;
    return true;
}

static void document_forget_undo_records(Document *document, uint64_t record_count, uint64_t undo_piece_count) {
    array_remove(&document->undo_pieces, 0, undo_piece_count);
    array_remove(&document->undo_records, 0, record_count);
    for (uint64_t index = 0; index < document->undo_records.count; index += 1) {
        document->undo_records.items[index].first_undo_piece -= undo_piece_count;
    }
    document->applied_undo_record_count -= record_count;
    array_release_unused(&document->undo_pieces);
    array_release_unused(&document->undo_records);
}

// Applies one edit whose inserted bytes are already at `added_offset` of the added store.
static void document_apply_edit(Document *document, const DocumentEdit *edit, uint64_t added_offset,
                                uint64_t inserted_newline_count, uint64_t undo_group) {
    uint64_t start_offset = edit->offset;
    uint64_t end_offset = start_offset + edit->removed_size;
    uint64_t inserted_size = edit->inserted.size;
    uint64_t run_start_offset = start_offset;
    uint64_t run_end_offset = end_offset;
    uint64_t first_line = 0;
    uint64_t removed_newline_count = 0;
    uint64_t first_undo_piece = document->undo_pieces.count;
    uint64_t replaced_piece_count = 0;
    uint32_t replacing_piece_count = 0;

    Piece front_source = {};
    Piece back_source = {};
    uint64_t front_newline_count = 0;
    bool is_run_end_known = edit->removed_size == 0;
    bool is_run_one_piece = false;
    if (start_offset > 0) {
        PiecePosition position;
        piece_position_seek(document, start_offset - 1, &position);
        const Piece *piece = piece_position_piece(document, &position);
        uint64_t piece_end_offset = position.piece_offset + piece->size;
        uint64_t prefix_newline_count =
            piece_count_newlines_in_prefix(document, piece, start_offset - position.piece_offset);
        first_line = position.newline_count_before + prefix_newline_count;
        bool is_extended = inserted_size > 0 && piece->is_added && piece->store_offset + piece->size == added_offset;
        // The piece in front of the edit belongs to the replaced run when the edit cuts it or
        // extends it; otherwise it stays as it is.
        if (piece_end_offset > start_offset || is_extended) {
            run_start_offset = position.piece_offset;
            front_source = *piece;
            front_newline_count = prefix_newline_count;
            if (end_offset <= piece_end_offset) {
                run_end_offset = piece_end_offset;
                back_source = *piece;
                is_run_end_known = true;
                is_run_one_piece = true;
            }
        }
    }
    if (!is_run_end_known) {
        PiecePosition position;
        piece_position_seek(document, end_offset - 1, &position);
        const Piece *piece = piece_position_piece(document, &position);
        run_end_offset = position.piece_offset + piece->size;
        back_source = *piece;
    }

    Piece replacing[3] = {};
    uint64_t front_size = start_offset - run_start_offset;
    if (front_size > 0) {
        replacing[0] = front_source;
        replacing[0].size = front_size;
        replacing[0].newline_count = front_newline_count;
        replacing_piece_count = 1;
    }
    if (inserted_size > 0) {
        bool is_front_extended = replacing_piece_count == 1 && replacing[0].is_added &&
                                 replacing[0].store_offset + replacing[0].size == added_offset;
        if (is_front_extended) {
            replacing[0].size += inserted_size;
            replacing[0].newline_count += inserted_newline_count;
        } else {
            Piece *inserted = &replacing[replacing_piece_count];
            inserted->store_offset = added_offset & (UINT64_MAX >> 1);
            inserted->is_added = 1;
            inserted->size = inserted_size;
            inserted->newline_count = inserted_newline_count;
            replacing_piece_count += 1;
        }
    }
    uint64_t back_size = run_end_offset - end_offset;
    uint64_t back_newline_count = 0;
    if (back_size > 0) {
        uint64_t back_offset_in_piece = back_source.size - back_size;
        if (is_run_one_piece) {
            // The front of the same piece is counted already, and what an edit removes is mostly short.
            uint64_t removed_start_offset = back_source.store_offset + front_size;
            back_newline_count = back_source.newline_count - front_newline_count -
                                 store_count_newlines(piece_store(document, &back_source), removed_start_offset,
                                                      removed_start_offset + edit->removed_size);
        } else {
            back_newline_count =
                back_source.newline_count - piece_count_newlines_in_prefix(document, &back_source, back_offset_in_piece);
        }
        Piece *back = &replacing[replacing_piece_count];
        *back = back_source;
        back->store_offset = (back_source.store_offset + back_offset_in_piece) & (UINT64_MAX >> 1);
        back->size = back_size;
        back->newline_count = back_newline_count;
        replacing_piece_count += 1;
    }

    tree_replace_pieces(document, run_start_offset, run_end_offset, replacing, replacing_piece_count,
                        &document->undo_pieces);
    replaced_piece_count = document->undo_pieces.count - first_undo_piece;
    removed_newline_count =
        pieces_totals(document->undo_pieces.items + first_undo_piece, replaced_piece_count).newline_count -
        front_newline_count - back_newline_count;
    if (replacing_piece_count > 0) {
        Piece *recorded_pieces = array_append(&document->undo_pieces, replacing_piece_count);
        ASSERT(recorded_pieces != nullptr);
        memcpy(recorded_pieces, replacing, replacing_piece_count * sizeof(Piece));
    }

    DocumentUndoRecord *record = array_append(&document->undo_records);
    ASSERT(record != nullptr);
    record->offset = start_offset;
    record->removed_size = edit->removed_size;
    record->inserted_size = inserted_size;
    record->removed_newline_count = removed_newline_count;
    record->inserted_newline_count = inserted_newline_count;
    record->piece_run_offset = run_start_offset;
    record->first_undo_piece = first_undo_piece;
    record->replaced_piece_count = (uint32_t)replaced_piece_count;
    record->replacing_piece_count = replacing_piece_count;
    record->undo_group = undo_group;
    record->state_id_before = document->state_id;
    document->state_id = document->next_state_id;
    document->next_state_id += 1;
    record->state_id_after = document->state_id;
    document->applied_undo_record_count += 1;
    document_append_change(document, start_offset, edit->removed_size, inserted_size, first_line, removed_newline_count,
                           inserted_newline_count);
}

bool document_apply_edits(Document *document, const DocumentEdit *edits, uint64_t edit_count, uint64_t undo_group) {
    if (document->is_undo_unfinished || document->is_redo_unfinished) return false;
    if (edit_count > DOCUMENT_EDITS_PER_CALL_LIMIT) return false;
    if (edit_count == 0) return true;

    uint64_t copy_slot_count = 2;
    while (copy_slot_count < edit_count * 2) copy_slot_count *= 2;
    DocumentInsertedCopy *copies = array_append(&document->inserted_copies, copy_slot_count);
    ASSERT(copies != nullptr);

    EditPlan plan = {};
    bool is_applied = document_plan_edits(document, edits, edit_count, undo_group, copies, copy_slot_count, &plan);
    if (is_applied && plan.applied_edit_count > 0) {
        document->undo_records.count = document->applied_undo_record_count;
        document->undo_pieces.count = plan.kept_undo_piece_count;
        if (plan.forgotten_record_count > 0) {
            document_forget_undo_records(document, plan.forgotten_record_count, plan.forgotten_undo_piece_count);
        }
        for (uint64_t index = 0; index < edit_count; index += 1) {
            if (edits[index].inserted.size == 0) continue;
            DocumentInsertedCopy *copy = inserted_copy_slot(copies, copy_slot_count, edits[index].inserted);
            // Copies were given their places in this order, so the one whose place is the end of
            // the store has not been written yet.
            if (copy->added_offset == document->added.size)
                copy->newline_count = added_store_append(document, edits[index].inserted);
        }
        for (uint64_t index = edit_count; index > 0; index -= 1) {
            const DocumentEdit *edit = &edits[index - 1];
            if (edit_is_empty(edit)) continue;
            uint64_t added_offset = 0;
            uint64_t inserted_newline_count = 0;
            if (edit->inserted.size > 0) {
                const DocumentInsertedCopy *copy = inserted_copy_slot(copies, copy_slot_count, edit->inserted);
                added_offset = copy->added_offset;
                inserted_newline_count = copy->newline_count;
            }
            document_apply_edit(document, edit, added_offset, inserted_newline_count, undo_group);
        }
    }

    array_clear(&document->inserted_copies);
    if (copy_slot_count * sizeof(DocumentInsertedCopy) > DOCUMENT_INSERTED_COPY_KEPT_SIZE) {
        array_release_unused(&document->inserted_copies);
    }
    return is_applied;
}

// Puts the replaced pieces of a record back in place of its replacing pieces when `is_reverting`,
// and the replacing pieces in place of the replaced ones otherwise.
static void document_exchange_record_pieces(Document *document, const DocumentUndoRecord *record, bool is_reverting) {
    const Piece *replaced_pieces = document->undo_pieces.items + record->first_undo_piece;
    const Piece *replacing_pieces = replaced_pieces + record->replaced_piece_count;
    const Piece *old_pieces = is_reverting ? replacing_pieces : replaced_pieces;
    const Piece *new_pieces = is_reverting ? replaced_pieces : replacing_pieces;
    uint32_t old_piece_count = is_reverting ? record->replacing_piece_count : record->replaced_piece_count;
    uint32_t new_piece_count = is_reverting ? record->replaced_piece_count : record->replacing_piece_count;
    uint64_t run_end_offset = record->piece_run_offset + pieces_totals(old_pieces, old_piece_count).size;
    tree_replace_pieces(document, record->piece_run_offset, run_end_offset, new_pieces, new_piece_count, nullptr);
}

DocumentUndoResult document_undo(Document *document, uint64_t edit_limit, uint64_t *undo_group) {
    if (document->is_redo_unfinished || document->applied_undo_record_count == 0) return DocumentUndoResult::NothingToDo;
    const DocumentUndoRecord *records = document->undo_records.items;
    uint64_t group = records[document->applied_undo_record_count - 1].undo_group;
    if (undo_group != nullptr) *undo_group = group;
    uint64_t remaining_edit_count = maximum<uint64_t>(edit_limit, 1);
    bool is_group_left = true;
    while (remaining_edit_count > 0 && is_group_left) {
        const DocumentUndoRecord *record = &records[document->applied_undo_record_count - 1];
        uint64_t first_line = document_line_at_offset(document, record->offset);
        document_exchange_record_pieces(document, record, true);
        document->state_id = record->state_id_before;
        document->applied_undo_record_count -= 1;
        document_append_change(document, record->offset, record->inserted_size, record->removed_size, first_line,
                               record->inserted_newline_count, record->removed_newline_count);
        remaining_edit_count -= 1;
        is_group_left =
            document->applied_undo_record_count > 0 && records[document->applied_undo_record_count - 1].undo_group == group;
    }
    document->is_undo_unfinished = is_group_left;
    return is_group_left ? DocumentUndoResult::Unfinished : DocumentUndoResult::Finished;
}

DocumentUndoResult document_redo(Document *document, uint64_t edit_limit, uint64_t *undo_group) {
    if (document->is_undo_unfinished || document->applied_undo_record_count == document->undo_records.count) {
        return DocumentUndoResult::NothingToDo;
    }
    const DocumentUndoRecord *records = document->undo_records.items;
    uint64_t group = records[document->applied_undo_record_count].undo_group;
    if (undo_group != nullptr) *undo_group = group;
    uint64_t remaining_edit_count = maximum<uint64_t>(edit_limit, 1);
    bool is_group_left = true;
    while (remaining_edit_count > 0 && is_group_left) {
        const DocumentUndoRecord *record = &records[document->applied_undo_record_count];
        uint64_t first_line = document_line_at_offset(document, record->offset);
        document_exchange_record_pieces(document, record, false);
        document->state_id = record->state_id_after;
        document->applied_undo_record_count += 1;
        document_append_change(document, record->offset, record->removed_size, record->inserted_size, first_line,
                               record->removed_newline_count, record->inserted_newline_count);
        remaining_edit_count -= 1;
        is_group_left = document->applied_undo_record_count < document->undo_records.count &&
                        records[document->applied_undo_record_count].undo_group == group;
    }
    document->is_redo_unfinished = is_group_left;
    return is_group_left ? DocumentUndoResult::Unfinished : DocumentUndoResult::Finished;
}

void document_discard_redo(Document *document) {
    if (document->is_undo_unfinished || document->is_redo_unfinished) return;
    uint64_t kept_record_count = document->applied_undo_record_count;
    if (kept_record_count == document->undo_records.count) return;
    document->undo_pieces.count = document->undo_records.items[kept_record_count].first_undo_piece;
    document->undo_records.count = kept_record_count;
}

bool document_changes_since(const Document *document, uint64_t after_change_sequence, const DocumentChange **changes,
                            uint64_t *change_count) {
    *changes = nullptr;
    *change_count = 0;
    if (after_change_sequence < document->first_change_sequence || after_change_sequence > document->change_sequence)
        return false;
    uint64_t wanted_count = document->change_sequence - after_change_sequence;
    if (wanted_count > document->changes.count) return false;
    *changes = document->changes.items + (document->changes.count - wanted_count);
    *change_count = wanted_count;
    return true;
}

bool document_snapshot_create(DocumentSnapshot *snapshot, const Document *document, Arena *arena) {
    *snapshot = {};
    Piece *pieces = nullptr;
    if (document->piece_count > 0) {
        pieces = arena_allocate_array<Piece>(arena, document->piece_count);
        if (pieces == nullptr) return false;
        PiecePosition position;
        piece_position_seek(document, 0, &position);
        uint64_t copied_count = 0;
        do {
            const PieceLeaf *leaf = tree_leaf(document, position.nodes[document->tree_height]);
            ASSERT(leaf->piece_count <= document->piece_count - copied_count);
            memcpy(pieces + copied_count, leaf->pieces, leaf->piece_count * sizeof(Piece));
            copied_count += leaf->piece_count;
        } while (tree_position_next_leaf(document, &position));
        ASSERT(copied_count == document->piece_count);
    }
    snapshot->pieces = pieces;
    snapshot->piece_count = document->piece_count;
    snapshot->original_data = document->original.data;
    snapshot->added_data = document->added.data;
    snapshot->size = document->size;
    snapshot->newline_count = document->newline_count;
    snapshot->change_sequence = document->change_sequence;
    snapshot->state_id = document->state_id;
    return true;
}
