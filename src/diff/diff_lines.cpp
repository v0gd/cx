#include "diff/diff.h"

// Lines between two looks at the job control: well below a millisecond of any pass.
constexpr uint64_t DIFF_LINES_CONTROL_INTERVAL = 1 << 16;

constexpr uint32_t DIFF_LINES_NO_CLASS = INVALID_INDEX;
// A region of at most DIFF_LINES_ANCHOR_REGION_LINE_LIMIT lines is split at a run of equal lines
// that goes through a rare line: one whose class forms at most DIFF_LINES_ANCHOR_PAIR_LIMIT pairs of
// a base line and a document line inside the region. Every such split costs up to that many looks
// at each line of the region and may match a single line, which is why larger regions are split at
// their unique lines only, all of them in one pass.
constexpr uint64_t DIFF_LINES_ANCHOR_PAIR_LIMIT = 16;
constexpr uint64_t DIFF_LINES_ANCHOR_REGION_LINE_LIMIT = 1024;
// Slots looked at per line, on average, before the table of classes gives up. Hashes fill it so
// evenly that a line needs two or three; only values that are not hashes can need this many.
constexpr uint64_t DIFF_LINES_PROBE_LIMIT_PER_LINE = 32;
// A shortest edit script of n changed lines is found after n / 2 edits, rounded up, from each end.
// A region gets a shortest script when the search for it takes no more rounds than this. Otherwise
// it is split at its anchors. A region without anchors is searched for as many rounds as the work
// allows, never fewer than this, and cut where the search stands then.
constexpr uint64_t DIFF_LINES_SCRIPT_ROUND_LIMIT = DIFF_LINES_SHORT_SCRIPT_LINE_COUNT / 2;
// Work per line of a region that one round of a search is taken to cost before a cut has shown
// what it costs there.
constexpr uint64_t DIFF_LINES_CUT_WORK_PER_ROUND = 4;
// When a region is cut in two the smaller part is taken first, so the parts waiting on the stack at
// least halve from one to the next, and 32 bits of line numbers cannot need more.
constexpr uint32_t DIFF_LINES_REGION_STACK_CAPACITY = 40;

struct DiffLinesSlot {
    uint64_t hash;
    uint32_t stored_class;   // class + 1; 0 marks a free slot, so that 0 - 1 reads as DIFF_LINES_NO_CLASS
};

// How the lines of one class lie inside the region with the number `region`.
struct DiffLinesClass {
    uint32_t region;
    uint32_t base_first_line;
    uint32_t base_line_count;
    uint32_t document_first_line;
    uint32_t document_line_count;
};

// Unmatched lines of both sides between two matched pairs; the end lines are exclusive.
struct DiffLinesRegion {
    uint32_t base_start_line;
    uint32_t base_end_line;
    uint32_t document_start_line;
    uint32_t document_end_line;
};

// The lines left between the common prefix and the common suffix, which is all the passes below
// look at. Line numbers are relative to the first line behind the prefix and fit 32 bits.
struct DiffLinesState {
    const uint64_t *base_hashes;
    const uint64_t *document_hashes;
    uint32_t base_line_count;
    uint32_t document_line_count;
    uint64_t prefix_line_count;
    uint64_t suffix_line_count;
    // One byte per line: 1 when the line has an equal partner on the other side. The matched lines
    // of both sides pair up in order, so the partner itself is not stored.
    uint8_t *base_is_matched;
    uint8_t *document_is_matched;
    uint64_t matched_line_count;
    // Lines are equal exactly when their classes are equal. Every line of the side with fewer lines
    // has a class; a line of the other side that equals none of them has DIFF_LINES_NO_CLASS.
    uint32_t *base_classes;
    uint32_t *document_classes;
    DiffLinesClass *classes;
    uint32_t class_count;
    uint32_t region_count;   // number of the region whose classes were counted last
    // Per base line, one other base line: the next line of its class inside the region that was
    // counted last or, while the unique lines of that region are sorted, the unique line before it.
    uint32_t *base_links;
    uint64_t work_left;
    // The part of work_left that is kept for the regions below the one being resolved.
    uint64_t work_reserved;
    uint64_t work_until_control;
    JobControl *control;
    bool is_complete;
    // Set together with a false is_complete when it was the work that ran out.
    bool is_out_of_work;
    // Searches that were cut for lack of work: with any, the hunks are not those of unlimited work.
    uint64_t cut_count;
};

// Accounts for `work` units about to be done. False when the work limit does not cover them or the
// job is cancelled: the caller then leaves what it was about to do undone.
static bool diff_lines_spend_work(DiffLinesState *state, uint64_t work) {
    if (!state->is_complete) return false;
    if (work > state->work_left - state->work_reserved) {
        state->is_out_of_work = true;
        state->is_complete = false;
        return false;
    }
    state->work_left -= work;
    if (work >= state->work_until_control) {
        state->work_until_control = DIFF_LINES_CONTROL_INTERVAL;
        if (job_control_is_cancel_requested(state->control)) state->is_complete = false;
    } else {
        state->work_until_control -= work;
    }
    return state->is_complete;
}

static uint64_t diff_lines_common_prefix(const uint64_t *base_hashes, const uint64_t *document_hashes, uint64_t line_limit,
                                         JobControl *control, bool *is_complete) {
    uint64_t line = 0;
    while (line < line_limit) {
        if (job_control_is_cancel_requested(control)) {
            *is_complete = false;
            return line;
        }
        uint64_t chunk_line_count = minimum(line_limit - line, DIFF_LINES_CONTROL_INTERVAL);
        if (memcmp(base_hashes + line, document_hashes + line, chunk_line_count * sizeof(uint64_t)) != 0) break;
        line += chunk_line_count;
    }
    while (line < line_limit && base_hashes[line] == document_hashes[line]) line += 1;
    return line;
}

static uint64_t diff_lines_common_suffix(const uint64_t *base_hashes_end, const uint64_t *document_hashes_end,
                                         uint64_t line_limit, JobControl *control, bool *is_complete) {
    uint64_t line_count = 0;
    while (line_count < line_limit) {
        if (job_control_is_cancel_requested(control)) {
            *is_complete = false;
            return line_count;
        }
        uint64_t chunk_line_count = minimum(line_limit - line_count, DIFF_LINES_CONTROL_INTERVAL);
        uint64_t chunk_end = line_count + chunk_line_count;
        if (memcmp(base_hashes_end - chunk_end, document_hashes_end - chunk_end, chunk_line_count * sizeof(uint64_t)) != 0)
            break;
        line_count = chunk_end;
    }
    while (line_count < line_limit && *(base_hashes_end - line_count - 1) == *(document_hashes_end - line_count - 1)) {
        line_count += 1;
    }
    return line_count;
}

static void diff_lines_match_pair(DiffLinesState *state, uint32_t base_line, uint32_t document_line) {
    state->base_is_matched[base_line] = 1;
    state->document_is_matched[document_line] = 1;
    state->matched_line_count += 1;
}

static bool diff_lines_is_cancelled_at(DiffLinesState *state, uint64_t line) {
    if (line % DIFF_LINES_CONTROL_INTERVAL != 0 || !job_control_is_cancel_requested(state->control)) return false;
    state->is_complete = false;
    return true;
}

// Gives equal lines equal classes through a table that holds every distinct hash of the side with
// fewer lines once, so that a line occurring a million times is found in the first slot probed
// each time. False when `scratch` is too small, the job is cancelled, or the hashes collide so
// often that the pass would not stay linear (DIFF_LINES_PROBE_LIMIT_PER_LINE).
static bool diff_lines_assign_classes(DiffLinesState *state, Arena *scratch) {
    bool is_base_inserted = state->base_line_count <= state->document_line_count;
    const uint64_t *inserted_hashes = is_base_inserted ? state->base_hashes : state->document_hashes;
    const uint64_t *found_hashes = is_base_inserted ? state->document_hashes : state->base_hashes;
    uint32_t *inserted_classes = is_base_inserted ? state->base_classes : state->document_classes;
    uint32_t *found_classes = is_base_inserted ? state->document_classes : state->base_classes;
    uint64_t inserted_line_count = is_base_inserted ? state->base_line_count : state->document_line_count;
    uint64_t found_line_count = is_base_inserted ? state->document_line_count : state->base_line_count;

    uint64_t scratch_used_size = scratch->used_size;
    uint64_t slot_count = 2 * inserted_line_count;
    DiffLinesSlot *slots = arena_allocate_array<DiffLinesSlot>(scratch, slot_count);
    if (slots == nullptr) {
        state->is_complete = false;
        return false;
    }
    uint32_t class_count = 0;
    uint64_t probe_count = 0;
    uint64_t probe_limit = DIFF_LINES_PROBE_LIMIT_PER_LINE * (inserted_line_count + found_line_count);
    for (uint64_t line = 0; line < inserted_line_count; line++) {
        if (diff_lines_is_cancelled_at(state, line)) break;
        uint64_t hash = inserted_hashes[line];
        uint64_t slot = (uint64_t)(((__uint128_t)hash_uint64(hash) * slot_count) >> 64);
        while (slots[slot].stored_class != 0 && slots[slot].hash != hash && probe_count < probe_limit) {
            slot = slot + 1 == slot_count ? 0 : slot + 1;
            probe_count += 1;
        }
        if (probe_count == probe_limit) {
            state->is_complete = false;
            break;
        }
        if (slots[slot].stored_class == 0) {
            class_count += 1;
            slots[slot].hash = hash;
            slots[slot].stored_class = class_count;
        }
        inserted_classes[line] = slots[slot].stored_class - 1;
    }
    for (uint64_t line = 0; line < found_line_count && state->is_complete; line++) {
        if (diff_lines_is_cancelled_at(state, line)) break;
        uint64_t hash = found_hashes[line];
        uint64_t slot = (uint64_t)(((__uint128_t)hash_uint64(hash) * slot_count) >> 64);
        while (slots[slot].stored_class != 0 && slots[slot].hash != hash && probe_count < probe_limit) {
            slot = slot + 1 == slot_count ? 0 : slot + 1;
            probe_count += 1;
        }
        if (probe_count == probe_limit) {
            state->is_complete = false;
            break;
        }
        found_classes[line] = slots[slot].stored_class - 1;
    }
    arena_rewind(scratch, scratch_used_size);
    state->class_count = class_count;
    return state->is_complete;
}

// Counts, for the lines of `region`, how often each class occurs on either side, and chains the base
// lines of each class through base_links, ascending from the class's base_first_line. Classes the
// base lines of the region do not have keep an older region number. Stops early when the job is
// cancelled.
static void diff_lines_count_region_classes(DiffLinesState *state, DiffLinesRegion region) {
    state->region_count += 1;
    for (uint32_t line = region.base_end_line; line > region.base_start_line; line--) {
        if (diff_lines_is_cancelled_at(state, line)) return;
        uint32_t line_class = state->base_classes[line - 1];
        if (line_class == DIFF_LINES_NO_CLASS) continue;
        DiffLinesClass *counted = &state->classes[line_class];
        if (counted->region != state->region_count) {
            *counted = {};
            counted->region = state->region_count;
            state->base_links[line - 1] = INVALID_INDEX;
        } else {
            state->base_links[line - 1] = counted->base_first_line;
        }
        counted->base_first_line = line - 1;
        counted->base_line_count += 1;
    }
    for (uint32_t line = region.document_end_line; line > region.document_start_line; line--) {
        if (diff_lines_is_cancelled_at(state, line)) return;
        uint32_t line_class = state->document_classes[line - 1];
        if (line_class == DIFF_LINES_NO_CLASS || state->classes[line_class].region != state->region_count) continue;
        state->classes[line_class].document_first_line = line - 1;
        state->classes[line_class].document_line_count += 1;
    }
}

// How many pairs of equal lines a document line of the region forms with base lines of the region:
// 0 for a line the base lines do not have, 1 for a line that occurs once on each side.
static uint64_t diff_lines_pair_count(const DiffLinesState *state, uint32_t document_line) {
    uint32_t line_class = state->document_classes[document_line];
    if (line_class == DIFF_LINES_NO_CLASS || state->classes[line_class].region != state->region_count) return 0;
    return (uint64_t)state->classes[line_class].base_line_count * state->classes[line_class].document_line_count;
}

// Whether a document line of the counted region occurs once on each side of it. With `is_backed`
// the line before or the line behind the two must be equal as well: a line that was removed in one
// place and happens to turn up in another is unique too, but its neighbours give it away.
static bool diff_lines_is_unique_line(const DiffLinesState *state, DiffLinesRegion region, uint32_t document_line,
                                      bool is_backed) {
    if (diff_lines_pair_count(state, document_line) != 1) return false;
    if (!is_backed) return true;
    uint32_t base_line = state->classes[state->document_classes[document_line]].base_first_line;
    bool is_equal_before = base_line > region.base_start_line && document_line > region.document_start_line &&
                           state->base_classes[base_line - 1] == state->document_classes[document_line - 1];
    bool is_equal_behind = base_line + 1 < region.base_end_line && document_line + 1 < region.document_end_line &&
                           state->base_classes[base_line + 1] == state->document_classes[document_line + 1];
    return is_equal_before || is_equal_behind;
}

// Matches the lines that occur once on each side of the counted region (diff_lines_is_unique_line),
// as far as they stand in the same order on both: the longest increasing run of them, found by
// patience sorting. A line that continues the longest run found so far costs constant time, any
// other line one binary search, which is charged as work.
static void diff_lines_match_unique_lines(DiffLinesState *state, DiffLinesRegion region, uint32_t unique_line_count,
                                          bool is_backed, Arena *scratch) {
    uint64_t scratch_used_size = scratch->used_size;
    uint32_t *pile_tops = arena_allocate_array<uint32_t>(scratch, unique_line_count);
    if (pile_tops == nullptr) {
        state->is_complete = false;
        return;
    }
    // pile_tops[n] is the smallest base line that ends an increasing run of n + 1 unique lines.
    uint32_t pile_count = 0;
    for (uint32_t line = region.document_start_line; line < region.document_end_line; line++) {
        if (diff_lines_is_cancelled_at(state, line)) break;
        if (!diff_lines_is_unique_line(state, region, line, is_backed)) continue;
        uint32_t base_line = state->classes[state->document_classes[line]].base_first_line;
        uint32_t pile = pile_count;
        if (pile_count > 0 && base_line < pile_tops[pile_count - 1]) {
            uint32_t search_end = pile_count;
            uint64_t step_count = 0;
            pile = 0;
            while (pile < search_end) {
                uint32_t middle = pile + (search_end - pile) / 2;
                if (pile_tops[middle] < base_line) {
                    pile = middle + 1;
                } else {
                    search_end = middle;
                }
                step_count += 1;
            }
            if (!diff_lines_spend_work(state, step_count)) break;
        }
        state->base_links[base_line] = pile > 0 ? pile_tops[pile - 1] : INVALID_INDEX;
        pile_tops[pile] = base_line;
        if (pile == pile_count) pile_count += 1;
    }
    uint32_t base_line = pile_count > 0 ? pile_tops[pile_count - 1] : INVALID_INDEX;
    while (base_line != INVALID_INDEX) {
        diff_lines_match_pair(state, base_line, state->classes[state->base_classes[base_line]].document_first_line);
        base_line = state->base_links[base_line];
    }
    arena_rewind(scratch, scratch_used_size);
}

// Matches the longest run of equal lines that goes through a pair of lines whose class forms at most
// DIFF_LINES_ANCHOR_PAIR_LIMIT pairs in the counted region: where much differs, a long run is the
// best sign that two lines belong together, better than their being rare. Of runs equally long the
// first in the document wins, then the first in the base. A document line inside a run already
// measured is not tried again, which keeps a long run from being measured once per line.
static void diff_lines_match_longest_run(DiffLinesState *state, DiffLinesRegion region) {
    uint32_t best_base_line = 0;
    uint32_t best_document_line = 0;
    uint32_t best_line_count = 0;
    uint32_t line = region.document_start_line;
    while (line < region.document_end_line) {
        uint64_t pair_count = diff_lines_pair_count(state, line);
        if (pair_count == 0 || pair_count > DIFF_LINES_ANCHOR_PAIR_LIMIT) {
            line += 1;
            if (diff_lines_is_cancelled_at(state, line)) break;
            continue;
        }
        uint32_t next_line = line + 1;
        uint64_t work = 0;
        for (uint32_t base_line = state->classes[state->document_classes[line]].base_first_line; base_line != INVALID_INDEX;
             base_line = state->base_links[base_line]) {
            uint32_t base_start_line = base_line;
            uint32_t document_start_line = line;
            while (base_start_line > region.base_start_line && document_start_line > region.document_start_line &&
                   state->base_classes[base_start_line - 1] == state->document_classes[document_start_line - 1]) {
                base_start_line -= 1;
                document_start_line -= 1;
            }
            uint32_t base_end_line = base_line + 1;
            uint32_t document_end_line = line + 1;
            while (base_end_line < region.base_end_line && document_end_line < region.document_end_line &&
                   state->base_classes[base_end_line] == state->document_classes[document_end_line]) {
                base_end_line += 1;
                document_end_line += 1;
            }
            work += document_end_line - document_start_line + 1;
            if (document_end_line - document_start_line > best_line_count) {
                best_base_line = base_start_line;
                best_document_line = document_start_line;
                best_line_count = document_end_line - document_start_line;
            }
            next_line = maximum(next_line, document_end_line);
        }
        if (!diff_lines_spend_work(state, work)) break;
        line = next_line;
    }
    for (uint32_t index = 0; index < best_line_count; index++) {
        diff_lines_match_pair(state, best_base_line + index, best_document_line + index);
    }
}

// Matches the equal lines at the start and at the end of the region and takes them out of it, as
// far as the job is not cancelled.
static void diff_lines_trim_region(DiffLinesState *state, DiffLinesRegion *region) {
    const uint64_t *base_hashes = state->base_hashes;
    const uint64_t *document_hashes = state->document_hashes;
    while (region->base_start_line < region->base_end_line && region->document_start_line < region->document_end_line &&
           base_hashes[region->base_start_line] == document_hashes[region->document_start_line]) {
        if (diff_lines_is_cancelled_at(state, region->base_start_line)) return;
        diff_lines_match_pair(state, region->base_start_line, region->document_start_line);
        region->base_start_line += 1;
        region->document_start_line += 1;
    }
    while (region->base_start_line < region->base_end_line && region->document_start_line < region->document_end_line &&
           base_hashes[region->base_end_line - 1] == document_hashes[region->document_end_line - 1]) {
        if (diff_lines_is_cancelled_at(state, region->base_end_line)) return;
        region->base_end_line -= 1;
        region->document_end_line -= 1;
        diff_lines_match_pair(state, region->base_end_line, region->document_end_line);
    }
}

static uint64_t diff_lines_region_line_count(DiffLinesRegion region) {
    return (uint64_t)(region.base_end_line - region.base_start_line) +
           (region.document_end_line - region.document_start_line);
}

// Entries diff_lines_find_middle needs in each of its two arrays.
static uint64_t diff_lines_middle_entry_count(DiffLinesRegion region, uint64_t round_limit) {
    return minimum(diff_lines_region_line_count(region), 2 * round_limit) + 3;
}

// Finds a point that a shortest edit script of the region passes through, by Myers' search from both
// ends at once: `forward` holds, per diagonal (base line minus document line), the furthest base
// line reached from the start with the edits made so far, `backward` the nearest reached from the
// end. The first and the last lines of the region differ, so the point lies strictly inside.
//
// When the searches have not met after `round_limit` edits from each end, the script is long: the
// function returns false, or with `is_cutting` the point where the search that came further stands,
// which need not be on a shortest script, and in `cut_line_count` the lines of the region that this
// search has behind it (0 for a point on a shortest script). False also when the work ran out.
static bool diff_lines_find_middle(DiffLinesState *state, DiffLinesRegion region, uint64_t round_limit, bool is_cutting,
                                   int32_t *forward, int32_t *backward, uint32_t *middle_base_line,
                                   uint32_t *middle_document_line, uint64_t *cut_line_count) {
    const uint64_t *base_hashes = state->base_hashes + region.base_start_line;
    const uint64_t *document_hashes = state->document_hashes + region.document_start_line;
    int64_t base_line_count = region.base_end_line - region.base_start_line;
    int64_t document_line_count = region.document_end_line - region.document_start_line;
    int64_t distance_limit = (int64_t)minimum(round_limit, (uint64_t)(base_line_count + document_line_count));
    int64_t delta = base_line_count - document_line_count;
    bool is_delta_odd = (delta & 1) != 0;
    // One entry beyond the diagonals a search can reach on either side stays unreachable, so that the
    // neighbours of every diagonal can be read without a test.
    int64_t forward_first_diagonal = maximum(-document_line_count, -distance_limit) - 1;
    int64_t forward_last_diagonal = minimum(base_line_count, distance_limit) + 1;
    int64_t backward_first_diagonal = maximum(-document_line_count, delta - distance_limit) - 1;
    int64_t backward_last_diagonal = minimum(base_line_count, delta + distance_limit) + 1;
    int64_t entry_count = (int64_t)diff_lines_middle_entry_count(region, round_limit);
    *cut_line_count = 0;
    ASSERT(forward_last_diagonal - forward_first_diagonal < entry_count);
    ASSERT(backward_last_diagonal - backward_first_diagonal < entry_count);
    if (!diff_lines_spend_work(state, (uint64_t)entry_count)) return false;
    for (int64_t index = 0; index < entry_count; index++) {
        forward[index] = -1;
        backward[index] = INT32_MAX;
    }
    forward[0 - forward_first_diagonal] = 0;
    backward[delta - backward_first_diagonal] = (int32_t)base_line_count;

    for (int64_t distance = 1; distance <= distance_limit; distance++) {
        uint64_t work = 0;
        int64_t first_diagonal = maximum(-distance, -document_line_count);
        int64_t last_diagonal = minimum(distance, base_line_count);
        first_diagonal += (first_diagonal + distance) & 1;
        for (int64_t diagonal = first_diagonal; diagonal <= last_diagonal; diagonal += 2) {
            int64_t from_left = forward[diagonal - 1 - forward_first_diagonal];
            int64_t from_above = forward[diagonal + 1 - forward_first_diagonal];
            int64_t base_line = from_left >= 0 && from_left < base_line_count ? from_left + 1 : -1;
            if (from_above >= 0 && from_above - diagonal <= document_line_count) base_line = maximum(base_line, from_above);
            if (base_line >= 0) {
                int64_t document_line = base_line - diagonal;
                int64_t run_start_line = base_line;
                while (base_line < base_line_count && document_line < document_line_count &&
                       base_hashes[base_line] == document_hashes[document_line]) {
                    base_line += 1;
                    document_line += 1;
                }
                work += (uint64_t)(base_line - run_start_line);
                if (is_delta_odd && diagonal > backward_first_diagonal && diagonal < backward_last_diagonal &&
                    backward[diagonal - backward_first_diagonal] <= base_line) {
                    *middle_base_line = region.base_start_line + (uint32_t)base_line;
                    *middle_document_line = region.document_start_line + (uint32_t)document_line;
                    return diff_lines_spend_work(state, work);
                }
            }
            forward[diagonal - forward_first_diagonal] = (int32_t)base_line;
            work += 1;
        }

        first_diagonal = maximum(delta - distance, -document_line_count);
        last_diagonal = minimum(delta + distance, base_line_count);
        first_diagonal += (first_diagonal + delta + distance) & 1;
        for (int64_t diagonal = first_diagonal; diagonal <= last_diagonal; diagonal += 2) {
            int64_t from_right = backward[diagonal + 1 - backward_first_diagonal];
            int64_t from_below = backward[diagonal - 1 - backward_first_diagonal];
            int64_t base_line = from_right != INT32_MAX && from_right >= 1 ? from_right - 1 : INT32_MAX;
            if (from_below != INT32_MAX && from_below - diagonal >= 0) base_line = minimum(base_line, from_below);
            if (base_line != INT32_MAX) {
                int64_t document_line = base_line - diagonal;
                int64_t run_end_line = base_line;
                while (base_line > 0 && document_line > 0 &&
                       base_hashes[base_line - 1] == document_hashes[document_line - 1]) {
                    base_line -= 1;
                    document_line -= 1;
                }
                work += (uint64_t)(run_end_line - base_line);
                if (!is_delta_odd && diagonal > forward_first_diagonal && diagonal < forward_last_diagonal &&
                    forward[diagonal - forward_first_diagonal] >= base_line) {
                    *middle_base_line = region.base_start_line + (uint32_t)base_line;
                    *middle_document_line = region.document_start_line + (uint32_t)document_line;
                    return diff_lines_spend_work(state, work);
                }
            }
            backward[diagonal - backward_first_diagonal] = (int32_t)base_line;
            work += 1;
        }
        if (!diff_lines_spend_work(state, work)) return false;
    }
    if (!is_cutting) return false;

    // Of points equally far the one with the most document lines behind it is taken. A search may
    // also stand in the far corner without having met the other one, when the last round was its
    // own; that point would leave nothing on one side and is passed over.
    int64_t region_line_count = base_line_count + document_line_count;
    int64_t best_line_count = 0;
    int64_t best_base_line = 0;
    int64_t best_document_line = 0;
    for (int64_t diagonal = forward_first_diagonal + 1; diagonal < forward_last_diagonal; diagonal++) {
        int64_t base_line = forward[diagonal - forward_first_diagonal];
        int64_t line_count = 2 * base_line - diagonal;
        if (base_line < 0 || line_count == region_line_count || line_count <= best_line_count) continue;
        best_line_count = line_count;
        best_base_line = base_line;
        best_document_line = base_line - diagonal;
    }
    for (int64_t diagonal = backward_first_diagonal + 1; diagonal < backward_last_diagonal; diagonal++) {
        int64_t base_line = backward[diagonal - backward_first_diagonal];
        int64_t line_count = region_line_count - (2 * base_line - diagonal);
        if (base_line == INT32_MAX || line_count == region_line_count || line_count <= best_line_count) continue;
        best_line_count = line_count;
        best_base_line = base_line;
        best_document_line = base_line - diagonal;
    }
    if (best_line_count == 0) return false;
    *middle_base_line = region.base_start_line + (uint32_t)best_base_line;
    *middle_document_line = region.document_start_line + (uint32_t)best_document_line;
    *cut_line_count = (uint64_t)best_line_count;
    return true;
}

// Matches the lines that an edit script of the region keeps. Without `is_cutting` it is a shortest
// script, when one is found with at most DIFF_LINES_SCRIPT_ROUND_LIMIT edits from each end;
// otherwise nothing is matched and the function returns false. With `is_cutting` it is a shortest
// script when the work allows the search for it, and otherwise one made of pieces that are each a
// shortest one (diff_lines_find_middle).
//
// How many rounds a search may take before it is cut follows the work: the first cut assumes
// DIFF_LINES_CUT_WORK_PER_ROUND, every later one what the work since the cut before it has shown,
// so that the lines still unmatched cost what is left for them. A look-ahead at most doubles from
// one cut to the next: a cut that came cheap says little about the lines behind it.
//
// The parts a middle point leaves are searched in turn from an explicit stack; those of a shortest
// script have shorter ones, so the same limit finds them. The smaller part is taken first: the
// parts waiting at least halve from one to the next.
static bool diff_lines_match_script(DiffLinesState *state, DiffLinesRegion first_region, bool is_cutting, Arena *scratch) {
    uint64_t scratch_used_size = scratch->used_size;
    uint64_t line_count_left = diff_lines_region_line_count(first_region);
    uint64_t round_limit = DIFF_LINES_SCRIPT_ROUND_LIMIT;
    // With less scratch than a search of any length needs, there is room for the shortest look-ahead only.
    uint64_t round_capacity = DIFF_LINES_SCRIPT_ROUND_LIMIT;
    int32_t *forward = nullptr;
    int32_t *backward = nullptr;
    if (is_cutting) {
        uint64_t entry_count = diff_lines_middle_entry_count(first_region, line_count_left);
        forward = arena_allocate_array<int32_t>(scratch, entry_count);
        backward = arena_allocate_array<int32_t>(scratch, entry_count);
        if (forward != nullptr && backward != nullptr) {
            round_capacity = maximum(line_count_left, DIFF_LINES_SCRIPT_ROUND_LIMIT);
        } else {
            arena_rewind(scratch, scratch_used_size);
            forward = nullptr;
        }
        uint64_t work_per_line = (state->work_left - state->work_reserved) / line_count_left;
        round_limit = clamp(work_per_line / DIFF_LINES_CUT_WORK_PER_ROUND, round_limit, round_capacity);
    }
    if (forward == nullptr) {
        uint64_t entry_count = diff_lines_middle_entry_count(first_region, DIFF_LINES_SCRIPT_ROUND_LIMIT);
        forward = arena_allocate_array<int32_t>(scratch, entry_count);
        backward = arena_allocate_array<int32_t>(scratch, entry_count);
    }
    if (forward == nullptr || backward == nullptr) {
        arena_rewind(scratch, scratch_used_size);
        state->is_complete = false;
        return false;
    }
    DiffLinesRegion stack[DIFF_LINES_REGION_STACK_CAPACITY];
    uint32_t stack_count = 1;
    stack[0] = first_region;
    bool is_found = false;
    uint64_t work_left_at_cut = state->work_left;
    while (stack_count > 0 && state->is_complete) {
        stack_count -= 1;
        DiffLinesRegion region = stack[stack_count];
        uint64_t untrimmed_line_count = diff_lines_region_line_count(region);
        diff_lines_trim_region(state, &region);
        if (region.base_start_line == region.base_end_line || region.document_start_line == region.document_end_line) {
            line_count_left -= untrimmed_line_count;
            continue;
        }
        line_count_left -= untrimmed_line_count - diff_lines_region_line_count(region);

        uint32_t middle_base_line;
        uint32_t middle_document_line;
        uint64_t cut_line_count;
        if (!diff_lines_find_middle(state, region, round_limit, is_cutting, forward, backward, &middle_base_line,
                                    &middle_document_line, &cut_line_count)) {
            if (!is_found) break;
            line_count_left -= diff_lines_region_line_count(region);
            continue;
        }
        is_found = true;
        if (cut_line_count > 0) {
            state->cut_count += 1;
            uint64_t work = work_left_at_cut - state->work_left;
            work_left_at_cut = state->work_left;
            uint64_t work_per_line = (state->work_left - state->work_reserved) / line_count_left;
            // What the lines of this cut may cost against what the lines since the last cut did cost.
            __uint128_t affordable_round_limit =
                (__uint128_t)work_per_line * cut_line_count * round_limit / maximum(work, 1ull);
            if (affordable_round_limit >= 2 * round_limit) {
                round_limit = minimum(2 * round_limit, round_capacity);
            } else if (affordable_round_limit < round_limit) {
                round_limit = maximum((uint64_t)affordable_round_limit, DIFF_LINES_SCRIPT_ROUND_LIMIT);
            }
        }
        DiffLinesRegion smaller = {region.base_start_line, middle_base_line, region.document_start_line,
                                   middle_document_line};
        DiffLinesRegion larger = {middle_base_line, region.base_end_line, middle_document_line, region.document_end_line};
        ASSERT(diff_lines_region_line_count(smaller) > 0 && diff_lines_region_line_count(larger) > 0);
        if (diff_lines_region_line_count(smaller) > diff_lines_region_line_count(larger)) {
            DiffLinesRegion swapped = smaller;
            smaller = larger;
            larger = swapped;
        }
        ASSERT(stack_count + 2 <= DIFF_LINES_REGION_STACK_CAPACITY);
        stack[stack_count] = larger;
        stack[stack_count + 1] = smaller;
        stack_count += 2;
    }
    arena_rewind(scratch, scratch_used_size);
    return is_found;
}

// Matches lines inside a region of unmatched lines that has lines of both sides. False when none
// were matched, because the region has no equal lines or the work ran out: it stays one hunk.
static bool diff_lines_split_region(DiffLinesState *state, DiffLinesRegion region, Arena *scratch) {
    uint64_t matched_line_count = state->matched_line_count;
    // Looking at every line once is among the passes each call makes; only what follows is work.
    bool is_whole = diff_lines_region_line_count(region) == (uint64_t)state->base_line_count + state->document_line_count;
    if (!is_whole && !diff_lines_spend_work(state, diff_lines_region_line_count(region))) return false;
    diff_lines_trim_region(state, &region);
    uint32_t base_line_count = region.base_end_line - region.base_start_line;
    uint32_t document_line_count = region.document_end_line - region.document_start_line;
    if (base_line_count == 0 || document_line_count == 0) return state->matched_line_count > matched_line_count;

    diff_lines_count_region_classes(state, region);
    uint64_t rarest_pair_count = UINT64_MAX;
    uint32_t unique_line_count = 0;
    uint32_t backed_line_count = 0;
    for (uint32_t line = region.document_start_line; line < region.document_end_line && state->is_complete; line++) {
        diff_lines_is_cancelled_at(state, line);
        uint64_t pair_count = diff_lines_pair_count(state, line);
        if (pair_count == 0) continue;
        rarest_pair_count = minimum(rarest_pair_count, pair_count);
        if (pair_count == 1) unique_line_count += 1;
        if (diff_lines_is_unique_line(state, region, line, true)) backed_line_count += 1;
    }
    if (!state->is_complete || rarest_pair_count == UINT64_MAX) return state->matched_line_count > matched_line_count;

    bool has_anchors =
        unique_line_count > 0 || (rarest_pair_count <= DIFF_LINES_ANCHOR_PAIR_LIMIT &&
                                  diff_lines_region_line_count(region) <= DIFF_LINES_ANCHOR_REGION_LINE_LIMIT);
    if (!has_anchors) {
        diff_lines_match_script(state, region, true, scratch);
        return state->matched_line_count > matched_line_count;
    }
    // A few changed lines are what a person sees when a few lines suffice, whatever the rare lines
    // suggest: one unique line that moved far would otherwise tear its surroundings apart. For the
    // region of all lines diff_lines has tried that already.
    if (!is_whole && base_line_count > 1 && document_line_count > 1 &&
        diff_lines_match_script(state, region, false, scratch)) {
        return state->matched_line_count > matched_line_count;
    }
    if (!state->is_complete) return state->matched_line_count > matched_line_count;
    if (diff_lines_region_line_count(region) <= DIFF_LINES_ANCHOR_REGION_LINE_LIMIT) {
        diff_lines_match_longest_run(state, region);
    } else if (backed_line_count > 0) {
        diff_lines_match_unique_lines(state, region, backed_line_count, true, scratch);
    } else {
        diff_lines_match_unique_lines(state, region, unique_line_count, false, scratch);
    }
    return state->matched_line_count > matched_line_count;
}

// `line_count` of `total_line_count` lines as a share of the work limit, rounded down. Both counts
// are below 2^32, which keeps the second product inside 64 bits.
static uint64_t diff_lines_work_share(uint64_t work_limit, uint64_t line_count, uint64_t total_line_count) {
    return work_limit / total_line_count * line_count + work_limit % total_line_count * line_count / total_line_count;
}

// Walks over the unmatched regions in ascending order. A region in which lines were matched is
// walked over again, so that what is left of it is found as smaller regions, without a stack.
//
// The work limit is spread over the lines: on the first walk a region gets the share that belongs
// to the lines down to its end, less what the regions above it have used. An expensive region can
// therefore use up what cheaper regions above it have left, but never the share of a region below
// it. A region that needs more is left as it was found, unless a search in it was cut, and is
// resolved on a second walk, from the top, with all the work that is left then. The region of all
// lines comes first and may use everything: the shares are of what it leaves.
static void diff_lines_match_lines(DiffLinesState *state, Arena *scratch) {
    uint64_t line_count = (uint64_t)state->base_line_count + state->document_line_count;
    uint64_t spread_work = state->work_left;
    bool is_spreading = true;
    bool has_starved_region = false;
    uint32_t base_line = 0;
    uint32_t document_line = 0;
    while (state->is_complete) {
        if (base_line == state->base_line_count && document_line == state->document_line_count) {
            if (!is_spreading || !has_starved_region) break;
            is_spreading = false;
            base_line = 0;
            document_line = 0;
            continue;
        }
        if (base_line < state->base_line_count && document_line < state->document_line_count &&
            state->base_is_matched[base_line] != 0 && state->document_is_matched[document_line] != 0) {
            base_line += 1;
            document_line += 1;
            diff_lines_is_cancelled_at(state, base_line);
            continue;
        }
        DiffLinesRegion region = {base_line, base_line, document_line, document_line};
        while (region.base_end_line < state->base_line_count && state->base_is_matched[region.base_end_line] == 0) {
            region.base_end_line += 1;
            diff_lines_is_cancelled_at(state, region.base_end_line);
        }
        while (region.document_end_line < state->document_line_count &&
               state->document_is_matched[region.document_end_line] == 0) {
            region.document_end_line += 1;
            diff_lines_is_cancelled_at(state, region.document_end_line);
        }
        if (region.base_start_line < region.base_end_line && region.document_start_line < region.document_end_line) {
            bool is_whole = diff_lines_region_line_count(region) == line_count;
            uint64_t line_count_below = line_count - region.base_end_line - region.document_end_line;
            uint64_t matched_line_count = state->matched_line_count;
            uint64_t cut_count = state->cut_count;
            state->work_reserved = 0;
            if (is_spreading) {
                state->work_reserved =
                    minimum(state->work_left, diff_lines_work_share(spread_work, line_count_below, line_count));
            }
            bool is_split = diff_lines_split_region(state, region, scratch);
            if (is_whole) spread_work = state->work_left;
            // Work that ran out with nothing kept back will not do on a second walk either.
            if (is_spreading && state->is_out_of_work && state->work_reserved > 0) {
                state->is_out_of_work = false;
                state->is_complete = true;
                has_starved_region = true;
                if (state->cut_count == cut_count) {
                    // What the second walk makes of the region must not depend on how far this one came.
                    memset(state->base_is_matched + region.base_start_line, 0,
                           region.base_end_line - region.base_start_line);
                    memset(state->document_is_matched + region.document_start_line, 0,
                           region.document_end_line - region.document_start_line);
                    state->matched_line_count = matched_line_count;
                }
            } else if (is_split) {
                continue;
            }
        }
        base_line = region.base_end_line;
        document_line = region.document_end_line;
    }
}

// Appends a hunk behind the hunks this call has appended since `first_hunk`, or widens the last of
// them to cover it when the array is full.
static void diff_lines_append_hunk(Array<DiffHunk> *hunks, uint64_t first_hunk, uint64_t base_first_line,
                                   uint64_t base_line_count, uint64_t document_first_line, uint64_t document_line_count,
                                   bool *is_complete) {
    DiffHunk *hunk = array_append(hunks);
    if (hunk != nullptr) {
        *hunk = {base_first_line, base_line_count, document_first_line, document_line_count};
        return;
    }
    *is_complete = false;
    if (hunks->count == first_hunk) return;
    DiffHunk *last = &hunks->items[hunks->count - 1];
    last->base_line_count = base_first_line + base_line_count - last->base_first_line;
    last->document_line_count = document_first_line + document_line_count - last->document_first_line;
}

// Turns the unmatched lines into hunks. Lines of the common suffix count as matched, so that a hunk
// at the end of the trimmed lines can slide into it.
static void diff_lines_append_hunks(DiffLinesState *state, Array<DiffHunk> *hunks, uint64_t first_hunk) {
    const uint64_t *base_hashes = state->base_hashes;
    const uint64_t *document_hashes = state->document_hashes;
    uint64_t base_line_count = state->base_line_count;
    uint64_t document_line_count = state->document_line_count;
    uint64_t base_line = 0;
    uint64_t document_line = 0;
    uint64_t control_line = 0;
    while (base_line < base_line_count || document_line < document_line_count) {
        if (base_line < base_line_count && document_line < document_line_count && state->base_is_matched[base_line] != 0 &&
            state->document_is_matched[document_line] != 0) {
            base_line += 1;
            document_line += 1;
            continue;
        }
        uint64_t base_first_line = base_line;
        uint64_t document_first_line = document_line;
        bool is_cancelled = false;
        if (base_line >= control_line) {
            control_line = base_line + DIFF_LINES_CONTROL_INTERVAL;
            is_cancelled = job_control_is_cancel_requested(state->control);
        }
        if (is_cancelled) {
            state->is_complete = false;
            base_line = base_line_count;
            document_line = document_line_count;
        }
        for (;;) {
            while (base_line < base_line_count && state->base_is_matched[base_line] == 0) base_line += 1;
            while (document_line < document_line_count && state->document_is_matched[document_line] == 0) document_line += 1;
            // Behind the hunk stands a matched pair or the end of both sides, so a hunk of one side
            // only can move down one line when the line behind it equals its first line.
            bool is_sliding = false;
            if (base_line == base_first_line) {
                is_sliding = document_line < document_line_count + state->suffix_line_count &&
                             document_hashes[document_line] == document_hashes[document_first_line];
            } else if (document_line == document_first_line) {
                is_sliding = base_line < base_line_count + state->suffix_line_count &&
                             base_hashes[base_line] == base_hashes[base_first_line];
            }
            if (!is_sliding || is_cancelled || diff_lines_is_cancelled_at(state, base_line + 1)) break;
            base_first_line += 1;
            document_first_line += 1;
            base_line += 1;
            document_line += 1;
        }
        diff_lines_append_hunk(hunks, first_hunk, state->prefix_line_count + base_first_line, base_line - base_first_line,
                               state->prefix_line_count + document_first_line, document_line - document_first_line,
                               &state->is_complete);
    }
}

bool diff_lines(const uint64_t *base_hashes, uint64_t base_line_count, const uint64_t *document_hashes,
                uint64_t document_line_count, uint64_t work_limit, Arena *scratch, Array<DiffHunk> *hunks,
                JobControl *control) {
    uint64_t first_hunk = hunks->count;
    bool is_complete = true;
    uint64_t common_line_limit = minimum(base_line_count, document_line_count);
    uint64_t prefix_line_count =
        diff_lines_common_prefix(base_hashes, document_hashes, common_line_limit, control, &is_complete);
    uint64_t suffix_line_count = 0;
    if (is_complete) {
        suffix_line_count = diff_lines_common_suffix(base_hashes + base_line_count, document_hashes + document_line_count,
                                                     common_line_limit - prefix_line_count, control, &is_complete);
    }
    uint64_t base_rest_line_count = base_line_count - prefix_line_count - suffix_line_count;
    uint64_t document_rest_line_count = document_line_count - prefix_line_count - suffix_line_count;
    if (base_rest_line_count == 0 && document_rest_line_count == 0) return is_complete;

    // With one side empty, or one line against one line, nothing is left to match. The prefix was
    // taken first and as long as possible, which is what leaves such a hunk as far down as it can be.
    bool is_resolved = base_rest_line_count == 0 || document_rest_line_count == 0 ||
                       (base_rest_line_count == 1 && document_rest_line_count == 1);
    uint64_t scratch_used_size = scratch->used_size;
    DiffLinesState state = {};
    state.base_hashes = base_hashes + prefix_line_count;
    state.document_hashes = document_hashes + prefix_line_count;
    state.prefix_line_count = prefix_line_count;
    state.suffix_line_count = suffix_line_count;
    state.work_left = UINT64_MAX;
    state.work_until_control = DIFF_LINES_CONTROL_INTERVAL;
    state.control = control;
    state.is_complete = is_complete;
    if (!is_resolved && is_complete && base_rest_line_count <= DIFF_LINES_LINE_LIMIT &&
        document_rest_line_count <= DIFF_LINES_LINE_LIMIT) {
        state.base_line_count = (uint32_t)base_rest_line_count;
        state.document_line_count = (uint32_t)document_rest_line_count;
        state.base_is_matched = arena_allocate(scratch, base_rest_line_count, 1);
        state.document_is_matched = arena_allocate(scratch, document_rest_line_count, 1);
    }
    if (state.base_is_matched == nullptr || state.document_is_matched == nullptr) {
        arena_rewind(scratch, scratch_used_size);
        diff_lines_append_hunk(hunks, first_hunk, prefix_line_count, base_rest_line_count, prefix_line_count,
                               document_rest_line_count, &is_complete);
        return is_complete && is_resolved;
    }

    // Most differences are a few lines in a few places. Their shortest script is found on the hashes
    // as they are, at little more than the cost of reading the lines between those places once. The
    // search is one of the passes each call makes: it ends after a fixed number of rounds, each a
    // fixed number of runs over lines, so the work limit starts to count behind it.
    DiffLinesRegion whole = {0, state.base_line_count, 0, state.document_line_count};
    bool is_matched = diff_lines_match_script(&state, whole, false, scratch);
    state.work_left = work_limit;
    if (!is_matched && state.is_complete) {
        state.base_classes = arena_allocate_array<uint32_t>(scratch, base_rest_line_count);
        state.document_classes = arena_allocate_array<uint32_t>(scratch, document_rest_line_count);
        if (state.base_classes == nullptr || state.document_classes == nullptr) {
            state.is_complete = false;
        } else if (diff_lines_assign_classes(&state, scratch)) {
            state.classes = arena_allocate_array<DiffLinesClass>(scratch, state.class_count);
            state.base_links = arena_allocate_array<uint32_t>(scratch, base_rest_line_count);
            if (state.classes == nullptr || state.base_links == nullptr) {
                state.is_complete = false;
            } else {
                diff_lines_match_lines(&state, scratch);
            }
        }
    }
    diff_lines_append_hunks(&state, hunks, first_hunk);
    arena_rewind(scratch, scratch_used_size);
    return state.is_complete && state.cut_count == 0;
}
