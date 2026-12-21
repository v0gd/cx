#include "test_text_document_checks.h"

// A second oracle for the test that makes a million scattered edits: the text in chunks, so that
// an edit moves some KB instead of the whole text.
constexpr uint64_t CHUNK_CAPACITY = 1 << 16;
constexpr uint64_t CHUNK_LIMIT = 1 << 10;

struct ChunkedText {
    Array<uint8_t> bytes;          // chunk c holds bytes [c * CHUNK_CAPACITY, c * CHUNK_CAPACITY + chunk_sizes.items[c])
    Array<uint64_t> chunk_sizes;
    Array<uint32_t> chunk_order;   // the chunks in the order of the text
    uint64_t size;
};

static void chunked_text_insert(ChunkedText *text, uint64_t offset, String inserted) {
    uint64_t inserted_size = 0;
    while (inserted_size < inserted.size) {
        uint64_t position = 0;
        uint64_t offset_in_chunk = offset + inserted_size;
        while (position + 1 < text->chunk_order.count &&
               offset_in_chunk > text->chunk_sizes.items[text->chunk_order.items[position]]) {
            offset_in_chunk -= text->chunk_sizes.items[text->chunk_order.items[position]];
            position += 1;
        }
        uint32_t chunk = text->chunk_order.items[position];
        if (text->chunk_sizes.items[chunk] == CHUNK_CAPACITY) {
            uint32_t new_chunk = (uint32_t)text->chunk_sizes.count;
            uint64_t half_size = CHUNK_CAPACITY / 2;
            uint8_t *new_bytes = array_append(&text->bytes, CHUNK_CAPACITY);
            ASSERT(new_bytes != nullptr);
            memcpy(new_bytes, text->bytes.items + chunk * CHUNK_CAPACITY + half_size, half_size);
            *array_append(&text->chunk_sizes) = half_size;
            text->chunk_sizes.items[chunk] = half_size;
            *array_insert(&text->chunk_order, position + 1) = new_chunk;
            if (offset_in_chunk > half_size) {
                chunk = new_chunk;
                offset_in_chunk -= half_size;
            }
        }
        uint64_t chunk_size = text->chunk_sizes.items[chunk];
        uint64_t run_size = minimum(CHUNK_CAPACITY - chunk_size, inserted.size - inserted_size);
        uint8_t *chunk_bytes = text->bytes.items + chunk * CHUNK_CAPACITY;
        memmove(chunk_bytes + offset_in_chunk + run_size, chunk_bytes + offset_in_chunk, chunk_size - offset_in_chunk);
        memcpy(chunk_bytes + offset_in_chunk, inserted.data + inserted_size, run_size);
        text->chunk_sizes.items[chunk] += run_size;
        text->size += run_size;
        inserted_size += run_size;
    }
}

static void chunked_text_remove(ChunkedText *text, uint64_t offset, uint64_t size) {
    uint64_t position = 0;
    uint64_t offset_in_chunk = offset;
    while (size > 0) {
        uint32_t chunk = text->chunk_order.items[position];
        uint64_t chunk_size = text->chunk_sizes.items[chunk];
        if (offset_in_chunk < chunk_size) {
            uint64_t run_size = minimum(size, chunk_size - offset_in_chunk);
            uint8_t *chunk_bytes = text->bytes.items + chunk * CHUNK_CAPACITY;
            memmove(chunk_bytes + offset_in_chunk, chunk_bytes + offset_in_chunk + run_size,
                    chunk_size - offset_in_chunk - run_size);
            text->chunk_sizes.items[chunk] -= run_size;
            text->size -= run_size;
            size -= run_size;
            offset_in_chunk = 0;
        } else {
            offset_in_chunk -= chunk_size;
        }
        position += 1;
    }
}

static void chunked_text_create(ChunkedText *text, String initial) {
    *text = {};
    text->bytes = array_create<uint8_t>(CHUNK_LIMIT * CHUNK_CAPACITY);
    text->chunk_sizes = array_create<uint64_t>(CHUNK_LIMIT);
    text->chunk_order = array_create<uint32_t>(CHUNK_LIMIT);
    // Half full chunks, and one also for an empty text.
    uint64_t offset = 0;
    do {
        uint64_t chunk_size = minimum(CHUNK_CAPACITY / 2, initial.size - offset);
        uint8_t *chunk_bytes = array_append(&text->bytes, CHUNK_CAPACITY);
        ASSERT(chunk_bytes != nullptr);
        if (chunk_size > 0) memcpy(chunk_bytes, initial.data + offset, chunk_size);
        *array_append(&text->chunk_order) = (uint32_t)text->chunk_sizes.count;
        *array_append(&text->chunk_sizes) = chunk_size;
        offset += chunk_size;
    } while (offset < initial.size);
    text->size = initial.size;
}

static void chunked_text_destroy(ChunkedText *text) {
    array_destroy(&text->bytes);
    array_destroy(&text->chunk_sizes);
    array_destroy(&text->chunk_order);
}

static String chunked_text_flatten(const ChunkedText *text, Array<uint8_t> *result) {
    array_clear(result);
    for (uint64_t position = 0; position < text->chunk_order.count; position += 1) {
        uint32_t chunk = text->chunk_order.items[position];
        uint64_t chunk_size = text->chunk_sizes.items[chunk];
        if (chunk_size > 0) memcpy(array_append(result, chunk_size), text->bytes.items + chunk * CHUNK_CAPACITY, chunk_size);
    }
    return {result->items, result->count};
}

// An edit as the scattered test replays it onto a fresh ChunkedText.
struct ScatteredEdit {
    uint64_t offset;
    uint64_t removed_size;
    String inserted;
    uint64_t undo_group;
};

struct ScatteredTest {
    Document document;
    ChunkedText model;
    Array<ScatteredEdit> log;
    Array<uint8_t> inserted_bytes;
    Array<uint8_t> flat_text;
    // The pieces each edit of the log put into the undo history.
    Array<uint32_t> undo_piece_counts;
    uint64_t random_state;
    uint64_t forgotten_record_count;
    bool is_single_group;
};

// Applies one edit to the document and, when the document takes it, to the model and the log.
static bool scattered_test_edit(ScatteredTest *test, uint64_t offset, uint64_t removed_size, String inserted,
                                uint64_t undo_group) {
    DocumentEdit edit = {offset, removed_size, inserted};
    uint64_t record_count_before = test->document.undo_records.count;
    if (!document_apply_edits(&test->document, &edit, 1, undo_group)) return false;
    test->forgotten_record_count += record_count_before + 1 - test->document.undo_records.count;
    const DocumentUndoRecord *record = &test->document.undo_records.items[test->document.undo_records.count - 1];
    *array_append(&test->undo_piece_counts) = record->replaced_piece_count + record->replacing_piece_count;
    chunked_text_remove(&test->model, offset, removed_size);
    chunked_text_insert(&test->model, offset, inserted);
    *array_append(&test->log) = {offset, removed_size, inserted, undo_group};
    return true;
}

static bool scattered_test_insert_byte(ScatteredTest *test, uint64_t undo_group) {
    uint8_t *byte = array_append(&test->inserted_bytes);
    *byte =
        random_next(&test->random_state) % 10 == 0 ? (uint8_t)'\n' : (uint8_t)('a' + random_next(&test->random_state) % 26);
    return scattered_test_edit(test, random_next(&test->random_state) % (test->document.size + 1), 0, {byte, 1}, undo_group);
}

static uint64_t scattered_test_group(const ScatteredTest *test) {
    return test->is_single_group ? 1 : test->log.count / 64;
}

// One byte between two bytes of one piece: three pieces where one was, and four pieces of history.
static bool scattered_test_insert_inside_piece(ScatteredTest *test) {
    uint64_t offset = 1 + random_next(&test->random_state) % (test->document.size - 1);
    while (document_contiguous_bytes(&test->document, offset - 1).size < 2)
        offset = 1 + random_next(&test->random_state) % (test->document.size - 1);
    uint8_t *byte = array_append(&test->inserted_bytes);
    *byte = '|';
    return scattered_test_edit(test, offset, 0, {byte, 1}, scattered_test_group(test));
}

// One byte in front of everything: one more piece, and one piece of history.
static bool scattered_test_insert_at_start(ScatteredTest *test) {
    uint8_t *byte = array_append(&test->inserted_bytes);
    *byte = '^';
    return scattered_test_edit(test, 0, 0, {byte, 1}, scattered_test_group(test));
}

// The offset of the first piece of at least `size` bytes that is followed by one of at least
// `next_size` bytes; the sizes of both are returned.
static uint64_t document_find_pieces(const Document *document, uint64_t size, uint64_t next_size, uint64_t *found_size,
                                     uint64_t *found_next_size) {
    uint64_t offset = 0;
    String piece = document_contiguous_bytes(document, 0);
    while (piece.size > 0) {
        String next_piece = document_contiguous_bytes(document, offset + piece.size);
        if (piece.size >= size && next_piece.size >= next_size) {
            *found_size = piece.size;
            *found_next_size = next_piece.size;
            return offset;
        }
        offset += piece.size;
        piece = next_piece;
    }
    return INVALID_OFFSET;
}

// At the piece limit an edit is judged by the pieces it is assumed to add: two, one when it removes
// one whole piece, none when it removes several. Ends with the document at exactly the limit.
static void scattered_test_check_piece_limit(ScatteredTest *test) {
    Document *document = &test->document;
    uint64_t size = 0;
    uint64_t next_size = 0;
    uint64_t offset = document_find_pieces(document, 3, 2, &size, &next_size);
    CHECK(offset != INVALID_OFFSET);
    uint64_t fingerprint = document_fingerprint(document);
    DocumentEdit refused_edits[5] = {{0, 0, string_literal("x")},
                                     {document->size, 0, string_literal("x")},
                                     {offset + 1, 1, {}},
                                     {offset + size - 1, 2, {}},
                                     {offset + 1, size, string_literal("x")}};
    for (uint32_t index = 0; index < 5; index += 1) CHECK(!document_apply_edits(document, &refused_edits[index], 1, 0));
    CHECK(!document_apply_edits(document, refused_edits, 2, 0));
    CHECK(document_fingerprint(document) == fingerprint);

    uint64_t piece_count_before = document->piece_count;
    CHECK(scattered_test_edit(test, offset, size + next_size, {}, scattered_test_group(test)));
    CHECK(document->piece_count == piece_count_before - 2);
    CHECK(scattered_test_insert_inside_piece(test));
    if (document->piece_count < DOCUMENT_PIECE_LIMIT) {
        offset = document_find_pieces(document, 1, 0, &size, &next_size);
        CHECK(scattered_test_edit(test, offset, size, {}, scattered_test_group(test)));
        CHECK(scattered_test_insert_inside_piece(test));
    }
    CHECK(document->piece_count == DOCUMENT_PIECE_LIMIT);

    offset = document_find_pieces(document, 1, 1, &size, &next_size);
    fingerprint = document_fingerprint(document);
    DocumentEdit one_piece_removal = {offset, size, {}};
    DocumentEdit empty_edit = {0, 0, {}};
    // An edit that is left out needs no piece.
    CHECK(!document_apply_edits(document, &one_piece_removal, 1, 0) && document_apply_edits(document, &empty_edit, 1, 0));
    CHECK(document_fingerprint(document) == fingerprint);
    // Two whole pieces replaced by one piece.
    uint8_t *byte = array_append(&test->inserted_bytes);
    *byte = '=';
    CHECK(scattered_test_edit(test, offset, size + next_size, {byte, 1}, scattered_test_group(test)));
    CHECK(document->piece_count == DOCUMENT_PIECE_LIMIT - 1);
}

static void scattered_test_check(ScatteredTest *test) {
    String text = chunked_text_flatten(&test->model, &test->flat_text);
    check_tree(&test->document, true);
    check_stores_and_history(&test->document);
    check_content(&test->document, text);
    check_lines(&test->document, text, 3000, &test->random_state);
}

// The seed is fixed, so the unoptimized build has the very trees of the optimized one at every step
// of an undo or a redo, and walking each of them took it a third of its run. It walks the tree
// after eight times as many calls; every walk is still made by the optimized build.
constexpr uint64_t TREE_CHECK_INTERVAL_FACTOR = IS_OPTIMIZED_BUILD ? 1 : 8;

// Single-byte insertions at random offsets until DOCUMENT_PIECE_LIMIT refuses, undo and redo of all
// of them, and then more history than DOCUMENT_UNDO_PIECE_LIMIT holds: with a group per 64 edits
// the oldest groups are forgotten, with one group for everything the edit is refused.
static void test_piece_limit(bool is_single_group) {
    ScatteredTest *test = (ScatteredTest *)memory_reserve(sizeof(ScatteredTest));
    test->random_state = 17;
    test->is_single_group = is_single_group;
    test->log = array_create<ScatteredEdit>(4ull << 20);
    test->undo_piece_counts = array_create<uint32_t>(4ull << 20);
    test->inserted_bytes = array_create<uint8_t>(16ull << 20);
    test->flat_text = array_create<uint8_t>(CHUNK_LIMIT * CHUNK_CAPACITY);
    // Large enough that most insertions cut a piece in two.
    uint64_t original_size = 4ull << 20;
    uint8_t *original_bytes = array_append(&test->inserted_bytes, original_size);
    fill_random_text(original_bytes, original_size, TextKind::Mixed, &test->random_state);
    String original = {original_bytes, original_size};
    Document *document = &test->document;
    CHECK(document_create(document, original, 0, nullptr));
    chunked_text_create(&test->model, original);

    // Single bytes never leave two pieces of several bytes side by side, which the checks at the limit need.
    for (uint64_t index = 1; index <= 16; index += 1) {
        uint8_t *bytes = array_append(&test->inserted_bytes, 2);
        memcpy(bytes, "ab", 2);
        CHECK(scattered_test_edit(test, index * (original_size / 20), 0, {bytes, 2}, scattered_test_group(test)));
    }
    while (scattered_test_insert_byte(test, scattered_test_group(test))) {}
    CHECK(document->piece_count <= DOCUMENT_PIECE_LIMIT && document->piece_count + 2 > DOCUMENT_PIECE_LIMIT);
    printf("piece limit: refused after %llu insertions at %llu pieces, tree height %u, %llu leaves, %llu branches, %llu "
           "undo pieces\n",
           (unsigned long long)test->log.count, (unsigned long long)document->piece_count, document->tree_height,
           (unsigned long long)document->leaves.count, (unsigned long long)document->branches.count,
           (unsigned long long)document->undo_pieces.count);
    scattered_test_check_piece_limit(test);
    uint64_t insertion_count = test->log.count;
    CHECK(test->forgotten_record_count == 0 && document->undo_records.count == insertion_count);
    scattered_test_check(test);

    SnapshotCheck snapshot_check = {};
    snapshot_check_take(&snapshot_check, document, {test->flat_text.items, test->flat_text.count});

    undo_everything(document, 1000, 50 * TREE_CHECK_INTERVAL_FACTOR);
    CHECK(document->piece_count == 1 && document->tree_height == 0 && document->applied_undo_record_count == 0);
    check_tree(document, true);
    check_content(document, original);
    redo_everything(document, 777, 50 * TREE_CHECK_INTERVAL_FACTOR);
    CHECK(document->applied_undo_record_count == insertion_count);
    scattered_test_check(test);
    snapshot_check_release(&snapshot_check);

    // Removing everything moves a million pieces into the history.
    uint64_t removal_group = is_single_group ? 1 : UINT64_MAX;
    uint64_t undo_piece_count_before = document->undo_pieces.count;
    uint64_t piece_count_before = document->piece_count;
    CHECK(scattered_test_edit(test, 0, document->size, {}, removal_group));
    CHECK(document->piece_count == 0 && document->tree_height == 0 &&
          document->undo_pieces.count == undo_piece_count_before + piece_count_before);
    check_tree(document, true);
    uint64_t large_size = 4ull << 20;
    uint8_t *large_bytes = array_append(&test->inserted_bytes, large_size);
    fill_random_text(large_bytes, large_size, TextKind::Mixed, &test->random_state);
    CHECK(scattered_test_edit(test, 0, 0, {large_bytes, large_size}, removal_group));

    // The history is judged by the pieces an edit is assumed to need: four more than it replaces.
    // An insertion inside a piece needs them all, one in front of everything needs one.
    while (document->undo_pieces.count + 64 <= DOCUMENT_UNDO_PIECE_LIMIT)
        CHECK(scattered_test_insert_byte(test, scattered_test_group(test)));
    uint64_t stepped_undo_piece_count = DOCUMENT_UNDO_PIECE_LIMIT - (is_single_group ? 7 : 8);
    while (document->undo_pieces.count < stepped_undo_piece_count) CHECK(scattered_test_insert_at_start(test));
    CHECK(document->undo_pieces.count == stepped_undo_piece_count);
    CHECK(scattered_test_insert_inside_piece(test));
    CHECK(test->forgotten_record_count == 0);
    // The pieces of the history run out, not its edits.
    CHECK(document->undo_records.count < DOCUMENT_UNDO_EDIT_LIMIT - 1000);
    if (is_single_group) {
        // Three pieces below the limit, and nothing can be forgotten for an edit of the one group.
        CHECK(document->undo_pieces.count == DOCUMENT_UNDO_PIECE_LIMIT - 3);
        uint64_t fingerprint = document_fingerprint(document);
        CHECK(!scattered_test_insert_inside_piece(test) && !scattered_test_insert_at_start(test));
        CHECK(document_fingerprint(document) == fingerprint && test->forgotten_record_count == 0);
        // An edit of another group makes room by forgetting the one group, which is the whole history.
        CHECK(scattered_test_insert_byte(test, 2));
        CHECK(document->undo_records.count == 1 && test->forgotten_record_count == test->log.count - 1);
    } else {
        // Four pieces below the limit an insertion still fits; the next edit forgets the oldest groups.
        CHECK(scattered_test_insert_inside_piece(test));
        CHECK(document->undo_pieces.count == DOCUMENT_UNDO_PIECE_LIMIT && test->forgotten_record_count == 0);
        CHECK(scattered_test_insert_at_start(test));
        CHECK(test->forgotten_record_count > 0);
        CHECK(document->undo_pieces.count <= DOCUMENT_UNDO_PIECE_LIMIT / 2 + 1 &&
              document->undo_records.count <= DOCUMENT_UNDO_EDIT_LIMIT / 2 + 1);
        const ScatteredEdit *log = test->log.items;
        CHECK(log[test->forgotten_record_count - 1].undo_group != log[test->forgotten_record_count].undo_group);
        // Forgetting stops as soon as the history is half full: one more group would have been too many.
        uint64_t kept_undo_piece_count = document->undo_pieces.count - 1;
        uint64_t last_forgotten_group = log[test->forgotten_record_count - 1].undo_group;
        uint64_t last_group_undo_piece_count = 0;
        for (uint64_t index = test->forgotten_record_count; index > 0 && log[index - 1].undo_group == last_forgotten_group;
             index -= 1) {
            last_group_undo_piece_count += test->undo_piece_counts.items[index - 1];
        }
        CHECK(kept_undo_piece_count + last_group_undo_piece_count > DOCUMENT_UNDO_PIECE_LIMIT / 2);
        for (uint64_t index = 0; index < 1000; index += 1)
            CHECK(scattered_test_insert_byte(test, scattered_test_group(test)));
    }
    scattered_test_check(test);

    // What is left of the history leads back to the text after the edits that were forgotten.
    ChunkedText replayed;
    chunked_text_create(&replayed, original);
    for (uint64_t index = 0; index < test->forgotten_record_count; index += 1) {
        chunked_text_remove(&replayed, test->log.items[index].offset, test->log.items[index].removed_size);
        chunked_text_insert(&replayed, test->log.items[index].offset, test->log.items[index].inserted);
    }
    undo_everything(document, 5000, 10 * TREE_CHECK_INTERVAL_FACTOR);
    check_tree(document, true);
    check_content(document, chunked_text_flatten(&replayed, &test->flat_text));
    chunked_text_destroy(&replayed);
    if (IS_OPTIMIZED_BUILD) {
        redo_everything(document, UINT64_MAX);
        scattered_test_check(test);
    }

    document_destroy(document);
    chunked_text_destroy(&test->model);
    array_destroy(&test->flat_text);
    array_destroy(&test->inserted_bytes);
    array_destroy(&test->log);
    array_destroy(&test->undo_piece_counts);
    memory_release((uint8_t *)test, sizeof(ScatteredTest));
}

int32_t main() {
    check_scratch_create();
    uint64_t time_before = time_now_nanoseconds();
    test_piece_limit(false);
    report_duration("test_piece_limit", &time_before);
    // Two million more edits take the unoptimized build most of a minute; the limit they reach is
    // refused by the same check as the others.
    if (IS_OPTIMIZED_BUILD) test_piece_limit(true);
    report_duration("test_piece_limit, one group", &time_before);
    check_scratch_destroy();
    return test_finish("text_document_piece_limit");
}
