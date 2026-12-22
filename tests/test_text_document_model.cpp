// The document against a model that was written from document.h alone: the text as one flat byte
// array, an undo history that keeps the removed and the inserted bytes of every edit, and a third
// copy of the text that only follows the change log.

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <pthread.h>

#include "base/string.h"
#include "test.h"
#include "text/document.h"
#include "text/line_hash.h"
#include "text/utf8.h"

#ifdef NDEBUG
constexpr bool IS_OPTIMIZED_BUILD = true;
#else
constexpr bool IS_OPTIMIZED_BUILD = false;
#endif

constexpr uint64_t MODEL_SIZE_LIMIT = 1ull << 26;
constexpr uint64_t MODEL_RECORD_LIMIT = 1ull << 21;
constexpr uint64_t MODEL_STATE_LIMIT = 1ull << 21;

struct ModelRecord {
    uint64_t offset;
    uint64_t removed_size;
    uint64_t inserted_size;
    uint64_t text_offset;   // the removed bytes, then the inserted bytes, in Model.record_text
    uint64_t undo_group;
    uint64_t state_id_before;   // 0 where the header does not say what the state id is
    uint64_t state_id_after;
};

struct ModelState {
    uint64_t state_id;
    uint64_t content_hash;
    uint64_t size;
};

struct Model {
    Array<uint8_t> bytes;
    Array<uint8_t> replayed_bytes;
    Array<uint8_t> record_text;
    Array<ModelRecord> records;
    uint64_t applied_record_count;
    bool is_undo_unfinished;
    bool is_redo_unfinished;
    Array<ModelState> states;
    HashIndex state_index;
    Array<uint64_t> line_starts;
    Array<uint8_t> read_bytes;
    const DocumentChange *changes;
    uint64_t change_count;
    uint64_t followed_change_count;
};

static void model_create(Model *model, String original) {
    *model = {};
    model->bytes = array_create<uint8_t>(MODEL_SIZE_LIMIT);
    model->replayed_bytes = array_create<uint8_t>(MODEL_SIZE_LIMIT);
    model->record_text = array_create<uint8_t>(MODEL_SIZE_LIMIT * 4);
    model->records = array_create<ModelRecord>(MODEL_RECORD_LIMIT);
    model->states = array_create<ModelState>(MODEL_STATE_LIMIT);
    model->state_index = hash_index_create(MODEL_STATE_LIMIT);
    model->line_starts = array_create<uint64_t>(MODEL_SIZE_LIMIT + 1);
    model->read_bytes = array_create<uint8_t>(MODEL_SIZE_LIMIT);
    if (original.size > 0) {
        memcpy(array_append(&model->bytes, original.size), original.data, original.size);
        memcpy(array_append(&model->replayed_bytes, original.size), original.data, original.size);
    }
}

static void model_destroy(Model *model) {
    array_destroy(&model->bytes);
    array_destroy(&model->replayed_bytes);
    array_destroy(&model->record_text);
    array_destroy(&model->records);
    array_destroy(&model->states);
    hash_index_destroy(&model->state_index);
    array_destroy(&model->line_starts);
    array_destroy(&model->read_bytes);
    *model = {};
}

static void bytes_replace(Array<uint8_t> *bytes, uint64_t offset, uint64_t removed_size, const uint8_t *inserted,
                          uint64_t inserted_size) {
    array_remove(bytes, offset, removed_size);
    uint8_t *gap = array_insert(bytes, offset, inserted_size);
    ASSERT(gap != nullptr);
    if (inserted_size > 0) memcpy(gap, inserted, inserted_size);
}

static uint64_t bytes_count(const uint8_t *data, uint64_t size, uint8_t byte) {
    uint64_t count = 0;
    for (uint64_t offset = 0; offset < size; offset += 1) count += data[offset] == byte;
    return count;
}

// Takes the next change of the document's change log, compares it with the replacement the model
// has just made, and applies it to the third copy.
static void model_follow_change(Model *model, uint64_t offset, uint64_t removed_size, uint64_t inserted_size,
                                uint64_t removed_newline_count) {
    CHECK(model->followed_change_count < model->change_count);
    if (model->followed_change_count >= model->change_count) return;
    const DocumentChange *change = &model->changes[model->followed_change_count];
    model->followed_change_count += 1;
    CHECK(change->offset == offset);
    CHECK(change->removed_size == removed_size);
    CHECK(change->inserted_size == inserted_size);
    CHECK(change->first_line == bytes_count(model->bytes.items, offset, '\n'));
    CHECK(change->removed_newline_count == removed_newline_count);
    CHECK(change->inserted_newline_count == bytes_count(model->bytes.items + offset, inserted_size, '\n'));
    if (change->offset <= model->replayed_bytes.count &&
        change->removed_size <= model->replayed_bytes.count - change->offset &&
        change->offset + change->inserted_size <= model->bytes.count) {
        bytes_replace(&model->replayed_bytes, change->offset, change->removed_size, model->bytes.items + change->offset,
                      change->inserted_size);
    } else {
        CHECK(false);
    }
}

static bool model_accepts_edits(const Model *model, const DocumentEdit *edits, uint64_t edit_count) {
    if (model->is_undo_unfinished || model->is_redo_unfinished) return false;
    if (edit_count > DOCUMENT_EDITS_PER_CALL_LIMIT) return false;
    uint64_t previous_end = 0;
    for (uint64_t index = 0; index < edit_count; index += 1) {
        if (edits[index].offset < previous_end || edits[index].offset > model->bytes.count) return false;
        if (edits[index].removed_size > model->bytes.count - edits[index].offset) return false;
        previous_end = edits[index].offset + edits[index].removed_size;
    }
    return true;
}

static bool edit_is_empty(const DocumentEdit *edit) {
    return edit->removed_size == 0 && edit->inserted.size == 0;
}

static void model_apply_edits(Model *model, const DocumentEdit *edits, uint64_t edit_count, uint64_t undo_group,
                              uint64_t state_id_before, uint64_t state_id_after) {
    uint64_t applied_count = 0;
    for (uint64_t index = 0; index < edit_count; index += 1) applied_count += !edit_is_empty(&edits[index]);
    if (applied_count == 0) return;
    if (model->applied_record_count < model->records.count) {
        model->record_text.count = model->records.items[model->applied_record_count].text_offset;
        model->records.count = model->applied_record_count;
    }
    uint64_t first_record = model->records.count;
    for (uint64_t index = edit_count; index > 0; index -= 1) {
        const DocumentEdit *edit = &edits[index - 1];
        if (edit_is_empty(edit)) continue;
        ModelRecord *record = array_append(&model->records);
        ASSERT(record != nullptr);
        record->offset = edit->offset;
        record->removed_size = edit->removed_size;
        record->inserted_size = edit->inserted.size;
        record->text_offset = model->record_text.count;
        record->undo_group = undo_group;
        uint8_t *text = array_append(&model->record_text, edit->removed_size + edit->inserted.size);
        ASSERT(text != nullptr);
        if (edit->removed_size > 0) memcpy(text, model->bytes.items + edit->offset, edit->removed_size);
        if (edit->inserted.size > 0) memcpy(text + edit->removed_size, edit->inserted.data, edit->inserted.size);
        bytes_replace(&model->bytes, edit->offset, edit->removed_size, edit->inserted.data, edit->inserted.size);
        model_follow_change(model, edit->offset, edit->removed_size, edit->inserted.size,
                            bytes_count(text, edit->removed_size, '\n'));
    }
    model->records.items[first_record].state_id_before = state_id_before;
    model->records.items[model->records.count - 1].state_id_after = state_id_after;
    model->applied_record_count = model->records.count;
}

static DocumentUndoResult model_undo(Model *model, uint64_t edit_limit, uint64_t *undo_group) {
    if (model->is_redo_unfinished || model->applied_record_count == 0) return DocumentUndoResult::NothingToDo;
    *undo_group = model->records.items[model->applied_record_count - 1].undo_group;
    for (uint64_t count = 0; count < edit_limit; count += 1) {
        if (model->applied_record_count == 0) break;
        const ModelRecord *record = &model->records.items[model->applied_record_count - 1];
        if (record->undo_group != *undo_group) break;
        const uint8_t *text = model->record_text.items + record->text_offset;
        bytes_replace(&model->bytes, record->offset, record->inserted_size, text, record->removed_size);
        model->applied_record_count -= 1;
        model_follow_change(model, record->offset, record->inserted_size, record->removed_size,
                            bytes_count(text + record->removed_size, record->inserted_size, '\n'));
    }
    model->is_undo_unfinished =
        model->applied_record_count > 0 && model->records.items[model->applied_record_count - 1].undo_group == *undo_group;
    return model->is_undo_unfinished ? DocumentUndoResult::Unfinished : DocumentUndoResult::Finished;
}

static DocumentUndoResult model_redo(Model *model, uint64_t edit_limit, uint64_t *undo_group) {
    if (model->is_undo_unfinished || model->applied_record_count == model->records.count) {
        return DocumentUndoResult::NothingToDo;
    }
    *undo_group = model->records.items[model->applied_record_count].undo_group;
    for (uint64_t count = 0; count < edit_limit; count += 1) {
        if (model->applied_record_count == model->records.count) break;
        const ModelRecord *record = &model->records.items[model->applied_record_count];
        if (record->undo_group != *undo_group) break;
        const uint8_t *text = model->record_text.items + record->text_offset;
        bytes_replace(&model->bytes, record->offset, record->removed_size, text + record->removed_size,
                      record->inserted_size);
        model->applied_record_count += 1;
        model_follow_change(model, record->offset, record->removed_size, record->inserted_size,
                            bytes_count(text, record->removed_size, '\n'));
    }
    model->is_redo_unfinished = model->applied_record_count < model->records.count &&
                                model->records.items[model->applied_record_count].undo_group == *undo_group;
    return model->is_redo_unfinished ? DocumentUndoResult::Unfinished : DocumentUndoResult::Finished;
}

static void model_discard_redo(Model *model) {
    if (model->is_undo_unfinished || model->is_redo_unfinished) return;
    if (model->applied_record_count == model->records.count) return;
    model->record_text.count = model->records.items[model->applied_record_count].text_offset;
    model->records.count = model->applied_record_count;
}

// Equal state ids must mean equal content, at every moment at which the document can be read.
static void model_check_state_id(Model *model, uint64_t state_id) {
    CHECK(state_id != 0);
    uint64_t content_hash = hash_bytes(model->bytes.items, model->bytes.count);
    HashProbe probe;
    for (uint32_t index = hash_index_first(&model->state_index, state_id, &probe); index != INVALID_INDEX;
         index = hash_index_next(&model->state_index, state_id, &probe)) {
        const ModelState *state = &model->states.items[index];
        if (state->state_id != state_id) continue;
        CHECK(state->content_hash == content_hash && state->size == model->bytes.count);
        return;
    }
    ModelState *state = array_append(&model->states);
    ASSERT(state != nullptr);
    *state = {state_id, content_hash, model->bytes.count};
    ASSERT(hash_index_insert(&model->state_index, state_id, (uint32_t)(model->states.count - 1)));
}

static bool model_has_state_id(const Model *model, uint64_t state_id) {
    HashProbe probe;
    for (uint32_t index = hash_index_first(&model->state_index, state_id, &probe); index != INVALID_INDEX;
         index = hash_index_next(&model->state_index, state_id, &probe)) {
        if (model->states.items[index].state_id == state_id) return true;
    }
    return false;
}

static LineRange model_line_range(const Model *model, uint64_t line) {
    const uint8_t *bytes = model->bytes.items;
    LineRange range = {};
    range.start_offset = model->line_starts.items[line];
    if (line + 1 == model->line_starts.count) {
        range.end_offset = model->bytes.count;
        range.content_end_offset = model->bytes.count;
    } else {
        range.end_offset = model->line_starts.items[line + 1];
        range.content_end_offset = range.end_offset - 1;
        if (range.content_end_offset > range.start_offset && bytes[range.content_end_offset - 1] == '\r') {
            range.content_end_offset -= 1;
        }
    }
    return range;
}

static void check_line(const Document *document, const Model *model, uint64_t line) {
    LineRange expected = model_line_range(model, line);
    LineRange range = document_line_range(document, line);
    CHECK(range.start_offset == expected.start_offset);
    CHECK(range.content_end_offset == expected.content_end_offset);
    CHECK(range.end_offset == expected.end_offset);
    CHECK(document_line_at_offset(document, expected.start_offset) == line);
    CHECK(document_line_at_offset(document, expected.content_end_offset) == line);
    if (expected.end_offset > expected.start_offset) {
        CHECK(document_line_at_offset(document, expected.end_offset - 1) == line);
    }
}

static void check_offset(const Document *document, const Model *model, uint64_t offset) {
    const uint8_t *bytes = model->bytes.items;
    uint64_t size = model->bytes.count;
    uint64_t low = 0;
    uint64_t high = model->line_starts.count - 1;
    while (low < high) {
        uint64_t middle = low + (high - low + 1) / 2;
        if (model->line_starts.items[middle] <= offset) {
            low = middle;
        } else {
            high = middle - 1;
        }
    }
    CHECK(document_line_at_offset(document, offset) == low);

    String contiguous = document_contiguous_bytes(document, offset);
    CHECK(contiguous.size <= size - offset);
    CHECK((contiguous.size == 0) == (offset == size));
    if (contiguous.size <= size - offset) CHECK(memcmp(contiguous.data, bytes + offset, contiguous.size) == 0);

    // utf8_decode is applied from an offset that is certainly the start of a step: behind an ASCII
    // byte, or the start of the text.
    uint64_t step_start = offset;
    while (step_start > 0 && bytes[step_start - 1] >= 0x80) step_start -= 1;
    uint64_t expected_step_start = step_start;
    while (step_start <= offset) {
        expected_step_start = step_start;
        if (step_start == size) break;
        step_start += utf8_decode(bytes + step_start, size - step_start).size;
    }
    CHECK(document_utf8_step_start(document, offset) == expected_step_start);
}

enum struct CheckLevel : uint8_t {
    Samples,   // for a document that takes long to read whole
    Content,
    Thorough,
};

static void check_all(const Document *document, Model *model, uint64_t *random, CheckLevel level) {
    bool is_thorough = level == CheckLevel::Thorough;
    const uint8_t *bytes = model->bytes.items;
    uint64_t size = model->bytes.count;
    CHECK(document->size == size);
    if (document->size != size) return;

    array_clear(&model->line_starts);
    *array_append(&model->line_starts) = 0;
    for (uint64_t offset = 0; offset < size; offset += 1) {
        if (bytes[offset] == '\n') *array_append(&model->line_starts) = offset + 1;
    }
    uint64_t line_count = model->line_starts.count;
    CHECK(document_line_count(document) == line_count);
    CHECK(document->newline_count == line_count - 1);
    if (document_line_count(document) != line_count) return;

    if (level != CheckLevel::Samples) {
        document_read(document, 0, model->read_bytes.items, size);
        CHECK(memcmp(model->read_bytes.items, bytes, size) == 0);
    }
    for (uint32_t round = 0; round < 4 && size > 0; round += 1) {
        uint64_t offset = random_next(random) % (size + 1);
        uint64_t read_size = random_next(random) % (size - offset + 1);
        if (round & 1) read_size = minimum<uint64_t>(read_size, 9);
        // The target ends at the inaccessible page behind the array.
        uint8_t *target = model->read_bytes.items + model->read_bytes.capacity - read_size;
        document_read(document, offset, target, read_size);
        CHECK(memcmp(target, bytes + offset, read_size) == 0);
    }

    uint64_t walked_size = level == CheckLevel::Samples ? size : 0;
    while (walked_size < size) {
        String contiguous = document_contiguous_bytes(document, walked_size);
        CHECK(contiguous.size > 0 && contiguous.size <= size - walked_size);
        if (contiguous.size == 0 || contiguous.size > size - walked_size) break;
        CHECK(memcmp(contiguous.data, bytes + walked_size, contiguous.size) == 0);
        walked_size += contiguous.size;
    }
    CHECK(walked_size == size);
    CHECK(document_contiguous_bytes(document, size).size == 0);

    check_line(document, model, 0);
    check_line(document, model, line_count - 1);
    uint64_t sampled_line_count = is_thorough ? 4000 : 6;
    for (uint64_t index = 0; index < minimum(sampled_line_count, line_count); index += 1) {
        check_line(document, model, line_count <= sampled_line_count ? index : random_next(random) % line_count);
    }
    check_offset(document, model, 0);
    check_offset(document, model, size);
    uint64_t sampled_offset_count = is_thorough ? 3000 : 6;
    for (uint64_t index = 0; index < minimum(sampled_offset_count, size); index += 1) {
        check_offset(document, model, size <= sampled_offset_count ? index : random_next(random) % size);
    }

    model_check_state_id(model, document->state_id);
    CHECK(model->replayed_bytes.count == size);
    if (model->replayed_bytes.count == size) CHECK(memcmp(model->replayed_bytes.items, bytes, size) == 0);
}

struct DocumentCounters {
    uint64_t size;
    uint64_t newline_count;
    uint64_t state_id;
    uint64_t next_state_id;
    uint64_t change_sequence;
    uint64_t change_count;
    uint64_t undo_record_count;
    uint64_t applied_undo_record_count;
    uint64_t undo_piece_count;
    uint64_t piece_count;
    uint64_t added_size;
};

static DocumentCounters document_counters(const Document *document) {
    return {document->size,
            document->newline_count,
            document->state_id,
            document->next_state_id,
            document->change_sequence,
            document->changes.count,
            document->undo_records.count,
            document->applied_undo_record_count,
            document->undo_pieces.count,
            document->piece_count,
            document->added.size};
}

static bool counters_equal(const DocumentCounters *a, const DocumentCounters *b) {
    return memcmp(a, b, sizeof(*a)) == 0;
}

constexpr uint32_t SAVED_SNAPSHOT_CAPACITY = 24;

struct SavedSnapshot {
    DocumentSnapshot snapshot;
    const uint8_t *bytes;
    uint64_t size;
    uint64_t state_id;
    uint64_t change_sequence;
};

struct Driver {
    Document document;
    Model model;
    uint64_t random;
    Arena arena;
    Arena snapshot_arena;
    SavedSnapshot snapshots[SAVED_SNAPSHOT_CAPACITY];
    uint32_t snapshot_count;
    uint64_t next_undo_group;
    uint64_t size_target;
    uint64_t check_count;
    bool is_large;
    // Records of the document's undo history, all older than the model's, that the model does not have.
    uint64_t unmodeled_record_count;
    uint64_t refused_for_pieces_count;
    uint64_t refused_for_history_count;
    uint64_t forgetting_count;
    uint64_t forgetting_for_edits_count;
    uint64_t forgetting_for_undo_pieces_count;
};

static void driver_check(Driver *driver) {
    driver->check_count += 1;
    CheckLevel level = driver->check_count % 16 == 0 ? CheckLevel::Thorough : CheckLevel::Content;
    if (driver->is_large) {
        level = driver->check_count % 64 == 0 ? CheckLevel::Thorough
                                              : (driver->check_count % 8 == 0 ? CheckLevel::Content : CheckLevel::Samples);
    }
    check_all(&driver->document, &driver->model, &driver->random, level);
}

static void driver_check_snapshots(Driver *driver) {
    for (uint32_t index = 0; index < driver->snapshot_count; index += 1) {
        const SavedSnapshot *saved = &driver->snapshots[index];
        const DocumentSnapshot *snapshot = &saved->snapshot;
        CHECK(snapshot->size == saved->size);
        CHECK(snapshot->state_id == saved->state_id);
        CHECK(snapshot->change_sequence == saved->change_sequence);
        CHECK(snapshot->newline_count == bytes_count(saved->bytes, saved->size, '\n'));
        uint64_t offset = 0;
        for (uint64_t piece_index = 0; piece_index < snapshot->piece_count; piece_index += 1) {
            String piece = document_snapshot_piece_bytes(snapshot, piece_index);
            CHECK(piece.size <= saved->size - offset);
            if (piece.size > saved->size - offset) break;
            CHECK(memcmp(piece.data, saved->bytes + offset, piece.size) == 0);
            CHECK(snapshot->pieces[piece_index].newline_count == bytes_count(piece.data, piece.size, '\n'));
            offset += piece.size;
        }
        CHECK(offset == saved->size);
    }
}

static void driver_take_snapshot(Driver *driver) {
    if (driver->snapshot_count == SAVED_SNAPSHOT_CAPACITY) {
        driver_check_snapshots(driver);
        driver->snapshot_count = 0;
        arena_rewind(&driver->snapshot_arena, 0);
    }
    SavedSnapshot *saved = &driver->snapshots[driver->snapshot_count];
    uint8_t *bytes = arena_allocate(&driver->snapshot_arena, driver->model.bytes.count, 1);
    ASSERT(bytes != nullptr);
    memcpy(bytes, driver->model.bytes.items, driver->model.bytes.count);
    saved->bytes = bytes;
    saved->size = driver->model.bytes.count;
    saved->state_id = driver->document.state_id;
    saved->change_sequence = driver->document.change_sequence;
    CHECK(document_snapshot_create(&saved->snapshot, &driver->document, &driver->snapshot_arena));
    driver->snapshot_count += 1;
}

static void driver_fetch_changes(Driver *driver, uint64_t after_change_sequence) {
    Model *model = &driver->model;
    model->followed_change_count = 0;
    model->changes = nullptr;
    model->change_count = 0;
    CHECK(document_changes_since(&driver->document, after_change_sequence, &model->changes, &model->change_count));
    for (uint64_t index = 0; index < model->change_count; index += 1) {
        CHECK(model->changes[index].change_sequence == after_change_sequence + 1 + index);
    }
    CHECK(driver->document.change_sequence == after_change_sequence + model->change_count);
}

struct AssumedCounts {
    uint64_t piece_count;
    uint64_t undo_piece_count;
};

// What the header says the check before the first edit assumes the edits to need. Pieces: two per
// edit, one for an edit that removes one whole piece, none for an edit that removes several. Pieces
// of the undo history: four more per edit than the edit replaces. Pieces are seen through
// document_contiguous_bytes alone. Without `should_count_undo_pieces` only piece_count is right.
static AssumedCounts document_assumed_counts(const Document *document, const DocumentEdit *edits, uint64_t edit_count,
                                             bool should_count_undo_pieces) {
    AssumedCounts assumed = {};
    for (uint64_t index = 0; index < edit_count; index += 1) {
        const DocumentEdit *edit = &edits[index];
        if (edit_is_empty(edit)) continue;
        uint64_t end_offset = edit->offset + edit->removed_size;
        uint64_t offset = edit->offset;
        bool is_piece_start = offset == 0 || document_contiguous_bytes(document, offset - 1).size == 1;
        uint64_t whole_count = 0;
        uint64_t replaced_count = 0;
        while (offset < end_offset && (whole_count < 2 || should_count_undo_pieces)) {
            uint64_t piece_end_offset = offset + document_contiguous_bytes(document, offset).size;
            if (is_piece_start && piece_end_offset <= end_offset) whole_count += 1;
            replaced_count += 1;
            offset = piece_end_offset;
            is_piece_start = true;
        }
        assumed.piece_count += 2 - minimum<uint64_t>(whole_count, 2);
        assumed.undo_piece_count += 4 + replaced_count;
    }
    return assumed;
}

// How many of its oldest records the header says a document forgets for edits of `undo_group` that
// its history cannot take: whole undo groups, oldest first, until the history is at most half full,
// and never the undo group that the edits belong to. Undo groups and the pieces of the history are
// read from the document's own records.
static uint64_t document_expected_forgotten_count(const Document *document, uint64_t kept_undo_piece_count,
                                                  uint64_t undo_group) {
    const DocumentUndoRecord *records = document->undo_records.items;
    uint64_t record_count = document->applied_undo_record_count;
    uint64_t forgotten_count = 0;
    while (forgotten_count < record_count) {
        uint64_t left_piece_count = kept_undo_piece_count - records[forgotten_count].first_undo_piece;
        if (record_count - forgotten_count <= DOCUMENT_UNDO_EDIT_LIMIT / 2 &&
            left_piece_count <= DOCUMENT_UNDO_PIECE_LIMIT / 2) {
            break;
        }
        uint64_t group_end = forgotten_count + 1;
        while (group_end < record_count && records[group_end].undo_group == records[forgotten_count].undo_group) {
            group_end += 1;
        }
        if (group_end == record_count && records[forgotten_count].undo_group == undo_group) break;
        forgotten_count = group_end;
    }
    return forgotten_count;
}

// Follows the document when it has forgotten its oldest undo groups to make room.
static void driver_forget_records(Driver *driver, uint64_t forgotten_count, uint64_t undo_group) {
    Model *model = &driver->model;
    CHECK(forgotten_count >= driver->unmodeled_record_count);
    if (forgotten_count < driver->unmodeled_record_count) return;
    forgotten_count -= driver->unmodeled_record_count;
    driver->unmodeled_record_count = 0;
    CHECK(forgotten_count <= model->applied_record_count);
    if (forgotten_count == 0 || forgotten_count > model->applied_record_count) return;
    const ModelRecord *records = model->records.items;
    if (forgotten_count < model->applied_record_count) {
        CHECK(records[forgotten_count - 1].undo_group != records[forgotten_count].undo_group);
    } else {
        CHECK(records[forgotten_count - 1].undo_group != undo_group);
    }
    array_remove(&model->records, 0, forgotten_count);
    model->applied_record_count -= forgotten_count;
}

static bool driver_apply_edits(Driver *driver, const DocumentEdit *edits, uint64_t edit_count, uint64_t undo_group) {
    Document *document = &driver->document;
    Model *model = &driver->model;
    bool is_expected = model_accepts_edits(model, edits, edit_count);
    uint64_t applied_count = 0;
    for (uint64_t index = 0; index < edit_count; index += 1) applied_count += !edit_is_empty(&edits[index]);
    DocumentCounters before = document_counters(document);
    uint64_t kept_undo_piece_count = before.applied_undo_record_count < before.undo_record_count
                                         ? document->undo_records.items[before.applied_undo_record_count].first_undo_piece
                                         : before.undo_piece_count;
    bool is_undo_piece_limit_reached = false;
    uint64_t expected_forgotten_count = 0;
    if (is_expected) {
        uint64_t removed_size = 0;
        for (uint64_t index = 0; index < edit_count; index += 1) removed_size += edits[index].removed_size;
        bool is_near_piece_limit = before.piece_count + 2 * applied_count > DOCUMENT_PIECE_LIMIT;
        // An edit replaces at most as many pieces as it removes bytes.
        bool is_near_undo_piece_limit = kept_undo_piece_count + 4 * applied_count + removed_size > DOCUMENT_UNDO_PIECE_LIMIT;
        AssumedCounts assumed = {};
        if (is_near_piece_limit || is_near_undo_piece_limit) {
            assumed = document_assumed_counts(document, edits, edit_count, is_near_undo_piece_limit);
        }
        is_undo_piece_limit_reached =
            is_near_undo_piece_limit && kept_undo_piece_count + assumed.undo_piece_count > DOCUMENT_UNDO_PIECE_LIMIT;
        if (before.applied_undo_record_count + applied_count > DOCUMENT_UNDO_EDIT_LIMIT || is_undo_piece_limit_reached) {
            expected_forgotten_count = document_expected_forgotten_count(document, kept_undo_piece_count, undo_group);
        }
        uint64_t left_record_count = before.applied_undo_record_count - expected_forgotten_count;
        uint64_t left_undo_piece_count =
            left_record_count > 0
                ? kept_undo_piece_count - document->undo_records.items[expected_forgotten_count].first_undo_piece
                : 0;
        if (is_near_piece_limit && assumed.piece_count > DOCUMENT_PIECE_LIMIT - before.piece_count) {
            is_expected = false;
            driver->refused_for_pieces_count += 1;
        } else if (left_record_count + applied_count > DOCUMENT_UNDO_EDIT_LIMIT ||
                   (is_near_undo_piece_limit &&
                    left_undo_piece_count + assumed.undo_piece_count > DOCUMENT_UNDO_PIECE_LIMIT)) {
            // Not even without every undo group that may be forgotten.
            is_expected = false;
            driver->refused_for_history_count += 1;
        }
    }
    bool is_applied = document_apply_edits(document, edits, edit_count, undo_group);
    CHECK(is_applied == is_expected);
    DocumentCounters after = document_counters(document);
    CHECK(after.piece_count <= DOCUMENT_PIECE_LIMIT);
    if (!is_applied || applied_count == 0) {
        CHECK(counters_equal(&before, &after));
    } else {
        CHECK(after.change_sequence == before.change_sequence + applied_count);
        CHECK(after.applied_undo_record_count <= before.applied_undo_record_count + applied_count);
        CHECK(after.undo_record_count == after.applied_undo_record_count);
        CHECK(!model_has_state_id(model, after.state_id));
        uint64_t forgotten_count = before.applied_undo_record_count + applied_count - after.applied_undo_record_count;
        // Only a history that cannot take the edits forgets, and then no more than the header says.
        CHECK(forgotten_count == expected_forgotten_count);
        if (forgotten_count > 0) {
            driver->forgetting_count += 1;
            if (is_undo_piece_limit_reached) {
                driver->forgetting_for_undo_pieces_count += 1;
            } else {
                driver->forgetting_for_edits_count += 1;
            }
            driver_forget_records(driver, forgotten_count, undo_group);
            uint64_t record_count = after.applied_undo_record_count - applied_count;
            const DocumentUndoRecord *records = document->undo_records.items;
            if (record_count > DOCUMENT_UNDO_EDIT_LIMIT / 2 ||
                records[record_count].first_undo_piece > DOCUMENT_UNDO_PIECE_LIMIT / 2) {
                // More is left only of the undo group that the edits belong to.
                for (uint64_t index = 0; index < record_count; index += 1) CHECK(records[index].undo_group == undo_group);
            }
        }
    }
    if (is_applied && is_expected) {
        driver_fetch_changes(driver, before.change_sequence);
        model_apply_edits(model, edits, edit_count, undo_group, before.state_id, after.state_id);
        CHECK(model->followed_change_count == model->change_count);
    }
    driver_check(driver);
    return is_applied;
}

// Reverts or reapplies one undo group in steps, and tries between the steps what must be refused.
static void driver_undo_or_redo(Driver *driver, bool is_redo, uint64_t edit_limit) {
    Document *document = &driver->document;
    Model *model = &driver->model;
    for (;;) {
        uint64_t change_sequence_before = document->change_sequence;
        uint64_t undo_group = UINT64_MAX;
        uint64_t expected_undo_group = UINT64_MAX;
        DocumentUndoResult result =
            is_redo ? document_redo(document, edit_limit, &undo_group) : document_undo(document, edit_limit, &undo_group);
        driver_fetch_changes(driver, change_sequence_before);
        DocumentUndoResult expected_result = is_redo ? model_redo(model, edit_limit, &expected_undo_group)
                                                     : model_undo(model, edit_limit, &expected_undo_group);
        CHECK(result == expected_result);
        CHECK(model->followed_change_count == model->change_count);
        if (result != DocumentUndoResult::NothingToDo) CHECK(undo_group == expected_undo_group);
        if (result == DocumentUndoResult::NothingToDo) CHECK(model->change_count == 0);
        if (result == DocumentUndoResult::Finished) {
            uint64_t expected_state_id = is_redo ? model->records.items[model->applied_record_count - 1].state_id_after
                                                 : model->records.items[model->applied_record_count].state_id_before;
            CHECK(expected_state_id != 0 && document->state_id == expected_state_id);
        }
        driver_check(driver);
        if (result != DocumentUndoResult::Unfinished || expected_result != DocumentUndoResult::Unfinished) break;

        DocumentCounters before = document_counters(document);
        uint64_t other_undo_group = 0;
        DocumentUndoResult other_result =
            is_redo ? document_undo(document, 1, &other_undo_group) : document_redo(document, 1, &other_undo_group);
        CHECK(other_result == DocumentUndoResult::NothingToDo);
        DocumentEdit edit = {random_next(&driver->random) % (document->size + 1), 0, string_literal("refused")};
        CHECK(!driver_apply_edits(driver, &edit, 1, driver->next_undo_group));
        document_discard_redo(document);
        DocumentCounters after = document_counters(document);
        CHECK(counters_equal(&before, &after));
        if (random_next(&driver->random) % 4 == 0) edit_limit = 1 + random_next(&driver->random) % 5;
    }
}

// Discards what could be redone, as the next edit would: the content, the applied records and
// their pieces stay, no redo follows, and the history goes on from there.
static void driver_discard_redo(Driver *driver) {
    Document *document = &driver->document;
    Model *model = &driver->model;
    DocumentCounters before = document_counters(document);
    uint64_t kept_undo_piece_count = document->applied_undo_record_count < document->undo_records.count
                                         ? document->undo_records.items[document->applied_undo_record_count].first_undo_piece
                                         : document->undo_pieces.count;
    document_discard_redo(document);
    model_discard_redo(model);
    DocumentCounters expected = before;
    expected.undo_record_count = before.applied_undo_record_count;
    expected.undo_piece_count = kept_undo_piece_count;
    DocumentCounters after = document_counters(document);
    CHECK(counters_equal(&expected, &after));
    CHECK(after.undo_record_count == driver->unmodeled_record_count + model->records.count);
    driver_check(driver);
    driver_undo_or_redo(driver, true, 1);
    CHECK(document->state_id == before.state_id);
}

static String random_text(uint64_t *random, uint64_t size, Arena *arena) {
    uint8_t *data = arena_allocate(arena, size + 4, 1);
    ASSERT(data != nullptr);
    uint64_t offset = 0;
    while (offset < size) {
        uint64_t kind = random_next(random) % 100;
        if (kind < 55) {
            data[offset++] = (uint8_t)('a' + random_next(random) % 26);
        } else if (kind < 68) {
            data[offset++] = '\n';
        } else if (kind < 75) {
            data[offset++] = '\r';
            data[offset++] = '\n';
        } else if (kind < 80) {
            data[offset++] = '\r';
        } else if (kind < 90) {
            uint32_t code_points[4] = {0xE9, 0x20AC, 0x1F600, 0x301};
            offset += utf8_encode(code_points[random_next(random) % 4], data + offset, size + 4 - offset);
        } else if (kind < 95) {
            data[offset++] = (uint8_t)(0x80 + random_next(random) % 0x80);
        } else {
            data[offset++] = ' ';
        }
    }
    return {data, size};
}

// The start of the piece behind the one that holds `offset`, as far as a caller can see pieces.
static uint64_t next_piece_start(const Document *document, uint64_t offset) {
    return offset + document_contiguous_bytes(document, offset).size;
}

static uint64_t random_removed_size(Driver *driver, uint64_t offset) {
    const Document *document = &driver->document;
    uint64_t rest_size = document->size - offset;
    uint64_t kind = random_next(&driver->random) % 100;
    bool is_over_target = document->size > driver->size_target;
    uint64_t removed_size = 0;
    if (kind < 30 && !is_over_target) {
        removed_size = 0;
    } else if (kind < 50) {
        removed_size = 1;
    } else if (kind < 70) {
        removed_size = random_next(&driver->random) % 24;
    } else if (kind < 80) {
        removed_size = next_piece_start(document, offset) - offset;
    } else if (kind < 90) {
        uint64_t end_offset = offset;
        for (uint64_t count = 1 + random_next(&driver->random) % 40; count > 0; count -= 1) {
            end_offset = next_piece_start(document, end_offset);
        }
        removed_size = end_offset - offset + (random_next(&driver->random) % 3 == 0 ? 1 : 0);
    } else if (kind < 97) {
        removed_size = random_next(&driver->random) % 3000;
    } else {
        removed_size = rest_size;
    }
    if (is_over_target) removed_size += random_next(&driver->random) % 2000;
    // What a large document loses in pieces takes long to bring back.
    if (driver->is_large) removed_size = minimum<uint64_t>(removed_size, 600);
    return minimum(removed_size, rest_size);
}

static String random_inserted(Driver *driver) {
    uint64_t kind = random_next(&driver->random) % 100;
    uint64_t size = 0;
    if (kind < 20) {
        size = 0;
    } else if (kind < 50) {
        size = 1;
    } else if (kind < 80) {
        size = 1 + random_next(&driver->random) % 20;
    } else if (kind < 96) {
        size = 1 + random_next(&driver->random) % 300;
    } else {
        size = 3000 + random_next(&driver->random) % 20000;
    }
    if (driver->document.size > driver->size_target) size = minimum<uint64_t>(size, 8);
    return random_text(&driver->random, size, &driver->arena);
}

static void driver_random_edits(Driver *driver) {
    Document *document = &driver->document;
    uint64_t *random = &driver->random;
    arena_rewind(&driver->arena, 0);
    uint64_t kind = random_next(random) % 100;
    uint64_t edit_count = kind < 50 ? 1 : (kind < 85 ? 2 + random_next(random) % 6 : 1 + random_next(random) % 300);
    DocumentEdit *edits = arena_allocate_array<DocumentEdit>(&driver->arena, edit_count);
    ASSERT(edits != nullptr);
    uint64_t start_kind = random_next(random) % 10;
    uint64_t offset = start_kind == 0 ? 0 : (start_kind == 1 ? document->size : random_next(random) % (document->size + 1));
    if (start_kind == 2 && document->size > 0) offset = document->size - 1;
    uint64_t gap_scale = 1 + random_next(random) % (document->size / edit_count + 2);
    String shared_inserted = random_inserted(driver);
    uint64_t made_count = 0;
    for (; made_count < edit_count && offset <= document->size; made_count += 1) {
        if (random_next(random) % 3 == 0) offset = minimum(next_piece_start(document, offset), document->size);
        DocumentEdit *edit = &edits[made_count];
        edit->offset = offset;
        edit->removed_size = random_removed_size(driver, offset);
        edit->inserted = random_next(random) % 3 == 0 ? shared_inserted : random_inserted(driver);
        offset += edit->removed_size;
        uint64_t gap_kind = random_next(random) % 4;
        if (gap_kind == 1) offset += 1;
        if (gap_kind >= 2) offset += random_next(random) % gap_scale;
    }
    uint64_t undo_group = random_next(random) % 3 == 0 ? driver->next_undo_group : ++driver->next_undo_group;
    driver_apply_edits(driver, edits, made_count, undo_group);
}

// Edits that a document must refuse without changing anything.
static void driver_refused_edits(Driver *driver) {
    Document *document = &driver->document;
    uint64_t *random = &driver->random;
    String text = string_literal("no");
    uint64_t offset = random_next(random) % (document->size + 1);
    DocumentEdit edits[3] = {{offset, 0, text}, {offset, 0, text}, {offset, 0, text}};
    switch (random_next(random) % 5) {
    case 0: edits[0].offset = document->size + 1; break;
    case 1: edits[1].removed_size = document->size - offset + 1; break;
    case 2:
        if (offset == 0) return;
        edits[2].offset = offset - 1;
        break;
    case 3:
        if (offset == document->size) return;
        edits[0].removed_size = 1;
        break;
    default: edits[2].removed_size = UINT64_MAX - offset + 1 + random_next(random) % 2; break;
    }
    driver_apply_edits(driver, edits, 3, ++driver->next_undo_group);
}

static void driver_type(Driver *driver) {
    Document *document = &driver->document;
    uint64_t *random = &driver->random;
    constexpr uint64_t CARET_CAPACITY = 12;
    uint64_t carets[CARET_CAPACITY];
    uint64_t caret_count = random_next(random) % 3 == 0 ? 1 + random_next(random) % CARET_CAPACITY : 1;
    uint64_t offset = random_next(random) % (document->size + 1);
    for (uint64_t index = 0; index < caret_count; index += 1) {
        carets[index] = offset;
        offset = minimum(document->size, offset + random_next(random) % 50);
    }
    uint64_t undo_group = ++driver->next_undo_group;
    for (uint64_t key_count = 1 + random_next(random) % 30; key_count > 0; key_count -= 1) {
        arena_rewind(&driver->arena, 0);
        uint64_t kind = random_next(random) % 20;
        String key =
            kind == 0 ? string_literal("\n") : (kind == 1 ? string_literal("\r") : random_text(random, 1, &driver->arena));
        bool is_backspace = kind == 2 && carets[0] > 0;
        DocumentEdit edits[CARET_CAPACITY];
        uint64_t edit_count = 0;
        for (uint64_t index = 0; index < caret_count; index += 1) {
            if (is_backspace) {
                if (edit_count > 0 && carets[index] - 1 < edits[edit_count - 1].offset + 1) continue;
                edits[edit_count++] = {carets[index] - 1, 1, String{}};
            } else {
                edits[edit_count++] = {carets[index], 0, key};
            }
        }
        if (!driver_apply_edits(driver, edits, edit_count, undo_group)) return;
        if (is_backspace) return;
        for (uint64_t index = 0; index < caret_count; index += 1) carets[index] += (index + 1) * key.size;
    }
}

static void test_random(uint64_t seed, uint64_t original_size, uint64_t size_target, uint64_t round_count) {
    static Driver driver_storage;
    Driver *driver = &driver_storage;
    *driver = {};
    driver->random = seed;
    driver->arena = arena_create(64ull << 20);
    driver->snapshot_arena = arena_create(256ull << 20);
    driver->size_target = size_target;
    Arena original_arena = arena_create(original_size + (1 << 16));
    String original = random_text(&driver->random, original_size, &original_arena);
    CHECK(document_create(&driver->document, original, seed * 1000, nullptr));
    model_create(&driver->model, original);
    CHECK(driver->document.change_sequence == seed * 1000);
    driver_check(driver);

    uint64_t *random = &driver->random;
    for (uint64_t round = 0; round < round_count; round += 1) {
        uint64_t kind = random_next(random) % 100;
        if (kind < 45) {
            driver_random_edits(driver);
        } else if (kind < 60) {
            driver_type(driver);
        } else if (kind < 80) {
            uint64_t limits[6] = {1, 2, 3, 5, 7, UINT64_MAX};
            for (uint64_t count = 1 + random_next(random) % 4; count > 0; count -= 1) {
                driver_undo_or_redo(driver, false, limits[random_next(random) % 6]);
            }
        } else if (kind < 92) {
            uint64_t limits[6] = {1, 2, 3, 5, 7, UINT64_MAX};
            for (uint64_t count = 1 + random_next(random) % 4; count > 0; count -= 1) {
                driver_undo_or_redo(driver, true, limits[random_next(random) % 6]);
            }
        } else if (kind < 96) {
            driver_refused_edits(driver);
        } else if (kind < 98) {
            driver_discard_redo(driver);
        } else {
            driver_take_snapshot(driver);
        }
        if (test_failure_count > 0) {
            printf("random test: seed %llu failed in round %llu\n", (unsigned long long)seed, (unsigned long long)round);
            break;
        }
    }
    driver_check_snapshots(driver);

    const DocumentChange *changes;
    uint64_t change_count;
    CHECK(document_changes_since(&driver->document, driver->document.change_sequence, &changes, &change_count));
    CHECK(change_count == 0);
    CHECK(!document_changes_since(&driver->document, driver->document.change_sequence + 1, &changes, &change_count));
    CHECK(!document_changes_since(&driver->document, seed * 1000 - 1, &changes, &change_count));

    document_destroy(&driver->document);
    Document zero = {};
    CHECK(memcmp(&driver->document, &zero, sizeof(zero)) == 0);
    document_destroy(&driver->document);
    model_destroy(&driver->model);
    arena_destroy(&driver->arena);
    arena_destroy(&driver->snapshot_arena);
    arena_destroy(&original_arena);
}

// Edits shaped after the cases of the estimate that document_apply_edits makes before its first
// change, around a piece chosen at random.
static void driver_shaped_edits(Driver *driver) {
    Document *document = &driver->document;
    uint64_t *random = &driver->random;
    arena_rewind(&driver->arena, 0);
    uint64_t start_offset = minimum(next_piece_start(document, random_next(random) % (document->size + 1)), document->size);
    uint64_t size = document_contiguous_bytes(document, start_offset).size;
    uint64_t next_size = document_contiguous_bytes(document, start_offset + size).size;
    String inserted =
        random_next(random) % 2 == 0 ? String{} : random_text(random, 1 + random_next(random) % 3, &driver->arena);
    DocumentEdit edits[40];
    uint64_t edit_count = 1;
    switch (random_next(random) % 9) {
    case 0: edits[0] = {start_offset, size, inserted}; break;
    case 1: edits[0] = {start_offset, size + next_size, inserted}; break;
    case 2: edits[0] = {start_offset + minimum<uint64_t>(size, 1), size >= 3 ? size - 2 : 0, inserted}; break;
    case 3: edits[0] = {start_offset + size / 2, size - size / 2 + next_size / 2, inserted}; break;
    case 4: edits[0] = {start_offset, 0, random_text(random, 2, &driver->arena)}; break;
    case 5: {
        // Several edits inside one piece, the longest of a few tries.
        for (uint32_t attempt = 0; attempt < 8; attempt += 1) {
            uint64_t other_offset =
                minimum(next_piece_start(document, random_next(random) % (document->size + 1)), document->size);
            uint64_t other_size = document_contiguous_bytes(document, other_offset).size;
            if (other_size > size) {
                start_offset = other_offset;
                size = other_size;
            }
        }
        edit_count = 0;
        for (uint64_t offset = start_offset + 1; offset < start_offset + size && edit_count < 40;
             offset += 1 + random_next(random) % 3) {
            uint64_t removed_size = minimum<uint64_t>(random_next(random) % 2, start_offset + size - offset - 1);
            edits[edit_count++] = {offset, removed_size, random_next(random) % 3 == 0 ? String{} : inserted};
            offset += removed_size;
        }
        break;
    }
    case 6: {
        // Whole pieces removed by one edit, and the same range by one edit per piece.
        bool is_one_edit = random_next(random) % 2 == 0;
        uint64_t offset = start_offset;
        edit_count = 0;
        for (uint64_t count = 2 + random_next(random) % 38; count > 0 && offset < document->size; count -= 1) {
            uint64_t piece_size = document_contiguous_bytes(document, offset).size;
            if (is_one_edit && edit_count == 1) {
                edits[0].removed_size += piece_size;
            } else {
                edits[edit_count++] = {offset, piece_size, inserted};
            }
            offset += piece_size;
        }
        break;
    }
    case 7:
        // Two edits that meet at a piece boundary: the second may extend the last piece the first removes.
        edits[0] = {start_offset, size, String{}};
        edits[1] = {start_offset + size, random_next(random) % 2 == 0 ? 0 : next_size,
                    random_text(random, 2, &driver->arena)};
        edit_count = 2;
        break;
    default: edits[0] = {start_offset + size, 0, inserted}; break;
    }
    driver_apply_edits(driver, edits, edit_count, ++driver->next_undo_group);
}

// Brings the document to DOCUMENT_PIECE_LIMIT, or one piece below it, with insertions inside pieces.
static bool driver_fill_to_piece_limit(Driver *driver) {
    Document *document = &driver->document;
    for (uint32_t attempt = 0; attempt < 10000 && document->piece_count + 2 <= DOCUMENT_PIECE_LIMIT; attempt += 1) {
        DocumentEdit edits[64];
        uint64_t wanted_count = minimum<uint64_t>(64, (DOCUMENT_PIECE_LIMIT - document->piece_count) / 2);
        uint64_t edit_count = 0;
        uint64_t offset = random_next(&driver->random) % (document->size + 1);
        while (offset < document->size && edit_count < wanted_count) {
            uint64_t piece_end_offset = next_piece_start(document, offset);
            if (piece_end_offset - offset >= 2) edits[edit_count++] = {offset + 1, 0, string_literal("+")};
            offset = piece_end_offset;
        }
        if (edit_count > 0 && !driver_apply_edits(driver, edits, edit_count, ++driver->next_undo_group)) return false;
    }
    return document->piece_count + 2 > DOCUMENT_PIECE_LIMIT;
}

// A document of DOCUMENT_PIECE_LIMIT pieces: what is refused there changes nothing, what is
// accepted is right, and undo and one edit that removes whole pieces lead away from the limit.
static void test_piece_limit(uint64_t seed, uint64_t round_count) {
    constexpr uint64_t INSERTION_COUNT = DOCUMENT_PIECE_LIMIT / 2 - 2;
    constexpr uint64_t ORIGINAL_SIZE = 3 * DOCUMENT_PIECE_LIMIT / 2;
    static Driver driver_storage;
    Driver *driver = &driver_storage;
    *driver = {};
    driver->random = seed;
    driver->arena = arena_create(64ull << 20);
    driver->snapshot_arena = arena_create(1ull << 30);
    driver->size_target = 2 * ORIGINAL_SIZE;
    driver->is_large = true;
    driver->next_undo_group = 1000;
    Arena original_arena = arena_create(ORIGINAL_SIZE + (1 << 16));
    String original = random_text(&driver->random, ORIGINAL_SIZE, &original_arena);
    Document *document = &driver->document;
    Model *model = &driver->model;
    CHECK(document_create(document, original, 0, nullptr));

    // One byte behind the first byte of every three: 2 * INSERTION_COUNT + 1 pieces. The model gets
    // the result without the edits, which it would take hours to apply to a flat text.
    Array<DocumentEdit> edits = array_create<DocumentEdit>(DOCUMENT_EDITS_PER_CALL_LIMIT);
    array_append(&edits, DOCUMENT_EDITS_PER_CALL_LIMIT);
    String inserted_texts[2] = {string_literal("\n"), string_literal("-")};
    for (uint64_t first = 0; first < INSERTION_COUNT; first += DOCUMENT_EDITS_PER_CALL_LIMIT) {
        uint64_t edit_count = minimum(DOCUMENT_EDITS_PER_CALL_LIMIT, INSERTION_COUNT - first);
        for (uint64_t index = 0; index < edit_count; index += 1) {
            edits.items[index] = {3 * (first + index) + 1 + first, 0, inserted_texts[(first + index) % 7 == 0 ? 0 : 1]};
        }
        CHECK(document_apply_edits(document, edits.items, edit_count, 0));
    }
    CHECK(document->piece_count == 2 * INSERTION_COUNT + 1);
    model_create(model, String{});
    uint8_t *bytes = array_append(&model->bytes, ORIGINAL_SIZE + INSERTION_COUNT);
    uint64_t size = 0;
    for (uint64_t index = 0; index < ORIGINAL_SIZE; index += 1) {
        bytes[size++] = original.data[index];
        if (index % 3 == 0 && index / 3 < INSERTION_COUNT)
            bytes[size++] = inserted_texts[index / 3 % 7 == 0 ? 0 : 1].data[0];
    }
    CHECK(size == model->bytes.count);
    memcpy(array_append(&model->replayed_bytes, size), bytes, size);
    driver->unmodeled_record_count = INSERTION_COUNT;
    driver_check(driver);

    // In front of everything: one piece more, which makes the count even; then up to the limit.
    DocumentEdit front = {0, 0, string_literal("^")};
    CHECK(driver_apply_edits(driver, &front, 1, ++driver->next_undo_group));
    CHECK(driver_fill_to_piece_limit(driver));
    CHECK(document->piece_count == DOCUMENT_PIECE_LIMIT);
    DocumentEdit refused = {0, 0, string_literal("^")};
    CHECK(!driver_apply_edits(driver, &refused, 1, ++driver->next_undo_group));

    uint64_t *random = &driver->random;
    uint64_t at_limit_count = 0;
    for (uint64_t round = 0; round < round_count && test_failure_count == 0; round += 1) {
        uint64_t kind = random_next(random) % 100;
        if (kind < 30) {
            driver_random_edits(driver);
        } else if (kind < 60) {
            driver_shaped_edits(driver);
        } else if (kind < 65) {
            driver_type(driver);
        } else if (kind < 80) {
            if (model->applied_record_count > 0) driver_undo_or_redo(driver, false, 1 + random_next(random) % 50);
        } else if (kind < 88) {
            driver_undo_or_redo(driver, true, 1 + random_next(random) % 50);
        } else if (kind < 90) {
            driver_take_snapshot(driver);
        } else {
            driver_fill_to_piece_limit(driver);
        }
        at_limit_count += document->piece_count + 2 > DOCUMENT_PIECE_LIMIT ? 1 : 0;
    }
    CHECK(driver->refused_for_pieces_count > round_count / 20 && at_limit_count > round_count / 20);
    driver_check_snapshots(driver);

    // The ways back from the limit.
    CHECK(driver_fill_to_piece_limit(driver));
    CHECK(document->piece_count + 1 >= DOCUMENT_PIECE_LIMIT);
    CHECK(!driver_apply_edits(driver, &refused, 1, ++driver->next_undo_group));
    DocumentEdit one_piece = {0, document_contiguous_bytes(document, 0).size, String{}};
    bool is_below_limit = document->piece_count < DOCUMENT_PIECE_LIMIT;
    CHECK(driver_apply_edits(driver, &one_piece, 1, ++driver->next_undo_group) == is_below_limit);
    if (is_below_limit) driver_undo_or_redo(driver, false, 1);
    uint64_t first_size = document_contiguous_bytes(document, 0).size;
    uint64_t second_size = document_contiguous_bytes(document, first_size).size;
    DocumentEdit two_pieces = {0, first_size + second_size, String{}};
    uint64_t piece_count = document->piece_count;
    CHECK(driver_apply_edits(driver, &two_pieces, 1, ++driver->next_undo_group) && document->piece_count == piece_count - 2);
    driver_undo_or_redo(driver, false, 1);
    CHECK(document->piece_count == piece_count);
    DocumentEdit everything = {0, document->size, string_literal("all")};
    CHECK(driver_apply_edits(driver, &everything, 1, ++driver->next_undo_group) && document->piece_count == 1);
    driver_undo_or_redo(driver, false, 1);
    CHECK(document->piece_count == piece_count);
    // That undo put the pieces back one behind the other, which leaves every leaf but the last
    // at its minimum fill: a document cannot have more leaves.
    CHECK(document->leaves.count >= DOCUMENT_PIECE_LIMIT / (PIECE_NODE_CAPACITY / 2) - 2);
    while (model->applied_record_count > 0 && test_failure_count == 0) driver_undo_or_redo(driver, false, 1000);
    if (driver->unmodeled_record_count > 0) {
        uint64_t undo_group = 1;
        CHECK(document_undo(document, UINT64_MAX, &undo_group) == DocumentUndoResult::Finished && undo_group == 0);
        CHECK(document->size == original.size && document->piece_count == 1);
        document_read(document, 0, model->read_bytes.items, original.size);
        CHECK(memcmp(model->read_bytes.items, original.data, original.size) == 0);
    }
    printf("piece limit: %llu calls refused for pieces, %llu calls forgot undo groups, %llu rounds at the limit\n",
           (unsigned long long)driver->refused_for_pieces_count, (unsigned long long)driver->forgetting_count,
           (unsigned long long)at_limit_count);

    document_destroy(document);
    model_destroy(model);
    array_destroy(&edits);
    arena_destroy(&driver->arena);
    arena_destroy(&driver->snapshot_arena);
    arena_destroy(&original_arena);
}

// A small document whose history is driven past DOCUMENT_UNDO_EDIT_LIMIT (typing at many carets:
// few pieces per edit) or past DOCUMENT_UNDO_PIECE_LIMIT (edits that replace thousands of pieces),
// with the model following every call. What the document forgets are whole undo groups from the old
// end, and all that is left can be undone and redone. With `is_one_group` every call belongs to
// the same undo group until the history is full of it: that call is refused, and the next one, of
// another undo group, forgets the whole history.
static void test_forgetting(uint64_t seed, bool is_for_undo_pieces, bool is_one_group) {
    constexpr uint64_t EDIT_CAPACITY = 2048;
    static Driver driver_storage;
    static DocumentEdit edits[EDIT_CAPACITY];
    Driver *driver = &driver_storage;
    *driver = {};
    driver->random = seed;
    driver->arena = arena_create(64ull << 20);
    driver->snapshot_arena = arena_create(256ull << 20);
    driver->is_large = true;
    uint64_t *random = &driver->random;
    Arena text_arena = arena_create(1 << 20);
    String text = random_text(random, 1 << 16, &text_arena);
    CHECK(document_create(&driver->document, {text.data, 4001}, 0, nullptr));
    model_create(&driver->model, {text.data, 4001});
    Document *document = &driver->document;

    uint64_t calls_per_undo_group = 1 + seed % 4;
    uint64_t call_count = 0;
    uint64_t applied_edit_count = 0;
    while (driver->forgetting_count < 2 && call_count < 100000 && test_failure_count == 0) {
        call_count += 1;
        uint64_t undo_group = is_one_group ? driver->refused_for_history_count : call_count / calls_per_undo_group;
        uint64_t kind = random_next(random) % 100;
        // An insertion is one edit and is assumed to need four pieces of history.
        uint64_t record_room = DOCUMENT_UNDO_EDIT_LIMIT - document->applied_undo_record_count;
        uint64_t undo_piece_room = (DOCUMENT_UNDO_PIECE_LIMIT - document->undo_pieces.count) / 4;
        uint64_t room = minimum(record_room, undo_piece_room);
        if (room < 2 * EDIT_CAPACITY) {
            // Up to a limit of the history and one call past it: all but two of the insertions that
            // still fit, then one at a time, so that the call that no longer fits is found exactly.
            uint64_t edit_count = clamp<uint64_t>(room > 2 ? room - 2 : 1, 1, minimum(EDIT_CAPACITY, document->size / 2));
            for (uint64_t index = 0; index < edit_count; index += 1) {
                edits[index] = {2 * index, 0, {text.data + random_next(random) % 60000, 1}};
            }
            applied_edit_count += driver_apply_edits(driver, edits, edit_count, undo_group) ? edit_count : 0;
        } else if (document->size > 7000 || (is_for_undo_pieces && document->piece_count > 3500)) {
            // One edit replaces most of the document and all the pieces in it.
            uint64_t offset = random_next(random) % 3;
            uint64_t kept_size = random_next(random) % 3;
            DocumentEdit edit = {
                offset, document->size - offset - kept_size, {text.data + random_next(random) % 30000, 4000}};
            applied_edit_count += driver_apply_edits(driver, &edit, 1, undo_group) ? 1 : 0;
        } else if (kind < 2 && call_count > 20 && !is_one_group) {
            uint64_t limits[3] = {1000, 100000, UINT64_MAX};
            driver_undo_or_redo(driver, false, limits[random_next(random) % 3]);
            if (random_next(random) % 3 != 0) driver_undo_or_redo(driver, true, limits[random_next(random) % 3]);
        } else if (is_for_undo_pieces) {
            // Insertions inside pieces: each makes three pieces of one.
            uint64_t edit_count = 0;
            uint64_t offset = 1 + random_next(random) % 2;
            while (offset < document->size && edit_count < EDIT_CAPACITY) {
                edits[edit_count++] = {
                    offset, random_next(random) % 9 == 0 ? 1ull : 0ull, {text.data + random_next(random) % 60000, 1}};
                offset += 2 + random_next(random) % 2;
            }
            applied_edit_count += driver_apply_edits(driver, edits, edit_count, undo_group) ? edit_count : 0;
        } else {
            // Keys typed at many carets: one copy of the key for all carets, and after the first key
            // every caret extends its piece.
            uint64_t caret_count = 1 + random_next(random) % 600;
            uint64_t stride = 1 + document->size / caret_count;
            for (uint64_t index = 0; index < caret_count; index += 1)
                edits[index] = {minimum(document->size, index * stride), 0, String{}};
            for (uint64_t key_count = 1 + random_next(random) % 12; key_count > 0 && test_failure_count == 0;
                 key_count -= 1) {
                String key = {text.data + random_next(random) % 60000, 1};
                for (uint64_t index = 0; index < caret_count; index += 1) edits[index].inserted = key;
                if (!driver_apply_edits(driver, edits, caret_count, undo_group)) break;
                applied_edit_count += caret_count;
                for (uint64_t index = 0; index < caret_count; index += 1) edits[index].offset += (index + 1) * key.size;
                call_count += 1;
            }
        }
        if (call_count % 512 == 0) driver_take_snapshot(driver);
    }
    CHECK(driver->forgetting_count == 2);
    CHECK(is_for_undo_pieces ? driver->forgetting_for_undo_pieces_count == 2 : driver->forgetting_for_edits_count == 2);
    CHECK(driver->document.undo_records.count < applied_edit_count);
    CHECK(driver->refused_for_history_count == (is_one_group ? 2 : 0));
    printf("forgetting: %llu edits applied in %llu calls; forgot %llu times for the count of edits and %llu times for the "
           "pieces of the history; %llu calls refused for the history; %llu records and %llu pieces of history left\n",
           (unsigned long long)applied_edit_count, (unsigned long long)call_count,
           (unsigned long long)driver->forgetting_for_edits_count,
           (unsigned long long)driver->forgetting_for_undo_pieces_count,
           (unsigned long long)driver->refused_for_history_count, (unsigned long long)document->undo_records.count,
           (unsigned long long)document->undo_pieces.count);

    // The model has the same history left: both come to its old end with the same call.
    driver_check_snapshots(driver);
    driver->snapshot_count = 0;
    uint64_t record_count = document->undo_records.count;
    while (driver->model.applied_record_count > 0 && test_failure_count == 0) driver_undo_or_redo(driver, false, UINT64_MAX);
    CHECK(document->applied_undo_record_count == 0 && document->undo_records.count == record_count);
    driver_undo_or_redo(driver, false, UINT64_MAX);
    check_all(document, &driver->model, random, CheckLevel::Thorough);
    while (driver->model.applied_record_count < driver->model.records.count && test_failure_count == 0) {
        driver_undo_or_redo(driver, true, 100000);
    }
    CHECK(document->applied_undo_record_count == record_count);
    driver_undo_or_redo(driver, true, UINT64_MAX);
    check_all(document, &driver->model, random, CheckLevel::Thorough);

    document_destroy(&driver->document);
    model_destroy(&driver->model);
    arena_destroy(&driver->arena);
    arena_destroy(&driver->snapshot_arena);
    arena_destroy(&text_arena);
}

// A thread that reads the snapshot it is given over and over, up to the last byte that was written
// when the snapshot was taken, while the document is typed on right behind that byte.
constexpr uint64_t FRONTIER_SIZE = 16;
constexpr uint32_t FRONTIER_READ_COUNT = 2000;

struct FrontierReader {
    DocumentSnapshot snapshot;
    uint64_t content_hash;
    // The last bytes of the added store that belong to a piece of the snapshot, and a copy of them.
    const uint8_t *frontier_bytes;
    uint8_t expected_frontier_bytes[FRONTIER_SIZE];
    uint64_t frontier_size;
    Array<uint64_t> expected_line_hashes;
    Array<uint64_t> line_hashes;
    Arena arena;
    // Odd while `snapshot` and what is expected of it may be read by the thread.
    std::atomic<uint64_t> wanted_generation;
    std::atomic<uint64_t> started_generation;
    std::atomic<uint64_t> seen_generation;
    std::atomic<bool> should_stop;
    std::atomic<uint64_t> pass_count;
    std::atomic<uint64_t> mismatch_count;
    pthread_t thread;
};

static uint64_t snapshot_content_hash(const DocumentSnapshot *snapshot) {
    uint64_t hash = snapshot->size;
    for (uint64_t piece_index = 0; piece_index < snapshot->piece_count; piece_index += 1) {
        String bytes = document_snapshot_piece_bytes(snapshot, piece_index);
        hash = hash_uint64(hash ^ hash_bytes(bytes.data, bytes.size));
    }
    return hash;
}

static void *frontier_reader_run(void *argument) {
    FrontierReader *reader = (FrontierReader *)argument;
    while (!reader->should_stop.load()) {
        uint64_t generation = reader->wanted_generation.load();
        if (generation % 2 == 1) {
            // First the bytes next to the ones that the edit after the snapshot writes, over and
            // over while that edit is made: a byte that is wrong for an instant is seen here.
            reader->started_generation.store(generation);
            const volatile uint8_t *frontier_bytes = reader->frontier_bytes;
            uint8_t difference = 0;
            for (uint32_t repeat = 0; repeat < FRONTIER_READ_COUNT; repeat += 1) {
                for (uint64_t index = 0; index < reader->frontier_size; index += 1) {
                    difference |= (uint8_t)(frontier_bytes[index] ^ reader->expected_frontier_bytes[index]);
                }
            }
            array_clear(&reader->line_hashes);
            bool is_equal = difference == 0 && snapshot_content_hash(&reader->snapshot) == reader->content_hash &&
                            document_snapshot_hash_lines(&reader->snapshot, &reader->line_hashes, nullptr) &&
                            reader->line_hashes.count == reader->expected_line_hashes.count &&
                            memcmp(reader->line_hashes.items, reader->expected_line_hashes.items,
                                   reader->line_hashes.count * sizeof(uint64_t)) == 0;
            if (!is_equal) reader->mismatch_count.fetch_add(1);
            reader->pass_count.fetch_add(1);
        }
        reader->seen_generation.store(generation);
    }
    return nullptr;
}

// Takes the snapshot away from the thread, which may be in the middle of reading it.
static void frontier_reader_pause(FrontierReader *reader) {
    uint64_t generation = reader->wanted_generation.load();
    if (generation % 2 == 1) {
        generation += 1;
        reader->wanted_generation.store(generation);
    }
    while (reader->seen_generation.load() != generation) {}
}

static void frontier_reader_give_snapshot(FrontierReader *reader, const Document *document) {
    frontier_reader_pause(reader);
    arena_rewind(&reader->arena, 0);
    CHECK(document_snapshot_create(&reader->snapshot, document, &reader->arena));
    reader->content_hash = snapshot_content_hash(&reader->snapshot);
    array_clear(&reader->expected_line_hashes);
    CHECK(document_snapshot_hash_lines(&reader->snapshot, &reader->expected_line_hashes, nullptr));
    CHECK(reader->expected_line_hashes.count == document_line_count(document));
    uint64_t frontier_end_offset = 0;
    for (uint64_t piece_index = 0; piece_index < reader->snapshot.piece_count; piece_index += 1) {
        const Piece *piece = &reader->snapshot.pieces[piece_index];
        if (piece->is_added) frontier_end_offset = maximum<uint64_t>(frontier_end_offset, piece->store_offset + piece->size);
    }
    reader->frontier_size = minimum(frontier_end_offset, FRONTIER_SIZE);
    reader->frontier_bytes = reader->snapshot.added_data + frontier_end_offset - reader->frontier_size;
    memcpy(reader->expected_frontier_bytes, reader->frontier_bytes, reader->frontier_size);
    uint64_t generation = reader->wanted_generation.load() + 1;
    reader->wanted_generation.store(generation);
    // The edits go on only when the thread is reading.
    while (reader->started_generation.load() != generation) {}
}

// The bytes a snapshot reads lie right in front of the bytes that the next insertion writes, in
// the same page and often in the same word: a new snapshot every few edits, read by two threads
// while typing extends the piece that ends where the added store ends.
static void test_snapshots_at_the_end_of_the_added_store(uint64_t seed, uint64_t round_count) {
    constexpr uint32_t READER_COUNT = 2;
    FrontierReader readers[READER_COUNT] = {};
    uint64_t random = seed;
    Arena text_arena = arena_create(8ull << 20);
    String original = random_text(&random, 5000, &text_arena);
    String inserted = random_text(&random, 200000, &text_arena);
    Document document;
    CHECK(document_create(&document, original, 0, nullptr));
    for (uint32_t index = 0; index < READER_COUNT; index += 1) {
        FrontierReader *reader = &readers[index];
        reader->arena = arena_create(64ull << 20);
        reader->expected_line_hashes = array_create<uint64_t>(1 << 22);
        reader->line_hashes = array_create<uint64_t>(1 << 22);
        CHECK(pthread_create(&reader->thread, nullptr, frontier_reader_run, reader) == 0);
    }

    uint64_t typing_offset = document.size / 2;
    uint64_t failure_count = 0;
    for (uint64_t round = 0; round < round_count; round += 1) {
        if (round % 7 == 0) frontier_reader_give_snapshot(&readers[round / 7 % READER_COUNT], &document);
        uint64_t kind = random_next(&random) % 100;
        if (document.size > (4ull << 20)) kind = 97;
        if (kind < 70) {
            // Typing: the bytes go behind the last byte of the added store and into the piece that ends there.
            DocumentEdit edit = {
                typing_offset, 0, {inserted.data + random_next(&random) % (inserted.size - 3), 1 + round % 3}};
            if (!document_apply_edits(&document, &edit, 1, round / 16)) failure_count += 1;
            typing_offset += edit.inserted.size;
        } else if (kind < 80) {
            // Enough to fill pages, which become read-only under the readers.
            uint64_t size = 1 + random_next(&random) % 40000;
            typing_offset = random_next(&random) % (document.size + 1);
            DocumentEdit edit = {typing_offset, 0, {inserted.data + random_next(&random) % (inserted.size - size), size}};
            if (!document_apply_edits(&document, &edit, 1, round / 16)) failure_count += 1;
            typing_offset += size;
        } else if (kind < 90) {
            uint64_t offset = random_next(&random) % (document.size + 1);
            DocumentEdit edit = {offset, minimum<uint64_t>(document.size - offset, random_next(&random) % 300), String{}};
            if (!document_apply_edits(&document, &edit, 1, round / 16)) failure_count += 1;
            typing_offset = offset;
        } else if (kind < 96) {
            uint64_t undo_group = 0;
            if (random_next(&random) % 3 == 0) {
                document_redo(&document, UINT64_MAX, &undo_group);
            } else {
                document_undo(&document, UINT64_MAX, &undo_group);
            }
            typing_offset = minimum(typing_offset, document.size);
        } else {
            DocumentEdit edit = {0, document.size, original};
            if (!document_apply_edits(&document, &edit, 1, round / 16)) failure_count += 1;
            typing_offset = document.size;
        }
    }
    CHECK(failure_count == 0);
    for (uint32_t index = 0; index < READER_COUNT; index += 1) {
        FrontierReader *reader = &readers[index];
        while (reader->pass_count.load() < 3) {}
        reader->should_stop.store(true);
        CHECK(pthread_join(reader->thread, nullptr) == 0);
        CHECK(reader->mismatch_count.load() == 0);
        CHECK(snapshot_content_hash(&reader->snapshot) == reader->content_hash);
        array_destroy(&reader->expected_line_hashes);
        array_destroy(&reader->line_hashes);
        arena_destroy(&reader->arena);
    }
    document_destroy(&document);
    arena_destroy(&text_arena);
}

// Arguments, all optional, for hunting with other seeds: first seed, seed count, rounds per seed,
// rounds at the piece limit, snapshot rounds, and which of the history tests run (0 for none).
// A snapshot whose piece list does not fit into the arena is refused and leaves the arena as it was.
static void test_snapshot_in_a_full_arena() {
    static uint8_t text[4096];
    for (uint64_t index = 0; index < sizeof(text); index += 1) text[index] = (uint8_t)('a' + index % 26);
    Document document = {};
    CHECK(document_create(&document, {text, sizeof(text)}, 0, nullptr));
    uint8_t newline = '\n';
    for (uint64_t offset = 100; offset < 4000; offset += 100) {
        DocumentEdit edit = {offset, 0, {&newline, 1}};
        CHECK(document_apply_edits(&document, &edit, 1, offset));
    }
    uint64_t pieces_size = document.piece_count * sizeof(Piece);
    Arena arena = arena_create(1 << 16);
    CHECK(arena.reserved_size > 2 * pieces_size);
    // Room for all pieces but one.
    CHECK(arena_allocate(&arena, arena.reserved_size - pieces_size + sizeof(Piece), alignof(Piece)) != nullptr);
    uint64_t used_size = arena.used_size;
    DocumentSnapshot snapshot = {};
    CHECK(!document_snapshot_create(&snapshot, &document, &arena));
    CHECK(arena.used_size == used_size);
    arena_rewind(&arena, used_size - sizeof(Piece));
    CHECK(document_snapshot_create(&snapshot, &document, &arena));
    CHECK(arena.used_size == arena.reserved_size);
    CHECK(snapshot.piece_count == document.piece_count && snapshot.size == document.size);
    uint64_t offset = 0;
    for (uint64_t piece_index = 0; piece_index < snapshot.piece_count; piece_index += 1) {
        String bytes = document_snapshot_piece_bytes(&snapshot, piece_index);
        String document_bytes = document_contiguous_bytes(&document, offset);
        CHECK(bytes.data == document_bytes.data && bytes.size == document_bytes.size);
        offset += bytes.size;
    }
    CHECK(offset == document.size);
    arena_destroy(&arena);
    document_destroy(&document);
}

int main(int argument_count, char **arguments) {
    uint64_t values[6] = {1, 8, 300, 300, 30000, 1};
    if (!IS_OPTIMIZED_BUILD) {
        values[1] = 4;
        values[2] = 150;
        values[3] = 60;
        values[4] = 5000;
        values[5] = 0;
    }
    for (int index = 1; index < argument_count && index <= 6; index += 1)
        values[index - 1] = strtoull(arguments[index], nullptr, 10);
    uint64_t first_seed = values[0];
    test_snapshot_in_a_full_arena();
    for (uint64_t seed = first_seed; seed < first_seed + values[1]; seed += 1) {
        uint64_t original_sizes[4] = {0, 300, 20000, 150000};
        uint64_t size_targets[3] = {2000, 30000, 200000};
        test_random(seed, original_sizes[seed % 4], size_targets[seed % 3], values[2]);
        if (test_failure_count > 0) break;
    }
    if (test_failure_count == 0 && values[3] > 0) test_piece_limit(first_seed, values[3]);
    if (test_failure_count == 0 && values[5] > 0) test_forgetting(first_seed, false, false);
    if (test_failure_count == 0 && values[5] > 0) test_forgetting(first_seed + 1, true, false);
    if (test_failure_count == 0 && values[5] > 0) test_forgetting(first_seed + 2, false, true);
    if (test_failure_count == 0 && values[5] > 0) test_forgetting(first_seed + 3, true, true);
    if (test_failure_count == 0 && values[4] > 0) test_snapshots_at_the_end_of_the_added_store(first_seed, values[4]);
    return test_finish("text_document_model");
}
