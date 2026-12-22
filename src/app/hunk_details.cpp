#include "app/editor_area_internal.h"

// Above this much use a drop returns the physical memory; below it the pages are simply used again.
constexpr uint64_t HUNK_DETAILS_RELEASE_SIZE = 4ull << 20;

void hunk_details_create(HunkDetails *details) {
    *details = {};
    details->arena = arena_create(HUNK_DETAILS_ARENA_SIZE);
    details->details = array_create<HunkDetail>(HUNK_DETAIL_LIMIT);
}

void hunk_details_destroy(HunkDetails *details) {
    arena_destroy(&details->arena);
    array_destroy(&details->details);
    *details = {};
}

static void hunk_details_drop(HunkDetails *details) {
    bool should_release = details->arena.used_size > HUNK_DETAILS_RELEASE_SIZE;
    arena_rewind(&details->arena, 0);
    if (should_release) arena_release_unused(&details->arena);
    array_clear(&details->details);
}

void hunk_details_follow(HunkDetails *details, uint64_t hunks_generation) {
    if (details->hunks_generation == hunks_generation) return;
    hunk_details_drop(details);
    details->hunks_generation = hunks_generation;
}

static bool hunk_is_before(const DiffHunk *a, const DiffHunk *b) {
    if (a->document_first_line != b->document_first_line) return a->document_first_line < b->document_first_line;
    return a->base_first_line < b->base_first_line;
}

static bool hunk_equals(const DiffHunk *a, const DiffHunk *b) {
    return a->base_first_line == b->base_first_line && a->base_line_count == b->base_line_count &&
           a->document_first_line == b->document_first_line && a->document_line_count == b->document_line_count;
}

// The index of the first detail that is not before `hunk`.
static uint64_t hunk_details_lower_bound(const HunkDetails *details, const DiffHunk *hunk) {
    uint64_t low = 0;
    uint64_t high = details->details.count;
    while (low < high) {
        uint64_t middle = low + (high - low) / 2;
        if (hunk_is_before(&details->details.items[middle].hunk, hunk)) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return low;
}

const HunkDetail *hunk_details_find(const HunkDetails *details, const DiffHunk *hunk) {
    uint64_t index = hunk_details_lower_bound(details, hunk);
    if (index == details->details.count || !hunk_equals(&details->details.items[index].hunk, hunk)) return nullptr;
    return &details->details.items[index];
}

static bool frame_has_budget(const HunkDetailsFrame *frame) {
    return !frame->has_worked || time_now_nanoseconds() - frame->start_nanoseconds < frame->budget_nanoseconds;
}

// The first `size_limit` bytes of the content of `line`. False when `scratch` is full.
static bool document_line_read(const Document *document, uint64_t line, uint64_t size_limit, Arena *scratch, String *text) {
    LineRange range = document_line_range(document, line);
    uint64_t size = minimum(range.content_end_offset - range.start_offset, size_limit);
    return document_range_text(document, range.start_offset, range.start_offset + size, scratch, text);
}

enum struct HunkDetailStep : uint8_t {
    Done,
    NoRoom,      // the arena or the array of the details is full
    NoScratch,
};

// Pairs the lines of `hunk` and inserts its detail at `index`.
static HunkDetailStep hunk_details_add(HunkDetails *details, const Layout *layout, const DiffHunk *hunk, uint64_t index,
                                       Arena *scratch) {
    uint32_t base_line_count = (uint32_t)hunk->base_line_count;
    uint32_t document_line_count = (uint32_t)hunk->document_line_count;
    uint32_t pair_capacity = minimum(base_line_count, document_line_count);
    if (details->details.count == details->details.capacity) return HunkDetailStep::NoRoom;

    uint64_t scratch_used_size = scratch->used_size;
    String *base_lines = arena_allocate_array<String>(scratch, base_line_count);
    String *document_lines = arena_allocate_array<String>(scratch, document_line_count);
    bool has_lines = base_lines != nullptr && document_lines != nullptr;
    for (uint32_t line = 0; line < base_line_count && has_lines; line += 1) {
        has_lines = document_line_read(layout->base_document, hunk->base_first_line + line, DIFF_PAIRING_LINE_SIZE_LIMIT,
                                       scratch, &base_lines[line]);
    }
    for (uint32_t line = 0; line < document_line_count && has_lines; line += 1) {
        has_lines = document_line_read(layout->document, hunk->document_first_line + line, DIFF_PAIRING_LINE_SIZE_LIMIT,
                                       scratch, &document_lines[line]);
    }
    // With less scratch diff_pair_lines pairs nothing, which would pass for a hunk without pairs.
    if (!has_lines || scratch->reserved_size - scratch->used_size < DIFF_PAIRING_SCRATCH_SIZE) {
        arena_rewind(scratch, scratch_used_size);
        return HunkDetailStep::NoScratch;
    }

    uint64_t arena_used_size = details->arena.used_size;
    DiffLinePair *pairs = arena_allocate_array<DiffLinePair>(&details->arena, pair_capacity);
    uint32_t pair_count = 0;
    IntralineDiff *pair_diffs = nullptr;
    if (pairs != nullptr) {
        pair_count =
            diff_pair_lines(base_lines, base_line_count, document_lines, document_line_count, scratch, pairs, pair_capacity);
        if (pair_count == 0 && base_line_count == 1 && document_line_count == 1) {
            pairs[0] = {0, 0};
            pair_count = 1;
        }
        if (pair_count > 0) pair_diffs = arena_allocate_array<IntralineDiff>(&details->arena, pair_count);
    }
    arena_rewind(scratch, scratch_used_size);
    if (pairs == nullptr || (pair_count > 0 && pair_diffs == nullptr)) {
        arena_rewind(&details->arena, arena_used_size);
        return HunkDetailStep::NoRoom;
    }
    HunkDetail *detail = array_insert(&details->details, index);
    if (detail == nullptr) {
        arena_rewind(&details->arena, arena_used_size);
        return HunkDetailStep::NoRoom;
    }
    detail->hunk = *hunk;
    detail->pairs = pairs;
    detail->pair_diffs = pair_diffs;
    detail->pair_count = pair_count;
    return HunkDetailStep::Done;
}

// The ranges cover both lines whole, which is what diff_intraline says of lines that have too
// little in common.
static bool intraline_diff_is_whole_lines(const IntralineDiff *diff, String base_text, String document_text) {
    uint64_t base_size = 0;
    uint64_t document_size = 0;
    for (uint32_t index = 0; index < diff->base_range_count; index += 1) {
        base_size += diff->base_ranges[index].end_offset - diff->base_ranges[index].start_offset;
    }
    for (uint32_t index = 0; index < diff->document_range_count; index += 1) {
        document_size += diff->document_ranges[index].end_offset - diff->document_ranges[index].start_offset;
    }
    return base_size == base_text.size && document_size == document_text.size;
}

// Compares the next pair of `detail`.
static HunkDetailStep hunk_detail_compare_pair(HunkDetails *details, const Layout *layout, HunkDetail *detail,
                                               Arena *scratch) {
    DiffLinePair pair = detail->pairs[detail->compared_pair_count];
    uint64_t base_line = detail->hunk.base_first_line + pair.base_line;
    uint64_t document_line = detail->hunk.document_first_line + pair.document_line;
    uint64_t scratch_used_size = scratch->used_size;
    // One byte more than is compared tells a line at the limit from a longer one.
    String base_text = {};
    String document_text = {};
    bool has_lines =
        document_line_read(layout->base_document, base_line, DIFF_INTRALINE_SIZE_LIMIT + 1, scratch, &base_text) &&
        document_line_read(layout->document, document_line, DIFF_INTRALINE_SIZE_LIMIT + 1, scratch, &document_text);
    if (!has_lines) {
        arena_rewind(scratch, scratch_used_size);
        return HunkDetailStep::NoScratch;
    }
    IntralineDiff diff = {};
    HunkDetailStep step = HunkDetailStep::Done;
    if (base_text.size <= DIFF_INTRALINE_SIZE_LIMIT && document_text.size <= DIFF_INTRALINE_SIZE_LIMIT) {
        uint64_t arena_used_size = details->arena.used_size;
        if (!diff_intraline(base_text, document_text, &details->arena, &diff)) {
            step = HunkDetailStep::NoRoom;
        } else if (diff.base_range_count > HUNK_DETAIL_RANGE_LIMIT || diff.document_range_count > HUNK_DETAIL_RANGE_LIMIT ||
                   (detail->hunk.base_line_count == 1 && detail->hunk.document_line_count == 1 &&
                    intraline_diff_is_whole_lines(&diff, base_text, document_text))) {
            arena_rewind(&details->arena, arena_used_size);
            diff = {};
        }
    }
    arena_rewind(scratch, scratch_used_size);
    if (step != HunkDetailStep::Done) return step;
    detail->pair_diffs[detail->compared_pair_count] = diff;
    detail->compared_pair_count += 1;
    return HunkDetailStep::Done;
}

HunkDetailsResult hunk_details_compute(HunkDetails *details, const Layout *layout, const DiffHunk *hunk, Arena *scratch,
                                       HunkDetailsFrame *frame) {
    if (hunk->base_line_count == 0 || hunk->document_line_count == 0) return HunkDetailsResult::Complete;
    if (hunk->base_line_count > DIFF_PAIRING_LINE_LIMIT || hunk->document_line_count > DIFF_PAIRING_LINE_LIMIT) {
        return HunkDetailsResult::Complete;
    }
    while (true) {
        uint64_t index = hunk_details_lower_bound(details, hunk);
        bool is_found = index < details->details.count && hunk_equals(&details->details.items[index].hunk, hunk);
        HunkDetailStep step = HunkDetailStep::Done;
        if (!is_found) {
            if (!frame_has_budget(frame)) return HunkDetailsResult::Outstanding;
            step = hunk_details_add(details, layout, hunk, index, scratch);
            frame->has_worked = true;
        }
        HunkDetail *detail = step == HunkDetailStep::Done ? &details->details.items[index] : nullptr;
        while (detail != nullptr && detail->compared_pair_count < detail->pair_count) {
            if (!frame_has_budget(frame)) return HunkDetailsResult::Outstanding;
            step = hunk_detail_compare_pair(details, layout, detail, scratch);
            frame->has_worked = true;
            if (step != HunkDetailStep::Done) break;
        }
        if (step == HunkDetailStep::Done) return HunkDetailsResult::Complete;
        // Too little scratch now is too little in the next frame: asking for one would never end.
        if (step == HunkDetailStep::NoScratch) return HunkDetailsResult::Complete;
        if (frame->has_dropped) {
            // What one frame shows fits into an empty arena, so this is a hunk the arena never
            // holds: it keeps what it has, so that no frame tries again.
            if (detail != nullptr) detail->compared_pair_count = detail->pair_count;
            return HunkDetailsResult::Complete;
        }
        hunk_details_drop(details);
        frame->has_dropped = true;
    }
}
