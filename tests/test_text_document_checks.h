#pragma once

#include <cstdio>

#include "base/memory.h"
#include "base/string.h"
#include "test.h"
#include "text/document.h"
#include "text/utf8.h"

// What the test executables of text/document.h share: the checks of a document against its
// invariants and against a text that is held flat, random text, and undo and redo of a whole history.

#ifdef NDEBUG
constexpr bool IS_OPTIMIZED_BUILD = true;
#else
constexpr bool IS_OPTIMIZED_BUILD = false;
#endif

constexpr uint32_t FILL_MINIMUM = PIECE_NODE_CAPACITY / 2;
constexpr uint64_t MODEL_TEXT_SIZE_LIMIT = 512ull << 20;
constexpr uint64_t CHECK_NODE_LIMIT = 1ull << 17;

static inline uint64_t count_newlines(const uint8_t *bytes, uint64_t size) {
    uint64_t count = 0;
    for (uint64_t offset = 0; offset < size; offset += 1) count += bytes[offset] == '\n' ? 1 : 0;
    return count;
}

static inline void bytes_replace(Array<uint8_t> *text, uint64_t offset, uint64_t removed_size, const uint8_t *inserted,
                                 uint64_t inserted_size) {
    array_remove(text, offset, removed_size);
    uint8_t *gap = array_insert(text, offset, inserted_size);
    ASSERT(gap != nullptr);
    if (inserted_size > 0) memcpy(gap, inserted, inserted_size);
}

// The text after `edits`, built in one pass over the text before them.
static inline void text_apply_edits(String text, const DocumentEdit *edits, uint64_t edit_count, Array<uint8_t> *result) {
    array_clear(result);
    uint64_t offset = 0;
    for (uint64_t index = 0; index < edit_count; index += 1) {
        const DocumentEdit *edit = &edits[index];
        if (edit->offset > offset)
            memcpy(array_append(result, edit->offset - offset), text.data + offset, edit->offset - offset);
        if (edit->inserted.size > 0)
            memcpy(array_append(result, edit->inserted.size), edit->inserted.data, edit->inserted.size);
        offset = edit->offset + edit->removed_size;
    }
    if (text.size > offset) memcpy(array_append(result, text.size - offset), text.data + offset, text.size - offset);
}

static inline bool edit_is_empty(const DocumentEdit *edit) {
    return edit->removed_size == 0 && edit->inserted.size == 0;
}

// The edits of a call that the document does not leave out.
static inline uint64_t edits_applied_count(const DocumentEdit *edits, uint64_t edit_count) {
    uint64_t count = 0;
    for (uint64_t index = 0; index < edit_count; index += 1) count += edit_is_empty(&edits[index]) ? 0 : 1;
    return count;
}

// Scratch that the checks share, created once in main.
struct CheckScratch {
    Array<uint32_t> nodes;
    Array<uint32_t> next_nodes;
    Array<uint64_t> node_sizes;
    Array<uint64_t> next_node_sizes;
    Array<uint64_t> node_newline_counts;
    Array<uint64_t> next_node_newline_counts;
    Array<uint8_t> leaf_marks;
    Array<uint8_t> branch_marks;
    Array<uint8_t> bytes;
    Array<uint64_t> line_starts;
    Array<uint8_t> mirror;
};

static CheckScratch scratch;

static inline void check_scratch_create() {
    scratch.nodes = array_create<uint32_t>(CHECK_NODE_LIMIT);
    scratch.next_nodes = array_create<uint32_t>(CHECK_NODE_LIMIT);
    scratch.node_sizes = array_create<uint64_t>(CHECK_NODE_LIMIT);
    scratch.next_node_sizes = array_create<uint64_t>(CHECK_NODE_LIMIT);
    scratch.node_newline_counts = array_create<uint64_t>(CHECK_NODE_LIMIT);
    scratch.next_node_newline_counts = array_create<uint64_t>(CHECK_NODE_LIMIT);
    scratch.leaf_marks = array_create<uint8_t>(CHECK_NODE_LIMIT);
    scratch.branch_marks = array_create<uint8_t>(CHECK_NODE_LIMIT);
    scratch.bytes = array_create<uint8_t>(MODEL_TEXT_SIZE_LIMIT);
    scratch.line_starts = array_create<uint64_t>(MODEL_TEXT_SIZE_LIMIT / 2);
    scratch.mirror = array_create<uint8_t>(MODEL_TEXT_SIZE_LIMIT);
}

static inline void check_scratch_destroy() {
    array_destroy(&scratch.nodes);
    array_destroy(&scratch.next_nodes);
    array_destroy(&scratch.node_sizes);
    array_destroy(&scratch.next_node_sizes);
    array_destroy(&scratch.node_newline_counts);
    array_destroy(&scratch.next_node_newline_counts);
    array_destroy(&scratch.leaf_marks);
    array_destroy(&scratch.branch_marks);
    array_destroy(&scratch.bytes);
    array_destroy(&scratch.line_starts);
    array_destroy(&scratch.mirror);
}

static uint64_t problem_count;

static inline void expect(bool condition, const char *problem) {
    if (condition) return;
    problem_count += 1;
    if (problem_count <= 5) fprintf(stderr, "  invariant broken: %s\n", problem);
}

template <typename T> static inline void swap_arrays(Array<T> *a, Array<T> *b) {
    Array<T> swapped = *a;
    *a = *b;
    *b = swapped;
}

// Walks the whole tree level by level: fills, totals against the parent's entries, the depth of
// every leaf, every piece against its store, the free lists, and that every node is either in the
// tree once or free.
static inline void check_tree(const Document *document, bool should_count_newlines) {
    problem_count = 0;
    expect(document->tree_height <= 8, "tree height");
    expect(document->leaves.count <= CHECK_NODE_LIMIT && document->branches.count <= CHECK_NODE_LIMIT, "node counts");
    expect(document->piece_count <= DOCUMENT_PIECE_LIMIT, "piece limit");
    if (problem_count > 0) {
        CHECK(problem_count == 0);
        return;
    }
    array_clear(&scratch.leaf_marks);
    array_clear(&scratch.branch_marks);
    uint8_t *leaf_marks = array_append(&scratch.leaf_marks, document->leaves.count);
    uint8_t *branch_marks = array_append(&scratch.branch_marks, document->branches.count);
    array_clear(&scratch.nodes);
    array_clear(&scratch.node_sizes);
    array_clear(&scratch.node_newline_counts);
    *array_append(&scratch.nodes) = document->root;
    *array_append(&scratch.node_sizes) = document->size;
    *array_append(&scratch.node_newline_counts) = document->newline_count;

    uint64_t live_branch_count = 0;
    for (uint32_t level = 0; level < document->tree_height && problem_count == 0; level += 1) {
        array_clear(&scratch.next_nodes);
        array_clear(&scratch.next_node_sizes);
        array_clear(&scratch.next_node_newline_counts);
        for (uint64_t index = 0; index < scratch.nodes.count && problem_count == 0; index += 1) {
            uint32_t node = scratch.nodes.items[index];
            expect(node < document->branches.count && branch_marks[node] == 0, "branch index");
            if (problem_count > 0) break;
            branch_marks[node] = 1;
            live_branch_count += 1;
            const PieceBranch *branch = &document->branches.items[node];
            expect(branch->child_count <= PIECE_NODE_CAPACITY, "branch above capacity");
            expect(branch->child_count >= (level == 0 ? (uint32_t)2 : FILL_MINIMUM), "branch below minimum fill");
            expect(branch->next_free_branch == INVALID_INDEX, "live branch on the free list");
            if (problem_count > 0) break;
            uint64_t size = 0;
            uint64_t newline_count = 0;
            for (uint32_t child = 0; child < branch->child_count; child += 1) {
                size += branch->child_sizes[child];
                newline_count += branch->child_newline_counts[child];
                expect(scratch.next_nodes.count < CHECK_NODE_LIMIT, "too many nodes");
                if (problem_count > 0) break;
                *array_append(&scratch.next_nodes) = branch->children[child];
                *array_append(&scratch.next_node_sizes) = branch->child_sizes[child];
                *array_append(&scratch.next_node_newline_counts) = branch->child_newline_counts[child];
            }
            expect(size == scratch.node_sizes.items[index], "branch size total");
            expect(newline_count == scratch.node_newline_counts.items[index], "branch newline total");
        }
        swap_arrays(&scratch.nodes, &scratch.next_nodes);
        swap_arrays(&scratch.node_sizes, &scratch.next_node_sizes);
        swap_arrays(&scratch.node_newline_counts, &scratch.next_node_newline_counts);
    }

    uint64_t piece_count = 0;
    uint64_t live_leaf_count = 0;
    uint64_t original_size = document->original.size;
    uint64_t added_size = document->added.size;
    for (uint64_t index = 0; index < scratch.nodes.count && problem_count == 0; index += 1) {
        uint32_t node = scratch.nodes.items[index];
        expect(node < document->leaves.count && leaf_marks[node] == 0, "leaf index");
        if (problem_count > 0) break;
        leaf_marks[node] = 1;
        live_leaf_count += 1;
        const PieceLeaf *leaf = &document->leaves.items[node];
        expect(leaf->piece_count <= PIECE_NODE_CAPACITY, "leaf above capacity");
        expect(leaf->piece_count >= FILL_MINIMUM || document->tree_height == 0, "leaf below minimum fill");
        expect(leaf->next_free_leaf == INVALID_INDEX, "live leaf on the free list");
        if (problem_count > 0) break;
        uint64_t size = 0;
        uint64_t newline_count = 0;
        // The unoptimized build checks every access through a pointer, which is most of what a
        // walk of a large tree costs it: the pieces of a leaf are copied once and judged together.
        Piece pieces[PIECE_NODE_CAPACITY];
        uint32_t leaf_piece_count = leaf->piece_count;
        memcpy(pieces, leaf->pieces, leaf_piece_count * sizeof(Piece));
        bool has_empty_piece = false;
        bool has_piece_outside_store = false;
        for (uint32_t piece_index = 0; piece_index < leaf_piece_count; piece_index += 1) {
            Piece piece = pieces[piece_index];
            uint64_t store_size = piece.is_added ? added_size : original_size;
            bool is_inside_store = piece.store_offset <= store_size && piece.size <= store_size - piece.store_offset;
            if (piece.size == 0) has_empty_piece = true;
            if (!is_inside_store) has_piece_outside_store = true;
            if (should_count_newlines && is_inside_store) {
                const uint8_t *store_data = piece.is_added ? document->added.data : document->original.data;
                expect(count_newlines(store_data + piece.store_offset, piece.size) == piece.newline_count,
                       "piece newline count");
            }
            size += piece.size;
            newline_count += piece.newline_count;
        }
        expect(!has_empty_piece, "empty piece");
        expect(!has_piece_outside_store, "piece outside its store");
        piece_count += leaf->piece_count;
        expect(size == scratch.node_sizes.items[index], "leaf size total");
        expect(newline_count == scratch.node_newline_counts.items[index], "leaf newline total");
    }
    expect(piece_count == document->piece_count, "piece count");

    uint64_t free_leaf_count = 0;
    for (uint32_t leaf = document->first_free_leaf; leaf != INVALID_INDEX && problem_count == 0;
         leaf = document->leaves.items[leaf].next_free_leaf) {
        expect(leaf < document->leaves.count && leaf_marks[leaf] == 0, "free leaf list");
        if (problem_count > 0) break;
        leaf_marks[leaf] = 2;
        free_leaf_count += 1;
    }
    expect(live_leaf_count + free_leaf_count == document->leaves.count, "leaf neither in the tree nor free");
    uint64_t free_branch_count = 0;
    for (uint32_t branch = document->first_free_branch; branch != INVALID_INDEX && problem_count == 0;
         branch = document->branches.items[branch].next_free_branch) {
        expect(branch < document->branches.count && branch_marks[branch] == 0, "free branch list");
        if (problem_count > 0) break;
        branch_marks[branch] = 2;
        free_branch_count += 1;
    }
    expect(live_branch_count + free_branch_count == document->branches.count, "branch neither in the tree nor free");
    CHECK(problem_count == 0);
}

// The newline tables of both stores against a scan, and the bookkeeping of the undo history and of
// the change log: O(stores + history), so the random tests call it at intervals.
static inline void check_stores_and_history(const Document *document) {
    problem_count = 0;
    const TextStore *stores[2] = {&document->original, &document->added};
    for (uint32_t store_index = 0; store_index < 2; store_index += 1) {
        const TextStore *store = stores[store_index];
        uint64_t block_count = store->size / NEWLINE_BLOCK_SIZE + (store->size % NEWLINE_BLOCK_SIZE != 0 ? 1 : 0);
        expect(store->newlines_before_block.count == block_count, "newline table size");
        if (problem_count > 0) break;
        uint64_t newline_count = 0;
        for (uint64_t block = 0; block < block_count; block += 1) {
            expect(store->newlines_before_block.items[block] == newline_count, "newline table entry");
            uint64_t block_offset = block * NEWLINE_BLOCK_SIZE;
            newline_count +=
                count_newlines(store->data + block_offset, minimum(NEWLINE_BLOCK_SIZE, store->size - block_offset));
        }
    }
    expect(document->added.size <= DOCUMENT_ADDED_SIZE_LIMIT, "added size limit");
    expect(document->applied_undo_record_count <= document->undo_records.count, "applied record count");
    expect(!(document->is_undo_unfinished && document->is_redo_unfinished), "undo and redo both unfinished");
    expect(document->state_id != 0 && document->state_id < document->next_state_id, "state id");
    expect(document->inserted_copies.count == 0, "inserted copies left behind");
    uint64_t undo_piece_count = 0;
    for (uint64_t index = 0; index < document->undo_records.count; index += 1) {
        const DocumentUndoRecord *record = &document->undo_records.items[index];
        expect(record->first_undo_piece == undo_piece_count, "undo pieces not contiguous");
        undo_piece_count += record->replaced_piece_count + record->replacing_piece_count;
        expect(record->state_id_before != 0 && record->state_id_after != 0, "state id of a record");
    }
    expect(undo_piece_count == document->undo_pieces.count, "undo piece count");
    expect(document->changes.count <= DOCUMENT_CHANGE_LIMIT, "change limit");
    for (uint64_t index = 0; index < document->changes.count; index += 1) {
        uint64_t expected_sequence = document->change_sequence - (document->changes.count - 1 - index);
        expect(document->changes.items[index].change_sequence == expected_sequence, "change sequence");
    }
    CHECK(problem_count == 0);
}

// Size, newline count and every byte, through document_read and through document_contiguous_bytes.
static inline void check_content(const Document *document, String text) {
    CHECK(document->size == text.size);
    CHECK(document->newline_count == count_newlines(text.data, text.size));
    CHECK(document_line_count(document) == document->newline_count + 1);
    if (document->size != text.size) return;
    array_clear(&scratch.bytes);
    uint8_t *bytes = array_append(&scratch.bytes, text.size + 1);
    bytes[text.size] = 0xA5;
    document_read(document, 0, bytes, text.size);
    CHECK(text.size == 0 || memcmp(bytes, text.data, text.size) == 0);
    CHECK(bytes[text.size] == 0xA5);

    bool is_contiguous_content_equal = true;
    uint64_t offset = 0;
    while (offset < text.size && is_contiguous_content_equal) {
        String run = document_contiguous_bytes(document, offset);
        if (run.size == 0 || run.size > text.size - offset || memcmp(run.data, text.data + offset, run.size) != 0) {
            is_contiguous_content_equal = false;
        }
        offset += run.size;
    }
    CHECK(is_contiguous_content_equal);
    CHECK(document_contiguous_bytes(document, text.size).size == 0);
}

static inline LineRange text_line_range(String text, const uint64_t *line_starts, uint64_t line_count, uint64_t line) {
    LineRange range = {line_starts[line], text.size, text.size};
    if (line + 1 < line_count) {
        range.end_offset = line_starts[line + 1];
        range.content_end_offset = range.end_offset - 1;
        if (range.content_end_offset > range.start_offset && text.data[range.content_end_offset - 1] == '\r') {
            range.content_end_offset -= 1;
        }
    }
    return range;
}

static inline uint64_t text_line_at_offset(const uint64_t *line_starts, uint64_t line_count, uint64_t offset) {
    uint64_t low = 0;
    uint64_t high = line_count - 1;
    while (low < high) {
        uint64_t middle = low + (high - low + 1) / 2;
        if (line_starts[middle] <= offset) {
            low = middle;
        } else {
            high = middle - 1;
        }
    }
    return low;
}

// Line ranges, offset-to-line answers and UTF-8 step starts against a scan of the text: all of
// them when there are at most `sample_count`, otherwise the first, the last and random ones.
static inline void check_lines(const Document *document, String text, uint64_t sample_count, uint64_t *random_state) {
    array_clear(&scratch.line_starts);
    *array_append(&scratch.line_starts) = 0;
    for (uint64_t offset = 0; offset < text.size; offset += 1) {
        if (text.data[offset] == '\n') *array_append(&scratch.line_starts) = offset + 1;
    }
    const uint64_t *line_starts = scratch.line_starts.items;
    uint64_t line_count = scratch.line_starts.count;
    CHECK(document_line_count(document) == line_count);
    if (document_line_count(document) != line_count || document->size != text.size) return;

    uint64_t mismatch_count = 0;
    uint64_t checked_line_count = minimum(line_count, sample_count);
    for (uint64_t index = 0; index < checked_line_count; index += 1) {
        uint64_t line = index;
        if (line_count > sample_count && index >= 2) line = random_next(random_state) % line_count;
        if (line_count > sample_count && index == 1) line = line_count - 1;
        LineRange expected = text_line_range(text, line_starts, line_count, line);
        LineRange range = document_line_range(document, line);
        if (range.start_offset != expected.start_offset || range.content_end_offset != expected.content_end_offset ||
            range.end_offset != expected.end_offset) {
            mismatch_count += 1;
        }
    }
    CHECK(mismatch_count == 0);

    uint64_t checked_offset_count = minimum(text.size + 1, sample_count);
    for (uint64_t index = 0; index < checked_offset_count; index += 1) {
        uint64_t offset = index;
        if (text.size + 1 > sample_count && index >= 2) offset = random_next(random_state) % (text.size + 1);
        if (text.size + 1 > sample_count && index == 1) offset = text.size;
        if (document_line_at_offset(document, offset) != text_line_at_offset(line_starts, line_count, offset))
            mismatch_count += 1;
        if (document_utf8_step_start(document, offset) != utf8_step_start(text, offset)) mismatch_count += 1;
    }
    CHECK(mismatch_count == 0);
}

static inline uint64_t hash_combine(uint64_t hash, const void *data, uint64_t size) {
    return hash_uint64(hash ^ hash_bytes((const uint8_t *)data, size));
}

// A hash of everything a document holds but the bytes of the added store.
static inline uint64_t document_fingerprint_without_added_bytes(const Document *document) {
    uint64_t hash = hash_bytes((const uint8_t *)document, sizeof(Document));
    hash = hash_combine(hash, document->leaves.items, document->leaves.count * sizeof(PieceLeaf));
    hash = hash_combine(hash, document->branches.items, document->branches.count * sizeof(PieceBranch));
    hash = hash_combine(hash, document->undo_records.items, document->undo_records.count * sizeof(DocumentUndoRecord));
    hash = hash_combine(hash, document->undo_pieces.items, document->undo_pieces.count * sizeof(Piece));
    hash = hash_combine(hash, document->changes.items, document->changes.count * sizeof(DocumentChange));
    hash = hash_combine(hash, document->added.newlines_before_block.items,
                        document->added.newlines_before_block.count * sizeof(uint64_t));
    return hash;
}

// A hash of everything a document holds, to show that a refused call changed nothing.
static inline uint64_t document_fingerprint(const Document *document) {
    return hash_combine(document_fingerprint_without_added_bytes(document), document->added.data, document->added.size);
}

enum struct TextKind : uint8_t {
    Mixed,          // letters, all three line terminator forms, multi-byte and invalid UTF-8
    LineTerminators,   // almost nothing but '\n' and '\r'
    Letters,
};

static inline void fill_random_text(uint8_t *bytes, uint64_t size, TextKind kind, uint64_t *random_state) {
    const uint8_t euro[] = {0xE2, 0x82, 0xAC};
    const uint8_t face[] = {0xF0, 0x9F, 0x98, 0x80};
    uint64_t offset = 0;
    while (offset < size) {
        uint64_t roll = random_next(random_state) % 100;
        uint8_t sequence[4] = {(uint8_t)('a' + roll % 26), 0, 0, 0};
        uint64_t sequence_size = 1;
        if (kind == TextKind::LineTerminators) {
            sequence[0] = (uint8_t)(roll < 55 ? '\n' : (roll < 95 ? '\r' : 'x'));
        } else if (kind == TextKind::Mixed) {
            if (roll < 12) {
                sequence[0] = '\n';
            } else if (roll < 20) {
                sequence[0] = '\r';
                sequence[1] = '\n';
                sequence_size = 2;
            } else if (roll < 25) {
                sequence[0] = '\r';
            } else if (roll < 29) {
                memcpy(sequence, euro, sizeof(euro));
                sequence_size = sizeof(euro);
            } else if (roll < 33) {
                memcpy(sequence, face, sizeof(face));
                sequence_size = sizeof(face);
            } else if (roll < 36) {
                sequence[0] = (uint8_t)(0x80 + random_next(random_state) % 0x80);
            }
        }
        // A sequence cut off by the end of the buffer leaves invalid UTF-8 or a lone '\r', on purpose.
        uint64_t copied_size = minimum(sequence_size, size - offset);
        memcpy(bytes + offset, sequence, copied_size);
        offset += copied_size;
    }
}

constexpr uint32_t SNAPSHOT_SLOT_COUNT = 4;

// A snapshot with a copy of the text the model held when it was taken.
struct SnapshotCheck {
    Arena arena;
    DocumentSnapshot snapshot;
    String text;
    uint64_t change_sequence;
    uint64_t state_id;
    bool is_used;
};

static inline void snapshot_check_take(SnapshotCheck *check, const Document *document, String text) {
    check->arena = arena_create(document->piece_count * sizeof(Piece) + text.size + (1 << 16));
    CHECK(document_snapshot_create(&check->snapshot, document, &check->arena));
    uint8_t *copy = arena_allocate(&check->arena, maximum<uint64_t>(text.size, 1), 1);
    ASSERT(copy != nullptr);
    if (text.size > 0) memcpy(copy, text.data, text.size);
    check->text = {copy, text.size};
    check->change_sequence = document->change_sequence;
    check->state_id = document->state_id;
    check->is_used = true;
}

static inline void snapshot_check_verify(const SnapshotCheck *check) {
    const DocumentSnapshot *snapshot = &check->snapshot;
    CHECK(snapshot->size == check->text.size);
    CHECK(snapshot->newline_count == count_newlines(check->text.data, check->text.size));
    CHECK(snapshot->change_sequence == check->change_sequence && snapshot->state_id == check->state_id);
    uint64_t offset = 0;
    bool is_equal = true;
    for (uint64_t piece_index = 0; piece_index < snapshot->piece_count && is_equal; piece_index += 1) {
        String bytes = document_snapshot_piece_bytes(snapshot, piece_index);
        is_equal = bytes.size > 0 && bytes.size <= check->text.size - offset &&
                   memcmp(bytes.data, check->text.data + offset, bytes.size) == 0;
        offset += bytes.size;
    }
    CHECK(is_equal && offset == check->text.size);
}

static inline void snapshot_check_release(SnapshotCheck *check) {
    if (!check->is_used) return;
    snapshot_check_verify(check);
    arena_destroy(&check->arena);
    *check = {};
}

// With a `check_interval` the tree is walked after every so many calls, which catches a tree that
// is broken between two steps.
static inline void undo_everything(Document *document, uint64_t edit_limit, uint64_t check_interval = 0) {
    uint64_t group = 0;
    for (uint64_t call = 1; document_undo(document, edit_limit, &group) != DocumentUndoResult::NothingToDo; call += 1) {
        if (check_interval > 0 && call % check_interval == 0) check_tree(document, false);
    }
}

static inline void redo_everything(Document *document, uint64_t edit_limit, uint64_t check_interval = 0) {
    uint64_t group = 0;
    for (uint64_t call = 1; document_redo(document, edit_limit, &group) != DocumentUndoResult::NothingToDo; call += 1) {
        if (check_interval > 0 && call % check_interval == 0) check_tree(document, false);
    }
}

// Prints how long a part of the suite took, so that the slow ones are seen.
static inline void report_duration(const char *name, uint64_t *time_before) {
    uint64_t time_now = time_now_nanoseconds();
    printf("%8.2f s  %s\n", (double)(time_now - *time_before) / 1e9, name);
    *time_before = time_now;
}
