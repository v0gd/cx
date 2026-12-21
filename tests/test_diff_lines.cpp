#include <cstdio>
#include <pthread.h>
#include <unistd.h>

#include "diff/diff.h"
#include "test.h"

struct Lines {
    const uint64_t *hashes;
    uint64_t count;
};

// The validity oracle: hunks ascend, are apart and not empty, lie inside both sides, and every line
// outside them equals the line it faces, so that applying the hunks to the base gives the document.
static bool hunks_are_valid(Lines base, Lines document, const DiffHunk *hunks, uint64_t hunk_count) {
    uint64_t base_line = 0;
    uint64_t document_line = 0;
    for (uint64_t index = 0; index <= hunk_count; index++) {
        uint64_t base_end = base.count;
        uint64_t document_end = document.count;
        if (index < hunk_count) {
            const DiffHunk *hunk = &hunks[index];
            if (hunk->base_line_count == 0 && hunk->document_line_count == 0) return false;
            if (hunk->base_first_line > base.count || hunk->base_line_count > base.count - hunk->base_first_line) return false;
            if (hunk->document_first_line > document.count ||
                hunk->document_line_count > document.count - hunk->document_first_line) {
                return false;
            }
            base_end = hunk->base_first_line;
            document_end = hunk->document_first_line;
            if (index > 0 && base_end == base_line) return false;
        }
        if (base_end < base_line || document_end < document_line) return false;
        if (base_end - base_line != document_end - document_line) return false;
        for (uint64_t line = 0; line < base_end - base_line; line++) {
            if (base.hashes[base_line + line] != document.hashes[document_line + line]) return false;
        }
        if (index < hunk_count) {
            base_line = base_end + hunks[index].base_line_count;
            document_line = document_end + hunks[index].document_line_count;
        }
    }
    return true;
}

// A hunk of one side only must not be able to move down.
static bool hunks_are_slid_down(Lines base, Lines document, const DiffHunk *hunks, uint64_t hunk_count) {
    for (uint64_t index = 0; index < hunk_count; index++) {
        const DiffHunk *hunk = &hunks[index];
        uint64_t document_end = hunk->document_first_line + hunk->document_line_count;
        uint64_t base_end = hunk->base_first_line + hunk->base_line_count;
        if (hunk->base_line_count == 0 && document_end < document.count &&
            document.hashes[document_end] == document.hashes[hunk->document_first_line]) {
            return false;
        }
        if (hunk->document_line_count == 0 && base_end < base.count && base.hashes[base_end] == base.hashes[hunk->base_first_line]) {
            return false;
        }
    }
    return true;
}

static uint64_t hunks_changed_line_count(const DiffHunk *hunks, uint64_t hunk_count) {
    uint64_t changed_line_count = 0;
    for (uint64_t index = 0; index < hunk_count; index++) {
        changed_line_count += hunks[index].base_line_count + hunks[index].document_line_count;
    }
    return changed_line_count;
}

struct DiffOutcome {
    bool is_complete;
    bool is_valid;
};

// Runs diff_lines behind a hunk that is already in the array and checks everything that must hold
// for every call, whatever stops it.
static DiffOutcome diff_lines_checked(Lines base, Lines document, uint64_t work_limit, Arena *scratch, Array<DiffHunk> *hunks,
                                      JobControl *control) {
    ASSERT(hunks->capacity >= 2);
    array_clear(hunks);
    DiffHunk sentinel = {UINT64_MAX - 3, 1, UINT64_MAX - 5, 2};
    *array_append(hunks) = sentinel;
    uint64_t scratch_used_size = scratch->used_size;
    DiffOutcome outcome = {};
    outcome.is_complete = diff_lines(base.hashes, base.count, document.hashes, document.count, work_limit, scratch, hunks, control);
    outcome.is_valid = scratch->used_size == scratch_used_size && hunks->count >= 1 &&
                       memcmp(&hunks->items[0], &sentinel, sizeof(sentinel)) == 0 &&
                       hunks_are_valid(base, document, hunks->items + 1, hunks->count - 1) &&
                       hunks_are_slid_down(base, document, hunks->items + 1, hunks->count - 1);
    array_remove(hunks, 0);
    return outcome;
}

static void test_simple_cases() {
    Arena scratch = arena_create(1 << 16);
    Array<DiffHunk> hunks = array_create<DiffHunk>(16);
    uint64_t base[] = {1, 2, 3, 4, 5, 6};
    DiffOutcome outcome = diff_lines_checked({nullptr, 0}, {nullptr, 0}, UINT64_MAX, &scratch, &hunks, nullptr);
    CHECK(outcome.is_complete && outcome.is_valid && hunks.count == 0);

    outcome = diff_lines_checked({base, 6}, {base, 6}, UINT64_MAX, &scratch, &hunks, nullptr);
    CHECK(outcome.is_complete && outcome.is_valid && hunks.count == 0);

    outcome = diff_lines_checked({base, 0}, {base, 6}, UINT64_MAX, &scratch, &hunks, nullptr);
    CHECK(outcome.is_complete && outcome.is_valid && hunks.count == 1);
    CHECK(hunks.items[0].base_first_line == 0 && hunks.items[0].base_line_count == 0);
    CHECK(hunks.items[0].document_first_line == 0 && hunks.items[0].document_line_count == 6);

    outcome = diff_lines_checked({base, 6}, {base, 0}, UINT64_MAX, &scratch, &hunks, nullptr);
    CHECK(outcome.is_complete && outcome.is_valid && hunks.count == 1);
    CHECK(hunks.items[0].base_first_line == 0 && hunks.items[0].base_line_count == 6);
    CHECK(hunks.items[0].document_first_line == 0 && hunks.items[0].document_line_count == 0);

    uint64_t one_modified[] = {1, 2, 3, 9, 5, 6};
    outcome = diff_lines_checked({base, 6}, {one_modified, 6}, UINT64_MAX, &scratch, &hunks, nullptr);
    CHECK(outcome.is_complete && outcome.is_valid && hunks.count == 1);
    CHECK(hunks.items[0].base_first_line == 3 && hunks.items[0].base_line_count == 1);
    CHECK(hunks.items[0].document_first_line == 3 && hunks.items[0].document_line_count == 1);

    uint64_t two_removed[] = {1, 2, 5, 6};
    outcome = diff_lines_checked({base, 6}, {two_removed, 4}, UINT64_MAX, &scratch, &hunks, nullptr);
    CHECK(outcome.is_complete && outcome.is_valid && hunks.count == 1);
    CHECK(hunks.items[0].base_first_line == 2 && hunks.items[0].base_line_count == 2);
    CHECK(hunks.items[0].document_first_line == 2 && hunks.items[0].document_line_count == 0);

    // Removed at the end: the hunk stands in front of the document's line count.
    outcome = diff_lines_checked({base, 6}, {base, 4}, UINT64_MAX, &scratch, &hunks, nullptr);
    CHECK(outcome.is_complete && outcome.is_valid && hunks.count == 1);
    CHECK(hunks.items[0].base_first_line == 4 && hunks.items[0].base_line_count == 2);
    CHECK(hunks.items[0].document_first_line == 4 && hunks.items[0].document_line_count == 0);

    // One of three equal lines removed: the last one counts as the removed one.
    uint64_t repeated[] = {1, 7, 7, 7, 2};
    outcome = diff_lines_checked({repeated, 5}, {repeated + 1, 4}, UINT64_MAX, &scratch, &hunks, nullptr);
    CHECK(outcome.is_complete && outcome.is_valid && hunks.count == 1);
    CHECK(hunks.items[0].base_first_line == 0 && hunks.items[0].base_line_count == 1);
    uint64_t repeated_less[] = {1, 7, 7, 2};
    outcome = diff_lines_checked({repeated, 5}, {repeated_less, 4}, UINT64_MAX, &scratch, &hunks, nullptr);
    CHECK(outcome.is_complete && outcome.is_valid && hunks.count == 1);
    CHECK(hunks.items[0].base_first_line == 3 && hunks.items[0].base_line_count == 1);
    CHECK(hunks.items[0].document_first_line == 3 && hunks.items[0].document_line_count == 0);
    outcome = diff_lines_checked({repeated_less, 4}, {repeated, 5}, UINT64_MAX, &scratch, &hunks, nullptr);
    CHECK(outcome.is_complete && outcome.is_valid && hunks.count == 1);
    CHECK(hunks.items[0].base_first_line == 3 && hunks.items[0].base_line_count == 0);
    CHECK(hunks.items[0].document_first_line == 3 && hunks.items[0].document_line_count == 1);

    // A hunk of one side only at the end of what differs slides into the lines both sides end with.
    uint64_t slide_base[] = {1, 2, 3};
    uint64_t slide_document[] = {9, 2, 3, 4, 3};
    outcome = diff_lines_checked({slide_base, 3}, {slide_document, 5}, UINT64_MAX, &scratch, &hunks, nullptr);
    CHECK(outcome.is_complete && outcome.is_valid && hunks.count == 2);
    CHECK(hunks.items[0].base_first_line == 0 && hunks.items[0].base_line_count == 1);
    CHECK(hunks.items[0].document_first_line == 0 && hunks.items[0].document_line_count == 1);
    CHECK(hunks.items[1].base_first_line == 3 && hunks.items[1].base_line_count == 0);
    CHECK(hunks.items[1].document_first_line == 3 && hunks.items[1].document_line_count == 2);
    outcome = diff_lines_checked({slide_document, 5}, {slide_base, 3}, UINT64_MAX, &scratch, &hunks, nullptr);
    CHECK(outcome.is_complete && outcome.is_valid && hunks.count == 2);
    CHECK(hunks.items[1].base_first_line == 3 && hunks.items[1].base_line_count == 2);
    CHECK(hunks.items[1].document_first_line == 3 && hunks.items[1].document_line_count == 0);

    // A hunk that slides down to the next one becomes one hunk with it.
    uint64_t merge_base[] = {1, 5, 6, 5, 2, 3};
    uint64_t merge_document[] = {1, 5, 6, 5, 6, 5, 8, 3};
    outcome = diff_lines_checked({merge_base, 6}, {merge_document, 8}, UINT64_MAX, &scratch, &hunks, nullptr);
    CHECK(outcome.is_complete && outcome.is_valid && hunks.count == 1);
    CHECK(hunks.items[0].base_first_line == 4 && hunks.items[0].base_line_count == 1);
    CHECK(hunks.items[0].document_first_line == 4 && hunks.items[0].document_line_count == 3);

    // An array without room for a hunk is against the contract; it is left alone all the same.
    Array<DiffHunk> full_hunks = array_create<DiffHunk>(1);
    DiffHunk kept = {100, 1, 100, 1};
    *array_append(&full_hunks) = kept;
    CHECK(!diff_lines(base, 6, one_modified, 6, UINT64_MAX, &scratch, &full_hunks, nullptr));
    CHECK(full_hunks.count == 1 && memcmp(&full_hunks.items[0], &kept, sizeof(kept)) == 0);
    CHECK(diff_lines(base, 6, base, 6, UINT64_MAX, &scratch, &full_hunks, nullptr));
    array_destroy(&full_hunks);

    array_destroy(&hunks);
    arena_destroy(&scratch);
}

constexpr uint64_t TEST_LINE_CAPACITY = 1 << 12;

// Lines drawn from `alphabet_size` values: a small alphabet gives many equal lines.
static void lines_fill_randomly(Array<uint64_t> *lines, uint64_t line_count, uint64_t alphabet_size, uint64_t *random_state) {
    array_clear(lines);
    for (uint64_t index = 0; index < line_count; index++) *array_append(lines) = random_next(random_state) % alphabet_size;
}

// Copies `base` with `edit_count` runs of lines removed, inserted or replaced.
static void lines_fill_edited(Array<uint64_t> *lines, const Array<uint64_t> *base, uint64_t edit_count, uint64_t run_limit,
                              uint64_t alphabet_size, uint64_t *random_state) {
    array_clear(lines);
    memcpy(array_append(lines, base->count), base->items, base->count * sizeof(uint64_t));
    for (uint64_t edit = 0; edit < edit_count; edit++) {
        uint64_t first_line = random_next(random_state) % (lines->count + 1);
        uint64_t kind = random_next(random_state) % 3;
        if (kind != 0) array_remove(lines, first_line, minimum(random_next(random_state) % run_limit + 1, lines->count - first_line));
        if (kind != 1) {
            uint64_t inserted_count = random_next(random_state) % run_limit + 1;
            uint64_t *inserted = array_insert(lines, first_line, inserted_count);
            if (inserted == nullptr) continue;
            // Inserted lines are new ones as often as copies of lines that exist elsewhere.
            bool is_new = random_next(random_state) % 2 == 0;
            for (uint64_t index = 0; index < inserted_count; index++) {
                inserted[index] = is_new ? alphabet_size + random_next(random_state) % 1000 : random_next(random_state) % alphabet_size;
            }
        }
    }
}

static bool hunk_lists_are_equal(const Array<DiffHunk> *first, const Array<DiffHunk> *second) {
    return first->count == second->count &&
           (first->count == 0 || memcmp(first->items, second->items, first->count * sizeof(DiffHunk)) == 0);
}

// An arena with exactly `size` bytes left.
static void arena_leave_size(Arena *arena, uint64_t size) {
    arena_rewind(arena, 0);
    ASSERT(size <= arena->reserved_size);
    if (size == arena->reserved_size) return;
    uint8_t *filler = arena_allocate(arena, arena->reserved_size - size, 1);
    ASSERT(filler != nullptr);
}

// Every way of stopping early for one pair of sides: the result is valid, and a call that claims
// to be complete gives the hunks of the unlimited call.
static bool early_stops_are_right(Lines base, Lines document, Arena *scratch, Array<DiffHunk> *full_hunks,
                                  Array<DiffHunk> *hunks) {
    arena_rewind(scratch, 0);
    DiffOutcome full = diff_lines_checked(base, document, UINT64_MAX, scratch, full_hunks, nullptr);
    bool is_right = full.is_valid && full.is_complete;
    DiffOutcome again = diff_lines_checked(base, document, UINT64_MAX, scratch, hunks, nullptr);
    is_right = is_right && again.is_valid && again.is_complete == full.is_complete && hunk_lists_are_equal(hunks, full_hunks);

    for (uint64_t capacity = 2; capacity <= 4; capacity++) {
        Array<DiffHunk> small_hunks = array_create<DiffHunk>(capacity);
        DiffOutcome outcome = diff_lines_checked(base, document, UINT64_MAX, scratch, &small_hunks, nullptr);
        is_right = is_right && outcome.is_valid && small_hunks.count <= capacity - 1;
        if (full.is_complete) is_right = is_right && outcome.is_complete == (full_hunks->count <= capacity - 1);
        if (outcome.is_complete) is_right = is_right && hunk_lists_are_equal(&small_hunks, full_hunks);
        array_destroy(&small_hunks);
    }

    uint64_t line_count = base.count + document.count;
    uint64_t scratch_size_limit = line_count * DIFF_SCRATCH_SIZE_PER_LINE;
    for (uint64_t scratch_size = 0; scratch_size <= scratch_size_limit; scratch_size += 1 + scratch_size / 7) {
        arena_leave_size(scratch, scratch_size);
        DiffOutcome outcome = diff_lines_checked(base, document, UINT64_MAX, scratch, hunks, nullptr);
        is_right = is_right && outcome.is_valid;
        if (outcome.is_complete) is_right = is_right && hunk_lists_are_equal(hunks, full_hunks);
    }
    // The promised scratch size is enough, to the byte.
    arena_leave_size(scratch, scratch_size_limit);
    DiffOutcome promised = diff_lines_checked(base, document, UINT64_MAX, scratch, hunks, nullptr);
    is_right = is_right && promised.is_valid && promised.is_complete && hunk_lists_are_equal(hunks, full_hunks);
    arena_rewind(scratch, 0);

    for (uint64_t work_limit = 0; work_limit <= 4 * line_count + 64; work_limit += 1 + work_limit / 9) {
        DiffOutcome outcome = diff_lines_checked(base, document, work_limit, scratch, hunks, nullptr);
        is_right = is_right && outcome.is_valid;
        if (outcome.is_complete) is_right = is_right && hunk_lists_are_equal(hunks, full_hunks);
    }

    JobControl control = {};
    control.is_cancel_requested.store(true);
    DiffOutcome cancelled = diff_lines_checked(base, document, UINT64_MAX, scratch, hunks, &control);
    is_right = is_right && cancelled.is_valid;
    // With one side empty there is nothing to do that a cancellation could interrupt.
    if (base.count > 0 && document.count > 0) is_right = is_right && !cancelled.is_complete;
    if (cancelled.is_complete) is_right = is_right && hunk_lists_are_equal(hunks, full_hunks);
    return is_right;
}

static void test_early_stops() {
    Arena scratch = arena_create(TEST_LINE_CAPACITY * 2 * DIFF_SCRATCH_SIZE_PER_LINE);
    Array<DiffHunk> full_hunks = array_create<DiffHunk>(TEST_LINE_CAPACITY);
    Array<DiffHunk> hunks = array_create<DiffHunk>(TEST_LINE_CAPACITY);
    Array<uint64_t> base = array_create<uint64_t>(TEST_LINE_CAPACITY);
    Array<uint64_t> document = array_create<uint64_t>(TEST_LINE_CAPACITY);
    uint64_t seed_count = memory_is_guarded() ? 200 : 600;
    uint64_t failure_count = 0;
    for (uint64_t seed = 1; seed <= seed_count && failure_count < 5; seed++) {
        uint64_t random_state = seed * 7919;
        uint64_t alphabet_size = 1 + random_next(&random_state) % 30;
        lines_fill_randomly(&base, random_next(&random_state) % 60, alphabet_size, &random_state);
        if (seed % 3 == 0) {
            lines_fill_randomly(&document, random_next(&random_state) % 60, alphabet_size, &random_state);
        } else {
            lines_fill_edited(&document, &base, random_next(&random_state) % 6, 4, alphabet_size, &random_state);
        }
        bool is_right = early_stops_are_right({base.items, base.count}, {document.items, document.count}, &scratch, &full_hunks, &hunks);
        CHECK(is_right);
        if (!is_right) {
            printf("test_early_stops: seed %llu\n", (unsigned long long)seed);
            failure_count += 1;
        }
    }
    array_destroy(&base);
    array_destroy(&document);
    array_destroy(&hunks);
    array_destroy(&full_hunks);
    arena_destroy(&scratch);
}

// The textbook oracle: the fewest changed lines any edit script has, from the length of the longest
// common subsequence by dynamic programming.
static uint64_t changed_line_count_minimum(Lines base, Lines document, Arena *arena) {
    uint64_t arena_used_size = arena->used_size;
    uint64_t row_size = document.count + 1;
    uint32_t *lengths = arena_allocate_array<uint32_t>(arena, (base.count + 1) * row_size);
    ASSERT(lengths != nullptr);
    for (uint64_t base_line = 1; base_line <= base.count; base_line++) {
        for (uint64_t document_line = 1; document_line <= document.count; document_line++) {
            uint32_t length = maximum(lengths[(base_line - 1) * row_size + document_line],
                                      lengths[base_line * row_size + document_line - 1]);
            if (base.hashes[base_line - 1] == document.hashes[document_line - 1]) {
                length = maximum(length, lengths[(base_line - 1) * row_size + document_line - 1] + 1);
            }
            lengths[base_line * row_size + document_line] = length;
        }
    }
    uint64_t common_line_count = lengths[base.count * row_size + document.count];
    arena_rewind(arena, arena_used_size);
    return base.count + document.count - 2 * common_line_count;
}

// What diff_lines is held to here beyond its contract: a difference larger than
// DIFF_LINES_SHORT_SCRIPT_LINE_COUNT is reported with at most this many times the changed lines of a
// shortest script. The worst seen on twenty times the inputs tried here is below three times.
constexpr uint64_t CHANGED_LINE_FACTOR = 4;

static void test_quality_against_shortest_script() {
    Arena scratch = arena_create(TEST_LINE_CAPACITY * 2 * DIFF_SCRATCH_SIZE_PER_LINE);
    Arena oracle_arena = arena_create(1 << 22);
    Array<DiffHunk> hunks = array_create<DiffHunk>(TEST_LINE_CAPACITY);
    Array<uint64_t> base = array_create<uint64_t>(TEST_LINE_CAPACITY);
    Array<uint64_t> document = array_create<uint64_t>(TEST_LINE_CAPACITY);
    uint64_t seed_count = memory_is_guarded() ? 5000 : 20000;
    uint64_t failure_count = 0;
    uint64_t changed_line_total = 0;
    uint64_t minimum_total = 0;
    uint64_t long_script_count = 0;
    uint64_t shortest_count = 0;
    uint64_t worst_changed_line_count = 0;
    uint64_t worst_changed_line_minimum = 1;
    for (uint64_t seed = 1; seed <= seed_count && failure_count < 5; seed++) {
        uint64_t random_state = seed * 104729;
        uint64_t alphabet_size = 1 + random_next(&random_state) % (seed % 2 == 0 ? 6 : 200);
        // Every seventh input is large enough for a difference beyond the shortest scripts.
        uint64_t line_limit = seed % 7 == 0 ? 500 : 120;
        lines_fill_randomly(&base, random_next(&random_state) % line_limit, alphabet_size, &random_state);
        if (seed % 5 == 0) {
            lines_fill_randomly(&document, random_next(&random_state) % line_limit, alphabet_size, &random_state);
        } else {
            lines_fill_edited(&document, &base, random_next(&random_state) % (line_limit / 6), 5, alphabet_size, &random_state);
        }
        Lines base_lines = {base.items, base.count};
        Lines document_lines = {document.items, document.count};
        DiffOutcome outcome = diff_lines_checked(base_lines, document_lines, UINT64_MAX, &scratch, &hunks, nullptr);
        uint64_t changed_line_count = hunks_changed_line_count(hunks.items, hunks.count);
        uint64_t changed_line_minimum = changed_line_count_minimum(base_lines, document_lines, &oracle_arena);
        bool is_right = outcome.is_valid && outcome.is_complete && changed_line_count >= changed_line_minimum &&
                        changed_line_count <= changed_line_minimum * CHANGED_LINE_FACTOR;
        if (changed_line_minimum <= DIFF_LINES_SHORT_SCRIPT_LINE_COUNT) {
            // A shortest script, and one that the work limit does not have to pay for.
            DiffOutcome unpaid = diff_lines_checked(base_lines, document_lines, 0, &scratch, &hunks, nullptr);
            is_right = is_right && changed_line_count == changed_line_minimum && unpaid.is_valid && unpaid.is_complete &&
                       hunks_changed_line_count(hunks.items, hunks.count) == changed_line_minimum;
        } else {
            long_script_count += 1;
            changed_line_total += changed_line_count;
            minimum_total += changed_line_minimum;
            if (changed_line_count == changed_line_minimum) shortest_count += 1;
            if (changed_line_count * worst_changed_line_minimum > worst_changed_line_count * changed_line_minimum) {
                worst_changed_line_count = changed_line_count;
                worst_changed_line_minimum = changed_line_minimum;
            }
        }
        CHECK(is_right);
        if (!is_right) {
            printf("test_quality_against_shortest_script: seed %llu\n", (unsigned long long)seed);
            failure_count += 1;
        }
    }
    printf("diff_lines against the shortest script on %llu random inputs: %llu of them need more than %llu changed lines; "
           "for those, %llu changed lines where %llu are the minimum, %llu inputs at the minimum, worst input %llu lines "
           "where %llu are the minimum\n",
           (unsigned long long)seed_count, (unsigned long long)long_script_count,
           (unsigned long long)DIFF_LINES_SHORT_SCRIPT_LINE_COUNT, (unsigned long long)changed_line_total,
           (unsigned long long)minimum_total, (unsigned long long)shortest_count, (unsigned long long)worst_changed_line_count,
           (unsigned long long)worst_changed_line_minimum);
    array_destroy(&base);
    array_destroy(&document);
    array_destroy(&hunks);
    arena_destroy(&oracle_arena);
    arena_destroy(&scratch);
}

// A few edits to a file in which two lines of three are unique and the rest are common ones, like
// blank lines and braces: the hunks stay near the edits.
static void test_edited_files() {
    constexpr uint64_t LINE_COUNT = 800;
    Arena scratch = arena_create(TEST_LINE_CAPACITY * 2 * DIFF_SCRATCH_SIZE_PER_LINE);
    Arena oracle_arena = arena_create(1 << 25);
    Array<DiffHunk> hunks = array_create<DiffHunk>(TEST_LINE_CAPACITY);
    Array<uint64_t> base = array_create<uint64_t>(TEST_LINE_CAPACITY);
    Array<uint64_t> document = array_create<uint64_t>(TEST_LINE_CAPACITY);
    uint64_t seed_count = memory_is_guarded() ? 50 : 200;
    uint64_t failure_count = 0;
    uint64_t changed_line_total = 0;
    uint64_t minimum_total = 0;
    for (uint64_t seed = 1; seed <= seed_count && failure_count < 5; seed++) {
        uint64_t random_state = seed * 15485863;
        array_clear(&base);
        for (uint64_t line = 0; line < LINE_COUNT; line++) {
            uint64_t value = random_next(&random_state);
            *array_append(&base) = value % 3 == 0 ? value % 8 : value;
        }
        lines_fill_edited(&document, &base, 1 + random_next(&random_state) % 12, 30, 8, &random_state);
        Lines base_lines = {base.items, base.count};
        Lines document_lines = {document.items, document.count};
        DiffOutcome outcome = diff_lines_checked(base_lines, document_lines, UINT64_MAX, &scratch, &hunks, nullptr);
        uint64_t changed_line_count = hunks_changed_line_count(hunks.items, hunks.count);
        uint64_t changed_line_minimum = changed_line_count_minimum(base_lines, document_lines, &oracle_arena);
        bool is_right = outcome.is_valid && outcome.is_complete && changed_line_count >= changed_line_minimum &&
                        changed_line_count <= changed_line_minimum * CHANGED_LINE_FACTOR &&
                        changed_line_count < base.count + document.count;
        if (changed_line_minimum <= DIFF_LINES_SHORT_SCRIPT_LINE_COUNT) is_right = is_right && changed_line_count == changed_line_minimum;
        CHECK(is_right);
        if (!is_right) {
            printf("test_edited_files: seed %llu\n", (unsigned long long)seed);
            failure_count += 1;
        }
        changed_line_total += changed_line_count;
        minimum_total += changed_line_minimum;
    }
    printf("diff_lines on %llu edited files of %llu lines: %llu changed lines where %llu are the minimum\n",
           (unsigned long long)seed_count, (unsigned long long)LINE_COUNT, (unsigned long long)changed_line_total,
           (unsigned long long)minimum_total);
    array_destroy(&base);
    array_destroy(&document);
    array_destroy(&hunks);
    arena_destroy(&oracle_arena);
    arena_destroy(&scratch);
}

// Sides with structure that random lines do not have: repeated blocks, moved and reversed parts,
// periods, long runs of one line. Checked against everything that holds without an oracle.
static void lines_fill_structured(Array<uint64_t> *base, Array<uint64_t> *document, uint64_t *random_state) {
    uint64_t line_count = 1 + random_next(random_state) % 3000;
    uint64_t alphabet_sizes[] = {1, 2, 3, 4, 8, 50, 1000, 1 << 20};
    uint64_t alphabet_size = alphabet_sizes[random_next(random_state) % 8];
    uint64_t period = 1 + random_next(random_state) % 7;
    uint64_t base_shape = random_next(random_state) % 4;
    array_clear(base);
    for (uint64_t line = 0; line < line_count; line++) {
        uint64_t value = random_next(random_state) % alphabet_size;
        if (base_shape == 1) value = line % period;
        if (base_shape == 2) value = line / (line_count / 4 + 1) % alphabet_size;
        if (base_shape == 3 && line >= line_count / 2) value = base->items[line - line_count / 2];
        *array_append(base) = value;
    }
    array_clear(document);
    memcpy(array_append(document, line_count), base->items, line_count * sizeof(uint64_t));
    uint64_t change_count = random_next(random_state) % 4;
    for (uint64_t change = 0; change < change_count && document->count > 0; change++) {
        uint64_t first_line = random_next(random_state) % document->count;
        uint64_t run_line_count = 1 + random_next(random_state) % (document->count - first_line);
        if (random_next(random_state) % 2 == 0) run_line_count = minimum<uint64_t>(run_line_count, 40);
        uint64_t *run = document->items + first_line;
        uint64_t kind = random_next(random_state) % 5;
        if (kind == 0) {
            for (uint64_t index = 0; index < run_line_count / 2; index++) {
                uint64_t swapped = run[index];
                run[index] = run[run_line_count - 1 - index];
                run[run_line_count - 1 - index] = swapped;
            }
        } else if (kind == 1) {
            // Rotating the run by a third moves a block across the rest of it.
            uint64_t shift = run_line_count / 3;
            for (uint64_t index = 0; index < shift; index++) {
                uint64_t moved = run[0];
                memmove(run, run + 1, (run_line_count - 1) * sizeof(uint64_t));
                run[run_line_count - 1] = moved;
            }
        } else if (kind == 2) {
            array_remove(document, first_line, run_line_count);
        } else if (kind == 3) {
            for (uint64_t index = 0; index < run_line_count; index += 1 + random_next(random_state) % 3) {
                run[index] = alphabet_size + random_next(random_state) % 5;
            }
        } else if (document->count + run_line_count <= document->capacity) {
            // The run a second time, in front of itself.
            uint64_t *inserted = array_insert(document, first_line, run_line_count);
            memcpy(inserted, inserted + run_line_count, run_line_count * sizeof(uint64_t));
        }
    }
    if (random_next(random_state) % 2 == 0) {
        uint64_t edit_count = 1 + random_next(random_state) % 60;
        Array<uint64_t> edited = array_create<uint64_t>(document->capacity);
        lines_fill_edited(&edited, document, edit_count, 6, alphabet_size, random_state);
        array_clear(document);
        memcpy(array_append(document, edited.count), edited.items, edited.count * sizeof(uint64_t));
        array_destroy(&edited);
    }
}

static void test_structured_inputs() {
    constexpr uint64_t LINE_CAPACITY = 1 << 14;
    Arena scratch = arena_create(LINE_CAPACITY * 2 * DIFF_SCRATCH_SIZE_PER_LINE);
    Arena oracle_arena = arena_create(1ull << 27);
    Array<DiffHunk> full_hunks = array_create<DiffHunk>(LINE_CAPACITY);
    Array<DiffHunk> hunks = array_create<DiffHunk>(LINE_CAPACITY);
    Array<uint64_t> base = array_create<uint64_t>(LINE_CAPACITY);
    Array<uint64_t> document = array_create<uint64_t>(LINE_CAPACITY);
    uint64_t seed_count = memory_is_guarded() ? 300 : 1500;
    uint64_t failure_count = 0;
    for (uint64_t seed = 1; seed <= seed_count && failure_count < 5; seed++) {
        uint64_t random_state = seed * 6700417;
        lines_fill_structured(&base, &document, &random_state);
        Lines base_lines = {base.items, base.count};
        Lines document_lines = {document.items, document.count};
        DiffOutcome full = diff_lines_checked(base_lines, document_lines, UINT64_MAX, &scratch, &full_hunks, nullptr);
        bool is_right = full.is_valid && full.is_complete;
        // The oracle is quadratic: only the smaller inputs are held against it.
        if (base.count * document.count <= 1 << 20) {
            uint64_t changed_line_count = hunks_changed_line_count(full_hunks.items, full_hunks.count);
            uint64_t changed_line_minimum = changed_line_count_minimum(base_lines, document_lines, &oracle_arena);
            is_right = is_right && changed_line_count >= changed_line_minimum;
            if (changed_line_minimum <= DIFF_LINES_SHORT_SCRIPT_LINE_COUNT) {
                is_right = is_right && changed_line_count == changed_line_minimum;
            }
        }
        for (uint64_t round = 0; round < 6; round++) {
            uint64_t work_limit = random_next(&random_state) % (1ull << (4 + 3 * round));
            DiffOutcome limited = diff_lines_checked(base_lines, document_lines, work_limit, &scratch, &hunks, nullptr);
            is_right = is_right && limited.is_valid && (!limited.is_complete || hunk_lists_are_equal(&hunks, &full_hunks));
        }
        uint64_t scratch_size = random_next(&random_state) % ((base.count + document.count) * DIFF_SCRATCH_SIZE_PER_LINE + 1);
        arena_leave_size(&scratch, scratch_size);
        DiffOutcome cramped = diff_lines_checked(base_lines, document_lines, UINT64_MAX, &scratch, &hunks, nullptr);
        is_right = is_right && cramped.is_valid && (!cramped.is_complete || hunk_lists_are_equal(&hunks, &full_hunks));
        arena_rewind(&scratch, 0);
        CHECK(is_right);
        if (!is_right) {
            printf("test_structured_inputs: seed %llu\n", (unsigned long long)seed);
            failure_count += 1;
        }
    }
    array_destroy(&base);
    array_destroy(&document);
    array_destroy(&hunks);
    array_destroy(&full_hunks);
    arena_destroy(&oracle_arena);
    arena_destroy(&scratch);
}

// Values that all want the same few slots of a table, which hashes never do: grouping them must give
// up instead of probing a quadratic number of slots.
static void test_colliding_values() {
    constexpr uint64_t LINE_COUNT = 4000;
    Arena scratch = arena_create(LINE_COUNT * 2 * DIFF_SCRATCH_SIZE_PER_LINE);
    Array<DiffHunk> hunks = array_create<DiffHunk>(16);
    Array<uint64_t> lines = array_create<uint64_t>(2 * LINE_COUNT);
    for (uint64_t value = 0; lines.count < 2 * LINE_COUNT; value++) {
        if (hash_uint64(value) >> 54 == 0) *array_append(&lines) = value;
    }
    uint64_t start_time = time_now_nanoseconds();
    DiffOutcome outcome = diff_lines_checked({lines.items, LINE_COUNT}, {lines.items + LINE_COUNT, LINE_COUNT}, UINT64_MAX, &scratch,
                                             &hunks, nullptr);
    uint64_t nanoseconds = time_now_nanoseconds() - start_time;
    CHECK(outcome.is_valid && !outcome.is_complete && hunks.count == 1);
    printf("diff_lines on %llu values made to collide: %.3f ms\n", (unsigned long long)(2 * LINE_COUNT), (double)nanoseconds / 1e6);
    array_destroy(&lines);
    array_destroy(&hunks);
    arena_destroy(&scratch);
}

// More lines than diff_lines looks into. It reads nothing but the two ends of such sides, so they
// can be address space that was never written.
static void test_line_limit() {
    uint64_t line_count = DIFF_LINES_LINE_LIMIT + 2;
    uint64_t *base = (uint64_t *)memory_reserve(line_count * sizeof(uint64_t));
    uint64_t *document = (uint64_t *)memory_reserve(line_count * sizeof(uint64_t));
    base[0] = 1;
    document[0] = 1;
    base[1] = 2;
    document[1] = 3;
    base[line_count - 1] = 4;
    document[line_count - 1] = 5;
    Arena scratch = arena_create(1 << 16);
    Array<DiffHunk> hunks = array_create<DiffHunk>(4);
    DiffOutcome outcome = diff_lines_checked({base, line_count}, {document, line_count}, UINT64_MAX, &scratch, &hunks, nullptr);
    CHECK(outcome.is_valid && !outcome.is_complete && hunks.count == 1);
    CHECK(hunks.items[0].base_first_line == 1 && hunks.items[0].base_line_count == line_count - 1);
    CHECK(hunks.items[0].document_first_line == 1 && hunks.items[0].document_line_count == line_count - 1);

    uint64_t few_lines[] = {1, 3, 2, 5};
    outcome = diff_lines_checked({base, line_count}, {few_lines, 4}, UINT64_MAX, &scratch, &hunks, nullptr);
    CHECK(outcome.is_valid && !outcome.is_complete && hunks.count == 1);
    CHECK(hunks.items[0].base_first_line == 1 && hunks.items[0].base_line_count == line_count - 1);
    CHECK(hunks.items[0].document_first_line == 1 && hunks.items[0].document_line_count == 3);
    outcome = diff_lines_checked({few_lines, 4}, {base, line_count}, UINT64_MAX, &scratch, &hunks, nullptr);
    CHECK(outcome.is_valid && !outcome.is_complete && hunks.count == 1);
    CHECK(hunks.items[0].base_line_count == 3 && hunks.items[0].document_line_count == line_count - 1);

    array_destroy(&hunks);
    arena_destroy(&scratch);
    memory_release((uint8_t *)base, line_count * sizeof(uint64_t));
    memory_release((uint8_t *)document, line_count * sizeof(uint64_t));
}

// Memory for the tests with large sides, reserved once.
struct LargeTest {
    Array<uint64_t> base;
    Array<uint64_t> document;
    Array<DiffHunk> hunks;
    Arena scratch;
    uint64_t line_scale;   // lines that stand for a million: fewer under Guard Malloc
};

constexpr uint64_t LARGE_HUNK_CAPACITY = 1 << 22;
// About 16 comparisons per line of a million-line side: what the large cases must get by with.
constexpr uint64_t LARGE_WORK_LIMIT = 1 << 25;

static void large_test_create(LargeTest *test) {
    test->line_scale = memory_is_guarded() ? 100000 : 1000000;
    uint64_t line_capacity = 10 * test->line_scale + 16;
    test->base = array_create<uint64_t>(line_capacity);
    test->document = array_create<uint64_t>(line_capacity);
    test->hunks = array_create<DiffHunk>(LARGE_HUNK_CAPACITY);
    test->scratch = arena_create(2 * line_capacity * DIFF_SCRATCH_SIZE_PER_LINE);
}

static void large_test_destroy(LargeTest *test) {
    array_destroy(&test->base);
    array_destroy(&test->document);
    array_destroy(&test->hunks);
    arena_destroy(&test->scratch);
}

struct LargeResult {
    bool is_complete;
    uint64_t hunk_count;
    uint64_t changed_line_count;
    uint64_t nanoseconds;
};

// Runs diff_lines on the two sides of `test`, prints what it took and checks what holds for every
// input. `nanosecond_limit` is thirty to a hundred times what the unoptimized build was measured to
// need, or 50 ms where that is more: it catches an accidental quadratic, no more.
static LargeResult large_test_run(LargeTest *test, const char *name, uint64_t work_limit, uint64_t nanosecond_limit) {
    Lines base = {test->base.items, test->base.count};
    Lines document = {test->document.items, test->document.count};
    array_clear(&test->hunks);
    uint64_t start_time = time_now_nanoseconds();
    LargeResult result = {};
    result.is_complete = diff_lines(base.hashes, base.count, document.hashes, document.count, work_limit, &test->scratch,
                                    &test->hunks, nullptr);
    result.nanoseconds = time_now_nanoseconds() - start_time;
    result.hunk_count = test->hunks.count;
    result.changed_line_count = hunks_changed_line_count(test->hunks.items, test->hunks.count);
    CHECK(test->scratch.used_size == 0);
    CHECK(hunks_are_valid(base, document, test->hunks.items, test->hunks.count));
    CHECK(hunks_are_slid_down(base, document, test->hunks.items, test->hunks.count));
    CHECK(memory_is_guarded() || result.nanoseconds < nanosecond_limit);
    printf("diff_lines %-58s %8llu + %8llu lines: %9.3f ms, %7llu hunks, %8llu changed lines, %s\n", name,
           (unsigned long long)base.count, (unsigned long long)document.count, (double)result.nanoseconds / 1e6,
           (unsigned long long)result.hunk_count, (unsigned long long)result.changed_line_count,
           result.is_complete ? "complete" : "coarse");
    return result;
}

static void large_test_fill(Array<uint64_t> *lines, uint64_t line_count, uint64_t first_value, uint64_t value_step) {
    array_clear(lines);
    uint64_t *items = array_append(lines, line_count);
    for (uint64_t index = 0; index < line_count; index++) items[index] = first_value + index * value_step;
}

static void large_test_copy(Array<uint64_t> *lines, const Array<uint64_t> *source) {
    array_clear(lines);
    memcpy(array_append(lines, source->count), source->items, source->count * sizeof(uint64_t));
}

constexpr uint64_t MILLISECOND = 1000000;

static void test_identical_lines(LargeTest *test) {
    uint64_t line_count = test->line_scale;
    large_test_fill(&test->base, line_count, 7, 0);
    large_test_fill(&test->document, line_count, 7, 0);
    LargeResult result = large_test_run(test, "a million identical lines, both sides", LARGE_WORK_LIMIT, 50 * MILLISECOND);
    CHECK(result.is_complete && result.hunk_count == 0);
}

static void test_identical_lines_one_inserted(LargeTest *test) {
    uint64_t line_count = test->line_scale;
    large_test_fill(&test->base, line_count, 7, 0);
    large_test_fill(&test->document, line_count + 1, 7, 0);
    LargeResult result = large_test_run(test, "identical lines, one more of them in the middle", LARGE_WORK_LIMIT, 50 * MILLISECOND);
    CHECK(result.is_complete && result.hunk_count == 1 && result.changed_line_count == 1);
    // Which of the equal lines is the added one cannot be told: it is the last.
    CHECK(test->hunks.items[0].document_first_line == line_count && test->hunks.items[0].base_first_line == line_count);

    test->document.items[line_count / 2] = 8;
    result = large_test_run(test, "identical lines, another line inserted in the middle", LARGE_WORK_LIMIT, 50 * MILLISECOND);
    CHECK(result.is_complete && result.hunk_count == 1 && result.changed_line_count == 1);
    CHECK(test->hunks.items[0].document_first_line == line_count / 2 && test->hunks.items[0].document_line_count == 1);
}

static void test_identical_lines_one_removed_at_start(LargeTest *test) {
    uint64_t line_count = test->line_scale;
    large_test_fill(&test->base, line_count, 7, 0);
    large_test_fill(&test->document, line_count - 1, 7, 0);
    LargeResult result = large_test_run(test, "identical lines, one removed at the start", LARGE_WORK_LIMIT, 50 * MILLISECOND);
    CHECK(result.is_complete && result.hunk_count == 1 && result.changed_line_count == 1);
    CHECK(test->hunks.items[0].base_first_line == line_count - 1 && test->hunks.items[0].base_line_count == 1);

    test->base.items[0] = 8;
    result = large_test_run(test, "identical lines, another line removed at the start", LARGE_WORK_LIMIT, 50 * MILLISECOND);
    CHECK(result.is_complete && result.hunk_count == 1 && result.changed_line_count == 1);
    CHECK(test->hunks.items[0].base_first_line == 0 && test->hunks.items[0].document_first_line == 0);
}

static void test_identical_lines_one_appended(LargeTest *test) {
    uint64_t line_count = test->line_scale;
    large_test_fill(&test->base, line_count, 7, 0);
    large_test_fill(&test->document, line_count + 1, 7, 0);
    test->document.items[line_count] = 9;
    LargeResult result = large_test_run(test, "identical lines, another line appended at the end", LARGE_WORK_LIMIT, 50 * MILLISECOND);
    CHECK(result.is_complete && result.hunk_count == 1 && result.changed_line_count == 1);
    CHECK(test->hunks.items[0].document_first_line == line_count && test->hunks.items[0].document_line_count == 1);
}

// No common prefix or suffix, and all but four lines equal.
static void test_identical_lines_ends_differ(LargeTest *test) {
    uint64_t line_count = test->line_scale;
    large_test_fill(&test->base, line_count, 7, 0);
    large_test_fill(&test->document, line_count + 1, 7, 0);
    test->document.items[0] = 10;
    test->document.items[line_count] = 9;
    test->base.items[line_count - 1] = 11;
    LargeResult result = large_test_run(test, "identical lines, first and last differ", LARGE_WORK_LIMIT, 7000 * MILLISECOND);
    CHECK(result.is_complete && result.changed_line_count == 3);

    // Too many lines differ for a shortest script: every line is in one class, which must cost one
    // probe per line and not a probe run per line, and there is no rare line to anchor on.
    uint64_t changed_line_count = DIFF_LINES_SHORT_SCRIPT_LINE_COUNT;
    for (uint64_t change = 0; change < changed_line_count; change++) {
        test->document.items[(change + 1) * (line_count / (changed_line_count + 2))] = 100 + change;
    }
    result = large_test_run(test, "identical lines, 128 lines modified", LARGE_WORK_LIMIT, 20000 * MILLISECOND);
    CHECK(result.is_complete && result.changed_line_count >= 3 + 2 * changed_line_count);
    CHECK(result.changed_line_count <= CHANGED_LINE_FACTOR * (3 + 2 * changed_line_count));
}

static void test_nothing_in_common(LargeTest *test) {
    uint64_t line_count = test->line_scale;
    large_test_fill(&test->base, line_count, 1, 2);
    large_test_fill(&test->document, line_count, 2, 2);
    LargeResult result = large_test_run(test, "two files with nothing in common", LARGE_WORK_LIMIT, 12000 * MILLISECOND);
    CHECK(result.is_complete && result.hunk_count == 1 && result.changed_line_count == 2 * line_count);
}

static void test_every_second_line_blank(LargeTest *test) {
    uint64_t line_count = test->line_scale;
    large_test_fill(&test->base, line_count, 1000, 1);
    for (uint64_t index = 0; index < line_count; index += 2) test->base.items[index] = 5;
    large_test_copy(&test->document, &test->base);
    uint64_t random_state = 11;
    uint64_t changed_line_count = line_count / 100;
    for (uint64_t change = 0; change < changed_line_count; change++) {
        test->document.items[random_next(&random_state) % line_count] = (1ull << 40) + change;
    }
    LargeResult result = large_test_run(test, "every second line blank, 1% of the lines modified", LARGE_WORK_LIMIT, 15000 * MILLISECOND);
    CHECK(result.is_complete && result.changed_line_count <= 2 * changed_line_count);

    // Without the unique lines only the blank lines are left to align.
    for (uint64_t index = 1; index < line_count; index += 2) test->document.items[index] = (1ull << 41) + index;
    result = large_test_run(test, "every second line blank, every other line modified", LARGE_WORK_LIMIT, 50000 * MILLISECOND);
    CHECK(result.changed_line_count <= 2 * line_count);
}

static void test_reversed(LargeTest *test) {
    uint64_t line_count = test->line_scale;
    large_test_fill(&test->base, line_count, 1, 1);
    large_test_fill(&test->document, line_count, line_count, 0 - 1ull);
    LargeResult result = large_test_run(test, "a file reversed", LARGE_WORK_LIMIT, 18000 * MILLISECOND);
    CHECK(result.is_complete && result.changed_line_count == 2 * line_count - 2);
}

static void test_block_moved(LargeTest *test) {
    uint64_t line_count = test->line_scale;
    uint64_t block_line_count = line_count / 10;
    large_test_fill(&test->base, line_count, 1, 1);
    array_clear(&test->document);
    memcpy(array_append(&test->document, line_count - block_line_count), test->base.items + block_line_count,
           (line_count - block_line_count) * sizeof(uint64_t));
    memcpy(array_append(&test->document, block_line_count), test->base.items, block_line_count * sizeof(uint64_t));
    LargeResult result = large_test_run(test, "a block of a tenth moved from top to bottom", LARGE_WORK_LIMIT, 18000 * MILLISECOND);
    CHECK(result.is_complete && result.hunk_count == 2 && result.changed_line_count == 2 * block_line_count);
}

static void large_test_shuffle(Array<uint64_t> *lines, uint64_t *random_state) {
    for (uint64_t index = lines->count - 1; index > 0; index--) {
        uint64_t other = random_next(random_state) % (index + 1);
        uint64_t swapped = lines->items[index];
        lines->items[index] = lines->items[other];
        lines->items[other] = swapped;
    }
}

static void test_shuffled_unique_lines(LargeTest *test) {
    uint64_t line_count = test->line_scale;
    large_test_fill(&test->base, line_count, 1, 1);
    large_test_copy(&test->document, &test->base);
    uint64_t random_state = 5;
    large_test_shuffle(&test->document, &random_state);
    LargeResult result = large_test_run(test, "a file of unique lines shuffled", LARGE_WORK_LIMIT, 30000 * MILLISECOND);
    CHECK(result.changed_line_count < 2 * line_count);
}

static void test_shuffled_frequent_lines(LargeTest *test) {
    uint64_t line_count = test->line_scale;
    array_clear(&test->base);
    for (uint64_t index = 0; index < line_count; index++) *array_append(&test->base) = index % 4;
    large_test_copy(&test->document, &test->base);
    uint64_t random_state = 6;
    large_test_shuffle(&test->base, &random_state);
    large_test_shuffle(&test->document, &random_state);
    LargeResult result = large_test_run(test, "a file of four distinct lines shuffled", LARGE_WORK_LIMIT, 45000 * MILLISECOND);
    CHECK(result.changed_line_count < 2 * line_count);
    // The same without a limit: the search is cut where it stands instead of running to its end.
    if (!memory_is_guarded()) {
        result = large_test_run(test, "a file of four distinct lines shuffled, unlimited work", UINT64_MAX, 120000 * MILLISECOND);
        CHECK(result.is_complete && result.changed_line_count < line_count);
    }
}

// Every line occurs twice on each side and nowhere near its partners: no line is unique, every class
// is rare, and anchoring on them one by one would cost a pass over the file per line.
static void test_shuffled_pairs(LargeTest *test) {
    uint64_t line_count = test->line_scale;
    array_clear(&test->base);
    for (uint64_t index = 0; index < line_count; index++) *array_append(&test->base) = index / 2;
    large_test_copy(&test->document, &test->base);
    uint64_t random_state = 12;
    large_test_shuffle(&test->base, &random_state);
    large_test_shuffle(&test->document, &random_state);
    LargeResult result = large_test_run(test, "every line twice on each side, shuffled", LARGE_WORK_LIMIT, 60000 * MILLISECOND);
    CHECK(result.changed_line_count < 2 * line_count);
}

static void test_blocks_swapped(LargeTest *test) {
    uint64_t line_count = test->line_scale;
    array_clear(&test->base);
    array_clear(&test->document);
    for (uint64_t index = 0; index < line_count; index++) {
        *array_append(&test->base) = index < line_count / 2 ? 1 : 2;
        *array_append(&test->document) = index < line_count / 2 ? 2 : 1;
    }
    LargeResult result = large_test_run(test, "two blocks of identical lines swapped", 8 * LARGE_WORK_LIMIT, 60000 * MILLISECOND);
    CHECK(result.is_complete && result.changed_line_count == line_count);
}

static void test_shuffled_rare_lines(LargeTest *test) {
    uint64_t line_count = test->line_scale;
    array_clear(&test->base);
    array_clear(&test->document);
    uint64_t random_state = 8;
    for (uint64_t index = 0; index < line_count; index++) {
        *array_append(&test->base) = random_next(&random_state) % (line_count / 3);
        *array_append(&test->document) = random_next(&random_state) % (line_count / 3);
    }
    large_test_run(test, "two files of random lines, each about three times", LARGE_WORK_LIMIT, 20000 * MILLISECOND);
}

struct Canceller {
    JobControl *control;
    uint32_t delay_microseconds;
};

static void *canceller_run(void *argument) {
    Canceller *canceller = (Canceller *)argument;
    usleep(canceller->delay_microseconds);
    canceller->control->is_cancel_requested.store(true);
    return nullptr;
}

// Cancels a call at several moments of its run, so that different passes are interrupted: whatever
// is returned is valid and is not called complete. The moments are fractions of what the call took
// when nothing stopped it, none later than a quarter, so that it cannot be done before one of them.
static void test_cancelled_while_running(LargeTest *test) {
    uint64_t line_count = test->line_scale;
    array_clear(&test->base);
    for (uint64_t index = 0; index < line_count; index++) *array_append(&test->base) = index % 4;
    large_test_copy(&test->document, &test->base);
    uint64_t random_state = 9;
    large_test_shuffle(&test->base, &random_state);
    large_test_shuffle(&test->document, &random_state);
    Lines base = {test->base.items, test->base.count};
    Lines document = {test->document.items, test->document.count};
    LargeResult full = large_test_run(test, "four distinct lines shuffled, before it is cancelled", UINT64_MAX, 120000 * MILLISECOND);
    CHECK(full.is_complete);
    uint64_t divisors[] = {0, 1000, 200, 50, 16, 8, 4};
    for (uint64_t divisor_index = 0; divisor_index < 7; divisor_index++) {
        uint64_t divisor = divisors[divisor_index];
        JobControl control = {};
        Canceller canceller = {&control, divisor == 0 ? 0 : (uint32_t)(full.nanoseconds / 1000 / divisor)};
        pthread_t thread;
        int32_t thread_error = pthread_create(&thread, nullptr, canceller_run, &canceller);
        ASSERT(thread_error == 0);
        array_clear(&test->hunks);
        uint64_t start_time = time_now_nanoseconds();
        bool is_complete = diff_lines(base.hashes, base.count, document.hashes, document.count, UINT64_MAX, &test->scratch,
                                      &test->hunks, &control);
        uint64_t nanoseconds = time_now_nanoseconds() - start_time;
        pthread_join(thread, nullptr);
        CHECK(!is_complete);
        CHECK(test->scratch.used_size == 0);
        CHECK(hunks_are_valid(base, document, test->hunks.items, test->hunks.count));
        printf("diff_lines cancelled after %7u microseconds: returned after %9.3f ms with %llu hunks\n",
               canceller.delay_microseconds, (double)nanoseconds / 1e6, (unsigned long long)test->hunks.count);
    }
}

// The limits of the small tests again where the passes are long: valid hunks whatever stops the call.
static void test_early_stops_in_large_file(LargeTest *test) {
    uint64_t line_count = test->line_scale;
    large_test_fill(&test->base, line_count, 1, 1);
    array_clear(&test->document);
    uint64_t random_state = 4;
    for (uint64_t index = 0; index < line_count; index++) {
        uint64_t choice = random_next(&random_state) % 200;
        if (choice == 0) continue;
        *array_append(&test->document) = choice == 1 ? (1ull << 42) + index : test->base.items[index];
    }
    Lines base = {test->base.items, test->base.count};
    Lines document = {test->document.items, test->document.count};
    LargeResult full = large_test_run(test, "1% of a million lines removed or modified", UINT64_MAX, 16000 * MILLISECOND);
    CHECK(full.is_complete);

    for (uint64_t capacity = 1; capacity <= 3; capacity++) {
        Array<DiffHunk> hunks = array_create<DiffHunk>(capacity);
        CHECK(!diff_lines(base.hashes, base.count, document.hashes, document.count, UINT64_MAX, &test->scratch, &hunks, nullptr));
        CHECK(hunks.count == capacity && hunks_are_valid(base, document, hunks.items, hunks.count));
        array_destroy(&hunks);
    }

    uint64_t work_limits[] = {0, 1, 1000, line_count / 100, line_count / 10, line_count, 64 * line_count};
    for (uint64_t limit_index = 0; limit_index < 7; limit_index++) {
        uint64_t work_limit = work_limits[limit_index];
        array_clear(&test->hunks);
        bool is_complete = diff_lines(base.hashes, base.count, document.hashes, document.count, work_limit, &test->scratch,
                                      &test->hunks, nullptr);
        CHECK(hunks_are_valid(base, document, test->hunks.items, test->hunks.count));
        CHECK(hunks_are_slid_down(base, document, test->hunks.items, test->hunks.count));
        CHECK(test->hunks.count <= full.hunk_count);
        printf("diff_lines with a work limit of %10llu: %7llu hunks, %s\n", (unsigned long long)work_limit,
               (unsigned long long)test->hunks.count, is_complete ? "complete" : "coarse");
    }

    uint64_t scratch_sizes_per_line[] = {0, 1, 2, 4, 6, 12, 20, 24, DIFF_SCRATCH_SIZE_PER_LINE};
    for (uint64_t size_index = 0; size_index < 9; size_index++) {
        uint64_t scratch_size_per_line = scratch_sizes_per_line[size_index];
        Arena scratch = arena_create((base.count + document.count) * scratch_size_per_line);
        array_clear(&test->hunks);
        bool is_complete = diff_lines(base.hashes, base.count, document.hashes, document.count, UINT64_MAX, &scratch, &test->hunks,
                                      nullptr);
        CHECK(scratch.used_size == 0);
        CHECK(hunks_are_valid(base, document, test->hunks.items, test->hunks.count));
        CHECK(is_complete || scratch_size_per_line < DIFF_SCRATCH_SIZE_PER_LINE);
        CHECK(!is_complete || test->hunks.count == full.hunk_count);
        printf("diff_lines with %2llu bytes of scratch per line: %7llu hunks, %s\n", (unsigned long long)scratch_size_per_line,
               (unsigned long long)test->hunks.count, is_complete ? "complete" : "coarse");
        arena_destroy(&scratch);
    }
}

static void test_typical_changes(LargeTest *test) {
    for (uint64_t scale = 1; scale <= 100; scale *= 100) {
        uint64_t line_count = test->line_scale * scale / 10;
        large_test_fill(&test->base, line_count, 1, 1);
        large_test_copy(&test->document, &test->base);
        test->document.items[line_count / 2] = 1ull << 40;
        LargeResult result = large_test_run(test, scale == 1 ? "one line modified in 100 thousand lines" : "one line modified in 10 million lines",
                                            LARGE_WORK_LIMIT, (scale == 1 ? 50 : 250) * MILLISECOND);
        CHECK(result.is_complete && result.hunk_count == 1 && result.changed_line_count == 2);
    }

    uint64_t line_count = 10 * test->line_scale;
    large_test_fill(&test->base, line_count, 1, 1);
    large_test_copy(&test->document, &test->base);
    test->document.items[line_count / 4] = 1ull << 40;
    test->document.items[line_count / 4 * 3] = 1ull << 41;
    LargeResult far_apart = large_test_run(test, "two lines modified, 5 million lines apart", LARGE_WORK_LIMIT, 50000 * MILLISECOND);
    CHECK(far_apart.is_complete && far_apart.hunk_count == 2 && far_apart.changed_line_count == 4);

    line_count = test->line_scale;
    large_test_fill(&test->base, line_count, 1, 1);
    uint64_t random_state = 3;
    for (uint64_t index = 0; index < line_count; index++) {
        if (random_next(&random_state) % 4 == 0) test->base.items[index] = (1ull << 50) + random_next(&random_state) % 20;
    }
    array_clear(&test->document);
    uint64_t edit_count = 0;
    for (uint64_t index = 0; index < line_count; index++) {
        uint64_t choice = random_next(&random_state) % 300;
        if (choice == 0) {
            edit_count += 1;
            continue;
        }
        if (choice == 1) {
            *array_append(&test->document) = (1ull << 41) + index;
            edit_count += 1;
        }
        *array_append(&test->document) = choice == 2 ? (1ull << 42) + index : test->base.items[index];
        if (choice == 2) edit_count += 2;
    }
    LargeResult result = large_test_run(test, "1% of a million lines removed, added or modified", LARGE_WORK_LIMIT, 16000 * MILLISECOND);
    CHECK(result.is_complete && result.changed_line_count <= edit_count);

    // Same input, same hunks.
    Array<DiffHunk> first_hunks = array_create<DiffHunk>(test->hunks.count + 1);
    memcpy(array_append(&first_hunks, test->hunks.count), test->hunks.items, test->hunks.count * sizeof(DiffHunk));
    large_test_run(test, "the same again", LARGE_WORK_LIMIT, 16000 * MILLISECOND);
    CHECK(hunk_lists_are_equal(&first_hunks, &test->hunks));
    array_destroy(&first_hunks);
}

int32_t main() {
    test_simple_cases();
    test_early_stops();
    test_quality_against_shortest_script();
    test_edited_files();
    test_structured_inputs();
    test_colliding_values();
    test_line_limit();
    LargeTest large_test = {};
    large_test_create(&large_test);
    test_typical_changes(&large_test);
    test_identical_lines(&large_test);
    test_identical_lines_one_inserted(&large_test);
    test_identical_lines_one_removed_at_start(&large_test);
    test_identical_lines_one_appended(&large_test);
    test_identical_lines_ends_differ(&large_test);
    test_nothing_in_common(&large_test);
    test_every_second_line_blank(&large_test);
    test_reversed(&large_test);
    test_block_moved(&large_test);
    test_shuffled_unique_lines(&large_test);
    test_shuffled_frequent_lines(&large_test);
    test_shuffled_rare_lines(&large_test);
    test_shuffled_pairs(&large_test);
    test_blocks_swapped(&large_test);
    test_early_stops_in_large_file(&large_test);
    test_cancelled_while_running(&large_test);
    large_test_destroy(&large_test);
    return test_finish("diff_lines");
}
