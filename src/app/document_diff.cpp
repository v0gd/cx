#include "app/document_diff.h"

#include "text/line_hash.h"

uint64_t document_diffed_line_count(const Document *document) {
    uint8_t last_byte = '\n';
    if (document->size > 0) document_read(document, document->size - 1, &last_byte, 1);
    return document->newline_count + (last_byte == '\n' ? 0 : 1);
}

// Makes the hashes of the lines of a text (text/line_hash.h), whose last byte is `last_byte` or
// which is empty, those of the lines a diff counts.
static void line_hashes_keep_diffed(Array<uint64_t> *hashes, bool is_empty, uint8_t last_byte) {
    if (is_empty || last_byte == '\n') {
        hashes->count -= 1;
    } else {
        hashes->items[hashes->count - 1] = ~hashes->items[hashes->count - 1];
    }
}

DiffBaseResult diff_base_create(DiffBase *base, String text, JobControl *control) {
    *base = {};
    job_control_set_total_size(control, text.size * 2);
    if (!document_create(&base->document, text, 0, control)) return DiffBaseResult::Cancelled;
    uint64_t line_count = document_line_count(&base->document);
    if (line_count > DOCUMENT_DIFF_LINE_LIMIT) {
        document_destroy(&base->document);
        return DiffBaseResult::TooManyLines;
    }
    base->hashes = array_create<uint64_t>(line_count);
    if (!text_hash_lines(text, &base->hashes, control)) {
        diff_base_destroy(base);
        return DiffBaseResult::Cancelled;
    }
    line_hashes_keep_diffed(&base->hashes, text.size == 0, text.size > 0 ? text.data[text.size - 1] : 0);
    return DiffBaseResult::Ok;
}

void diff_base_destroy(DiffBase *base) {
    document_destroy(&base->document);
    array_destroy(&base->hashes);
    *base = {};
}

void document_diff_create(DocumentDiff *diff) {
    document_diff_create_with_hunk_capacity(diff, DOCUMENT_DIFF_HUNK_LIMIT);
}

void document_diff_create_with_hunk_capacity(DocumentDiff *diff, uint64_t hunk_capacity) {
    *diff = {};
    hunk_capacity = maximum<uint64_t>(hunk_capacity, 1);
    diff->hunks = array_create<DiffHunk>(hunk_capacity);
    diff->staged_hunks = array_create<DiffHunk>(hunk_capacity);
    diff->refine_hashes = array_create<uint64_t>(DOCUMENT_DIFF_REFINE_LINE_LIMIT);
    diff->refine_hunks = array_create<DiffHunk>(DOCUMENT_DIFF_REFINE_LINE_LIMIT + 1);
}

void document_diff_destroy(DocumentDiff *diff) {
    array_destroy(&diff->hunks);
    array_destroy(&diff->staged_hunks);
    array_destroy(&diff->refine_hashes);
    array_destroy(&diff->refine_hunks);
    *diff = {};
}

// The count says nothing about the memory behind it: a change may have joined a million hunks into
// one, and hunks that waited at the end of the array have left their pages there. Releasing costs
// one system call, which a dropped diff or an installed compute result can afford.
static void hunks_clear(Array<DiffHunk> *hunks) {
    array_clear(hunks);
    array_release_unused(hunks);
}

static void document_diff_drop_hunks(DocumentDiff *diff, bool needs_compute) {
    hunks_clear(&diff->hunks);
    diff->has_hunks = false;
    diff->touched_range_count = 0;
    diff->needs_compute = needs_compute;
    diff->hunks_generation += 1;
}

// The one hunk of a document whose file is not at the base. Returns false when it found no room.
static bool document_diff_add_every_line(DocumentDiff *diff, const Document *document) {
    uint64_t line_count = document_diffed_line_count(document);
    array_clear(&diff->hunks);
    if (line_count == 0) return true;
    DiffHunk *hunk = array_append(&diff->hunks);
    if (hunk == nullptr) return false;
    *hunk = {0, 0, 0, line_count};
    return true;
}

void document_diff_set_base(DocumentDiff *diff, const Document *document, DiffBaseKind base_kind, uint64_t base_line_count) {
    document_diff_drop_hunks(diff, base_kind == DiffBaseKind::Present);
    diff->base_kind = base_kind;
    diff->base_line_count = base_kind == DiffBaseKind::Present ? base_line_count : 0;
    diff->followed_change_sequence = document->change_sequence;
    if (base_kind == DiffBaseKind::Absent) diff->has_hunks = document_diff_add_every_line(diff, document);
}

// Takes the empty last lines of the two texts, which follow counts as lines that a change replaced,
// out of the last hunk: no other hunk can hold them.
static void hunks_keep_diffed_lines(Array<DiffHunk> *hunks, uint64_t base_line_count, uint64_t document_line_count) {
    if (hunks->count == 0) return;
    DiffHunk *hunk = &hunks->items[hunks->count - 1];
    if (hunk->base_first_line + hunk->base_line_count > base_line_count) {
        hunk->base_first_line = minimum(hunk->base_first_line, base_line_count);
        hunk->base_line_count = base_line_count - hunk->base_first_line;
    }
    if (hunk->document_first_line + hunk->document_line_count > document_line_count) {
        hunk->document_first_line = minimum(hunk->document_first_line, document_line_count);
        hunk->document_line_count = document_line_count - hunk->document_first_line;
    }
    if (hunk->base_line_count + hunk->document_line_count == 0) hunks->count -= 1;
}

// A touched empty last line has widened the last hunk, which ends in front of that line once it
// holds diffed lines only: the last range reaches back to the line in front, where refine finds the hunk.
static void touched_ranges_keep_diffed_lines(DocumentLineRange *ranges, uint32_t *range_count,
                                             uint64_t document_line_count) {
    if (*range_count == 0) return;
    DocumentLineRange *range = &ranges[*range_count - 1];
    if (range->first_line + range->line_count <= document_line_count) return;
    if (document_line_count == 0) {
        *range_count -= 1;
        return;
    }
    range->first_line = minimum(range->first_line, document_line_count - 1);
    range->line_count = document_line_count - range->first_line;
    if (*range_count < 2) return;
    DocumentLineRange *previous = range - 1;
    if (previous->first_line + previous->line_count < range->first_line) return;
    previous->line_count = document_line_count - previous->first_line;
    *range_count -= 1;
}

// Carries the touched ranges across one change and adds the lines the change left behind.
static void touched_ranges_apply_change(DocumentLineRange *ranges, uint32_t *range_count, uint64_t first_line,
                                        uint64_t removed_newline_count, uint64_t inserted_newline_count) {
    DocumentLineRange result[DOCUMENT_DIFF_TOUCHED_RANGE_LIMIT + 1];
    uint32_t result_count = 0;
    uint64_t removed_end_line = first_line + removed_newline_count + 1;
    // Unsigned wrap-around makes one addition serve both directions.
    uint64_t line_shift = inserted_newline_count - removed_newline_count;
    uint64_t changed_first_line = first_line;
    uint64_t changed_end_line = first_line + inserted_newline_count + 1;
    bool is_changed_appended = false;
    for (uint32_t index = 0; index < *range_count; index++) {
        DocumentLineRange range = ranges[index];
        uint64_t end_line = range.first_line + range.line_count;
        if (end_line < first_line) {
            result[result_count++] = range;
        } else if (range.first_line > removed_end_line) {
            if (!is_changed_appended) {
                result[result_count++] = {changed_first_line, changed_end_line - changed_first_line};
                is_changed_appended = true;
            }
            result[result_count++] = {range.first_line + line_shift, range.line_count};
        } else {
            changed_first_line = minimum(changed_first_line, range.first_line);
            if (end_line > removed_end_line) changed_end_line = end_line + line_shift;
        }
    }
    if (!is_changed_appended) result[result_count++] = {changed_first_line, changed_end_line - changed_first_line};

    if (result_count > DOCUMENT_DIFF_TOUCHED_RANGE_LIMIT) {
        uint32_t nearest = 0;
        uint64_t nearest_distance = UINT64_MAX;
        for (uint32_t index = 0; index + 1 < result_count; index++) {
            uint64_t distance = result[index + 1].first_line - (result[index].first_line + result[index].line_count);
            if (distance < nearest_distance) {
                nearest = index;
                nearest_distance = distance;
            }
        }
        result[nearest].line_count =
            result[nearest + 1].first_line + result[nearest + 1].line_count - result[nearest].first_line;
        for (uint32_t index = nearest + 1; index + 1 < result_count; index++) result[index] = result[index + 1];
        result_count -= 1;
    }
    memcpy(ranges, result, result_count * sizeof(DocumentLineRange));
    *range_count = result_count;
}

// Hunks while they are changed in many places. Every change of the whole array that adds a line or
// alters the number of hunks moves all hunks behind it, which is quadratic for the changes of one
// document_apply_edits call with many edits. So the hunks behind the place of the last change wait
// at the end of the array's memory, their document lines lacking `tail_line_shift`, and a change
// moves only the hunks between its place and that of the change before it.
struct HunksGap {
    Array<DiffHunk> *hunks;   // the hunks in front; its capacity ends where the waiting hunks start
    uint64_t capacity;
    uint64_t tail_count;
    uint64_t tail_line_shift;
    uint64_t moved_hunk_count;
};

static uint64_t hunks_count_starting_until(const DiffHunk *hunks, uint64_t hunk_count, uint64_t line_shift,
                                           uint64_t last_line) {
    uint64_t count = 0;
    uint64_t search_end = hunk_count;
    while (count < search_end) {
        uint64_t middle = count + (search_end - count) / 2;
        if (hunks[middle].document_first_line + line_shift <= last_line) {
            count = middle + 1;
        } else {
            search_end = middle;
        }
    }
    return count;
}

static uint64_t hunks_count_ending_before(const DiffHunk *hunks, uint64_t hunk_count, uint64_t line) {
    uint64_t count = 0;
    uint64_t search_end = hunk_count;
    while (count < search_end) {
        uint64_t middle = count + (search_end - count) / 2;
        if (hunks[middle].document_first_line + hunks[middle].document_line_count < line) {
            count = middle + 1;
        } else {
            search_end = middle;
        }
    }
    return count;
}

// Leaves in front exactly the hunks that start at or before `last_line`. Returns false when that
// takes more work than one call may do.
static bool hunks_gap_move(HunksGap *gap, uint64_t last_line) {
    Array<DiffHunk> *hunks = gap->hunks;
    DiffHunk *tail = hunks->items + (gap->capacity - gap->tail_count);
    uint64_t returning_count = hunks_count_starting_until(tail, gap->tail_count, gap->tail_line_shift, last_line);
    uint64_t kept_count =
        returning_count > 0 ? hunks->count : hunks_count_starting_until(hunks->items, hunks->count, 0, last_line);
    uint64_t leaving_count = hunks->count - kept_count;
    if (returning_count + leaving_count > DOCUMENT_DIFF_FOLLOW_WORK_LIMIT - gap->moved_hunk_count) return false;
    gap->moved_hunk_count += returning_count + leaving_count;

    if (returning_count > 0) {
        DiffHunk *returned = hunks->items + hunks->count;
        memmove(returned, tail, returning_count * sizeof(DiffHunk));
        for (uint64_t index = 0; index < returning_count; index++)
            returned[index].document_first_line += gap->tail_line_shift;
        hunks->count += returning_count;
        gap->tail_count -= returning_count;
    }
    if (leaving_count > 0) {
        DiffHunk *left = tail - leaving_count;
        memmove(left, hunks->items + kept_count, leaving_count * sizeof(DiffHunk));
        for (uint64_t index = 0; index < leaving_count; index++) left[index].document_first_line -= gap->tail_line_shift;
        hunks->count = kept_count;
        gap->tail_count += leaving_count;
    }
    hunks->capacity = gap->capacity - gap->tail_count;
    return true;
}

static void hunks_gap_close(HunksGap *gap) {
    Array<DiffHunk> *hunks = gap->hunks;
    DiffHunk *returned = hunks->items + hunks->count;
    memmove(returned, hunks->items + (gap->capacity - gap->tail_count), gap->tail_count * sizeof(DiffHunk));
    for (uint64_t index = 0; index < gap->tail_count; index++) returned[index].document_first_line += gap->tail_line_shift;
    hunks->count += gap->tail_count;
    hunks->capacity = gap->capacity;
    gap->tail_count = 0;
}

// Applies changes to hunks and touched ranges. Returns false, with `hunks` holding nothing of use,
// when the hunks do not fit or DOCUMENT_DIFF_FOLLOW_WORK_LIMIT is exceeded.
static bool hunks_follow_changes(Array<DiffHunk> *hunks, const DocumentChange *changes, uint64_t change_count,
                                 DocumentLineRange *touched_ranges, uint32_t *touched_range_count) {
    HunksGap gap = {};
    gap.hunks = hunks;
    gap.capacity = hunks->capacity;
    uint64_t followed_count = 0;
    for (; followed_count < change_count; followed_count++) {
        uint64_t first_line = changes[followed_count].first_line;
        uint64_t removed_newline_count = changes[followed_count].removed_newline_count;
        uint64_t inserted_newline_count = changes[followed_count].inserted_newline_count;
        // The last line at which a hunk can start and still touch the replaced lines.
        uint64_t last_line;
        if (__builtin_add_overflow(first_line, removed_newline_count, &last_line) ||
            __builtin_add_overflow(last_line, 1, &last_line)) {
            break;
        }
        bool is_alone = gap.tail_count == 0 && followed_count + 1 == change_count;
        bool is_inside_one_hunk = false;
        if (!is_alone && removed_newline_count == inserted_newline_count) {
            const DiffHunk *tail = hunks->items + (gap.capacity - gap.tail_count);
            uint64_t touched_end = hunks_count_starting_until(hunks->items, hunks->count, 0, last_line);
            uint64_t first_touched = hunks_count_ending_before(hunks->items, touched_end, first_line);
            is_inside_one_hunk =
                touched_end - first_touched == 1 &&
                hunks_count_starting_until(tail, minimum<uint64_t>(gap.tail_count, 1), gap.tail_line_shift, last_line) == 0;
        }
        // The only change of a call, and a change that stays inside one hunk without adding or
        // removing a line, are applied where the hunks are: that moves as few of them as can be.
        if (!is_alone && !is_inside_one_hunk && !hunks_gap_move(&gap, last_line)) break;
        if (!diff_hunks_apply_change(hunks, first_line, removed_newline_count, inserted_newline_count)) break;
        if (!is_alone) gap.tail_line_shift += inserted_newline_count - removed_newline_count;
        touched_ranges_apply_change(touched_ranges, touched_range_count, first_line, removed_newline_count,
                                    inserted_newline_count);
    }
    hunks_gap_close(&gap);
    return followed_count == change_count;
}

void document_diff_follow(DocumentDiff *diff, const Document *document) {
    bool is_hunk_missing = diff->base_kind == DiffBaseKind::Absent && !diff->has_hunks;
    if (diff->followed_change_sequence == document->change_sequence && !is_hunk_missing) return;
    if (diff->base_kind == DiffBaseKind::Absent) {
        diff->has_hunks = document_diff_add_every_line(diff, document);
        diff->hunks_generation += 1;
    }
    if (diff->base_kind == DiffBaseKind::Present) {
        const DocumentChange *changes;
        uint64_t change_count;
        if (diff->has_hunks) {
            bool is_followed =
                document_changes_since(document, diff->followed_change_sequence, &changes, &change_count) &&
                hunks_follow_changes(&diff->hunks, changes, change_count, diff->touched_ranges, &diff->touched_range_count);
            if (is_followed) {
                uint64_t line_count = document_diffed_line_count(document);
                hunks_keep_diffed_lines(&diff->hunks, diff->base_line_count, line_count);
                touched_ranges_keep_diffed_lines(diff->touched_ranges, &diff->touched_range_count, line_count);
                diff->hunks_generation += 1;
            } else {
                document_diff_drop_hunks(diff, true);
            }
        }
        diff->needs_compute = true;
    }
    diff->followed_change_sequence = document->change_sequence;
}

// Lines [first_line, first_line + line_count) with their line terminators; line_count is not 0.
static uint64_t document_lines_size(const Document *document, uint64_t first_line, uint64_t line_count) {
    LineRange first_range = document_line_range(document, first_line);
    LineRange last_range = line_count == 1 ? first_range : document_line_range(document, first_line + line_count - 1);
    return last_range.end_offset - first_range.start_offset;
}

static void touched_ranges_remove_lines_before(DocumentDiff *diff, uint64_t end_line) {
    uint32_t removed_count = 0;
    while (removed_count < diff->touched_range_count) {
        DocumentLineRange *range = &diff->touched_ranges[removed_count];
        if (range->first_line >= end_line) break;
        if (range->first_line + range->line_count > end_line) {
            range->line_count -= end_line - range->first_line;
            range->first_line = end_line;
            break;
        }
        removed_count += 1;
    }
    diff->touched_range_count -= removed_count;
    memmove(diff->touched_ranges, diff->touched_ranges + removed_count,
            diff->touched_range_count * sizeof(DocumentLineRange));
}

// Replaces hunk `hunk_index`, which is within the refine limits, by the hunks diff_lines finds in it.
static void document_diff_refine_hunk(DocumentDiff *diff, const Document *document, const DiffBase *base,
                                      uint64_t hunk_index, Arena *scratch, HunksGap *gap, uint64_t *resized_hunk_count) {
    Array<DiffHunk> *hunks = &diff->hunks;
    DiffHunk hunk = hunks->items[hunk_index];
    uint64_t *hashes = array_append(&diff->refine_hashes, hunk.document_line_count);
    if (hashes == nullptr || diff->refine_hunks.capacity == 0) {
        diff->needs_compute = true;
        return;
    }
    for (uint64_t line = 0; line < hunk.document_line_count; line++) {
        hashes[line] = document_hash_line(document, hunk.document_first_line + line);
    }
    // The last line of the document is in a hunk only when it has content and no newline.
    if (hunk.document_first_line + hunk.document_line_count == document_line_count(document)) {
        hashes[hunk.document_line_count - 1] = ~hashes[hunk.document_line_count - 1];
    }
    Array<DiffHunk> *found_hunks = &diff->refine_hunks;
    if (!diff_lines(base->hashes.items + hunk.base_first_line, hunk.base_line_count, hashes, hunk.document_line_count,
                    DOCUMENT_DIFF_REFINE_WORK_LIMIT, scratch, found_hunks, nullptr)) {
        diff->needs_compute = true;
    }
    for (uint64_t index = 0; index < found_hunks->count; index++) {
        found_hunks->items[index].base_first_line += hunk.base_first_line;
        found_hunks->items[index].document_first_line += hunk.document_first_line;
    }

    bool is_same = found_hunks->count == 1 && memcmp(&found_hunks->items[0], &hunk, sizeof(DiffHunk)) == 0;
    if (!is_same) {
        bool has_room = true;
        if (found_hunks->count != 1) {
            // The first hunk of a call that vanishes or splits moves the hunks behind it once, as
            // cheap as it gets. From the second on they wait at the end until the call is over.
            if (*resized_hunk_count > 0 && gap->tail_count == 0) hunks_gap_move(gap, hunk.document_first_line);
            *resized_hunk_count += 1;
        }
        if (found_hunks->count == 0) {
            array_remove(hunks, hunk_index);
        } else if (found_hunks->count > 1) {
            has_room = array_insert(hunks, hunk_index + 1, found_hunks->count - 1) != nullptr;
        }
        if (has_room) {
            if (found_hunks->count > 0)
                memcpy(hunks->items + hunk_index, found_hunks->items, found_hunks->count * sizeof(DiffHunk));
            diff->hunks_generation += 1;
        } else {
            diff->needs_compute = true;
        }
    }
    array_clear(&diff->refine_hashes);
    array_clear(found_hunks);
}

bool document_diff_refine(DocumentDiff *diff, const Document *document, const DiffBase *base, uint64_t line_limit,
                          Arena *scratch) {
    bool is_refinable = diff->base_kind == DiffBaseKind::Present && diff->has_hunks &&
                        diff->followed_change_sequence == document->change_sequence;
    if (!is_refinable) return diff->touched_range_count > 0;
    Array<DiffHunk> *hunks = &diff->hunks;
    HunksGap gap = {};
    gap.hunks = hunks;
    gap.capacity = hunks->capacity;
    uint64_t resized_hunk_count = 0;
    uint64_t cost = 0;
    while (diff->touched_range_count > 0 && cost < line_limit) {
        DocumentLineRange range = diff->touched_ranges[0];
        uint64_t range_end_line = range.first_line + range.line_count;
        // The first hunk with lines behind the start of the range. While hunks wait at the end, the
        // ones in front lie before every touched range that is left.
        uint64_t hunk_index = hunks_count_ending_before(hunks->items, hunks->count, range.first_line + 1);
        if (hunk_index == hunks->count && gap.tail_count > 0) {
            const DiffHunk *tail = hunks->items + (gap.capacity - gap.tail_count);
            uint64_t tail_index = hunks_count_ending_before(tail, gap.tail_count, range.first_line + 1);
            if (tail_index < gap.tail_count) {
                if (!hunks_gap_move(&gap, tail[tail_index].document_first_line)) break;
                hunk_index = hunks->count - 1;
            }
        }
        if (hunk_index == hunks->count || hunks->items[hunk_index].document_first_line >= range_end_line) {
            touched_ranges_remove_lines_before(diff, range_end_line);
            continue;
        }

        DiffHunk hunk = hunks->items[hunk_index];
        cost += hunk.base_line_count + hunk.document_line_count;
        if (hunk.base_line_count > 0 && hunk.document_line_count > 0) {
            // A base that is not the one the hunks were made from must not be read out of bounds.
            bool is_within_limits = hunk.base_line_count <= DOCUMENT_DIFF_REFINE_LINE_LIMIT &&
                                    hunk.document_line_count <= DOCUMENT_DIFF_REFINE_LINE_LIMIT &&
                                    hunk.base_first_line <= base->hashes.count &&
                                    hunk.base_line_count <= base->hashes.count - hunk.base_first_line &&
                                    base->hashes.count == diff->base_line_count;
            uint64_t document_size = 0;
            if (is_within_limits) {
                document_size = document_lines_size(document, hunk.document_first_line, hunk.document_line_count);
                is_within_limits = document_size <= DOCUMENT_DIFF_REFINE_SIZE_LIMIT &&
                                   document_lines_size(&base->document, hunk.base_first_line, hunk.base_line_count) <=
                                       DOCUMENT_DIFF_REFINE_SIZE_LIMIT;
            }
            if (is_within_limits) {
                cost += document_size / DOCUMENT_DIFF_REFINE_SIZE_PER_LINE;
                cost += minimum(hunk.base_line_count * hunk.document_line_count, DOCUMENT_DIFF_REFINE_WORK_LIMIT) /
                        DOCUMENT_DIFF_REFINE_WORK_PER_LINE;
                document_diff_refine_hunk(diff, document, base, hunk_index, scratch, &gap, &resized_hunk_count);
            } else {
                diff->needs_compute = true;
            }
        }
        touched_ranges_remove_lines_before(diff, hunk.document_first_line + hunk.document_line_count);
    }
    hunks_gap_close(&gap);
    return diff->touched_range_count > 0;
}

DocumentDiffResult document_diff_compute(const DocumentSnapshot *snapshot, const DiffBase *base, uint64_t work_limit,
                                         Array<DiffHunk> *hunks, JobControl *control) {
    ASSERT(hunks->count < hunks->capacity);
    uint64_t line_count = snapshot->newline_count + 1;
    if (line_count > DOCUMENT_DIFF_LINE_LIMIT) return DocumentDiffResult::TooManyLines;
    job_control_set_total_size(control, snapshot->size);

    uint64_t first_hunk = hunks->count;
    DocumentDiffResult result = DocumentDiffResult::Cancelled;
    Array<uint64_t> hashes = array_create<uint64_t>(line_count);
    if (document_snapshot_hash_lines(snapshot, &hashes, control)) {
        uint8_t last_byte = 0;
        for (uint64_t piece_index = snapshot->piece_count; piece_index > 0; piece_index -= 1) {
            String bytes = document_snapshot_piece_bytes(snapshot, piece_index - 1);
            if (bytes.size == 0) continue;
            last_byte = bytes.data[bytes.size - 1];
            break;
        }
        line_hashes_keep_diffed(&hashes, snapshot->size == 0, last_byte);
        Arena scratch = arena_create((base->hashes.count + line_count) * DIFF_SCRATCH_SIZE_PER_LINE);
        bool is_exact = diff_lines(base->hashes.items, base->hashes.count, hashes.items, hashes.count, work_limit, &scratch,
                                   hunks, control);
        arena_destroy(&scratch);
        if (is_exact) {
            result = DocumentDiffResult::Ok;
        } else if (!job_control_is_cancel_requested(control)) {
            result = hunks->count == hunks->capacity ? DocumentDiffResult::TooManyHunks : DocumentDiffResult::Coarse;
        }
    }
    array_destroy(&hashes);
    if (result == DocumentDiffResult::Cancelled) hunks->count = first_hunk;
    return result;
}

// Applies to the staged hunks, a compute result made at `change_sequence`, what the document has
// changed since and makes them the hunks of `diff`, or drops them.
static bool document_diff_install_staged_hunks(DocumentDiff *diff, const Document *document, uint64_t change_sequence) {
    const DocumentChange *changes;
    uint64_t change_count;
    DocumentLineRange touched_ranges[DOCUMENT_DIFF_TOUCHED_RANGE_LIMIT];
    uint32_t touched_range_count = 0;
    Array<DiffHunk> *staged_hunks = &diff->staged_hunks;
    bool is_staged = document_changes_since(document, change_sequence, &changes, &change_count) &&
                     hunks_follow_changes(staged_hunks, changes, change_count, touched_ranges, &touched_range_count);
    if (is_staged && change_count > 0) {
        uint64_t line_count = document_diffed_line_count(document);
        hunks_keep_diffed_lines(staged_hunks, diff->base_line_count, line_count);
        touched_ranges_keep_diffed_lines(touched_ranges, &touched_range_count, line_count);
    }
    if (is_staged && staged_hunks->count > 0) {
        // Hunks made from another document would send the layout beyond the lines of this one.
        const DiffHunk *last_hunk = &staged_hunks->items[staged_hunks->count - 1];
        uint64_t line_count = document_diffed_line_count(document);
        is_staged = last_hunk->document_first_line <= line_count &&
                    last_hunk->document_line_count <= line_count - last_hunk->document_first_line;
    }
    if (!is_staged) {
        hunks_clear(staged_hunks);
        diff->needs_compute = true;
        return false;
    }

    Array<DiffHunk> previous_hunks = diff->hunks;
    diff->hunks = *staged_hunks;
    diff->staged_hunks = previous_hunks;
    hunks_clear(&diff->staged_hunks);
    memcpy(diff->touched_ranges, touched_ranges, touched_range_count * sizeof(DocumentLineRange));
    diff->touched_range_count = touched_range_count;
    diff->has_hunks = true;
    diff->followed_change_sequence = document->change_sequence;
    if (change_count > 0) diff->needs_compute = true;
    diff->hunks_generation += 1;
    return true;
}

bool document_diff_set_hunks(DocumentDiff *diff, const Document *document, const DiffHunk *hunks, uint64_t hunk_count,
                             uint64_t change_sequence) {
    if (diff->base_kind != DiffBaseKind::Present) return false;
    const DocumentChange *changes;
    uint64_t change_count;
    Array<DiffHunk> *staged_hunks = &diff->staged_hunks;
    array_clear(staged_hunks);
    if (!document_changes_since(document, change_sequence, &changes, &change_count) || hunk_count > staged_hunks->capacity) {
        hunks_clear(staged_hunks);
        diff->needs_compute = true;
        return false;
    }
    if (hunk_count > 0) {
        memcpy(staged_hunks->items, hunks, hunk_count * sizeof(DiffHunk));
        staged_hunks->count = hunk_count;
    }
    return document_diff_install_staged_hunks(diff, document, change_sequence);
}

bool document_diff_take_hunks(DocumentDiff *diff, const Document *document, Array<DiffHunk> *hunks,
                              uint64_t change_sequence) {
    if (diff->base_kind != DiffBaseKind::Present) return false;
    if (hunks->capacity != diff->staged_hunks.capacity) {
        bool is_installed = document_diff_set_hunks(diff, document, hunks->items, hunks->count, change_sequence);
        array_clear(hunks);
        return is_installed;
    }
    Array<DiffHunk> taken_hunks = *hunks;
    *hunks = diff->staged_hunks;
    array_clear(hunks);
    diff->staged_hunks = taken_hunks;
    return document_diff_install_staged_hunks(diff, document, change_sequence);
}
