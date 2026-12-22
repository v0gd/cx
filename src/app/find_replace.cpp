#include "app/find_replace.h"

constexpr uint32_t FIND_REPLACE_MATCH_CAPACITY = 2048;
// A gap of n bytes is in bucket bit_width(n): bucket 0 holds the gaps of no bytes, bucket k the
// gaps from 2^(k-1) up to 2^k - 1. Gaps smaller than 2^k are the buckets 0 to k.
constexpr uint32_t FIND_REPLACE_BUCKET_COUNT = 65;

struct GapHistogram {
    uint64_t counts[FIND_REPLACE_BUCKET_COUNT];
    uint64_t sizes[FIND_REPLACE_BUCKET_COUNT];
};

static uint32_t gap_bucket(uint64_t gap_size) {
    return gap_size == 0 ? 0 : 64 - (uint32_t)__builtin_clzll(gap_size);
}

// One pass over the matches of a request, some per step.
struct MatchWalk {
    const FindReplaceRequest *request;
    DocumentSnapshotSearchPosition position;
    uint64_t next_offset;
    uint64_t match_offsets[FIND_REPLACE_MATCH_CAPACITY];
    uint32_t match_count;
};

// Searches the next range. False when the snapshot was searched to its end before the call.
static bool match_walk_step(MatchWalk *walk, JobControl *control) {
    const FindReplaceRequest *request = walk->request;
    uint64_t size = request->snapshot.size;
    if (walk->next_offset >= size) return false;
    uint64_t start_offset = walk->next_offset;
    uint64_t end_offset = start_offset + minimum(FIND_REPLACE_RANGE_SIZE, size - start_offset);
    walk->match_count = document_snapshot_search_matches(&request->snapshot, request->pattern, request->options,
                                                         start_offset, end_offset, &walk->position, walk->match_offsets,
                                                         FIND_REPLACE_MATCH_CAPACITY, &walk->next_offset);
    job_control_add_done_size(control, walk->next_offset - start_offset);
    return true;
}

// Reads ascending ranges of a snapshot.
struct SnapshotReader {
    const DocumentSnapshot *snapshot;
    uint64_t piece_index;
    uint64_t piece_offset;   // the offset of the snapshot at which that piece starts
};

// Copies [start_offset, end_offset), which lies inside the snapshot and at or behind the start of
// the range read before it.
static void snapshot_reader_read(SnapshotReader *reader, uint64_t start_offset, uint64_t end_offset, uint8_t *bytes) {
    const DocumentSnapshot *snapshot = reader->snapshot;
    uint64_t offset = start_offset;
    while (offset < end_offset) {
        ASSERT(reader->piece_index < snapshot->piece_count);
        String piece = document_snapshot_piece_bytes(snapshot, reader->piece_index);
        uint64_t piece_end_offset = reader->piece_offset + piece.size;
        if (piece_end_offset <= offset) {
            reader->piece_index += 1;
            reader->piece_offset = piece_end_offset;
            continue;
        }
        uint64_t size = minimum(end_offset, piece_end_offset) - offset;
        memcpy(bytes, piece.data + (offset - reader->piece_offset), size);
        bytes += size;
        offset += size;
    }
}

FindReplaceResult find_replace_plan_create(FindReplacePlan *plan, const FindReplaceRequest *request, Arena *arena,
                                           JobControl *control) {
    *plan = {};
    uint64_t pattern_size = request->pattern.size;
    uint64_t replacement_size = request->replacement.size;
    job_control_set_total_size(control, 2 * request->snapshot.size);

    GapHistogram histogram = {};
    uint64_t match_count = 0;
    uint64_t previous_end_offset = 0;
    MatchWalk walk = {};
    walk.request = request;
    while (match_walk_step(&walk, control)) {
        if (job_control_is_cancel_requested(control)) return FindReplaceResult::Cancelled;
        for (uint32_t index = 0; index < walk.match_count; index += 1) {
            uint64_t match_offset = walk.match_offsets[index];
            if (match_count > 0) {
                uint32_t bucket = gap_bucket(match_offset - previous_end_offset);
                histogram.counts[bucket] += 1;
                histogram.sizes[bucket] += match_offset - previous_end_offset;
            }
            match_count += 1;
            previous_end_offset = match_offset + pattern_size;
        }
    }
    plan->match_count = match_count;
    if (match_count == 0) return FindReplaceResult::NoMatches;

    // The buckets [0, joined_bucket_count) are joined.
    uint32_t joined_bucket_count = 0;
    uint64_t edit_count_limit = match_count;
    uint64_t joined_size = 0;
    while (edit_count_limit > FIND_REPLACE_EDIT_LIMIT && joined_bucket_count < FIND_REPLACE_BUCKET_COUNT - 1) {
        edit_count_limit -= histogram.counts[joined_bucket_count];
        joined_size += histogram.sizes[joined_bucket_count];
        joined_bucket_count += 1;
    }
    plan->joined_gap_size = joined_bucket_count == 0 ? 0 : 1ull << (joined_bucket_count - 1);
    uint64_t text_size = 0;
    bool is_too_large = replacement_size > FIND_REPLACE_REPLACEMENT_SIZE_LIMIT ||
                        __builtin_mul_overflow(match_count, replacement_size, &text_size) ||
                        __builtin_add_overflow(text_size, joined_size, &text_size);
    plan->text_size = is_too_large ? UINT64_MAX : text_size;
    if (is_too_large || text_size > FIND_REPLACE_TEXT_SIZE_LIMIT) return FindReplaceResult::TextTooLarge;
    if (text_size > request->added_room) return FindReplaceResult::NoRoomInDocument;

    uint64_t used_size = arena->used_size;
    uint64_t edit_capacity = minimum(match_count, edit_count_limit + text_size / (FIND_REPLACE_EDIT_TEXT_SIZE / 2) + 1);
    DocumentEdit *edits = arena_allocate_array<DocumentEdit>(arena, edit_capacity);
    uint8_t *text = edits != nullptr ? arena_allocate(arena, text_size, 1) : nullptr;
    if (text == nullptr) {
        arena_rewind(arena, used_size);
        return FindReplaceResult::ArenaFull;
    }

    uint64_t edit_count = 0;
    uint64_t written_size = 0;
    previous_end_offset = 0;
    SnapshotReader reader = {&request->snapshot, 0, 0};
    walk = {};
    walk.request = request;
    while (match_walk_step(&walk, control)) {
        if (job_control_is_cancel_requested(control)) {
            arena_rewind(arena, used_size);
            return FindReplaceResult::Cancelled;
        }
        for (uint32_t index = 0; index < walk.match_count; index += 1) {
            uint64_t match_offset = walk.match_offsets[index];
            uint64_t gap_size = match_offset - previous_end_offset;
            DocumentEdit *edit = edit_count > 0 ? &edits[edit_count - 1] : nullptr;
            bool is_joined = edit != nullptr && gap_bucket(gap_size) < joined_bucket_count &&
                             edit->inserted.size + gap_size + replacement_size <= FIND_REPLACE_EDIT_TEXT_SIZE;
            if (is_joined) {
                ASSERT(written_size + gap_size + replacement_size <= text_size);
                snapshot_reader_read(&reader, previous_end_offset, match_offset, text + written_size);
                written_size += gap_size;
                edit->removed_size += gap_size + pattern_size;
                edit->inserted.size += gap_size + replacement_size;
            } else {
                ASSERT(edit_count < edit_capacity && written_size + replacement_size <= text_size);
                edit = &edits[edit_count];
                edit_count += 1;
                *edit = {match_offset, pattern_size, {text + written_size, replacement_size}};
            }
            if (replacement_size > 0) memcpy(text + written_size, request->replacement.data, replacement_size);
            written_size += replacement_size;
            previous_end_offset = match_offset + pattern_size;
        }
    }
    plan->edits = edits;
    plan->edit_count = (uint32_t)edit_count;
    return FindReplaceResult::Ok;
}
