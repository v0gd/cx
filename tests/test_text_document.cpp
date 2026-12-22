#include <atomic>
#include <cstdio>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>

#include "base/memory.h"
#include "base/string.h"
#include "test.h"
#include "test_text_document_checks.h"
#include "text/document.h"
#include "text/utf8.h"

constexpr uint64_t MODEL_RECORD_LIMIT = 4ull << 20;
constexpr uint64_t MODEL_BYTES_SIZE_LIMIT = 2ull << 30;

// The oracle: the whole text as one flat byte array, and an undo history that keeps the text of
// every edit. Lines are found by scanning.
struct ModelRecord {
    uint64_t offset;
    uint64_t removed_size;
    uint64_t inserted_size;
    uint64_t bytes_offset;   // in Model.record_bytes: the removed bytes, then the inserted bytes
    uint64_t undo_group;
};

// What the model expects the change log to report, with the inserted bytes so that the log can be
// replayed onto another text.
struct ModelChange {
    uint64_t offset;
    uint64_t removed_size;
    uint64_t inserted_size;
    uint64_t bytes_offset;   // of the inserted bytes in Model.change_bytes
};

struct Model {
    Array<uint8_t> text;
    Array<uint8_t> next_text;
    Array<ModelRecord> records;
    Array<uint8_t> record_bytes;
    uint64_t applied_record_count;
    bool is_undo_unfinished;
    bool is_redo_unfinished;
    // changes.items[index] is the change with sequence first_change_sequence + index + 1.
    Array<ModelChange> changes;
    Array<uint8_t> change_bytes;
    uint64_t first_change_sequence;
    // The state id the document had at each depth of the history, 0 while unknown.
    Array<uint64_t> state_ids;
};

static void model_create(Model *model, String text, uint64_t first_change_sequence) {
    *model = {};
    model->text = array_create<uint8_t>(MODEL_TEXT_SIZE_LIMIT);
    model->next_text = array_create<uint8_t>(MODEL_TEXT_SIZE_LIMIT);
    model->records = array_create<ModelRecord>(MODEL_RECORD_LIMIT);
    model->record_bytes = array_create<uint8_t>(MODEL_BYTES_SIZE_LIMIT);
    model->changes = array_create<ModelChange>(MODEL_RECORD_LIMIT * 2);
    model->change_bytes = array_create<uint8_t>(MODEL_BYTES_SIZE_LIMIT);
    model->state_ids = array_create<uint64_t>(MODEL_RECORD_LIMIT + 1);
    model->first_change_sequence = first_change_sequence;
    if (text.size > 0) memcpy(array_append(&model->text, text.size), text.data, text.size);
    array_append(&model->state_ids);
}

static void model_destroy(Model *model) {
    array_destroy(&model->text);
    array_destroy(&model->next_text);
    array_destroy(&model->records);
    array_destroy(&model->record_bytes);
    array_destroy(&model->changes);
    array_destroy(&model->change_bytes);
    array_destroy(&model->state_ids);
}

static void model_log_change(Model *model, uint64_t offset, uint64_t removed_size, const uint8_t *inserted,
                             uint64_t inserted_size) {
    ModelChange *change = array_append(&model->changes);
    ASSERT(change != nullptr);
    change->offset = offset;
    change->removed_size = removed_size;
    change->inserted_size = inserted_size;
    change->bytes_offset = model->change_bytes.count;
    uint8_t *bytes = array_append(&model->change_bytes, inserted_size);
    ASSERT(bytes != nullptr);
    if (inserted_size > 0) memcpy(bytes, inserted, inserted_size);
}

static bool model_accepts_edits(const Model *model, const DocumentEdit *edits, uint64_t edit_count) {
    if (model->is_undo_unfinished || model->is_redo_unfinished) return false;
    if (edit_count > DOCUMENT_EDITS_PER_CALL_LIMIT) return false;
    uint64_t previous_end_offset = 0;
    for (uint64_t index = 0; index < edit_count; index += 1) {
        if (edits[index].offset < previous_end_offset || edits[index].offset > model->text.count) return false;
        if (edits[index].removed_size > model->text.count - edits[index].offset) return false;
        previous_end_offset = edits[index].offset + edits[index].removed_size;
    }
    return true;
}

static void model_apply_edits(Model *model, const DocumentEdit *edits, uint64_t edit_count, uint64_t undo_group) {
    if (edits_applied_count(edits, edit_count) == 0) return;
    model->records.count = model->applied_record_count;
    model->record_bytes.count = model->records.count == 0 ? 0
                                                          : model->records.items[model->records.count - 1].bytes_offset +
                                                                model->records.items[model->records.count - 1].removed_size +
                                                                model->records.items[model->records.count - 1].inserted_size;
    model->state_ids.count = model->applied_record_count + 1;
    for (uint64_t index = edit_count; index > 0; index -= 1) {
        const DocumentEdit *edit = &edits[index - 1];
        if (edit_is_empty(edit)) continue;
        ModelRecord *record = array_append(&model->records);
        ASSERT(record != nullptr);
        record->offset = edit->offset;
        record->removed_size = edit->removed_size;
        record->inserted_size = edit->inserted.size;
        record->bytes_offset = model->record_bytes.count;
        record->undo_group = undo_group;
        uint8_t *bytes = array_append(&model->record_bytes, edit->removed_size + edit->inserted.size);
        ASSERT(bytes != nullptr);
        // The edits in front of this one are applied after it, so its offsets are still those of the text before the call.
        if (edit->removed_size > 0) memcpy(bytes, model->text.items + edit->offset, edit->removed_size);
        if (edit->inserted.size > 0) memcpy(bytes + edit->removed_size, edit->inserted.data, edit->inserted.size);
        model_log_change(model, edit->offset, edit->removed_size, edit->inserted.data, edit->inserted.size);
        model->applied_record_count += 1;
        ASSERT(array_append(&model->state_ids) != nullptr);
    }
    text_apply_edits({model->text.items, model->text.count}, edits, edit_count, &model->next_text);
    Array<uint8_t> text = model->text;
    model->text = model->next_text;
    model->next_text = text;
}

static DocumentUndoResult model_undo(Model *model, uint64_t edit_limit, uint64_t *undo_group) {
    if (model->is_redo_unfinished || model->applied_record_count == 0) return DocumentUndoResult::NothingToDo;
    uint64_t group = model->records.items[model->applied_record_count - 1].undo_group;
    *undo_group = group;
    bool is_group_left = true;
    for (uint64_t count = 0; count < edit_limit && is_group_left; count += 1) {
        const ModelRecord *record = &model->records.items[model->applied_record_count - 1];
        const uint8_t *removed = model->record_bytes.items + record->bytes_offset;
        bytes_replace(&model->text, record->offset, record->inserted_size, removed, record->removed_size);
        model_log_change(model, record->offset, record->inserted_size, removed, record->removed_size);
        model->applied_record_count -= 1;
        is_group_left =
            model->applied_record_count > 0 && model->records.items[model->applied_record_count - 1].undo_group == group;
    }
    model->is_undo_unfinished = is_group_left;
    return is_group_left ? DocumentUndoResult::Unfinished : DocumentUndoResult::Finished;
}

static DocumentUndoResult model_redo(Model *model, uint64_t edit_limit, uint64_t *undo_group) {
    if (model->is_undo_unfinished || model->applied_record_count == model->records.count)
        return DocumentUndoResult::NothingToDo;
    uint64_t group = model->records.items[model->applied_record_count].undo_group;
    *undo_group = group;
    bool is_group_left = true;
    for (uint64_t count = 0; count < edit_limit && is_group_left; count += 1) {
        const ModelRecord *record = &model->records.items[model->applied_record_count];
        const uint8_t *inserted = model->record_bytes.items + record->bytes_offset + record->removed_size;
        bytes_replace(&model->text, record->offset, record->removed_size, inserted, record->inserted_size);
        model_log_change(model, record->offset, record->removed_size, inserted, record->inserted_size);
        model->applied_record_count += 1;
        is_group_left = model->applied_record_count < model->records.count &&
                        model->records.items[model->applied_record_count].undo_group == group;
    }
    model->is_redo_unfinished = is_group_left;
    return is_group_left ? DocumentUndoResult::Unfinished : DocumentUndoResult::Finished;
}

// A second text that follows the document through its change log alone.
struct Mirror {
    Array<uint8_t> text;
    uint64_t change_sequence;
    // How many changes the log must still hold when it follows the rule of the header.
    uint64_t log_count;
    uint64_t logged_sequence;
    // The '\n' bytes in text[0, counted_offset), carried from change to change so that the first
    // line of every change is checked without a scan from the start.
    uint64_t counted_offset;
    uint64_t counted_newline_count;
};

static uint64_t mirror_count_newlines_before(Mirror *mirror, uint64_t offset) {
    if (offset >= mirror->counted_offset) {
        mirror->counted_newline_count +=
            count_newlines(mirror->text.items + mirror->counted_offset, offset - mirror->counted_offset);
    } else {
        mirror->counted_newline_count -= count_newlines(mirror->text.items + offset, mirror->counted_offset - offset);
    }
    mirror->counted_offset = offset;
    return mirror->counted_newline_count;
}

static void mirror_create(Mirror *mirror, String text, uint64_t change_sequence) {
    *mirror = {};
    mirror->text = array_create<uint8_t>(MODEL_TEXT_SIZE_LIMIT);
    if (text.size > 0) memcpy(array_append(&mirror->text, text.size), text.data, text.size);
    mirror->change_sequence = change_sequence;
    mirror->logged_sequence = change_sequence;
}

static void mirror_destroy(Mirror *mirror) {
    array_destroy(&mirror->text);
}

// Call after every operation on the document: tracks what the log has to hold.
static void mirror_count_changes(Mirror *mirror, const Document *document) {
    for (; mirror->logged_sequence < document->change_sequence; mirror->logged_sequence += 1) {
        if (mirror->log_count == DOCUMENT_CHANGE_LIMIT) mirror->log_count -= DOCUMENT_CHANGE_LIMIT / 2;
        mirror->log_count += 1;
    }
}

// Replays the changes the mirror has not seen. Each reported change is compared with what the
// model did, and its line values with a scan of the mirror, which is the document right before
// that change.
static void mirror_follow(Mirror *mirror, const Document *document, const Model *model) {
    mirror_count_changes(mirror, document);
    const DocumentChange *changes = nullptr;
    uint64_t change_count = 0;
    uint64_t missed_count = document->change_sequence - mirror->change_sequence;
    bool is_available = document_changes_since(document, mirror->change_sequence, &changes, &change_count);
    CHECK(is_available == (missed_count <= mirror->log_count));
    uint64_t mismatch_count = is_available ? 0 : 1;
    if (is_available) CHECK(change_count == missed_count);
    for (uint64_t index = 0; index < change_count && mismatch_count == 0; index += 1) {
        const DocumentChange *change = &changes[index];
        uint64_t sequence = mirror->change_sequence + index + 1;
        const ModelChange *expected = &model->changes.items[sequence - model->first_change_sequence - 1];
        if (change->change_sequence != sequence || change->offset != expected->offset ||
            change->removed_size != expected->removed_size || change->inserted_size != expected->inserted_size ||
            change->offset > mirror->text.count || change->removed_size > mirror->text.count - change->offset) {
            mismatch_count += 1;
            break;
        }
        const uint8_t *inserted = model->change_bytes.items + expected->bytes_offset;
        if (change->removed_newline_count != count_newlines(mirror->text.items + change->offset, change->removed_size))
            mismatch_count += 1;
        if (change->inserted_newline_count != count_newlines(inserted, change->inserted_size)) mismatch_count += 1;
        if (change->first_line != mirror_count_newlines_before(mirror, change->offset)) mismatch_count += 1;
        bytes_replace(&mirror->text, change->offset, change->removed_size, inserted, change->inserted_size);
    }
    if (is_available) {
        CHECK(mismatch_count == 0);
        CHECK(mirror->text.count == model->text.count);
        CHECK(mirror->text.count != model->text.count || mirror->text.count == 0 ||
              memcmp(mirror->text.items, model->text.items, mirror->text.count) == 0);
    }
    if (mismatch_count > 0) {
        mirror->counted_offset = 0;
        mirror->counted_newline_count = 0;
        array_clear(&mirror->text);
        if (model->text.count > 0)
            memcpy(array_append(&mirror->text, model->text.count), model->text.items, model->text.count);
    }
    mirror->change_sequence = document->change_sequence;

    CHECK(!document_changes_since(document, document->change_sequence + 1, &changes, &change_count));
    CHECK(document_changes_since(document, document->change_sequence, &changes, &change_count) && change_count == 0);
    if (document->first_change_sequence > 0) {
        CHECK(!document_changes_since(document, document->first_change_sequence - 1, &changes, &change_count));
    }
}

// Every state id the document has shown, with a hash of the content it stood for.
struct StateLog {
    HashIndex index;
    Array<uint64_t> state_ids;
    Array<uint64_t> content_hashes;
};

static void state_log_create(StateLog *log, uint64_t entry_limit) {
    log->index = hash_index_create(entry_limit);
    log->state_ids = array_create<uint64_t>(entry_limit);
    log->content_hashes = array_create<uint64_t>(entry_limit);
}

static void state_log_destroy(StateLog *log) {
    hash_index_destroy(&log->index);
    array_destroy(&log->state_ids);
    array_destroy(&log->content_hashes);
}

// Checks that a state id seen before stood for the same content. Returns true for a new state id.
static bool state_log_observe(StateLog *log, uint64_t state_id, String text) {
    uint64_t content_hash = hash_bytes(text.data, text.size);
    HashProbe probe;
    for (uint32_t value = hash_index_first(&log->index, state_id, &probe); value != INVALID_INDEX;
         value = hash_index_next(&log->index, state_id, &probe)) {
        if (log->state_ids.items[value] != state_id) continue;
        CHECK(log->content_hashes.items[value] == content_hash);
        return false;
    }
    if (log->state_ids.count == log->state_ids.capacity) return true;
    hash_index_insert(&log->index, state_id, (uint32_t)log->state_ids.count);
    *array_append(&log->state_ids) = state_id;
    *array_append(&log->content_hashes) = content_hash;
    return true;
}

// The bytes the added store must grow by: one copy per distinct data pointer and size.
static uint64_t edits_distinct_inserted_size(const DocumentEdit *edits, uint64_t edit_count) {
    uint64_t size = 0;
    for (uint64_t index = 0; index < edit_count; index += 1) {
        if (edits[index].inserted.size == 0) continue;
        bool is_repeated = false;
        for (uint64_t earlier = 0; earlier < index && !is_repeated; earlier += 1) {
            is_repeated = edits[earlier].inserted.data == edits[index].inserted.data &&
                          edits[earlier].inserted.size == edits[index].inserted.size;
        }
        if (!is_repeated) size += edits[index].inserted.size;
    }
    return size;
}

struct RandomTest {
    Document document;
    Model model;
    Mirror mirror;
    StateLog state_log;
    SnapshotCheck snapshots[SNAPSHOT_SLOT_COUNT];
    Array<uint8_t> original;
    Array<DocumentEdit> edits;
    Array<uint8_t> inserted_bytes; // the texts of the edits of one round
    uint64_t random_state;
    uint64_t undo_group;
    uint64_t round;
    TextKind text_kind;
    uint64_t size_limit;
    uint64_t full_check_interval;
    uint64_t edit_count_limit;
};

static String random_test_text(RandomTest *test, uint64_t size) {
    uint8_t *bytes = array_append(&test->inserted_bytes, size);
    ASSERT(bytes != nullptr);
    fill_random_text(bytes, size, test->text_kind, &test->random_state);
    return {bytes, size};
}

// Mostly small; sometimes more than a leaf of single bytes, sometimes more than a newline block.
static uint64_t random_size(uint64_t *random_state) {
    uint64_t roll = random_next(random_state) % 100;
    if (roll < 15) return 0;
    if (roll < 45) return 1;
    if (roll < 85) return 2 + random_next(random_state) % 30;
    if (roll < 96) return 32 + random_next(random_state) % 600;
    return NEWLINE_BLOCK_SIZE + 1 + random_next(random_state) % (3 * NEWLINE_BLOCK_SIZE);
}

static bool random_test_is_full_check(const RandomTest *test) {
    return test->full_check_interval <= 1 || test->round % test->full_check_interval == 0;
}

// Applies the edits to the document and, when the model says they are acceptable, to the model.
// A refused call must leave every byte of the document as it was.
static bool random_test_apply(RandomTest *test, const DocumentEdit *edits, uint64_t edit_count) {
    Document *document = &test->document;
    bool is_accepted = model_accepts_edits(&test->model, edits, edit_count);
    uint64_t fingerprint = is_accepted ? 0 : document_fingerprint(document);
    uint64_t expected_added_size = is_accepted ? edits_distinct_inserted_size(edits, edit_count) : 0;
    uint64_t piece_count_before = document->piece_count;
    uint64_t added_size_before = document->added.size;
    uint64_t change_sequence_before = document->change_sequence;
    uint64_t record_count_before = document->applied_undo_record_count;
    uint64_t applied_count = is_accepted ? edits_applied_count(edits, edit_count) : 0;
    if (is_accepted && applied_count == 0) fingerprint = document_fingerprint(document);

    bool is_applied = document_apply_edits(document, edits, edit_count, test->undo_group);
    CHECK(is_applied == is_accepted);
    if (!is_applied) {
        CHECK(document_fingerprint(document) == fingerprint);
        return false;
    }
    if (!is_accepted) return false;
    // A call that leaves every edit out changes nothing, the records that can be redone included.
    if (applied_count == 0) CHECK(document_fingerprint(document) == fingerprint);
    model_apply_edits(&test->model, edits, edit_count, test->undo_group);
    CHECK(document->added.size == added_size_before + expected_added_size);
    CHECK(document->piece_count <= piece_count_before + 2 * applied_count);
    CHECK(document->change_sequence == change_sequence_before + applied_count);
    if (applied_count > 0) {
        CHECK(document->undo_records.count == record_count_before + applied_count);
        CHECK(document->applied_undo_record_count == document->undo_records.count);
        if (test->full_check_interval <= 1) {
            CHECK(state_log_observe(&test->state_log, document->state_id, {test->model.text.items, test->model.text.count}));
        }
    }
    return true;
}

static void random_test_undo(RandomTest *test, bool is_redo, uint64_t edit_limit) {
    Document *document = &test->document;
    uint64_t expected_group = 0;
    uint64_t group = 0;
    DocumentUndoResult expected = is_redo ? model_redo(&test->model, edit_limit, &expected_group)
                                          : model_undo(&test->model, edit_limit, &expected_group);
    uint64_t fingerprint = expected == DocumentUndoResult::NothingToDo ? document_fingerprint(document) : 0;
    DocumentUndoResult result =
        is_redo ? document_redo(document, edit_limit, &group) : document_undo(document, edit_limit, &group);
    CHECK(result == expected);
    if (result != DocumentUndoResult::NothingToDo) CHECK(group == expected_group);
    if (expected == DocumentUndoResult::NothingToDo) CHECK(document_fingerprint(document) == fingerprint);
}

static uint64_t random_test_tree_height_maximum;
static uint64_t random_test_piece_count_maximum;
static uint64_t random_test_operation_count;

static void random_test_check(RandomTest *test) {
    const Document *document = &test->document;
    random_test_tree_height_maximum = maximum<uint64_t>(random_test_tree_height_maximum, document->tree_height);
    random_test_piece_count_maximum = maximum(random_test_piece_count_maximum, document->piece_count);
    random_test_operation_count += 1;
    Model *model = &test->model;
    String text = {model->text.items, model->text.count};
    mirror_count_changes(&test->mirror, document);
    CHECK(document->size == text.size);
    CHECK(document->is_undo_unfinished == model->is_undo_unfinished &&
          document->is_redo_unfinished == model->is_redo_unfinished);
    CHECK(document->applied_undo_record_count == model->applied_record_count &&
          document->undo_records.count == model->records.count);
    CHECK(document->change_sequence == model->first_change_sequence + model->changes.count);
    uint64_t *known_state_id = &model->state_ids.items[model->applied_record_count];
    if (*known_state_id == 0) *known_state_id = document->state_id;
    CHECK(*known_state_id == document->state_id);

    bool is_full_check = random_test_is_full_check(test);
    check_tree(document, is_full_check);
    if (document->size != text.size) return;
    if (is_full_check) {
        if (test->round % 64 == 0) check_stores_and_history(document);
        check_content(document, text);
        check_lines(document, text, 300, &test->random_state);
        state_log_observe(&test->state_log, document->state_id, text);
    } else if (text.size > 0) {
        uint64_t offset = random_next(&test->random_state) % text.size;
        uint64_t size = minimum<uint64_t>(text.size - offset, 1 + random_next(&test->random_state) % 4096);
        array_clear(&scratch.bytes);
        uint8_t *bytes = array_append(&scratch.bytes, size);
        document_read(document, offset, bytes, size);
        CHECK(memcmp(bytes, text.data + offset, size) == 0);
        String run = document_contiguous_bytes(document, offset);
        CHECK(run.size > 0 && run.size <= text.size - offset && run.data[0] == text.data[offset]);
    }
}

static void random_test_single_edit(RandomTest *test) {
    uint64_t size = test->model.text.count;
    uint64_t offset = random_next(&test->random_state) % (size + 1);
    uint64_t removed_size = minimum(random_size(&test->random_state), size - offset);
    if (random_next(&test->random_state) % 50 == 0) removed_size = random_next(&test->random_state) % (size - offset + 1);
    if (size > test->size_limit && size >= 2 && random_next(&test->random_state) % 2 == 0) {
        offset = random_next(&test->random_state) % (size / 2);
        removed_size = size / 4;
    }
    DocumentEdit edit = {offset, removed_size, random_test_text(test, random_size(&test->random_state))};
    random_test_apply(test, &edit, 1);
}

// Keys typed one call each at one place: after the first, a key must extend the piece of the one before.
static void random_test_type(RandomTest *test) {
    uint64_t offset = random_next(&test->random_state) % (test->model.text.count + 1);
    uint64_t key_count = 1 + random_next(&test->random_state) % 24;
    for (uint64_t key_index = 0; key_index < key_count; key_index += 1) {
        uint64_t key_size = random_next(&test->random_state) % 8 == 0 ? 1 + random_next(&test->random_state) % 4 : 1;
        DocumentEdit edit = {offset, 0, random_test_text(test, key_size)};
        uint64_t piece_count_before = test->document.piece_count;
        if (!random_test_apply(test, &edit, 1)) return;
        if (key_index > 0) CHECK(test->document.piece_count == piece_count_before);
        offset += key_size;
    }
}

// Many edits in one call: some touch each other, some share one `inserted`, also with other edits in between.
static void random_test_many_edits(RandomTest *test) {
    uint64_t size = test->model.text.count;
    uint64_t wanted_count = 2 + minimum(random_next(&test->random_state) % test->edit_count_limit,
                                        random_next(&test->random_state) % test->edit_count_limit);
    String shared_texts[4];
    // Shared by many edits, a text must be small for the result to stay near the size limit.
    uint64_t shared_size_limit = 4 + 2 * test->size_limit / wanted_count;
    for (uint32_t index = 0; index < 4; index += 1) {
        shared_texts[index] = random_test_text(test, minimum(random_size(&test->random_state), shared_size_limit));
    }
    bool is_all_shared = random_next(&test->random_state) % 4 == 0;
    array_clear(&test->edits);
    uint64_t offset = 0;
    for (uint64_t index = 0; index < wanted_count; index += 1) {
        if (random_next(&test->random_state) % 4 != 0)
            offset += random_next(&test->random_state) % (2 * size / wanted_count + 2);
        if (offset > size) break;
        DocumentEdit *edit = array_append(&test->edits);
        edit->offset = offset;
        if (random_next(&test->random_state) % 2 == 0)
            edit->removed_size = minimum(random_next(&test->random_state) % 8, size - offset);
        uint64_t roll = random_next(&test->random_state) % 10;
        if (is_all_shared) {
            edit->inserted = shared_texts[0];
        } else if (roll < 5) {
            edit->inserted = shared_texts[roll % 4];
        } else if (roll < 9) {
            edit->inserted = random_test_text(test, random_next(&test->random_state) % 6);
        }
        offset += edit->removed_size;
    }
    random_test_apply(test, test->edits.items, test->edits.count);
}

static void random_test_refused_edits(RandomTest *test) {
    uint64_t size = test->model.text.count;
    String text = random_test_text(test, 3);
    array_clear(&test->edits);
    DocumentEdit *edits = array_append(&test->edits, 4);
    uint64_t edit_count = 1;
    switch (random_next(&test->random_state) % 6) {
    case 0: edits[0] = {size + 1 + random_next(&test->random_state) % 100, 0, text}; break;
    case 1: edits[0] = {random_next(&test->random_state) % (size + 1), size + 1, text}; break;
    case 2:
        edits[0] = {random_next(&test->random_state) % (size + 1), UINT64_MAX - random_next(&test->random_state) % 3, text};
        break;
    case 3:
        edits[0] = {0, 0, text};
        edit_count = DOCUMENT_EDITS_PER_CALL_LIMIT + 1;
        break;
    case 4:
        // The second edit starts inside what the first removes, or in front of it.
        if (size < 2) return;
        edits[0] = {1 + random_next(&test->random_state) % (size - 1), 1, text};
        edits[1] = {edits[0].offset - random_next(&test->random_state) % 2, 0, text};
        edit_count = 2;
        break;
    default:
        // Valid edits in front of one that is not: nothing of the call may be applied.
        edits[0] = {0, 0, text};
        edits[1] = {size / 2, 0, random_test_text(test, 5000)};
        edits[2] = {size, 0, text};
        edits[3] = {size + 1, 0, text};
        edit_count = 4;
        break;
    }
    random_test_apply(test, edits, edit_count);
}

static uint64_t random_edit_limit(uint64_t *random_state) {
    switch (random_next(random_state) % 4) {
    case 0: return 1;
    case 1: return 1 + random_next(random_state) % 4;
    case 2: return 1 + random_next(random_state) % 200;
    default: return UINT64_MAX;
    }
}

static void random_test_round(RandomTest *test) {
    Model *model = &test->model;
    array_clear(&test->inserted_bytes);
    uint64_t roll = random_next(&test->random_state) % 100;
    if (model->is_undo_unfinished || model->is_redo_unfinished) {
        bool is_redo = model->is_redo_unfinished;
        if (roll < 20) {
            // Until the group is finished, edits are refused and the other direction has nothing to do.
            random_test_single_edit(test);
            random_test_undo(test, !is_redo, random_edit_limit(&test->random_state));
        } else {
            random_test_undo(test, is_redo, random_edit_limit(&test->random_state));
        }
        return;
    }
    if (random_next(&test->random_state) % 3 == 0) test->undo_group += 1;
    if (model->text.count > 2 * test->size_limit) {
        DocumentEdit edit = {random_next(&test->random_state) % (model->text.count / 2), model->text.count / 2, {}};
        random_test_apply(test, &edit, 1);
    } else if (roll < 30) {
        random_test_single_edit(test);
    } else if (roll < 42) {
        random_test_type(test);
    } else if (roll < 60) {
        random_test_many_edits(test);
    } else if (roll < 74) {
        uint64_t repeat_count = 1 + random_next(&test->random_state) % 3;
        for (uint64_t repeat = 0; repeat < repeat_count; repeat += 1)
            random_test_undo(test, false, random_edit_limit(&test->random_state));
    } else if (roll < 84) {
        uint64_t repeat_count = 1 + random_next(&test->random_state) % 3;
        for (uint64_t repeat = 0; repeat < repeat_count; repeat += 1)
            random_test_undo(test, true, random_edit_limit(&test->random_state));
    } else if (roll < 89) {
        random_test_refused_edits(test);
    } else if (roll < 93) {
        SnapshotCheck *check = &test->snapshots[random_next(&test->random_state) % SNAPSHOT_SLOT_COUNT];
        snapshot_check_release(check);
        snapshot_check_take(check, &test->document, {model->text.items, model->text.count});
    } else if (roll < 97) {
        // Replaying every change onto a large text takes too long: the small tests do it.
        if (test->full_check_interval <= 1) mirror_follow(&test->mirror, &test->document, model);
    } else {
        DocumentEdit edit = {0, model->text.count, random_test_text(test, random_next(&test->random_state) % 3000)};
        random_test_apply(test, &edit, 1);
    }
}

static void run_random_test(uint64_t seed, uint64_t round_count, TextKind text_kind, uint64_t initial_size,
                            uint64_t size_limit, uint64_t full_check_interval, uint64_t edit_count_limit) {
    RandomTest *test = (RandomTest *)memory_reserve(sizeof(RandomTest));
    test->random_state = seed;
    test->text_kind = text_kind;
    test->size_limit = size_limit;
    test->full_check_interval = full_check_interval;
    test->edit_count_limit = edit_count_limit;
    test->original = array_create<uint8_t>(maximum<uint64_t>(initial_size, 1));
    test->edits = array_create<DocumentEdit>(DOCUMENT_EDITS_PER_CALL_LIMIT + 8);
    test->inserted_bytes = array_create<uint8_t>(64ull << 20);
    fill_random_text(array_append(&test->original, initial_size), initial_size, text_kind, &test->random_state);
    String original = {test->original.items, test->original.count};
    uint64_t first_change_sequence = random_next(&test->random_state) % 1000;
    CHECK(document_create(&test->document, original, first_change_sequence, nullptr));
    model_create(&test->model, original, first_change_sequence);
    mirror_create(&test->mirror, original, first_change_sequence);
    state_log_create(&test->state_log, 1 << 20);

    uint64_t failure_count_before = test_failure_count;
    for (test->round = 0; test->round < round_count; test->round += 1) {
        random_test_round(test);
        random_test_check(test);
        if (test_failure_count != failure_count_before) {
            fprintf(stderr, "  random test failed: seed %llu, round %llu\n", (unsigned long long)seed,
                    (unsigned long long)test->round);
            break;
        }
    }

    if (test_failure_count == failure_count_before) {
        // Back to the original through the whole history, then forward to the last state again.
        test->full_check_interval = 1;
        uint64_t group = 0;
        while (document_redo(&test->document, UINT64_MAX, &group) != DocumentUndoResult::NothingToDo)
            model_redo(&test->model, UINT64_MAX, &group);
        while (document_undo(&test->document, 1000, &group) != DocumentUndoResult::NothingToDo)
            model_undo(&test->model, 1000, &group);
        random_test_check(test);
        CHECK(test->document.size == original.size);
        CHECK(test->document.state_id == test->model.state_ids.items[0]);
        check_content(&test->document, original);
        while (document_redo(&test->document, 1000, &group) != DocumentUndoResult::NothingToDo)
            model_redo(&test->model, 1000, &group);
        random_test_check(test);
        check_stores_and_history(&test->document);
        if (full_check_interval <= 1) mirror_follow(&test->mirror, &test->document, &test->model);
        if (test_failure_count != failure_count_before) {
            fprintf(stderr, "  random test failed after its rounds: seed %llu\n", (unsigned long long)seed);
        }
    }

    for (uint32_t slot = 0; slot < SNAPSHOT_SLOT_COUNT; slot += 1) snapshot_check_release(&test->snapshots[slot]);
    state_log_destroy(&test->state_log);
    mirror_destroy(&test->mirror);
    model_destroy(&test->model);
    document_destroy(&test->document);
    array_destroy(&test->inserted_bytes);
    array_destroy(&test->edits);
    array_destroy(&test->original);
    memory_release((uint8_t *)test, sizeof(RandomTest));
}

// A document beside the flat text it must equal, for tests that make few edits on large texts.
struct TextTest {
    Document document;
    Array<uint8_t> text;
    uint64_t random_state;
};

static void text_test_create(TextTest *test, String original, uint64_t seed) {
    *test = {};
    test->random_state = seed;
    test->text = array_create<uint8_t>(MODEL_TEXT_SIZE_LIMIT);
    if (original.size > 0) memcpy(array_append(&test->text, original.size), original.data, original.size);
    CHECK(document_create(&test->document, original, 0, nullptr));
}

static void text_test_destroy(TextTest *test) {
    document_destroy(&test->document);
    array_destroy(&test->text);
}

static void text_test_edit(TextTest *test, uint64_t offset, uint64_t removed_size, String inserted) {
    DocumentEdit edit = {offset, removed_size, inserted};
    CHECK(document_apply_edits(&test->document, &edit, 1, test->document.change_sequence));
    bytes_replace(&test->text, offset, removed_size, inserted.data, inserted.size);
}

static void text_test_check(TextTest *test, uint64_t sample_count) {
    String text = {test->text.items, test->text.count};
    check_tree(&test->document, true);
    check_stores_and_history(&test->document);
    check_content(&test->document, text);
    check_lines(&test->document, text, sample_count, &test->random_state);
}

static bool line_range_equals(LineRange range, uint64_t start_offset, uint64_t content_end_offset, uint64_t end_offset) {
    return range.start_offset == start_offset && range.content_end_offset == content_end_offset &&
           range.end_offset == end_offset;
}

static void test_empty_document() {
    Document document;
    CHECK(document_create(&document, {}, 7, nullptr));
    CHECK(document.size == 0 && document_line_count(&document) == 1 && document.piece_count == 0 &&
          document.tree_height == 0);
    CHECK(document.state_id != 0 && document.change_sequence == 7);
    CHECK(line_range_equals(document_line_range(&document, 0), 0, 0, 0));
    CHECK(document_line_at_offset(&document, 0) == 0);
    CHECK(document_utf8_step_start(&document, 0) == 0);
    CHECK(document_contiguous_bytes(&document, 0).size == 0);
    uint8_t byte = 0x5A;
    document_read(&document, 0, &byte, 0);
    CHECK(byte == 0x5A);

    uint64_t group = 99;
    CHECK(document_undo(&document, 1, &group) == DocumentUndoResult::NothingToDo && group == 99);
    CHECK(document_redo(&document, 1, &group) == DocumentUndoResult::NothingToDo && group == 99);
    const DocumentChange *changes = nullptr;
    uint64_t change_count = 1;
    CHECK(document_changes_since(&document, 7, &changes, &change_count) && change_count == 0);
    CHECK(!document_changes_since(&document, 6, &changes, &change_count));
    CHECK(!document_changes_since(&document, 8, &changes, &change_count));

    Arena arena = arena_create(1 << 16);
    DocumentSnapshot snapshot;
    CHECK(document_snapshot_create(&snapshot, &document, &arena));
    CHECK(snapshot.piece_count == 0 && snapshot.size == 0 && snapshot.newline_count == 0 && snapshot.change_sequence == 7);
    CHECK(arena.used_size == 0);

    uint64_t fingerprint = document_fingerprint(&document);
    CHECK(document_apply_edits(&document, nullptr, 0, 1));
    DocumentEdit refused_edits[2] = {{0, 1, {}}, {1, 0, {&byte, 1}}};
    CHECK(!document_apply_edits(&document, &refused_edits[0], 1, 1));
    CHECK(!document_apply_edits(&document, &refused_edits[1], 1, 1));
    CHECK(document_fingerprint(&document) == fingerprint);

    // An edit that removes nothing and inserts nothing is left out: no record, no change, no state id.
    uint64_t first_state_id = document.state_id;
    DocumentEdit empty_edit = {0, 0, {}};
    CHECK(document_apply_edits(&document, &empty_edit, 1, 1));
    CHECK(document_fingerprint(&document) == fingerprint);
    CHECK(document.change_sequence == 7 && document.state_id == first_state_id && document.undo_records.count == 0);
    DocumentEdit empty_edit_past_the_end = {1, 0, {}};
    CHECK(!document_apply_edits(&document, &empty_edit_past_the_end, 1, 1));

    DocumentEdit insertion = {0, 0, string_literal("\r")};
    CHECK(document_apply_edits(&document, &insertion, 1, 2));
    CHECK(line_range_equals(document_line_range(&document, 0), 0, 1, 1));
    insertion = {1, 0, string_literal("\n")};
    CHECK(document_apply_edits(&document, &insertion, 1, 2));
    CHECK(document.piece_count == 1 && document_line_count(&document) == 2);
    CHECK(line_range_equals(document_line_range(&document, 0), 0, 0, 2));
    CHECK(line_range_equals(document_line_range(&document, 1), 2, 2, 2));
    DocumentEdit removal = {0, 2, {}};
    CHECK(document_apply_edits(&document, &removal, 1, 3));
    CHECK(document.size == 0 && document.piece_count == 0 && document.tree_height == 0 &&
          document_line_count(&document) == 1);
    check_tree(&document, true);
    check_stores_and_history(&document);

    CHECK(document_undo(&document, 1, &group) == DocumentUndoResult::Finished && group == 3 && document.size == 2);
    CHECK(document_undo(&document, 1, &group) == DocumentUndoResult::Unfinished && group == 2 && document.size == 1);
    CHECK(!document_apply_edits(&document, &empty_edit, 1, 4));
    CHECK(document_redo(&document, 1, &group) == DocumentUndoResult::NothingToDo);
    CHECK(document_undo(&document, 0, &group) == DocumentUndoResult::Finished && document.size == 0);
    CHECK(document.state_id == first_state_id);
    CHECK(document_undo(&document, 1, &group) == DocumentUndoResult::NothingToDo);
    // Beside an edit that is applied an empty one is left out too, and it does not discard what can be redone alone.
    uint64_t record_count = document.undo_records.count;
    CHECK(document_apply_edits(&document, &empty_edit, 1, 4) && document.undo_records.count == record_count);
    CHECK(document_redo(&document, 1, &group) == DocumentUndoResult::Unfinished && group == 2 && document.size == 1);
    CHECK(document_redo(&document, 1, &group) == DocumentUndoResult::Finished && document.size == 2);
    DocumentEdit mixed_edits[3] = {{0, 0, {}}, {1, 0, string_literal("x")}, {2, 0, {}}};
    uint64_t change_sequence = document.change_sequence;
    CHECK(document_apply_edits(&document, mixed_edits, 3, 4));
    CHECK(document.change_sequence == change_sequence + 1 && document.undo_records.count == 3 && document.size == 3);
    CHECK(document_changes_since(&document, change_sequence, &changes, &change_count) && change_count == 1 &&
          changes[0].offset == 1 && changes[0].inserted_size == 1);
    CHECK(document_undo(&document, 1, &group) == DocumentUndoResult::Finished && group == 4 && document.size == 2);
    while (document_undo(&document, 5, &group) != DocumentUndoResult::NothingToDo) {}
    CHECK(document.size == 0 && document.state_id == first_state_id);
    check_tree(&document, true);

    arena_destroy(&arena);
    document_destroy(&document);
    CHECK(document.leaves.items == nullptr && document.added.data == nullptr && document.undo_records.items == nullptr &&
          document.size == 0);
    document_destroy(&document);
    CHECK(document.leaves.items == nullptr);
}

static void test_only_newlines() {
    uint64_t newline_count = 300000;
    Array<uint8_t> original = array_create<uint8_t>(newline_count);
    memset(array_append(&original, newline_count), '\n', newline_count);
    TextTest test;
    text_test_create(&test, {original.items, original.count}, 11);
    CHECK(document_line_count(&test.document) == newline_count + 1);
    uint64_t mismatch_count = 0;
    for (uint64_t line = 0; line < newline_count; line += 1) {
        if (!line_range_equals(document_line_range(&test.document, line), line, line, line + 1)) mismatch_count += 1;
        if (document_line_at_offset(&test.document, line) != line) mismatch_count += 1;
    }
    CHECK(mismatch_count == 0);
    CHECK(
        line_range_equals(document_line_range(&test.document, newline_count), newline_count, newline_count, newline_count));
    CHECK(document_line_at_offset(&test.document, newline_count) == newline_count);

    // At random offsets: a '\r', which most often lands in front of a '\n', removed ranges and line terminators.
    for (uint64_t round = 0; round < 400; round += 1) {
        uint64_t offset = random_next(&test.random_state) % (test.text.count + 1);
        uint64_t roll = random_next(&test.random_state) % 4;
        if (roll == 0) {
            text_test_edit(&test, offset, 0, string_literal("\r"));
        } else if (roll == 1) {
            text_test_edit(&test, offset,
                           minimum<uint64_t>(test.text.count - offset, random_next(&test.random_state) % 20000), {});
        } else if (roll == 2) {
            text_test_edit(&test, offset, 0, string_literal("\n\n\n\r\n\n"));
        } else {
            text_test_edit(&test, offset, minimum<uint64_t>(test.text.count - offset, 1), string_literal("\r\r"));
        }
        if (round % 100 == 99) text_test_check(&test, 2000);
    }
    text_test_edit(&test, 0, test.text.count, {});
    text_test_check(&test, 10);
    uint64_t group = 0;
    while (document_undo(&test.document, 7, &group) != DocumentUndoResult::NothingToDo) {}
    check_content(&test.document, {original.items, original.count});
    text_test_destroy(&test);
    array_destroy(&original);
}

static void test_huge_line() {
    // The checks scan the text several times, which the unoptimized build does slowly.
    uint64_t line_size = IS_OPTIMIZED_BUILD ? 256ull << 20 : 64ull << 20;
    uint8_t *original = memory_reserve(line_size);
    memset(original, 'x', line_size);

    JobControl control = {};
    control.is_cancel_requested.store(true);
    Document cancelled;
    CHECK(!document_create(&cancelled, {original, line_size}, 0, &control));
    CHECK(cancelled.leaves.items == nullptr && cancelled.added.data == nullptr && cancelled.size == 0);
    CHECK(control.done_size.load() < line_size);
    control.is_cancel_requested.store(false);
    control.done_size.store(0);
    CHECK(document_create(&cancelled, {original, line_size}, 0, &control));
    CHECK(control.done_size.load() == line_size);
    document_destroy(&cancelled);

    TextTest test;
    text_test_create(&test, {original, line_size}, 12);
    const Document *document = &test.document;
    CHECK(document_line_count(document) == 1);
    CHECK(line_range_equals(document_line_range(document, 0), 0, line_size, line_size));
    CHECK(document_contiguous_bytes(document, line_size / 3).size == line_size - line_size / 3);

    uint64_t middle = line_size / 2 + 12345;
    text_test_edit(&test, middle, 0, string_literal("\n"));
    CHECK(line_range_equals(document_line_range(document, 0), 0, middle, middle + 1));
    CHECK(line_range_equals(document_line_range(document, 1), middle + 1, line_size + 1, line_size + 1));
    // The '\r' arrives later and in its own piece.
    text_test_edit(&test, middle, 0, string_literal("\r"));
    CHECK(document->piece_count == 4);
    CHECK(line_range_equals(document_line_range(document, 0), 0, middle, middle + 2));
    CHECK(document_line_at_offset(document, middle) == 0 && document_line_at_offset(document, middle + 1) == 0 &&
          document_line_at_offset(document, middle + 2) == 1);
    text_test_check(&test, 300);

    // A code point whose bytes arrive in three edits and lie in three pieces.
    uint64_t code_point_offset = line_size / 4;
    const uint8_t face[] = {0xF0, 0x9F, 0x98, 0x80};
    text_test_edit(&test, code_point_offset, 0, {face + 2, 2});
    text_test_edit(&test, code_point_offset, 0, {face, 1});
    text_test_edit(&test, code_point_offset + 1, 0, {face + 1, 1});
    for (uint64_t distance = 0; distance <= 4; distance += 1) {
        CHECK(document_utf8_step_start(document, code_point_offset + distance) ==
              (distance < 4 ? code_point_offset : code_point_offset + 4));
    }

    uint64_t time_before = test_thread_time_nanoseconds();
    uint64_t line_sum = 0;
    for (uint64_t index = 0; index < 20000; index += 1) {
        line_sum += document_line_at_offset(document, random_next(&test.random_state) % (document->size + 1));
        line_sum += document_line_range(document, index % 2).end_offset;
    }
    uint64_t elapsed = test_thread_time_nanoseconds() - time_before;
    CHECK(line_sum > 0);
    // A scan of a whole line per call would take minutes of processor time.
    CHECK(elapsed < 5000000000ull);

    text_test_edit(&test, 1000, line_size / 3, string_literal("cut\r"));
    text_test_edit(&test, test.text.count, 0, string_literal("\nlast"));
    text_test_edit(&test, 0, 1, string_literal("\n\n"));
    for (uint64_t round = 0; round < 12; round += 1) {
        uint64_t offset = random_next(&test.random_state) % (test.text.count + 1);
        uint64_t removed_size =
            minimum<uint64_t>(test.text.count - offset, random_next(&test.random_state) % (line_size / 50));
        text_test_edit(&test, offset, removed_size, round % 3 == 0 ? string_literal("\r\n") : string_literal("\ny\r"));
    }
    text_test_check(&test, 300);

    uint64_t group = 0;
    while (document_undo(&test.document, 3, &group) != DocumentUndoResult::NothingToDo) {}
    CHECK(document->piece_count == 1 && document->tree_height == 0);
    check_content(document, {original, line_size});
    text_test_destroy(&test);
    memory_release(original, line_size);
}

static void test_two_byte_lines() {
    uint64_t line_count = 10000000;
    uint8_t *original = memory_reserve(line_count * 2);
    for (uint64_t line = 0; line < line_count; line += 1) {
        original[line * 2] = (uint8_t)('a' + line % 26);
        original[line * 2 + 1] = '\n';
    }
    TextTest test;
    text_test_create(&test, {original, line_count * 2}, 13);
    const Document *document = &test.document;
    CHECK(document_line_count(document) == line_count + 1);
    uint64_t mismatch_count = 0;
    uint64_t sample_count = IS_OPTIMIZED_BUILD ? 2000000 : 200000;
    for (uint64_t index = 0; index < sample_count; index += 1) {
        uint64_t line = index < 5000
                            ? index
                            : (index < 10000 ? line_count - (index - 4999) : random_next(&test.random_state) % line_count);
        if (!line_range_equals(document_line_range(document, line), line * 2, line * 2 + 1, line * 2 + 2))
            mismatch_count += 1;
        if (document_line_at_offset(document, line * 2) != line || document_line_at_offset(document, line * 2 + 1) != line)
            mismatch_count += 1;
    }
    CHECK(mismatch_count == 0);
    CHECK(line_range_equals(document_line_range(document, line_count), line_count * 2, line_count * 2, line_count * 2));

    for (uint64_t round = 0; round < 300; round += 1) {
        uint64_t line = random_next(&test.random_state) % (document->newline_count + 1);
        uint64_t offset = document_line_range(document, line).content_end_offset;
        uint64_t roll = random_next(&test.random_state) % 5;
        if (roll == 0) {
            text_test_edit(&test, offset, 0, string_literal("\r"));
        } else if (roll == 1) {
            text_test_edit(&test, offset, minimum<uint64_t>(test.text.count - offset, 1), {});
        } else if (roll == 2) {
            text_test_edit(&test, offset,
                           minimum<uint64_t>(test.text.count - offset, random_next(&test.random_state) % 300000),
                           string_literal("zz"));
        } else if (roll == 3) {
            text_test_edit(&test, offset, 0, string_literal("\n\r\n"));
        } else {
            text_test_edit(&test, random_next(&test.random_state) % (test.text.count + 1), 0, string_literal("\n"));
        }
        if (round == 150) text_test_check(&test, 20000);
    }
    text_test_check(&test, 20000);
    text_test_destroy(&test);
    memory_release(original, line_count * 2);
}

static void test_replace_whole_content() {
    Array<uint8_t> texts = array_create<uint8_t>(64ull << 20);
    uint64_t random_state = 14;
    uint64_t original_size = 3000;
    fill_random_text(array_append(&texts, original_size), original_size, TextKind::Mixed, &random_state);
    TextTest test;
    text_test_create(&test, {texts.items, original_size}, 14);
    uint64_t first_state_id = test.document.state_id;
    uint64_t round_count = IS_OPTIMIZED_BUILD ? 4000 : 1000;
    for (uint64_t round = 0; round < round_count; round += 1) {
        if (round % 10 == 9) {
            // Cut the text into many pieces first, so that the replacement removes whole leaves.
            for (uint64_t index = 0; index < 400 && test.text.count > 0; index += 1) {
                text_test_edit(&test, random_next(&random_state) % test.text.count, index % 2, string_literal("\n"));
            }
            CHECK(test.document.piece_count > 100 || test.text.count < 100);
        }
        uint64_t size = round % 50 == 49 ? 0 : random_next(&random_state) % 6000;
        uint8_t *bytes = array_append(&texts, size);
        fill_random_text(bytes, size, TextKind::Mixed, &random_state);
        text_test_edit(&test, 0, test.text.count, {bytes, size});
        CHECK(test.document.piece_count == (size > 0 ? 1 : 0) && test.document.tree_height == 0);
        if (round % 250 == 0) text_test_check(&test, 300);
    }
    text_test_check(&test, 300);
    uint64_t group = 0;
    while (document_undo(&test.document, UINT64_MAX, &group) != DocumentUndoResult::NothingToDo) {}
    check_content(&test.document, {texts.items, original_size});
    CHECK(test.document.state_id == first_state_id && test.document.piece_count == 1);
    text_test_destroy(&test);
    array_destroy(&texts);
}

// The offsets of the two stores are unrelated: an insertion behind bytes of the original that end
// at the offset at which the added store ends extends nothing.
static void test_store_offsets_coincide() {
    TextTest test;
    text_test_create(&test, string_literal("abcdefgh"), 24);
    text_test_edit(&test, 8, 0, string_literal("XYZ"));
    // Cuts the original behind its byte 3, where the added store ends.
    text_test_edit(&test, 3, 0, string_literal("Q"));
    CHECK(test.document.piece_count == 4);
    text_test_edit(&test, 0, 0, string_literal("WWWW"));
    // Behind the piece of the original that ends at its byte 8, where the added store ends now.
    text_test_edit(&test, 13, 0, string_literal("R"));
    CHECK(test.document.piece_count == 6);
    text_test_check(&test, 100);
    check_content(&test.document, string_literal("WWWWabcQdefghRXYZ"));
    text_test_destroy(&test);
}

// Edits that were taken back and discarded cannot be redone, and the history in front of them is
// as it was.
static void test_discard_redo() {
    Document document;
    CHECK(document_create(&document, string_literal("abcdefgh"), 0, nullptr));
    uint64_t group = 0;
    DocumentEdit first = {1, 1, string_literal("XY")};
    DocumentEdit second[2] = {{0, 1, string_literal("Q")}, {5, 2, {}}};
    CHECK(document_apply_edits(&document, &first, 1, 1) && document_apply_edits(&document, second, 2, 2));
    check_content(&document, string_literal("QXYcdgh"));
    document_discard_redo(&document);
    CHECK(document.undo_records.count == 3 && document.applied_undo_record_count == 3);
    uint64_t state_id = document.state_id;
    // In the middle of a group nothing is discarded.
    CHECK(document_undo(&document, 1, &group) == DocumentUndoResult::Unfinished);
    document_discard_redo(&document);
    CHECK(document.undo_records.count == 3);
    CHECK(document_undo(&document, 1, &group) == DocumentUndoResult::Finished && group == 2);
    check_content(&document, string_literal("aXYcdefgh"));
    uint64_t undo_piece_count = document.undo_records.items[1].first_undo_piece;
    document_discard_redo(&document);
    CHECK(document.undo_records.count == 1 && document.undo_pieces.count == undo_piece_count);
    CHECK(document_redo(&document, 10, &group) == DocumentUndoResult::NothingToDo && document.state_id != state_id);
    check_content(&document, string_literal("aXYcdefgh"));
    // The history goes on from there.
    DocumentEdit third = {8, 1, string_literal("Z")};
    CHECK(document_apply_edits(&document, &third, 1, 3));
    check_content(&document, string_literal("aXYcdefgZ"));
    CHECK(document_undo(&document, 10, &group) == DocumentUndoResult::Finished && group == 3);
    CHECK(document_undo(&document, 10, &group) == DocumentUndoResult::Finished && group == 1);
    check_content(&document, string_literal("abcdefgh"));
    CHECK(document_redo(&document, 10, &group) == DocumentUndoResult::Finished);
    CHECK(document_redo(&document, 10, &group) == DocumentUndoResult::Finished);
    check_content(&document, string_literal("aXYcdefgZ"));
    document_discard_redo(&document);
    CHECK(document.undo_records.count == 2);
    document_destroy(&document);
}

static bool memory_is_writable(const uint8_t *address) {
    mach_vm_address_t region_address = (mach_vm_address_t)address;
    mach_vm_size_t region_size = 0;
    vm_region_basic_info_data_64_t info = {};
    mach_msg_type_number_t info_count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object_name = MACH_PORT_NULL;
    kern_return_t result = mach_vm_region(mach_task_self(), &region_address, &region_size, VM_REGION_BASIC_INFO_64,
                                          (vm_region_info_t)&info, &info_count, &object_name);
    ASSERT(result == KERN_SUCCESS && region_address <= (mach_vm_address_t)address);
    return (info.protection & VM_PROT_WRITE) != 0;
}

// Every page of the added store that is full can no longer be written, whatever sizes the
// insertions had that filled it; the page that is being filled can.
static void test_added_pages_are_read_only() {
    uint64_t random_state = 22;
    uint64_t page_size = memory_round_up_to_page(1);
    Array<uint8_t> inserted = array_create<uint8_t>(8 * page_size);
    fill_random_text(array_append(&inserted, 8 * page_size), 8 * page_size, TextKind::Mixed, &random_state);
    Document document;
    CHECK(document_create(&document, string_literal("text"), 0, nullptr));
    const uint64_t sizes[] = {1,
                              page_size - 2,
                              1,
                              1,
                              page_size,
                              3 * page_size + 5,
                              page_size - 5,
                              2 * page_size,
                              7,
                              0,
                              page_size / 2,
                              page_size / 2};
    uint64_t mismatch_count = 0;
    for (uint64_t index = 0; index < sizeof(sizes) / sizeof(sizes[0]); index += 1) {
        DocumentEdit edit = {random_next(&random_state) % (document.size + 1), 0, {inserted.items + index, sizes[index]}};
        CHECK(document_apply_edits(&document, &edit, 1, index));
        uint64_t full_page_count = document.added.size / page_size;
        for (uint64_t page = 0; page <= full_page_count + 1; page += 1) {
            if (memory_is_writable(document.added.data + page * page_size) != (page >= full_page_count)) mismatch_count += 1;
        }
    }
    CHECK(mismatch_count == 0);
    CHECK(document.added.size == 9 * page_size + 8);
    // Undo and redo, which never write to the store, work on protected pages.
    undo_everything(&document, 1);
    check_content(&document, string_literal("text"));
    redo_everything(&document, UINT64_MAX);
    check_tree(&document, true);
    check_stores_and_history(&document);
    document_destroy(&document);
    array_destroy(&inserted);
}

// A thread that reads one snapshot over and over while the document it was taken from is edited.
struct SnapshotReader {
    DocumentSnapshot snapshot;
    uint64_t content_hash;
    std::atomic<bool> should_stop;
    std::atomic<uint64_t> pass_count;
    std::atomic<uint64_t> mismatch_count;
    pthread_t thread;
};

static uint64_t snapshot_content_hash(const DocumentSnapshot *snapshot) {
    uint64_t hash = snapshot->size;
    for (uint64_t piece_index = 0; piece_index < snapshot->piece_count; piece_index += 1) {
        String bytes = document_snapshot_piece_bytes(snapshot, piece_index);
        hash = hash_combine(hash, bytes.data, bytes.size);
    }
    return hash;
}

static void *snapshot_reader_run(void *argument) {
    SnapshotReader *reader = (SnapshotReader *)argument;
    while (!reader->should_stop.load()) {
        if (snapshot_content_hash(&reader->snapshot) != reader->content_hash) reader->mismatch_count.fetch_add(1);
        reader->pass_count.fetch_add(1);
    }
    return nullptr;
}

static void snapshot_reader_start(SnapshotReader *reader, const Document *document, Arena *arena) {
    CHECK(document_snapshot_create(&reader->snapshot, document, arena));
    reader->content_hash = snapshot_content_hash(&reader->snapshot);
    CHECK(pthread_create(&reader->thread, nullptr, snapshot_reader_run, reader) == 0);
}

static void snapshot_reader_stop(SnapshotReader *reader) {
    while (reader->pass_count.load() < 3) {}
    reader->should_stop.store(true);
    CHECK(pthread_join(reader->thread, nullptr) == 0);
    CHECK(reader->mismatch_count.load() == 0);
    CHECK(snapshot_content_hash(&reader->snapshot) == reader->content_hash);
}

// Snapshots taken at three moments are read by three threads while the document goes on through
// insertions that fill and protect pages of the added store, removals, undo and redo.
static void test_snapshots_on_other_threads() {
    uint64_t random_state = 20;
    uint64_t original_size = 300000;
    Array<uint8_t> original = array_create<uint8_t>(original_size);
    fill_random_text(array_append(&original, original_size), original_size, TextKind::Mixed, &random_state);
    Array<uint8_t> inserted = array_create<uint8_t>(100000);
    fill_random_text(array_append(&inserted, 100000), 100000, TextKind::Mixed, &random_state);
    Document document;
    CHECK(document_create(&document, {original.items, original.count}, 0, nullptr));
    Arena arena = arena_create(64ull << 20);
    SnapshotReader readers[3] = {};
    uint64_t round_count = IS_OPTIMIZED_BUILD ? 60000 : 15000;
    uint64_t failure_count = 0;
    uint64_t group = 0;
    for (uint64_t round = 0; round < round_count; round += 1) {
        if (round % (round_count / 3) == round_count / 6)
            snapshot_reader_start(&readers[round / (round_count / 3)], &document, &arena);
        uint64_t roll = random_next(&random_state) % 100;
        uint64_t offset = random_next(&random_state) % (document.size + 1);
        if (roll < 60) {
            uint64_t size = roll < 3 ? 20000 + random_next(&random_state) % 60000 : 1 + random_next(&random_state) % 40;
            DocumentEdit edit = {offset, 0, {inserted.items + random_next(&random_state) % (inserted.count - size), size}};
            if (!document_apply_edits(&document, &edit, 1, round / 8)) failure_count += 1;
        } else if (roll < 85) {
            DocumentEdit edit = {offset, minimum<uint64_t>(document.size - offset, random_next(&random_state) % 2000), {}};
            if (!document_apply_edits(&document, &edit, 1, round / 8)) failure_count += 1;
        } else if (roll < 95) {
            document_undo(&document, UINT64_MAX, &group);
        } else {
            document_redo(&document, UINT64_MAX, &group);
        }
    }
    CHECK(failure_count == 0);
    check_tree(&document, true);
    for (uint32_t index = 0; index < 3; index += 1) snapshot_reader_stop(&readers[index]);
    arena_destroy(&arena);
    document_destroy(&document);
    array_destroy(&inserted);
    array_destroy(&original);
}

static double milliseconds_since(uint64_t time_before) {
    return (double)(time_now_nanoseconds() - time_before) / 1e6;
}

static uint64_t physical_memory_size() {
    task_vm_info_data_t info = {};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) != KERN_SUCCESS) return 0;
    return info.phys_footprint;
}

static void measure_memory() {
    constexpr uint64_t DOCUMENT_COUNT = 200;
    static Document documents[DOCUMENT_COUNT];
    String original = string_literal("a small file\nof two lines\n");
    uint64_t size_before = physical_memory_size();
    for (uint64_t index = 0; index < DOCUMENT_COUNT; index += 1)
        CHECK(document_create(&documents[index], original, 0, nullptr));
    uint64_t size_created = physical_memory_size();
    for (uint64_t index = 0; index < DOCUMENT_COUNT; index += 1) {
        for (uint64_t keystroke = 0; keystroke < 100; keystroke += 1) {
            DocumentEdit edit = {5 + keystroke, 0, string_literal("x")};
            CHECK(document_apply_edits(&documents[index], &edit, 1, 0));
        }
    }
    uint64_t size_edited = physical_memory_size();
    printf("measure: physical memory of a small document: %.1f KB unedited, %.1f KB after 100 keystrokes\n",
           (double)(size_created - size_before) / 1024.0 / DOCUMENT_COUNT,
           (double)(size_edited - size_before) / 1024.0 / DOCUMENT_COUNT);
    for (uint64_t index = 0; index < DOCUMENT_COUNT; index += 1) document_destroy(&documents[index]);
}

static void measure_documents() {
    uint64_t random_state = 21;
    uint64_t large_size = 1ull << 30;
    uint64_t line_size = 40;
    uint8_t *large = memory_reserve(large_size);
    for (uint64_t offset = 0; offset < line_size; offset += 1)
        large[offset] = offset + 1 == line_size ? (uint8_t)'\n' : (uint8_t)('a' + offset % 26);
    for (uint64_t filled_size = line_size; filled_size < large_size; filled_size *= 2) {
        memcpy(large + filled_size, large, minimum(filled_size, large_size - filled_size));
    }

    Document document;
    double create_milliseconds = 1e9;
    for (uint32_t repeat = 0; repeat < 3; repeat += 1) {
        uint64_t time_before = time_now_nanoseconds();
        CHECK(document_create(&document, {large, large_size}, 0, nullptr));
        create_milliseconds = minimum(create_milliseconds, milliseconds_since(time_before));
        CHECK(document.newline_count == large_size / line_size);
        if (repeat < 2) document_destroy(&document);
    }
    uint64_t time_before = time_now_nanoseconds();
    uint64_t sum = 0;
    uint64_t query_count = 1000000;
    for (uint64_t index = 0; index < query_count; index += 1)
        sum += document_line_range(&document, random_next(&random_state) % document_line_count(&document)).end_offset;
    double pristine_line_range_nanoseconds = milliseconds_since(time_before) * 1e6 / (double)query_count;
    document_destroy(&document);
    printf("measure: document_create on 1 GB of 40-byte lines: %.1f ms (%.1f GB/s); document_line_range on it: %.0f ns\n",
           create_milliseconds, 1000.0 / create_milliseconds, pristine_line_range_nanoseconds);

    // Random single-byte edits in 100 MB, until a million are made or the piece limit refuses.
    String text = {large, 100ull << 20};
    CHECK(document_create(&document, text, 0, nullptr));
    uint64_t edit_count = 0;
    uint8_t byte = 'x';
    time_before = time_now_nanoseconds();
    for (; edit_count < 1000000; edit_count += 1) {
        uint64_t roll = random_next(&random_state) % 4;
        uint64_t offset = random_next(&random_state) % document.size;
        DocumentEdit edit = {offset, roll >= 2 ? (uint64_t)1 : (uint64_t)0, {&byte, roll <= 2 ? (uint64_t)1 : (uint64_t)0}};
        if (!document_apply_edits(&document, &edit, 1, edit_count)) break;
    }
    double edit_nanoseconds = milliseconds_since(time_before) * 1e6 / (double)edit_count;
    printf("measure: random single-byte edits in 100 MB: %llu applied%s, %.0f ns per edit, %llu pieces, tree height %u\n",
           (unsigned long long)edit_count, edit_count < 1000000 ? " before the piece limit refused" : "", edit_nanoseconds,
           (unsigned long long)document.piece_count, document.tree_height);
    check_tree(&document, false);

    time_before = time_now_nanoseconds();
    for (uint64_t index = 0; index < query_count; index += 1)
        sum += document_line_range(&document, random_next(&random_state) % document_line_count(&document)).end_offset;
    double line_range_nanoseconds = milliseconds_since(time_before) * 1e6 / (double)query_count;
    time_before = time_now_nanoseconds();
    for (uint64_t index = 0; index < query_count; index += 1)
        sum += document_line_at_offset(&document, random_next(&random_state) % (document.size + 1));
    double line_at_offset_nanoseconds = milliseconds_since(time_before) * 1e6 / (double)query_count;
    time_before = time_now_nanoseconds();
    for (uint64_t line = 1000000; line < 1000000 + query_count; line += 1)
        sum += document_line_range(&document, line).end_offset;
    double sequential_line_range_nanoseconds = milliseconds_since(time_before) * 1e6 / (double)query_count;
    CHECK(sum != 0);
    printf(
        "measure: on the edited document: document_line_range %.0f ns (%.0f ns for lines in sequence), document_line_at_offset %.0f ns\n",
        line_range_nanoseconds, sequential_line_range_nanoseconds, line_at_offset_nanoseconds);

    Arena arena = arena_create(64ull << 20);
    DocumentSnapshot snapshot;
    double snapshot_milliseconds = 1e9;
    for (uint32_t repeat = 0; repeat < 5; repeat += 1) {
        arena_rewind(&arena, 0);
        time_before = time_now_nanoseconds();
        CHECK(document_snapshot_create(&snapshot, &document, &arena));
        snapshot_milliseconds = minimum(snapshot_milliseconds, milliseconds_since(time_before));
    }
    printf("measure: document_snapshot_create at %llu pieces: %.2f ms\n", (unsigned long long)snapshot.piece_count,
           snapshot_milliseconds);
    arena_destroy(&arena);

    DocumentEdit removal = {0, document.size, {}};
    time_before = time_now_nanoseconds();
    CHECK(document_apply_edits(&document, &removal, 1, UINT64_MAX));
    double removal_milliseconds = milliseconds_since(time_before);
    uint64_t group = 0;
    time_before = time_now_nanoseconds();
    CHECK(document_undo(&document, 1, &group) == DocumentUndoResult::Finished);
    double removal_undo_milliseconds = milliseconds_since(time_before);
    time_before = time_now_nanoseconds();
    undo_everything(&document, 1000);
    double undo_nanoseconds = milliseconds_since(time_before) * 1e6 / (double)edit_count;
    printf(
        "measure: one edit that removes all %llu pieces: %.1f ms, its undo: %.1f ms; undo of the single-byte edits: %.0f ns per edit\n",
        (unsigned long long)snapshot.piece_count, removal_milliseconds, removal_undo_milliseconds, undo_nanoseconds);
    CHECK(document.piece_count == 1 && document.size == text.size);
    document_destroy(&document);

    // Keystrokes at one place, one call each. Past DOCUMENT_UNDO_EDIT_LIMIT the oldest groups are forgotten.
    CHECK(document_create(&document, text, 0, nullptr));
    uint64_t keystroke_count = 1000000;
    uint64_t typing_offset = text.size / 2;
    time_before = time_now_nanoseconds();
    for (uint64_t keystroke = 0; keystroke < keystroke_count; keystroke += 1) {
        DocumentEdit edit = {typing_offset + keystroke, 0, {&byte, 1}};
        if (!document_apply_edits(&document, &edit, 1, keystroke / 50)) break;
    }
    double keystroke_nanoseconds = milliseconds_since(time_before) * 1e6 / (double)keystroke_count;
    CHECK(document.size == text.size + keystroke_count && document.piece_count == 3);
    double slowest_call_milliseconds = 0;
    for (uint64_t keystroke = keystroke_count; keystroke < keystroke_count + 100000; keystroke += 1) {
        DocumentEdit edit = {typing_offset + keystroke, 0, {&byte, 1}};
        time_before = time_now_nanoseconds();
        CHECK(document_apply_edits(&document, &edit, 1, keystroke / 50));
        slowest_call_milliseconds = maximum(slowest_call_milliseconds, milliseconds_since(time_before));
    }
    CHECK(document.undo_records.count < DOCUMENT_UNDO_EDIT_LIMIT / 2 + 100000);
    printf(
        "measure: 1000000 keystrokes at one place: %.0f ns per keystroke, %llu pieces; the call that forgets half of the history: %.2f ms\n",
        keystroke_nanoseconds, (unsigned long long)document.piece_count, slowest_call_milliseconds);
    document_destroy(&document);

    // 100 keystrokes at each of 10000 carets, one call per keystroke.
    CHECK(document_create(&document, text, 0, nullptr));
    uint64_t caret_count = 10000;
    Array<DocumentEdit> edits = array_create<DocumentEdit>(DOCUMENT_EDITS_PER_CALL_LIMIT);
    array_append(&edits, DOCUMENT_EDITS_PER_CALL_LIMIT);
    double slowest_keystroke_milliseconds = 0;
    uint64_t typing_time_before = time_now_nanoseconds();
    for (uint64_t keystroke = 0; keystroke < 100; keystroke += 1) {
        for (uint64_t caret = 0; caret < caret_count; caret += 1)
            edits.items[caret] = {1000 + caret * 10000 + keystroke * (caret + 1), 0, {&byte, 1}};
        time_before = time_now_nanoseconds();
        CHECK(document_apply_edits(&document, edits.items, caret_count, 1));
        slowest_keystroke_milliseconds = maximum(slowest_keystroke_milliseconds, milliseconds_since(time_before));
    }
    printf(
        "measure: 100 keystrokes at each of 10000 carets: %.2f ms per keystroke on average, %.2f ms the slowest, %llu pieces, %llu bytes added\n",
        milliseconds_since(typing_time_before) / 100.0, slowest_keystroke_milliseconds,
        (unsigned long long)document.piece_count, (unsigned long long)document.added.size);
    CHECK(document.piece_count == 2 * caret_count + 1 && document.added.size == 100);
    check_tree(&document, false);
    document_destroy(&document);

    // 65536 edits in one call: the same replacement for every edit, then a different one for each.
    CHECK(document_create(&document, text, 0, nullptr));
    for (uint64_t index = 0; index < DOCUMENT_EDITS_PER_CALL_LIMIT; index += 1)
        edits.items[index] = {index * 1500 + 7, 2, string_literal("/* */")};
    time_before = time_now_nanoseconds();
    CHECK(document_apply_edits(&document, edits.items, DOCUMENT_EDITS_PER_CALL_LIMIT, 1));
    double shared_milliseconds = milliseconds_since(time_before);
    for (uint64_t index = 0; index < DOCUMENT_EDITS_PER_CALL_LIMIT; index += 1)
        edits.items[index] = {index * 1500 + 700, 2, {large + index * 8, 5}};
    time_before = time_now_nanoseconds();
    CHECK(document_apply_edits(&document, edits.items, DOCUMENT_EDITS_PER_CALL_LIMIT, 2));
    double distinct_milliseconds = milliseconds_since(time_before);
    time_before = time_now_nanoseconds();
    CHECK(document_undo(&document, UINT64_MAX, &group) == DocumentUndoResult::Finished);
    double group_undo_milliseconds = milliseconds_since(time_before);
    printf(
        "measure: 65536 edits in one call: %.1f ms with one shared text, %.1f ms with 65536 texts; undo of such a call: %.1f ms\n",
        shared_milliseconds, distinct_milliseconds, group_undo_milliseconds);
    check_tree(&document, false);
    document_destroy(&document);
    array_destroy(&edits);
    memory_release(large, large_size);
}

int32_t main() {
    check_scratch_create();
    uint64_t time_before = time_now_nanoseconds();
    test_empty_document();
    report_duration("test_empty_document", &time_before);
    test_only_newlines();
    report_duration("test_only_newlines", &time_before);
    test_huge_line();
    report_duration("test_huge_line", &time_before);
    test_two_byte_lines();
    report_duration("test_two_byte_lines", &time_before);
    test_replace_whole_content();
    report_duration("test_replace_whole_content", &time_before);
    test_store_offsets_coincide();
    test_discard_redo();
    test_added_pages_are_read_only();
    report_duration("test_added_pages_are_read_only", &time_before);
    test_snapshots_on_other_threads();
    report_duration("test_snapshots_on_other_threads", &time_before);

    // The unoptimized build runs a part of the rounds; the code under test is the same.
    uint64_t round_divisor = IS_OPTIMIZED_BUILD ? 1 : 8;
    for (uint64_t seed = 1; seed <= 20; seed += 1) {
        run_random_test(seed, 2000 / round_divisor, TextKind::Mixed, seed % 4 == 0 ? 0 : 500 * seed, 8000, 1, 200);
    }
    for (uint64_t seed = 21; seed <= 26; seed += 1)
        run_random_test(seed, 2000 / round_divisor, TextKind::LineTerminators, 300 * (seed - 21), 4000, 1, 100);
    for (uint64_t seed = 27; seed <= 29; seed += 1)
        run_random_test(seed, 2000 / round_divisor, TextKind::Letters, 20000, 60000, 1, 500);
    report_duration("random, small", &time_before);
    printf("random, small: %llu rounds, tree height up to %llu, up to %llu pieces\n",
           (unsigned long long)random_test_operation_count, (unsigned long long)random_test_tree_height_maximum,
           (unsigned long long)random_test_piece_count_maximum);
    // Large texts and calls of thousands of edits, to split and merge branches; a full check now and then.
    for (uint64_t seed = 30; seed <= 35; seed += 1) {
        run_random_test(seed, 1200 / round_divisor, seed % 2 == 0 ? TextKind::Mixed : TextKind::LineTerminators, 150000,
                        300000, 40, 6000);
    }
    report_duration("random, large", &time_before);
    printf("random, all: %llu rounds, tree height up to %llu, up to %llu pieces\n",
           (unsigned long long)random_test_operation_count, (unsigned long long)random_test_tree_height_maximum,
           (unsigned long long)random_test_piece_count_maximum);

    if (IS_OPTIMIZED_BUILD && !memory_is_guarded()) {
        measure_memory();
        measure_documents();
    }
    check_scratch_destroy();
    return test_finish("text_document");
}
