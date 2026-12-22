#include <cstdio>

#include "base/memory.h"
#include "base/string.h"
#include "diff/diff.h"
#include "test.h"

// Checks of what diff_intraline promises for every input, written without looking at how it works:
// any bytes, every limit reached and exceeded, an arena of every size, the work limit.

constexpr uint64_t TEST_ARENA_SIZE = 8ull << 20;

static bool offset_splits_sequence(String line, uint64_t offset) {
    return offset > 0 && offset < line.size && line.data[offset] >= 0x80 && line.data[offset] <= 0xBF &&
           line.data[offset - 1] >= 0x80;
}

// Marks the bytes of `line` that the ranges cover in `is_marked`; false when the ranges are not
// ascending, touch, leave the line or split a UTF-8 sequence.
static bool ranges_mark(String line, const ByteRange *ranges, uint32_t range_count, uint8_t *is_marked) {
    memset(is_marked, 0, line.size);
    uint64_t previous_end_offset = 0;
    for (uint32_t index = 0; index < range_count; index += 1) {
        uint64_t start_offset = ranges[index].start_offset;
        uint64_t end_offset = ranges[index].end_offset;
        if (start_offset >= end_offset || end_offset > line.size) return false;
        if (index > 0 && start_offset <= previous_end_offset) return false;
        if (offset_splits_sequence(line, start_offset) || offset_splits_sequence(line, end_offset)) return false;
        memset(is_marked + start_offset, 1, end_offset - start_offset);
        previous_end_offset = end_offset;
    }
    return true;
}

static bool diff_is_valid(String base_line, String document_line, const IntralineDiff *diff, Arena *scratch) {
    uint64_t scratch_mark = scratch->used_size;
    uint8_t *base_marks = arena_allocate(scratch, base_line.size, 1);
    uint8_t *document_marks = arena_allocate(scratch, document_line.size, 1);
    ASSERT(base_marks != nullptr && document_marks != nullptr);
    bool is_valid = ranges_mark(base_line, diff->base_ranges, diff->base_range_count, base_marks) &&
                    ranges_mark(document_line, diff->document_ranges, diff->document_range_count, document_marks);
    uint64_t base_offset = 0;
    uint64_t document_offset = 0;
    while (is_valid) {
        while (base_offset < base_line.size && base_marks[base_offset] != 0) base_offset += 1;
        while (document_offset < document_line.size && document_marks[document_offset] != 0) document_offset += 1;
        if (base_offset == base_line.size || document_offset == document_line.size) break;
        is_valid = base_line.data[base_offset] == document_line.data[document_offset];
        base_offset += 1;
        document_offset += 1;
    }
    is_valid = is_valid && base_offset == base_line.size && document_offset == document_line.size;
    arena_rewind(scratch, scratch_mark);
    return is_valid;
}

static bool diffs_are_equal(const IntralineDiff *first, const IntralineDiff *second) {
    if (first->base_range_count != second->base_range_count) return false;
    if (first->document_range_count != second->document_range_count) return false;
    for (uint32_t index = 0; index < first->base_range_count; index += 1) {
        if (first->base_ranges[index].start_offset != second->base_ranges[index].start_offset) return false;
        if (first->base_ranges[index].end_offset != second->base_ranges[index].end_offset) return false;
    }
    for (uint32_t index = 0; index < first->document_range_count; index += 1) {
        if (first->document_ranges[index].start_offset != second->document_ranges[index].start_offset) return false;
        if (first->document_ranges[index].end_offset != second->document_ranges[index].end_offset) return false;
    }
    return true;
}

static void pair_print(const char *what, String base_line, String document_line) {
    fprintf(stderr, "  %s\n    base:", what);
    for (uint64_t offset = 0; offset < base_line.size && offset < 80; offset += 1)
        fprintf(stderr, " %02X", base_line.data[offset]);
    fprintf(stderr, "\n    document:");
    for (uint64_t offset = 0; offset < document_line.size && offset < 80; offset += 1) {
        fprintf(stderr, " %02X", document_line.data[offset]);
    }
    fprintf(stderr, "\n");
}

// Runs the pair both ways in an arena that holds something already; false when a promise is broken.
static bool pair_check(String base_line, String document_line, Arena *arena, Arena *scratch) {
    uint64_t arena_mark = arena->used_size;
    bool is_valid = true;
    for (uint32_t direction = 0; direction < 2 && is_valid; direction += 1) {
        String first = direction == 0 ? base_line : document_line;
        String second = direction == 0 ? document_line : base_line;
        IntralineDiff diff = {};
        is_valid = diff_intraline(first, second, arena, &diff) && diff_is_valid(first, second, &diff, scratch);
        uint64_t ranges_size = ((uint64_t)diff.base_range_count + diff.document_range_count) * sizeof(ByteRange);
        is_valid = is_valid && arena->used_size - arena_mark >= ranges_size &&
                   arena->used_size - arena_mark < ranges_size + alignof(ByteRange);
        is_valid = is_valid && (diff.base_range_count == 0) == (diff.base_ranges == nullptr) &&
                   (diff.document_range_count == 0) == (diff.document_ranges == nullptr);
        if (is_valid && string_equals(first, second))
            is_valid = diff.base_range_count == 0 && diff.document_range_count == 0;
        if (is_valid && !string_equals(first, second)) is_valid = diff.base_range_count + diff.document_range_count > 0;
        arena_rewind(arena, arena_mark);
    }
    if (!is_valid) pair_print("a promise is broken for the pair", base_line, document_line);
    return is_valid;
}

// One byte of every kind the token and sequence rules tell apart.
static const uint8_t KIND_BYTES[] = {'a', 'B', '_', '7', ' ', '.', 0x85, 0xC3, 0xE4, 0xF0, 0xFF};

static void test_every_short_pair() {
    Arena arena = arena_create(TEST_ARENA_SIZE);
    Arena scratch = arena_create(TEST_ARENA_SIZE);
    arena_allocate(&arena, 3, 1);
    // Every line of up to three such bytes against every other one; fewer where each call is slow.
    uint32_t kind_count = memory_is_guarded() ? 5 : (uint32_t)sizeof(KIND_BYTES);
#ifndef NDEBUG
    kind_count = minimum<uint32_t>(kind_count, 9);
#endif
    const uint8_t *kinds = KIND_BYTES + sizeof(KIND_BYTES) - kind_count;
    uint32_t line_count = 1 + kind_count + kind_count * kind_count + kind_count * kind_count * kind_count;
    uint8_t(*lines)[3] = (uint8_t(*)[3])arena_allocate(&scratch, 3ull * line_count, 1);
    uint8_t *sizes = arena_allocate(&scratch, line_count, 1);
    uint32_t made_count = 0;
    for (uint32_t size = 0; size <= 3; size += 1) {
        uint32_t combination_count = 1;
        for (uint32_t index = 0; index < size; index += 1) combination_count *= kind_count;
        for (uint32_t combination = 0; combination < combination_count; combination += 1) {
            uint32_t rest = combination;
            for (uint32_t index = 0; index < size; index += 1) {
                lines[made_count][index] = kinds[rest % kind_count];
                rest /= kind_count;
            }
            sizes[made_count] = (uint8_t)size;
            made_count += 1;
        }
    }
    CHECK(made_count == line_count);
    uint64_t failure_count = 0;
    for (uint32_t base_index = 0; base_index < line_count && failure_count < 5; base_index += 1) {
        for (uint32_t document_index = base_index; document_index < line_count && failure_count < 5; document_index += 1) {
            String base_line = {lines[base_index], sizes[base_index]};
            String document_line = {lines[document_index], sizes[document_index]};
            if (!pair_check(base_line, document_line, &arena, &scratch)) {
                failure_count += 1;
            }
        }
    }
    CHECK(failure_count == 0);
    arena_destroy(&arena);
    arena_destroy(&scratch);
}

static uint8_t random_byte(uint64_t *random_state) {
    uint64_t choice = random_next(random_state) % 8;
    if (choice < 3) return KIND_BYTES[random_next(random_state) % sizeof(KIND_BYTES)];
    if (choice < 5) return (uint8_t)(0x80 + random_next(random_state) % 0x80);
    if (choice < 7) return (uint8_t)(0x20 + random_next(random_state) % 0x60);
    return (uint8_t)random_next(random_state);
}

// `line` with `edit_count` bytes removed, inserted or replaced anywhere, also inside sequences.
static String line_create_mutated(String line, uint64_t edit_count, uint64_t size_limit, uint64_t *random_state,
                                  Arena *arena) {
    uint8_t *bytes = arena_allocate(arena, line.size + edit_count, 1);
    ASSERT(bytes != nullptr);
    if (line.size > 0) memcpy(bytes, line.data, line.size);
    uint64_t size = line.size;
    for (uint64_t edit = 0; edit < edit_count; edit += 1) {
        uint64_t kind = random_next(random_state) % 3;
        uint64_t offset = random_next(random_state) % (size + 1);
        if (kind == 0 && offset < size) {
            memmove(bytes + offset, bytes + offset + 1, size - offset - 1);
            size -= 1;
        } else if (kind == 1 && offset < size) {
            bytes[offset] = random_byte(random_state);
        } else if (size < size_limit) {
            memmove(bytes + offset + 1, bytes + offset, size - offset);
            bytes[offset] = random_byte(random_state);
            size += 1;
        }
    }
    return {bytes, size};
}

static String line_create_random(uint64_t size, uint64_t *random_state, Arena *arena) {
    uint8_t *bytes = arena_allocate(arena, size, 1);
    ASSERT(bytes != nullptr);
    for (uint64_t offset = 0; offset < size; offset += 1) bytes[offset] = random_byte(random_state);
    return {bytes, size};
}

static void test_random_bytes() {
    Arena arena = arena_create(TEST_ARENA_SIZE);
    Arena scratch = arena_create(TEST_ARENA_SIZE);
    uint64_t random_state = 0x5eed0b17e5;
    uint32_t round_count = memory_is_guarded() ? 20000 : 300000;
    uint64_t failure_count = 0;
    for (uint32_t round = 0; round < round_count && failure_count < 5; round += 1) {
        uint64_t scratch_mark = scratch.used_size;
        String base_line = line_create_random(random_next(&random_state) % 48, &random_state, &scratch);
        String document_line =
            round % 4 == 0 ? line_create_random(random_next(&random_state) % 48, &random_state, &scratch)
                           : line_create_mutated(base_line, 1 + random_next(&random_state) % 4, 64, &random_state, &scratch);
        if (!pair_check(base_line, document_line, &arena, &scratch)) failure_count += 1;
        arena_rewind(&scratch, scratch_mark);
    }
    CHECK(failure_count == 0);
    arena_destroy(&arena);
    arena_destroy(&scratch);
}

static bool diff_is_whole_lines(String base_line, String document_line, const IntralineDiff *diff) {
    if (diff->base_range_count != (base_line.size > 0 ? 1u : 0u)) return false;
    if (diff->document_range_count != (document_line.size > 0 ? 1u : 0u)) return false;
    if (base_line.size > 0 &&
        (diff->base_ranges[0].start_offset != 0 || diff->base_ranges[0].end_offset != base_line.size)) {
        return false;
    }
    return document_line.size == 0 ||
           (diff->document_ranges[0].start_offset == 0 && diff->document_ranges[0].end_offset == document_line.size);
}

// Lines one byte below, at and one byte above the size limit, of every kind of content.
static void test_size_limit() {
    Arena arena = arena_create(TEST_ARENA_SIZE);
    Arena scratch = arena_create(TEST_ARENA_SIZE);
    uint64_t random_state = 0x512e11;
    uint32_t round_count = memory_is_guarded() ? 6 : 40;
    for (uint32_t round = 0; round < round_count; round += 1) {
        uint64_t scratch_mark = scratch.used_size;
        uint64_t base_size = DIFF_INTRALINE_SIZE_LIMIT - 1 + round % 3;
        uint64_t document_size = DIFF_INTRALINE_SIZE_LIMIT - 1 + round / 3 % 3;
        String base_line = line_create_random(base_size, &random_state, &scratch);
        String document_line = line_create_random(document_size, &random_state, &scratch);
        if (round % 2 == 0) {
            // Mostly the same line, so that the comparison has work to do up to the last byte.
            uint8_t *bytes = (uint8_t *)document_line.data;
            memcpy(bytes, base_line.data, minimum(base_size, document_size));
            for (uint32_t edit = 0; edit < 1 + round; edit += 1) {
                bytes[random_next(&random_state) % document_size] = random_byte(&random_state);
            }
        }
        CHECK(pair_check(base_line, document_line, &arena, &scratch));
        IntralineDiff diff = {};
        CHECK(diff_intraline(base_line, document_line, &arena, &diff));
        if (base_size > DIFF_INTRALINE_SIZE_LIMIT || document_size > DIFF_INTRALINE_SIZE_LIMIT) {
            CHECK(diff_is_whole_lines(base_line, document_line, &diff));
        }
        arena_rewind(&arena, 0);
        arena_rewind(&scratch, scratch_mark);
    }

    // Sizes that a ByteRange cannot hold; the bytes of a line above the limit are not looked at.
    const uint8_t byte = 'a';
    const uint64_t huge_sizes[] = {(1ull << 32) - 1, 1ull << 32, (1ull << 32) + 1, UINT64_MAX};
    for (uint64_t huge_size : huge_sizes) {
        IntralineDiff diff = {};
        diff.base_range_count = 3;
        uint64_t arena_mark = arena.used_size;
        bool is_done = diff_intraline({&byte, huge_size}, {&byte, 1}, &arena, &diff);
        if (huge_size <= UINT32_MAX) {
            CHECK(is_done && diff.base_range_count == 1 && diff.base_ranges[0].start_offset == 0 &&
                  diff.base_ranges[0].end_offset == huge_size && diff.document_range_count == 1);
        } else {
            CHECK(!is_done && diff.base_ranges == nullptr && diff.base_range_count == 0 && diff.document_ranges == nullptr &&
                  diff.document_range_count == 0 && arena.used_size == arena_mark);
        }
        arena_rewind(&arena, arena_mark);
        diff = {};
        is_done = diff_intraline({&byte, 1}, {&byte, huge_size}, &arena, &diff);
        CHECK(is_done == (huge_size <= UINT32_MAX) && arena.used_size == arena_mark + (is_done ? 2 * sizeof(ByteRange) : 0));
        arena_rewind(&arena, arena_mark);
    }
    arena_destroy(&arena);
    arena_destroy(&scratch);
}

// The smallest number of free bytes with which the call succeeds, found by trying every number
// up to `need_limit`: below it the call fails and changes nothing, from it on the result is the same.
static uint64_t arena_need_check(String base_line, String document_line, uint64_t need_limit, uint64_t step,
                                 Arena *scratch) {
    Arena reference_arena = arena_create(TEST_ARENA_SIZE);
    IntralineDiff expected = {};
    CHECK(diff_intraline(base_line, document_line, &reference_arena, &expected));
    Arena arena = arena_create(TEST_ARENA_SIZE);
    uint64_t need = UINT64_MAX;
    uint64_t failure_count = 0;
    for (uint64_t free_size = 0; free_size <= need_limit && failure_count == 0; free_size += step) {
        uint64_t filled_size = arena.reserved_size - free_size;
        uint8_t *filler = arena_allocate(&arena, filled_size, 1);
        ASSERT(filler != nullptr);
        IntralineDiff diff = {};
        diff.document_range_count = 9;
        if (diff_intraline(base_line, document_line, &arena, &diff)) {
            if (need == UINT64_MAX) need = free_size;
            if (!diffs_are_equal(&diff, &expected) || !diff_is_valid(base_line, document_line, &diff, scratch))
                failure_count += 1;
        } else {
            if (need != UINT64_MAX || arena.used_size != filled_size) failure_count += 1;
            if (diff.base_ranges != nullptr || diff.base_range_count != 0) failure_count += 1;
            if (diff.document_ranges != nullptr || diff.document_range_count != 0) failure_count += 1;
        }
        arena_rewind(&arena, 0);
    }
    CHECK(failure_count == 0);
    CHECK(need != UINT64_MAX);
    arena_destroy(&arena);
    arena_destroy(&reference_arena);
    return need;
}

static void test_arena_of_every_size() {
    Arena scratch = arena_create(TEST_ARENA_SIZE);
    const String pairs[][2] = {
        {string_literal("x"), string_literal("y")},
        {string_literal(""), string_literal("y")},
        {string_literal("int count = 0;"), string_literal("int item_count = 10; // more")},
        {string_literal("a.b.c.d.e.f.g.h.i.j"), string_literal("a,b.c,d.e,f.g,h.i,j")},
        {string_literal("one two three four"), string_literal("eins zwei drei vier")},
        {string_literal("\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E text"),
         string_literal("\xE6\x97\xA5\xE6\x9C\xAC text\xC3\xA9")},
    };
    for (const String *pair : pairs) {
        uint64_t need = arena_need_check(pair[0], pair[1], memory_is_guarded() ? 2048 : 8192, 1, &scratch);
        CHECK(need >= sizeof(ByteRange) && need <= 8192);
    }
    // A long pair: every size around each power of two and around the need itself.
    uint64_t random_state = 0xa2e7a;
    String base_line = line_create_random(3000, &random_state, &scratch);
    String document_line = line_create_mutated(base_line, 40, 4000, &random_state, &scratch);
    uint64_t coarse_need = arena_need_check(base_line, document_line, DIFF_INTRALINE_ARENA_SIZE, 4096, &scratch);
    CHECK(coarse_need <= DIFF_INTRALINE_ARENA_SIZE);
    Arena arena = arena_create(TEST_ARENA_SIZE);
    for (uint64_t free_size = coarse_need - 4096; free_size <= coarse_need; free_size += memory_is_guarded() ? 64 : 1) {
        uint64_t filled_size = arena.reserved_size - free_size;
        arena_allocate(&arena, filled_size, 1);
        IntralineDiff diff = {};
        bool is_done = diff_intraline(base_line, document_line, &arena, &diff);
        CHECK(is_done || arena.used_size == filled_size);
        CHECK(!is_done || diff_is_valid(base_line, document_line, &diff, &scratch));
        arena_rewind(&arena, 0);
    }
    arena_destroy(&arena);
    arena_destroy(&scratch);
}

struct LineBuilder {
    uint8_t *bytes;
    uint64_t size;
    uint64_t capacity;
};

static LineBuilder line_builder_create(uint64_t capacity, Arena *arena) {
    LineBuilder builder = {arena_allocate(arena, capacity, 1), 0, capacity};
    ASSERT(builder.bytes != nullptr);
    return builder;
}

// False, with nothing appended, when the text does not fit.
static bool line_builder_append(LineBuilder *builder, String text) {
    if (text.size > builder->capacity - builder->size) return false;
    memcpy(builder->bytes + builder->size, text.data, text.size);
    builder->size += text.size;
    return true;
}

static String line_builder_string(const LineBuilder *builder) {
    return {builder->bytes, builder->size};
}

struct SweepCounts {
    uint32_t single_range_count;
    uint32_t several_ranges_count;
};

static void sweep_pair_check(String base_line, String document_line, Arena *arena, Arena *scratch, SweepCounts *counts) {
    CHECK(pair_check(base_line, document_line, arena, scratch));
    IntralineDiff diff = {};
    CHECK(diff_intraline(base_line, document_line, arena, &diff));
    if (diff.base_range_count <= 1 && diff.document_range_count <= 1) {
        counts->single_range_count += 1;
    } else {
        counts->several_ranges_count += 1;
    }
    arena_rewind(arena, 0);
}

// Pairs that need a little less and a little more work than DIFF_INTRALINE_WORK_LIMIT allows, so
// that the comparison gives up before a round, in the middle of one, and not at all.
static void test_work_limit_at_every_point() {
    Arena arena = arena_create(TEST_ARENA_SIZE);
    Arena scratch = arena_create(TEST_ARENA_SIZE);
    uint64_t random_state = 0x11317;

    // Words that are all different, of which every tenth is replaced: the work is in the rounds,
    // about half the square of the number of replaced words.
    SweepCounts round_counts = {};
    uint32_t step = memory_is_guarded() ? 20 : 2;
    for (uint32_t replaced_count = 230; replaced_count <= 290; replaced_count += step) {
        uint64_t scratch_mark = scratch.used_size;
        LineBuilder base = line_builder_create(DIFF_INTRALINE_SIZE_LIMIT, &scratch);
        LineBuilder document = line_builder_create(DIFF_INTRALINE_SIZE_LIMIT, &scratch);
        line_builder_append(&base, string_literal("start "));
        line_builder_append(&document, string_literal("start "));
        for (uint32_t index = 0; index < 10 * replaced_count; index += 1) {
            uint8_t word[4] = {(uint8_t)('a' + index % 26), (uint8_t)('a' + index / 26 % 26),
                               (uint8_t)('a' + index / 676 % 26), ' '};
            uint8_t other_word[4] = {(uint8_t)('A' + random_next(&random_state) % 26), word[0], word[1], ' '};
            CHECK(line_builder_append(&base, {word, 4}));
            CHECK(line_builder_append(&document, {index % 10 == 5 ? other_word : word, 4}));
        }
        sweep_pair_check(line_builder_string(&base), line_builder_string(&document), &arena, &scratch, &round_counts);
        arena_rewind(&scratch, scratch_mark);
    }
    CHECK(round_counts.single_range_count > 0 && round_counts.several_ranges_count > 0);

    // One word repeated, with a few of them replaced: the work is in stepping over equal words on
    // every diagonal, thousands of them per replaced word.
    SweepCounts step_counts = {};
    for (uint32_t replaced_count = 1; replaced_count <= 48; replaced_count += memory_is_guarded() ? 8 : 1) {
        uint64_t scratch_mark = scratch.used_size;
        LineBuilder base = line_builder_create(DIFF_INTRALINE_SIZE_LIMIT, &scratch);
        LineBuilder document = line_builder_create(DIFF_INTRALINE_SIZE_LIMIT, &scratch);
        line_builder_append(&base, string_literal("{ "));
        line_builder_append(&document, string_literal("{ "));
        uint32_t word_count = (DIFF_INTRALINE_SIZE_LIMIT - 4) / 3;
        for (uint32_t index = 0; index < word_count; index += 1) {
            bool is_replaced = index % (word_count / replaced_count) == word_count / replaced_count / 2;
            CHECK(line_builder_append(&base, string_literal("0, ")));
            CHECK(line_builder_append(&document, is_replaced ? string_literal("1, ") : string_literal("0, ")));
        }
        sweep_pair_check(line_builder_string(&base), line_builder_string(&document), &arena, &scratch, &step_counts);
        arena_rewind(&scratch, scratch_mark);
    }
    CHECK(step_counts.single_range_count > 0 && step_counts.several_ranges_count > 0);
    printf("work limit: of %u pairs with words replaced among different words %u were compared to the end, of %u pairs with "
           "numbers replaced among equal numbers %u\n",
           round_counts.single_range_count + round_counts.several_ranges_count, round_counts.several_ranges_count,
           step_counts.single_range_count + step_counts.several_ranges_count, step_counts.several_ranges_count);
    arena_destroy(&arena);
    arena_destroy(&scratch);
}

// Fifty times what the slowest call took when it was measured, as in test_diff_intraline.cpp.
#ifdef NDEBUG
constexpr uint64_t TIME_BOUND_NANOSECONDS = 20 * 1000 * 1000;
#else
constexpr uint64_t TIME_BOUND_NANOSECONDS = 250 * 1000 * 1000;
#endif

static TestTimes intraline_measure(String base_line, String document_line, Arena *arena) {
    uint32_t repeat_count = memory_is_guarded() ? 2 : 100;
    uint64_t arena_mark = arena->used_size;
    TestTimes start = test_times_now();
    for (uint32_t repeat = 0; repeat < repeat_count; repeat += 1) {
        IntralineDiff diff = {};
        diff_intraline(base_line, document_line, arena, &diff);
        arena_rewind(arena, arena_mark);
    }
    TestTimes times = test_times_since(start);
    return {times.clock_nanoseconds / repeat_count, times.thread_nanoseconds / repeat_count};
}

// Words made so that the low 16 bits of their hash_bytes values are equal: whatever a table does
// with a hash that it cuts to its size, these words all land in one place.
static void test_words_with_colliding_hashes() {
    Arena arena = arena_create(TEST_ARENA_SIZE);
    Arena scratch = arena_create(TEST_ARENA_SIZE);
    constexpr uint32_t WORD_COUNT = 96;
    uint8_t words[WORD_COUNT][4];
    uint32_t found_count = 0;
    uint64_t wanted_bits = hash_bytes((const uint8_t *)"seed", 4) & 0xFFFF;
    for (uint32_t candidate = 0; found_count < WORD_COUNT; candidate += 1) {
        uint8_t word[4] = {(uint8_t)('a' + candidate % 26), (uint8_t)('a' + candidate / 26 % 26),
                           (uint8_t)('a' + candidate / 676 % 26), (uint8_t)(0x80 + candidate / 17576 % 96)};
        if (candidate >= 17576 * 96) word[0] = (uint8_t)(0x80 + candidate / (17576 * 96) % 96);
        if ((hash_bytes(word, 4) & 0xFFFF) != wanted_bits) continue;
        memcpy(words[found_count], word, 4);
        found_count += 1;
    }

    LineBuilder base = line_builder_create(DIFF_INTRALINE_SIZE_LIMIT, &scratch);
    LineBuilder document = line_builder_create(DIFF_INTRALINE_SIZE_LIMIT, &scratch);
    line_builder_append(&base, string_literal("old "));
    line_builder_append(&document, string_literal("new "));
    for (uint32_t index = 0; base.size + 5 <= DIFF_INTRALINE_SIZE_LIMIT - 8; index += 1) {
        line_builder_append(&base, {words[index % WORD_COUNT], 4});
        line_builder_append(&base, string_literal(" "));
        line_builder_append(&document, {words[index % WORD_COUNT], 4});
        line_builder_append(&document, string_literal(" "));
    }
    line_builder_append(&base, string_literal("then"));
    line_builder_append(&document, string_literal("now"));
    String base_line = line_builder_string(&base);
    String document_line = line_builder_string(&document);
    CHECK(pair_check(base_line, document_line, &arena, &scratch));
    IntralineDiff diff = {};
    CHECK(diff_intraline(base_line, document_line, &arena, &diff));
    // Equal words between the two changed ones may come out as changed, but never as a wrong diff.
    printf("diff_intraline, 16 KB of words with colliding hashes, first and last word changed: %u and %u ranges\n",
           diff.base_range_count, diff.document_range_count);
    arena_rewind(&arena, 0);
    TestTimes times = intraline_measure(base_line, document_line, &arena);
    printf("diff_intraline, 16 KB of words with colliding hashes: %llu ns\n", (unsigned long long)times.clock_nanoseconds);
    CHECK(memory_is_guarded() || times.thread_nanoseconds < TIME_BOUND_NANOSECONDS);

    // The same words when each stands once in a short line: all are found equal.
    base.size = 0;
    document.size = 0;
    line_builder_append(&base, string_literal("old "));
    line_builder_append(&document, string_literal("new "));
    for (uint32_t index = 0; index < 12; index += 1) {
        line_builder_append(&base, {words[index], 4});
        line_builder_append(&base, string_literal(" "));
        line_builder_append(&document, {words[index], 4});
        line_builder_append(&document, string_literal(" "));
    }
    CHECK(diff_intraline(line_builder_string(&base), line_builder_string(&document), &arena, &diff));
    CHECK(diff.base_range_count == 1 && diff.document_range_count == 1);
    CHECK(diff.base_range_count == 1 && diff.base_ranges[0].start_offset == 0 && diff.base_ranges[0].end_offset == 3);
    arena_destroy(&arena);
    arena_destroy(&scratch);
}

int32_t main() {
    test_every_short_pair();
    test_random_bytes();
    test_size_limit();
    test_arena_of_every_size();
    test_work_limit_at_every_point();
    test_words_with_colliding_hashes();
    return test_finish("diff_intraline_limits");
}
