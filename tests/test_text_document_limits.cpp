#include "test_text_document_checks.h"

// One byte inserted and removed again at the same offset, a million times: the tree must not grow,
// the history forgets its oldest groups twice over, and the change log drops its oldest half.
static void test_alternating_insert_and_remove() {
    uint64_t random_state = 15;
    uint64_t original_size = 100000;
    Array<uint8_t> original = array_create<uint8_t>(original_size);
    fill_random_text(array_append(&original, original_size), original_size, TextKind::Mixed, &random_state);
    String original_text = {original.items, original.count};
    Document document;
    CHECK(document_create(&document, original_text, 0, nullptr));

    uint64_t pair_count = 1000000;
    uint64_t offset = original_size / 2;
    uint64_t piece_count_maximum = 0;
    uint64_t record_count_maximum = 0;
    uint64_t forgetting_count = 0;
    uint64_t failure_count = 0;
    uint8_t byte = 'A';
    for (uint64_t pair = 0; pair < pair_count; pair += 1) {
        if (pair == pair_count / 2) {
            // The second half works behind a piece of the added store, which an insertion extends.
            DocumentEdit typed = {offset, 0, string_literal("typed")};
            if (!document_apply_edits(&document, &typed, 1, UINT64_MAX)) failure_count += 1;
            offset += 5;
        }
        byte = (uint8_t)('A' + pair % 26);
        uint64_t record_count_before = document.undo_records.count;
        DocumentEdit insertion = {offset, 0, {&byte, 1}};
        if (!document_apply_edits(&document, &insertion, 1, pair)) failure_count += 1;
        if (document.size != original_size + 1 + (pair >= pair_count / 2 ? 5 : 0)) failure_count += 1;
        DocumentEdit removal = {offset, 1, {}};
        if (!document_apply_edits(&document, &removal, 1, pair)) failure_count += 1;
        if (document.undo_records.count < record_count_before) {
            forgetting_count += 1;
            if (document.undo_records.count > DOCUMENT_UNDO_EDIT_LIMIT / 2 + 2) failure_count += 1;
        }
        piece_count_maximum = maximum(piece_count_maximum, document.piece_count);
        record_count_maximum = maximum(record_count_maximum, document.undo_records.count);
        if (pair % 100000 == 99999) {
            check_tree(&document, true);
            check_stores_and_history(&document);
        }
        if (pair == pair_count / 2 - 1) check_content(&document, original_text);
    }
    CHECK(failure_count == 0);
    CHECK(piece_count_maximum <= 4 && document.tree_height == 0);
    CHECK(record_count_maximum <= DOCUMENT_UNDO_EDIT_LIMIT);
    CHECK(forgetting_count >= 2);
    CHECK(document.added.size == pair_count + 5);
    CHECK(document.change_sequence == 2 * pair_count + 1);
    // The log by the rule of the header: full, it loses its oldest half and takes the new change.
    uint64_t logged_count = 0;
    for (uint64_t sequence = 0; sequence < document.change_sequence; sequence += 1) {
        if (logged_count == DOCUMENT_CHANGE_LIMIT) logged_count -= DOCUMENT_CHANGE_LIMIT / 2;
        logged_count += 1;
    }
    CHECK(document.changes.count == logged_count);
    const DocumentChange *changes = nullptr;
    uint64_t change_count = 0;
    CHECK(!document_changes_since(&document, 0, &changes, &change_count));
    CHECK(!document_changes_since(&document, document.change_sequence - logged_count - 1, &changes, &change_count));
    CHECK(document_changes_since(&document, document.change_sequence - logged_count, &changes, &change_count) &&
          change_count == logged_count && changes[0].change_sequence == document.change_sequence - logged_count + 1);
    uint64_t mismatch_count = 0;
    for (uint64_t index = 0; index < change_count; index += 1) {
        // Insertions have odd sequences in the first half; the edit that typed five bytes shifts the second.
        const DocumentChange *change = &changes[index];
        bool is_insertion =
            change->change_sequence > pair_count + 1 ? change->change_sequence % 2 == 0 : change->change_sequence % 2 == 1;
        if (change->change_sequence != changes[0].change_sequence + index || change->offset != offset ||
            change->removed_size != (is_insertion ? 0u : 1u) || change->inserted_size != (is_insertion ? 1u : 0u)) {
            mismatch_count += 1;
        }
    }
    CHECK(mismatch_count == 0);

    // Whole groups were forgotten, so undoing all that is left ends between two pairs.
    undo_everything(&document, 1000);
    CHECK(document.size == original_size + 5);
    check_tree(&document, true);
    check_stores_and_history(&document);
    array_clear(&scratch.bytes);
    uint8_t *bytes = array_append(&scratch.bytes, document.size);
    document_read(&document, 0, bytes, document.size);
    CHECK(memcmp(bytes, original.items, original_size / 2) == 0 && memcmp(bytes + original_size / 2, "typed", 5) == 0 &&
          memcmp(bytes + original_size / 2 + 5, original.items + original_size / 2, original_size - original_size / 2) == 0);
    redo_everything(&document, UINT64_MAX);
    CHECK(document.size == original_size + 5 && document.applied_undo_record_count == document.undo_records.count);
    document_destroy(&document);
    array_destroy(&original);
}

// One call with as many edits as a call may have, checked against the one-pass oracle, with its
// changes checked one by one. `text` is replaced by the text after the edits.
static void edit_count_limit_apply(Document *document, Array<uint8_t> *text, Array<uint8_t> *text_after,
                                   const DocumentEdit *edits, uint64_t edit_count, uint64_t *random_state) {
    String text_before = {text->items, text->count};
    uint64_t change_sequence_before = document->change_sequence;
    uint64_t piece_count_before = document->piece_count;
    CHECK(document_apply_edits(document, edits, edit_count, change_sequence_before));
    text_apply_edits(text_before, edits, edit_count, text_after);
    uint64_t applied_count = edits_applied_count(edits, edit_count);
    CHECK(document->piece_count <= piece_count_before + 2 * applied_count);

    const DocumentChange *changes = nullptr;
    uint64_t change_count = 0;
    CHECK(document_changes_since(document, change_sequence_before, &changes, &change_count) &&
          change_count == applied_count);
    uint64_t mismatch_count = change_count == applied_count ? 0 : 1;
    uint64_t line = 0;
    uint64_t counted_offset = 0;
    uint64_t applied_index = 0;
    for (uint64_t index = 0; index < edit_count && mismatch_count == 0; index += 1) {
        const DocumentEdit *edit = &edits[index];
        if (edit_is_empty(edit)) continue;
        // Changes run from the last edit to the first, and the text in front of an edit is still
        // the text before the call when the edit is applied.
        const DocumentChange *change = &changes[applied_count - 1 - applied_index];
        line += count_newlines(text_before.data + counted_offset, edit->offset - counted_offset);
        counted_offset = edit->offset;
        applied_index += 1;
        if (change->change_sequence != change_sequence_before + applied_count + 1 - applied_index ||
            change->offset != edit->offset || change->removed_size != edit->removed_size ||
            change->inserted_size != edit->inserted.size || change->first_line != line ||
            change->removed_newline_count != count_newlines(text_before.data + edit->offset, edit->removed_size) ||
            change->inserted_newline_count != count_newlines(edit->inserted.data, edit->inserted.size)) {
            mismatch_count += 1;
        }
    }
    CHECK(mismatch_count == 0);

    swap_arrays(text, text_after);
    String text_now = {text->items, text->count};
    check_tree(document, true);
    check_stores_and_history(document);
    check_content(document, text_now);
    check_lines(document, text_now, 3000, random_state);
}

static void test_edit_count_limit() {
    uint64_t random_state = 16;
    uint64_t edit_count = DOCUMENT_EDITS_PER_CALL_LIMIT;
    Array<uint8_t> text = array_create<uint8_t>(16ull << 20);
    Array<uint8_t> text_after = array_create<uint8_t>(16ull << 20);
    Array<uint8_t> original = array_create<uint8_t>(16ull << 20);
    Array<uint8_t> inserted_bytes = array_create<uint8_t>(16ull << 20);
    Array<DocumentEdit> edits = array_create<DocumentEdit>(edit_count + 1);
    for (uint64_t line = 0; line < edit_count; line += 1) {
        uint64_t size = random_next(&random_state) % 30;
        fill_random_text(array_append(&text, size), size, TextKind::Letters, &random_state);
        if (line + 1 == edit_count) break;
        if (random_next(&random_state) % 3 == 0) *array_append(&text) = '\r';
        *array_append(&text) = '\n';
    }
    memcpy(array_append(&original, text.count), text.items, text.count);
    Document document;
    CHECK(document_create(&document, {original.items, original.count}, 0, nullptr));
    CHECK(document_line_count(&document) == edit_count);

    // The same three bytes in front of every line: one copy in the added store.
    array_append(&edits, edit_count);
    String shared = string_literal("// ");
    for (uint64_t line = 0; line < edit_count; line += 1)
        edits.items[line] = {document_line_range(&document, line).start_offset, 0, shared};
    edit_count_limit_apply(&document, &text, &text_after, edits.items, edit_count, &random_state);
    CHECK(document.added.size == shared.size);
    uint64_t piece_count_after_first_call = document.piece_count;

    // Typed on: the same byte behind the three of every line extends each of the 65536 pieces.
    for (uint64_t line = 0; line < edit_count; line += 1)
        edits.items[line] = {document_line_range(&document, line).start_offset + 3, 0, string_literal("!")};
    edit_count_limit_apply(&document, &text, &text_after, edits.items, edit_count, &random_state);
    CHECK(document.added.size == shared.size + 1 && document.piece_count == piece_count_after_first_call);

    // A different replacement at the end of every line, also of the line terminator.
    for (uint64_t line = 0; line < edit_count; line += 1) {
        LineRange range = document_line_range(&document, line);
        uint64_t size = random_next(&random_state) % 4;
        uint8_t *bytes = array_append(&inserted_bytes, size);
        fill_random_text(bytes, size, TextKind::Mixed, &random_state);
        uint64_t removed_size = random_next(&random_state) % (range.end_offset - range.content_end_offset + 1);
        edits.items[line] = {range.content_end_offset, removed_size, {bytes, size}};
    }
    edit_count_limit_apply(&document, &text, &text_after, edits.items, edit_count, &random_state);

    // Edits that touch each other: every byte of the first 65536 replaced on its own.
    for (uint64_t index = 0; index < edit_count; index += 1)
        edits.items[index] = {index, 1, index % 3 == 0 ? string_literal("\n") : shared};
    edit_count_limit_apply(&document, &text, &text_after, edits.items, edit_count, &random_state);

    uint64_t fingerprint = document_fingerprint(&document);
    array_append(&edits);
    for (uint64_t index = 0; index <= edit_count; index += 1) edits.items[index] = {index, 0, shared};
    CHECK(!document_apply_edits(&document, edits.items, edit_count + 1, 0));
    CHECK(document_fingerprint(&document) == fingerprint);

    // Four groups of 65536 edits, undone in steps.
    uint64_t group = 0;
    uint64_t call_count = 0;
    DocumentUndoResult result = DocumentUndoResult::Unfinished;
    while (result == DocumentUndoResult::Unfinished) {
        result = document_undo(&document, 5000, &group);
        call_count += 1;
        if (call_count == 3) check_tree(&document, true);
    }
    CHECK(result == DocumentUndoResult::Finished && call_count == (edit_count + 4999) / 5000);
    // The third call had edits that removed and inserted nothing, which were left out.
    CHECK(document.applied_undo_record_count < 3 * edit_count && document.applied_undo_record_count > 2 * edit_count);
    undo_everything(&document, 1, 30000);
    CHECK(document.applied_undo_record_count == 0 && document.piece_count == 1 && document.tree_height == 0);
    check_tree(&document, true);
    check_content(&document, {original.items, original.count});
    redo_everything(&document, 30000);
    check_tree(&document, true);
    check_content(&document, {text.items, text.count});
    check_lines(&document, {text.items, text.count}, 3000, &random_state);

    document_destroy(&document);
    array_destroy(&edits);
    array_destroy(&inserted_bytes);
    array_destroy(&original);
    array_destroy(&text_after);
    array_destroy(&text);
}

// More keystrokes at one place than the history holds edits: whole groups of 1024 are forgotten,
// exactly as many as leave the history half full, and the tree stays one leaf.
static void test_undo_edit_limit_typing() {
    uint64_t keystroke_count = DOCUMENT_UNDO_EDIT_LIMIT + DOCUMENT_UNDO_EDIT_LIMIT / 4;
    String original = string_literal("start\r\nend");
    uint64_t typing_offset = 5;
    Array<uint8_t> text = array_create<uint8_t>(keystroke_count + original.size);
    memcpy(array_append(&text, typing_offset), original.data, typing_offset);
    Document document;
    CHECK(document_create(&document, original, 0, nullptr));

    uint64_t forgotten_record_count = 0;
    uint64_t failure_count = 0;
    uint64_t piece_count_maximum = 0;
    for (uint64_t keystroke = 0; keystroke < keystroke_count; keystroke += 1) {
        uint8_t *byte = array_append(&text);
        *byte = keystroke % 80 == 79 ? (uint8_t)'\n' : (uint8_t)('a' + keystroke % 26);
        DocumentEdit edit = {typing_offset + keystroke, 0, {byte, 1}};
        uint64_t record_count_before = document.undo_records.count;
        if (!document_apply_edits(&document, &edit, 1, keystroke / 1024)) failure_count += 1;
        if (document.undo_records.count != record_count_before + 1) {
            forgotten_record_count += record_count_before + 1 - document.undo_records.count;
            if (record_count_before != DOCUMENT_UNDO_EDIT_LIMIT ||
                document.undo_records.count != DOCUMENT_UNDO_EDIT_LIMIT / 2 + 1)
                failure_count += 1;
        }
        piece_count_maximum = maximum(piece_count_maximum, document.piece_count);
    }
    CHECK(failure_count == 0);
    CHECK(piece_count_maximum == 3 && document.tree_height == 0);
    CHECK(forgotten_record_count == DOCUMENT_UNDO_EDIT_LIMIT / 2);
    CHECK(document.added.size == keystroke_count && document.undo_pieces.count == 2 * document.undo_records.count);
    memcpy(array_append(&text, original.size - typing_offset), original.data + typing_offset, original.size - typing_offset);
    uint64_t random_state = 18;
    check_tree(&document, true);
    check_stores_and_history(&document);
    check_content(&document, {text.items, text.count});
    check_lines(&document, {text.items, text.count}, 3000, &random_state);

    // Undo ends at the text after the keystrokes that were forgotten.
    undo_everything(&document, 10000);
    CHECK(document.size == original.size + forgotten_record_count);
    array_remove(&text, typing_offset + forgotten_record_count, keystroke_count - forgotten_record_count);
    check_tree(&document, true);
    check_content(&document, {text.items, text.count});
    document_destroy(&document);
    array_destroy(&text);
}

// The text of the forgetting test after `edit_count` of its single edits: edit number n replaces,
// around the byte that insertion n % caret_count put into the original, the 2 * (n / caret_count) + 3
// bytes that the edits before it at that caret wrote and one byte on either side.
static void widening_edits_apply(uint8_t *text, uint64_t caret_count, uint64_t stride, uint64_t first_edit,
                                 uint64_t edit_count) {
    for (uint64_t number = first_edit; number < first_edit + edit_count; number += 1) {
        uint64_t round = number / caret_count;
        uint64_t center = number % caret_count * stride + stride / 2;
        memset(text + center - round - 1, (uint8_t)('A' + round), 2 * round + 3);
    }
}

// A history that runs out of pieces long before it runs out of edits: every edit is its own undo
// group and costs six pieces, so the forgetting has to stop within six pieces of half the limit.
static void test_undo_piece_limit_forgetting() {
    constexpr uint64_t CARET_COUNT = DOCUMENT_EDITS_PER_CALL_LIMIT;
    constexpr uint64_t STRIDE = 64;
    uint64_t random_state = 23;
    uint64_t text_size = CARET_COUNT * STRIDE;
    Array<uint8_t> original = array_create<uint8_t>(text_size);
    Array<uint8_t> text = array_create<uint8_t>(text_size);
    Array<uint8_t> text_after_forgotten = array_create<uint8_t>(text_size);
    Array<DocumentEdit> edits = array_create<DocumentEdit>(CARET_COUNT);
    array_append(&original, text_size - CARET_COUNT);
    array_append(&text, text_size);
    array_append(&text_after_forgotten, text_size);
    array_append(&edits, CARET_COUNT);
    fill_random_text(original.items, original.count, TextKind::Mixed, &random_state);
    Document document;
    CHECK(document_create(&document, {original.items, original.count}, 0, nullptr));

    // One byte at every caret, which cuts the original into pieces of STRIDE - 1 bytes.
    for (uint64_t caret = 0; caret < CARET_COUNT; caret += 1) {
        uint64_t original_offset = caret * (STRIDE - 1) + STRIDE / 2;
        edits.items[caret] = {original_offset, 0, string_literal("+")};
        uint64_t previous_original_offset = caret == 0 ? 0 : original_offset - (STRIDE - 1);
        memcpy(text.items + previous_original_offset + caret, original.items + previous_original_offset,
               original_offset - previous_original_offset);
        text.items[original_offset + caret] = '+';
    }
    uint64_t last_original_offset = (CARET_COUNT - 1) * (STRIDE - 1) + STRIDE / 2;
    memcpy(text.items + last_original_offset + CARET_COUNT, original.items + last_original_offset,
           original.count - last_original_offset);
    CHECK(document_apply_edits(&document, edits.items, CARET_COUNT, UINT64_MAX));
    CHECK(document.piece_count == 2 * CARET_COUNT + 1 && document.undo_pieces.count == 4 * CARET_COUNT);
    check_content(&document, {text.items, text.count});
    memcpy(text_after_forgotten.items, text.items, text_size);

    uint8_t inserted[2 * 16 + 3];
    uint64_t single_edit_count = 0;
    uint64_t forgotten_record_count = 0;
    uint64_t failure_count = 0;
    while (forgotten_record_count == 0 && single_edit_count < 16 * CARET_COUNT) {
        uint64_t round = single_edit_count / CARET_COUNT;
        uint64_t center = single_edit_count % CARET_COUNT * STRIDE + STRIDE / 2;
        memset(inserted, (uint8_t)('A' + round), 2 * round + 3);
        DocumentEdit edit = {center - round - 1, 2 * round + 3, {inserted, 2 * round + 3}};
        uint64_t record_count_before = document.undo_records.count;
        uint64_t undo_piece_count_before = document.undo_pieces.count;
        if (!document_apply_edits(&document, &edit, 1, single_edit_count)) failure_count += 1;
        forgotten_record_count = record_count_before + 1 - document.undo_records.count;
        if (forgotten_record_count == 0 && document.undo_pieces.count != undo_piece_count_before + 6) failure_count += 1;
        single_edit_count += 1;
    }
    CHECK(failure_count == 0 && document.piece_count == 2 * CARET_COUNT + 1);
    widening_edits_apply(text.items, CARET_COUNT, STRIDE, 0, single_edit_count);
    check_content(&document, {text.items, text.count});

    // The call of all carets and some single edits are gone, for the pieces and not for the edits.
    CHECK(forgotten_record_count > CARET_COUNT && document.undo_records.count < DOCUMENT_UNDO_EDIT_LIMIT / 2);
    uint64_t kept_undo_piece_count = document.undo_pieces.count - 6;
    CHECK(kept_undo_piece_count <= DOCUMENT_UNDO_PIECE_LIMIT / 2 &&
          kept_undo_piece_count + 6 > DOCUMENT_UNDO_PIECE_LIMIT / 2);
    CHECK(document.undo_pieces.count == 6 * document.undo_records.count);
    check_tree(&document, true);
    check_stores_and_history(&document);

    widening_edits_apply(text_after_forgotten.items, CARET_COUNT, STRIDE, 0, forgotten_record_count - CARET_COUNT);
    undo_everything(&document, 100000);
    check_tree(&document, true);
    check_content(&document, {text_after_forgotten.items, text_after_forgotten.count});
    redo_everything(&document, UINT64_MAX);
    check_content(&document, {text.items, text.count});
    check_lines(&document, {text.items, text.count}, 3000, &random_state);

    document_destroy(&document);
    array_destroy(&edits);
    array_destroy(&text_after_forgotten);
    array_destroy(&text);
    array_destroy(&original);
}

// A group that fills the history cannot be forgotten for an edit of its own, so that edit is
// refused; an edit of another group forgets it whole.
static void test_undo_edit_limit_one_group() {
    String original = string_literal("one\ntwo\n");
    Document document;
    CHECK(document_create(&document, original, 0, nullptr));
    // The same byte replaced over and over: a record and two pieces of history each, and no piece more.
    uint64_t failure_count = 0;
    for (uint64_t index = 0; index < DOCUMENT_UNDO_EDIT_LIMIT; index += 1) {
        DocumentEdit replacement = {7, 1, index % 2 == 0 ? string_literal("\r") : string_literal("\n")};
        if (!document_apply_edits(&document, &replacement, 1, 5)) failure_count += 1;
    }
    CHECK(failure_count == 0);
    CHECK(document.undo_records.count == DOCUMENT_UNDO_EDIT_LIMIT &&
          document.undo_pieces.count == 2 * DOCUMENT_UNDO_EDIT_LIMIT + 1 && document.piece_count == 2);
    check_stores_and_history(&document);
    check_content(&document, original);

    uint64_t fingerprint = document_fingerprint(&document);
    DocumentEdit edit = {3, 0, string_literal("!")};
    CHECK(!document_apply_edits(&document, &edit, 1, 5));
    CHECK(document_fingerprint(&document) == fingerprint);
    // Undone edits no longer count: the new edit takes the place of one that could have been redone.
    uint64_t group = 0;
    CHECK(document_undo(&document, 1, &group) == DocumentUndoResult::Unfinished);
    CHECK(!document_apply_edits(&document, &edit, 1, 5));
    CHECK(document_redo(&document, 1, &group) == DocumentUndoResult::NothingToDo);
    undo_everything(&document, 100000);
    CHECK(document_redo(&document, DOCUMENT_UNDO_EDIT_LIMIT - 1, &group) == DocumentUndoResult::Unfinished && group == 5);
    CHECK(document.is_redo_unfinished && document.applied_undo_record_count == DOCUMENT_UNDO_EDIT_LIMIT - 1);
    CHECK(document_undo(&document, 1, &group) == DocumentUndoResult::NothingToDo);
    CHECK(document_redo(&document, 1, &group) == DocumentUndoResult::Finished);
    CHECK(document.state_id == document.undo_records.items[DOCUMENT_UNDO_EDIT_LIMIT - 1].state_id_after);

    CHECK(document_apply_edits(&document, &edit, 1, 6));
    CHECK(document.undo_records.count == 1 && document.applied_undo_record_count == 1 && document.undo_pieces.count == 4);
    check_tree(&document, true);
    check_stores_and_history(&document);
    check_content(&document, string_literal("one!\ntwo\n"));
    CHECK(document_undo(&document, 1, &group) == DocumentUndoResult::Finished && group == 6);
    CHECK(document_undo(&document, 1, &group) == DocumentUndoResult::NothingToDo);
    check_content(&document, original);
    document_destroy(&document);
}

// DOCUMENT_ADDED_SIZE_LIMIT is 4 GB of inserted text. The test does not insert that much: it moves
// the end of the added store, whose untouched pages read as zero, to just below the limit.
static void test_added_size_limit() {
    String original = string_literal("abc\n");
    Document document;
    CHECK(document_create(&document, original, 0, nullptr));
    DocumentEdit edit = {1, 0, string_literal("first\n")};
    CHECK(document_apply_edits(&document, &edit, 1, 0));

    uint64_t room_size = 3 * NEWLINE_BLOCK_SIZE + 100;
    uint64_t staged_size = DOCUMENT_ADDED_SIZE_LIMIT - room_size;
    uint64_t staged_block_count = staged_size / NEWLINE_BLOCK_SIZE + 1;
    uint64_t *counts =
        array_append(&document.added.newlines_before_block, staged_block_count - document.added.newlines_before_block.count);
    ASSERT(counts != nullptr);
    for (uint64_t block = 1; block < staged_block_count; block += 1) document.added.newlines_before_block.items[block] = 1;
    document.added.size = staged_size;
    // Nothing below reads the gap: it would become 4 GB of physical memory.

    Array<uint8_t> inserted = array_create<uint8_t>(room_size + 1);
    array_append(&inserted, room_size + 1);
    uint64_t random_state = 19;
    fill_random_text(inserted.items, room_size + 1, TextKind::Mixed, &random_state);
    uint64_t fingerprint = document_fingerprint_without_added_bytes(&document);
    DocumentEdit edits[3] = {{0, 0, {inserted.items, room_size + 1}}, {2, 1, {}}, {3, 0, {}}};
    CHECK(!document_apply_edits(&document, edits, 1, 1));
    // Two distinct texts that fit one by one but not together, in front of and behind a valid edit.
    edits[0].inserted = {inserted.items, room_size / 2 + 1};
    edits[2].inserted = {inserted.items + 1, room_size / 2 + 1};
    CHECK(!document_apply_edits(&document, edits, 3, 1));
    CHECK(document_fingerprint_without_added_bytes(&document) == fingerprint);
    // The same text twice is one copy.
    edits[2].inserted = edits[0].inserted;
    CHECK(document_apply_edits(&document, edits, 3, 1));
    CHECK(document.added.size == staged_size + room_size / 2 + 1);
    String rest = {inserted.items + 7, DOCUMENT_ADDED_SIZE_LIMIT - document.added.size};
    edit = {document.size, 0, rest};
    CHECK(document_apply_edits(&document, &edit, 1, 2));
    CHECK(document.added.size == DOCUMENT_ADDED_SIZE_LIMIT);
    CHECK(document.added.newlines_before_block.count == DOCUMENT_ADDED_SIZE_LIMIT / NEWLINE_BLOCK_SIZE);

    Array<uint8_t> text = array_create<uint8_t>(4 * room_size);
    memcpy(array_append(&text, 11), "afirst\nbc\n", 10);
    text.count = 10;
    bytes_replace(&text, 3, 0, edits[2].inserted.data, edits[2].inserted.size);
    bytes_replace(&text, 2, 1, nullptr, 0);
    bytes_replace(&text, 0, 0, edits[0].inserted.data, edits[0].inserted.size);
    bytes_replace(&text, text.count, 0, rest.data, rest.size);
    check_tree(&document, true);
    check_content(&document, {text.items, text.count});
    check_lines(&document, {text.items, text.count}, 3000, &random_state);

    fingerprint = document_fingerprint_without_added_bytes(&document);
    edit = {0, 0, string_literal("x")};
    CHECK(!document_apply_edits(&document, &edit, 1, 3));
    CHECK(document_fingerprint_without_added_bytes(&document) == fingerprint);
    // Removing, undo and redo need no room.
    edit = {0, 5, {}};
    CHECK(document_apply_edits(&document, &edit, 1, 3));
    bytes_replace(&text, 0, 5, nullptr, 0);
    check_content(&document, {text.items, text.count});
    undo_everything(&document, 2);
    check_content(&document, original);
    redo_everything(&document, 2);
    check_content(&document, {text.items, text.count});
    document_destroy(&document);
    array_destroy(&text);
    array_destroy(&inserted);
}

int32_t main() {
    check_scratch_create();
    uint64_t time_before = time_now_nanoseconds();
    test_alternating_insert_and_remove();
    report_duration("test_alternating_insert_and_remove", &time_before);
    test_edit_count_limit();
    report_duration("test_edit_count_limit", &time_before);
    test_undo_edit_limit_typing();
    report_duration("test_undo_edit_limit_typing", &time_before);
    test_undo_piece_limit_forgetting();
    report_duration("test_undo_piece_limit_forgetting", &time_before);
    test_undo_edit_limit_one_group();
    report_duration("test_undo_edit_limit_one_group", &time_before);
    test_added_size_limit();
    report_duration("test_added_size_limit", &time_before);
    check_scratch_destroy();
    return test_finish("text_document_limits");
}
