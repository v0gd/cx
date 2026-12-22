#include <cstdio>

#include "base/memory.h"
#include "base/string.h"
#include "diff/diff.h"
#include "test.h"

constexpr uint64_t TEST_ARENA_SIZE = 16ull << 20;

// What the contract promises for any input. `scratch` must come back as it was given.
static bool pairs_are_well_formed(const DiffLinePair *pairs, uint32_t pair_count, uint32_t base_line_count,
                                  uint32_t document_line_count, uint32_t pair_capacity) {
    if (pair_count > pair_capacity || pair_count > base_line_count || pair_count > document_line_count) return false;
    for (uint32_t index = 0; index < pair_count; index += 1) {
        if (pairs[index].base_line >= base_line_count || pairs[index].document_line >= document_line_count) return false;
        if (index > 0 && pairs[index].base_line <= pairs[index - 1].base_line) return false;
        if (index > 0 && pairs[index].document_line <= pairs[index - 1].document_line) return false;
    }
    return true;
}

// Runs diff_pair_lines and checks the promises; returns INVALID_INDEX when one is broken.
static uint32_t pairing_run(const String *base_lines, uint32_t base_line_count, const String *document_lines,
                            uint32_t document_line_count, Arena *scratch, DiffLinePair *pairs, uint32_t pair_capacity) {
    uint64_t scratch_mark = scratch->used_size;
    uint32_t pair_count =
        diff_pair_lines(base_lines, base_line_count, document_lines, document_line_count, scratch, pairs, pair_capacity);
    if (scratch->used_size != scratch_mark) return INVALID_INDEX;
    if (!pairs_are_well_formed(pairs, pair_count, base_line_count, document_line_count, pair_capacity)) return INVALID_INDEX;
    return pair_count;
}

static void pairs_print(const DiffLinePair *pairs, uint32_t pair_count) {
    fprintf(stderr, "    pairs:");
    for (uint32_t index = 0; index < pair_count && index < 64; index += 1) {
        fprintf(stderr, " (%u, %u)", pairs[index].base_line, pairs[index].document_line);
    }
    fprintf(stderr, "\n");
}

constexpr uint32_t HUNK_CASE_LINE_CAPACITY = 8;

struct HunkCase {
    const char *name;
    const char *base_lines[HUNK_CASE_LINE_CAPACITY];       // ends at the first null
    const char *document_lines[HUNK_CASE_LINE_CAPACITY];
    uint32_t expected_pair_count;
    DiffLinePair expected_pairs[HUNK_CASE_LINE_CAPACITY];
};

static uint32_t hunk_case_lines(const char *const *texts, String *lines) {
    uint32_t line_count = 0;
    while (line_count < HUNK_CASE_LINE_CAPACITY && texts[line_count] != nullptr) {
        lines[line_count] = string_from_c_string(texts[line_count]);
        line_count += 1;
    }
    return line_count;
}

static void test_hand_written_hunks() {
    const HunkCase cases[] = {
        {"one line edited",
         {"    uint32_t count = array_count(items);"},
         {"    uint32_t item_count = array_count(items);"},
         1,
         {{0, 0}}},
        {"one line edited among unrelated lines",
         {"flush(output);", "    total = compute_total(items, count);", "}"},
         {"    total = compute_total(items, item_count);", "while (is_running) {"},
         1,
         {{1, 0}}},
        {"every line edited a little",
         {"int width = 10;", "int height = 20;", "return width * height;"},
         {"int width = 100;", "int height = 200;", "return width * height * depth;"},
         3,
         {{0, 0}, {1, 1}, {2, 2}}},
        {"a line added between edited lines",
         {"int width = 10;", "return width * height;"},
         {"int width = 100;", "int depth = 3;", "return width * height * depth;"},
         2,
         {{0, 0}, {1, 2}}},
        {"a line removed between edited lines",
         {"open_file(path, &file);", "check(file.is_open);", "read_file(&file, buffer, size);"},
         {"open_file(full_path, &file);", "read_file(&file, buffer, buffer_size);"},
         2,
         {{0, 0}, {2, 1}}},
        {"lines reordered: only the longer one can stay paired",
         {"count += 1;", "draw_text(list, position, text, color);"},
         {"draw_text(list, position, text, color);", "count += 1;"},
         1,
         {{1, 0}}},
        {"lines reordered that resemble each other: the longer one still stays paired with itself",
         {"first_function(argument);", "second_function(argument, other_argument);"},
         {"second_function(argument, other_argument);", "first_function(argument);"},
         1,
         {{1, 0}}},
        {"one line split into two",
         {"    result = compute(first_argument, second_argument);"},
         {"    result = compute(first_argument,", "                     second_argument);"},
         1,
         {{0, 0}}},
        {"two lines joined into one",
         {"    result = compute(first_argument,", "                     second_argument);"},
         {"    result = compute(first_argument, second_argument);"},
         1,
         {{0, 0}}},
        {"lines only added", {}, {"int width = 10;", "int height = 20;"}, 0, {}},
        {"lines only removed", {"int width = 10;", "int height = 20;"}, {}, 0, {}},
        {"unrelated lines",
         {"int width = 10;", "return compute(first);"},
         {"while (is_running) {", "    flush(output);", "}"},
         0,
         {}},
        {"blank lines among edited lines",
         {"int width = 10;", "", "return width * height;"},
         {"int width = 100;", "", "\t  ", "return width * height * depth;"},
         3,
         {{0, 0}, {1, 1}, {2, 3}}},
        {"blank lines pair with each other", {"", "  ", "\t"}, {"", "    "}, 2, {{0, 0}, {1, 1}}},
        {"blank lines do not pair with other lines", {"", "}", ""}, {"{", "  ", "x"}, 1, {{0, 1}}},
        {"a pair of blank lines gives way to a pair of lines that resemble each other",
         {"", "", "", "count = 1;"},
         {"count = 2;", "", "", ""},
         1,
         {{3, 0}}},
        {"blank lines before the edited line on one side only",
         {"", "", "draw_text(list, position, text, color);"},
         {"draw_text(list, position, text, theme_color);", "", ""},
         1,
         {{2, 0}}},
        {"three lines modified",
         {"    uint32_t count = 0;", "    for (uint32_t i = 0; i < n; i++) {", "        count += items[i].size;"},
         {"    uint64_t count = 0;", "    for (uint64_t i = 0; i < item_count; i++) {", "        total += items[i].size;"},
         3,
         {{0, 0}, {1, 1}, {2, 2}}},
        {"one modified, one replaced by an unrelated line, one unchanged",
         {"    x = compute(a, b);", "    log(x);", "    return x;"},
         {"    x = compute(a, b, c);", "    assert(x > 0);", "    return x;"},
         2,
         {{0, 0}, {2, 2}}},
        {"lines moved to the start",
         {"    open_file(path);", "    read_header(file);", "    check_version(header);"},
         {"    check_version(header);", "    open_file(path);", "    read_header(file);"},
         2,
         {{0, 1}, {1, 2}}},
        {"a line finds its old line and not a similar one in front of it",
         {"    case 1: return \"one\";", "    case 2: return \"two\";", "    case 3: return \"three\";"},
         {"    case 1: return \"uno\";", "    case 3: return \"tres\";", "    case 4: return \"cuatro\";"},
         2,
         {{0, 0}, {2, 1}}},
        {"lines sorted, one added",
         {"import os", "import sys", "import json"},
         {"import json", "import os", "import re", "import sys"},
         2,
         {{0, 1}, {1, 3}}},
        {"lines wrapped in a block",
         {"    foo();", "    bar();"},
         {"    if (is_enabled) {", "        foo();", "        bar();", "    }"},
         2,
         {{0, 1}, {1, 2}}},
        {"a block replaced by an unrelated block",
         {"    for (auto &item : items) {", "        total += item.weight;", "    return total / items.size();"},
         {"    if (!document->is_loaded) {", "        status_line_show(view, message);", "        view->is_stale = true;"},
         0,
         {}},
        {"fields of a struct",
         {"    uint32_t first_line;", "    uint32_t line_count;", "    bool is_visible;"},
         {"    uint64_t first_line;", "    uint64_t line_count;", "    uint32_t flags;", "    bool is_visible;"},
         3,
         {{0, 0}, {1, 1}, {2, 3}}},
        {"blank lines replaced by blank lines with other whitespace", {"", "", ""}, {"    ", "\t"}, 2, {{0, 0}, {1, 1}}},
        {"short lines with one byte changed", {"x = 1;", "i++;"}, {"x = 2;", "j++;"}, 2, {{0, 0}, {1, 1}}},
        {"short lines that share only their end", {"x = 1;", "i++;"}, {"y = 2;", "--j;"}, 0, {}},
        {"a blank line that got whitespace between modified lines",
         {"    int a = 1;", "", "    int b = 2;"},
         {"    int a = 10;", "    ", "    int b = 20;"},
         3,
         {{0, 0}, {1, 1}, {2, 2}}},
        {"changed indentation", {"return width * height;"}, {"\t\t    return width * height;"}, 1, {{0, 0}}},
        {"appended comment", {"count += 1;"}, {"count += 1; // the terminator of the last line"}, 1, {{0, 0}}},
        {"same closing brace", {"}"}, {"    }"}, 1, {{0, 0}}},
        {"different short lines", {"}"}, {"{"}, 0, {}},
        {"only punctuation in common", {"foo(a);"}, {"bar(b);"}, 0, {}},
        {"lines of multi-byte text",
         {"\xE5\x90\x8D\xE5\x89\x8D = \xE5\x80\xA4\xE3\x82\x92\xE8\xA8\x88\xE7\xAE\x97;"},
         {"\xE5\x90\x8D\xE5\x89\x8D = \xE6\x95\xB0\xE5\x80\xA4\xE3\x82\x92\xE8\xA8\x88\xE7\xAE\x97;"},
         1,
         {{0, 0}}},
    };
    Arena scratch = arena_create(TEST_ARENA_SIZE);
    for (const HunkCase &hunk_case : cases) {
        String base_lines[HUNK_CASE_LINE_CAPACITY] = {};
        String document_lines[HUNK_CASE_LINE_CAPACITY] = {};
        uint32_t base_line_count = hunk_case_lines(hunk_case.base_lines, base_lines);
        uint32_t document_line_count = hunk_case_lines(hunk_case.document_lines, document_lines);
        DiffLinePair pairs[HUNK_CASE_LINE_CAPACITY] = {};
        uint32_t pair_count = pairing_run(base_lines, base_line_count, document_lines, document_line_count, &scratch, pairs,
                                          HUNK_CASE_LINE_CAPACITY);
        bool is_as_expected = pair_count == hunk_case.expected_pair_count;
        for (uint32_t index = 0; is_as_expected && index < pair_count; index += 1) {
            is_as_expected = pairs[index].base_line == hunk_case.expected_pairs[index].base_line &&
                             pairs[index].document_line == hunk_case.expected_pairs[index].document_line;
        }
        CHECK(is_as_expected);
        if (!is_as_expected) {
            fprintf(stderr, "  hunk case \"%s\"\n", hunk_case.name);
            if (pair_count != INVALID_INDEX) pairs_print(pairs, pair_count);
        }
    }
    arena_destroy(&scratch);
}

// The model keeps the trigrams of a line as they are, where diff_pair_lines estimates their
// number from a signature.
struct ModelSummary {
    uint32_t *trigrams;   // ascending, each once
    uint32_t trigram_count;
};

static ModelSummary model_summary_create(String line, Arena *arena) {
    ModelSummary summary = {};
    constexpr uint32_t LINE_START = 300;
    constexpr uint32_t LINE_END = 301;
    uint32_t symbols[DIFF_PAIRING_LINE_SIZE_LIMIT + 4] = {LINE_START, LINE_START};
    uint32_t symbol_count = 2;
    for (uint64_t offset = 0; offset < line.size && offset < DIFF_PAIRING_LINE_SIZE_LIMIT; offset += 1) {
        if (line.data[offset] == ' ' || line.data[offset] == '\t') continue;
        symbols[symbol_count] = line.data[offset];
        symbol_count += 1;
    }
    if (symbol_count == 2) return summary;
    symbols[symbol_count] = LINE_END;
    symbols[symbol_count + 1] = LINE_END;
    symbol_count += 2;
    summary.trigrams = arena_allocate_array<uint32_t>(arena, symbol_count - 2);
    ASSERT(summary.trigrams != nullptr);
    for (uint32_t index = 0; index + 2 < symbol_count; index += 1) {
        uint32_t trigram = symbols[index] * 512 * 512 + symbols[index + 1] * 512 + symbols[index + 2];
        uint32_t position = summary.trigram_count;
        while (position > 0 && summary.trigrams[position - 1] > trigram) position -= 1;
        if (position > 0 && summary.trigrams[position - 1] == trigram) continue;
        memmove(summary.trigrams + position + 1, summary.trigrams + position,
                (summary.trigram_count - position) * sizeof(uint32_t));
        summary.trigrams[position] = trigram;
        summary.trigram_count += 1;
    }
    return summary;
}

static uint32_t model_shared_count(const ModelSummary *base, const ModelSummary *document) {
    uint32_t shared_count = 0;
    uint32_t base_index = 0;
    uint32_t document_index = 0;
    while (base_index < base->trigram_count && document_index < document->trigram_count) {
        if (base->trigrams[base_index] < document->trigrams[document_index]) {
            base_index += 1;
        } else if (base->trigrams[base_index] > document->trigrams[document_index]) {
            document_index += 1;
        } else {
            shared_count += 1;
            base_index += 1;
            document_index += 1;
        }
    }
    return shared_count;
}

// What a pair is worth by the exact numbers: the trigrams of the line with fewer that are shared
// less its other ones; 0 for lines that do not resemble each other.
static uint32_t model_pair_worth(const ModelSummary *base, const ModelSummary *document) {
    uint32_t shared_count = model_shared_count(base, document);
    uint32_t fewer_count = minimum(base->trigram_count, document->trigram_count);
    return 2 * shared_count > fewer_count ? 2 * shared_count - fewer_count : 0;
}

// The most that ascending pairs can be worth when only lines pair that share at least `percent` of
// the trigrams of the one that has fewer.
static uint32_t model_best_worth(const ModelSummary *base, uint32_t base_line_count, const ModelSummary *document,
                                 uint32_t document_line_count, uint32_t percent, Arena *scratch) {
    uint64_t scratch_mark = scratch->used_size;
    uint32_t column_count = document_line_count + 1;
    uint32_t *best_worths = arena_allocate_array<uint32_t>(scratch, (uint64_t)(base_line_count + 1) * column_count);
    ASSERT(best_worths != nullptr);
    for (uint32_t base_index = 1; base_index <= base_line_count; base_index += 1) {
        for (uint32_t document_index = 1; document_index <= document_line_count; document_index += 1) {
            uint32_t best_worth = maximum(best_worths[(base_index - 1) * column_count + document_index],
                                          best_worths[base_index * column_count + document_index - 1]);
            const ModelSummary *base_summary = &base[base_index - 1];
            const ModelSummary *document_summary = &document[document_index - 1];
            uint32_t fewer_count = minimum(base_summary->trigram_count, document_summary->trigram_count);
            if (100 * model_shared_count(base_summary, document_summary) >= percent * fewer_count) {
                best_worth = maximum(best_worth, best_worths[(base_index - 1) * column_count + document_index - 1] +
                                                     model_pair_worth(base_summary, document_summary));
            }
            best_worths[base_index * column_count + document_index] = best_worth;
        }
    }
    uint32_t best_worth = best_worths[base_line_count * column_count + document_line_count];
    arena_rewind(scratch, scratch_mark);
    return best_worth;
}

struct LineBuilder {
    uint8_t *bytes;
    uint64_t size;
    uint64_t capacity;
};

static void line_builder_append(LineBuilder *builder, String text) {
    uint64_t size = minimum(text.size, builder->capacity - builder->size);
    if (size > 0) memcpy(builder->bytes + builder->size, text.data, size);
    builder->size += size;
}

// One of 400 words of 3 to 10 letters; equal indices give equal words.
static void line_builder_append_word(LineBuilder *builder, uint64_t word_index) {
    uint64_t word_state = 0xabcdef + word_index % 400;
    uint8_t word[10];
    uint64_t word_size = 3 + random_next(&word_state) % 8;
    for (uint64_t index = 0; index < word_size; index += 1) word[index] = (uint8_t)('a' + random_next(&word_state) % 26);
    line_builder_append(builder, {word, word_size});
}

// A line of `word_count` random words with punctuation between them, allocated in `arena`.
static String random_line_create(uint64_t word_count, uint64_t capacity, uint64_t *random_state, Arena *arena) {
    const String separators[] = {string_literal(" "),  string_literal("("), string_literal(", "),  string_literal(" = "),
                                 string_literal(");"), string_literal("."), string_literal(" + "), string_literal("->")};
    LineBuilder builder = {arena_allocate(arena, capacity, 1), 0, capacity};
    ASSERT(builder.bytes != nullptr);
    if (random_next(random_state) % 2 == 0) line_builder_append(&builder, string_literal("    "));
    for (uint64_t index = 0; index < word_count; index += 1) {
        line_builder_append_word(&builder, random_next(random_state));
        line_builder_append(&builder, separators[random_next(random_state) % (sizeof(separators) / sizeof(separators[0]))]);
    }
    return {builder.bytes, builder.size};
}

// `line` with one in `change_divisor` of its words replaced, more or less.
static String random_line_create_edited(String line, uint64_t change_divisor, uint64_t *random_state, Arena *arena) {
    uint64_t capacity = line.size + 64;
    LineBuilder builder = {arena_allocate(arena, capacity, 1), 0, capacity};
    ASSERT(builder.bytes != nullptr);
    uint64_t offset = 0;
    while (offset < line.size) {
        uint64_t end_offset = offset;
        while (end_offset < line.size && line.data[end_offset] >= 'a' && line.data[end_offset] <= 'z') end_offset += 1;
        if (end_offset == offset) {
            line_builder_append(&builder, {line.data + offset, 1});
            offset += 1;
        } else {
            if (random_next(random_state) % change_divisor == 0) {
                line_builder_append_word(&builder, random_next(random_state));
            } else {
                line_builder_append(&builder, {line.data + offset, end_offset - offset});
            }
            offset = end_offset;
        }
    }
    return {builder.bytes, builder.size};
}

constexpr uint32_t RANDOM_HUNK_LINE_CAPACITY = 40;

// A random hunk: base lines, and document lines that are edited base lines in their order with
// lines added, removed and blank lines in between. False when the pairing breaks a promise or is
// far from what the model finds.
static bool random_hunk_check(uint64_t seed, uint64_t word_limit, Arena *scratch) {
    uint64_t random_state = seed;
    uint64_t scratch_mark = scratch->used_size;
    String base_lines[RANDOM_HUNK_LINE_CAPACITY];
    String document_lines[RANDOM_HUNK_LINE_CAPACITY];
    uint32_t base_line_count = (uint32_t)(random_next(&random_state) % (RANDOM_HUNK_LINE_CAPACITY / 2 + 1));
    uint32_t document_line_count = 0;
    uint64_t line_capacity = 16 * word_limit + 16;
    for (uint32_t index = 0; index < base_line_count; index += 1) {
        uint64_t kind = random_next(&random_state) % 16;
        base_lines[index] = kind == 0 ? String{}
                                      : random_line_create(1 + random_next(&random_state) % word_limit, line_capacity,
                                                           &random_state, scratch);
        uint64_t fate = random_next(&random_state) % 8;
        if (fate == 0) continue;
        if (fate == 1 && document_line_count < RANDOM_HUNK_LINE_CAPACITY - 1) {
            document_lines[document_line_count] =
                random_line_create(1 + random_next(&random_state) % word_limit, line_capacity, &random_state, scratch);
            document_line_count += 1;
        }
        if (fate == 2 && document_line_count < RANDOM_HUNK_LINE_CAPACITY - 1) {
            document_lines[document_line_count] = string_literal("  ");
            document_line_count += 1;
        }
        document_lines[document_line_count] =
            random_line_create_edited(base_lines[index], 2 + random_next(&random_state) % 8, &random_state, scratch);
        document_line_count += 1;
    }

    DiffLinePair pairs[RANDOM_HUNK_LINE_CAPACITY];
    uint32_t pair_count = pairing_run(base_lines, base_line_count, document_lines, document_line_count, scratch, pairs,
                                      RANDOM_HUNK_LINE_CAPACITY);
    bool is_correct = pair_count != INVALID_INDEX;
    if (is_correct) {
        ModelSummary base_summaries[RANDOM_HUNK_LINE_CAPACITY];
        ModelSummary document_summaries[RANDOM_HUNK_LINE_CAPACITY];
        for (uint32_t index = 0; index < base_line_count; index += 1) {
            base_summaries[index] = model_summary_create(base_lines[index], scratch);
        }
        for (uint32_t index = 0; index < document_line_count; index += 1) {
            document_summaries[index] = model_summary_create(document_lines[index], scratch);
        }
        // The estimate of what two lines share is off by a few trigrams, more for long lines. So a
        // pair must share clearly more than nothing, and the pairs together must be worth nearly as
        // much as the best pairing of lines that clearly resemble each other. A blank line pairs
        // with a blank line only.
        uint32_t worth = 0;
        for (uint32_t index = 0; index < pair_count; index += 1) {
            const ModelSummary *base_summary = &base_summaries[pairs[index].base_line];
            const ModelSummary *document_summary = &document_summaries[pairs[index].document_line];
            uint32_t pair_shared_count = model_shared_count(base_summary, document_summary);
            uint32_t fewer_count = minimum(base_summary->trigram_count, document_summary->trigram_count);
            if (fewer_count == 0) {
                is_correct = is_correct && base_summary->trigram_count == 0 && document_summary->trigram_count == 0;
            } else {
                is_correct = is_correct && 100 * pair_shared_count >= 30 * fewer_count;
                worth += model_pair_worth(base_summary, document_summary);
            }
        }
        uint32_t model_worth_of_clear_pairs =
            model_best_worth(base_summaries, base_line_count, document_summaries, document_line_count, 70, scratch);
        uint32_t model_worth_of_all_pairs =
            model_best_worth(base_summaries, base_line_count, document_summaries, document_line_count, 0, scratch);
        is_correct = is_correct && 100 * worth >= 90 * model_worth_of_clear_pairs && worth <= model_worth_of_all_pairs;
    }
    if (!is_correct) {
        fprintf(stderr, "  random hunk failed: seed 0x%llx, word limit %llu\n", (unsigned long long)seed,
                (unsigned long long)word_limit);
        if (pair_count != INVALID_INDEX) pairs_print(pairs, pair_count);
    }
    arena_rewind(scratch, scratch_mark);
    return is_correct;
}

static void test_random_hunks() {
    Arena scratch = arena_create(TEST_ARENA_SIZE);
    constexpr uint64_t SEED = 0x9a12;
    uint32_t round_count = memory_is_guarded() ? 3000 : 6000;
    uint32_t failure_count = 0;
    for (uint32_t round = 0; round < round_count && failure_count < 3; round += 1) {
        // Mostly lines of ordinary length; every eighth round lines up to and beyond the size limit.
        uint64_t word_limit = round % 8 == 7 ? 100 : 4 + round % 12;
        if (!random_hunk_check(SEED + round, word_limit, &scratch)) failure_count += 1;
    }
    CHECK(failure_count == 0);
    arena_destroy(&scratch);
}

struct TestHunk {
    String *base_lines;
    String *document_lines;
    DiffLinePair *pairs;
    uint32_t line_count;   // on each side
};

static TestHunk test_hunk_create(uint32_t line_count, Arena *arena) {
    TestHunk hunk = {};
    hunk.base_lines = arena_allocate_array<String>(arena, line_count);
    hunk.document_lines = arena_allocate_array<String>(arena, line_count);
    hunk.pairs = arena_allocate_array<DiffLinePair>(arena, line_count);
    ASSERT(hunk.base_lines != nullptr && hunk.document_lines != nullptr && hunk.pairs != nullptr);
    hunk.line_count = line_count;
    return hunk;
}

static bool pairs_are_diagonal(const DiffLinePair *pairs, uint32_t pair_count, uint32_t expected_pair_count) {
    if (pair_count != expected_pair_count) return false;
    for (uint32_t index = 0; index < pair_count; index += 1) {
        if (pairs[index].base_line != index || pairs[index].document_line != index) return false;
    }
    return true;
}

// Average time of one call in nanoseconds, by the clock and by the processor time of this thread.
static TestTimes pairing_measure(const TestHunk *hunk, Arena *scratch) {
    uint32_t repeat_count = memory_is_guarded() ? 1 : 20;
    TestTimes start = test_times_now();
    for (uint32_t repeat = 0; repeat < repeat_count; repeat += 1) {
        diff_pair_lines(hunk->base_lines, hunk->line_count, hunk->document_lines, hunk->line_count, scratch, hunk->pairs,
                        hunk->line_count);
    }
    TestTimes times = test_times_since(start);
    return {times.clock_nanoseconds / repeat_count, times.thread_nanoseconds / repeat_count};
}

// Fifty to seventy times what the slowest call at the limits took when it was measured (0.5 ms
// optimized, 12 ms in the debug build): only work that the limits do not bound at all gets there.
#ifdef NDEBUG
constexpr uint64_t PAIRING_TIME_BOUND_NANOSECONDS = 35 * 1000 * 1000;
#else
constexpr uint64_t PAIRING_TIME_BOUND_NANOSECONDS = 600 * 1000 * 1000;
#endif

static void pairing_report_time(const char *name, const TestHunk *hunk, Arena *scratch) {
    TestTimes times = pairing_measure(hunk, scratch);
    printf("diff_pair_lines, %s: %llu ns\n", name, (unsigned long long)times.clock_nanoseconds);
    CHECK(memory_is_guarded() || times.thread_nanoseconds < PAIRING_TIME_BOUND_NANOSECONDS);
}

// Lines of `word_count` random words each; the document lines are the base lines with about one
// word in `change_divisor` replaced, or unrelated lines when it is 0.
static TestHunk test_hunk_create_random(uint32_t line_count, uint64_t word_count, uint64_t change_divisor, uint64_t seed,
                                        Arena *arena) {
    TestHunk hunk = test_hunk_create(line_count, arena);
    uint64_t random_state = seed;
    for (uint32_t index = 0; index < line_count; index += 1) {
        hunk.base_lines[index] = random_line_create(word_count, DIFF_PAIRING_LINE_SIZE_LIMIT, &random_state, arena);
        hunk.document_lines[index] =
            change_divisor == 0 ? random_line_create(word_count, DIFF_PAIRING_LINE_SIZE_LIMIT, &random_state, arena)
                                : random_line_create_edited(hunk.base_lines[index], change_divisor, &random_state, arena);
        hunk.document_lines[index].size = minimum<uint64_t>(hunk.document_lines[index].size, DIFF_PAIRING_LINE_SIZE_LIMIT);
    }
    return hunk;
}

// Every document line becomes its base line with a comment appended, which surely resembles it.
static void test_hunk_set_commented(TestHunk *hunk, Arena *arena) {
    for (uint32_t index = 0; index < hunk->line_count; index += 1) {
        StringBuilder builder = string_builder_create(hunk->base_lines[index].size + 16, arena);
        string_builder_append(&builder, hunk->base_lines[index]);
        string_builder_append(&builder, string_literal(" // edited"));
        hunk->document_lines[index] = string_builder_string(&builder);
    }
}

static void test_scratch() {
    Arena arena = arena_create(TEST_ARENA_SIZE);
    Arena scratch = arena_create(TEST_ARENA_SIZE);
    TestHunk hunk = test_hunk_create_random(DIFF_PAIRING_LINE_LIMIT, 100, 8, 0x5c7a, &arena);
    CHECK(pairing_run(hunk.base_lines, hunk.line_count, hunk.document_lines, hunk.line_count, &scratch, hunk.pairs,
                      hunk.line_count) == hunk.line_count);

    // The smallest free size with which the largest hunk is paired; with less, nothing is paired.
    uint64_t low = 0;
    uint64_t high = scratch.reserved_size;
    while (low < high) {
        uint64_t free_size = low + (high - low) / 2;
        uint64_t filled_size = scratch.reserved_size - free_size;
        CHECK(arena_allocate(&scratch, filled_size, 1) != nullptr);
        uint32_t pair_count = pairing_run(hunk.base_lines, hunk.line_count, hunk.document_lines, hunk.line_count, &scratch,
                                          hunk.pairs, hunk.line_count);
        CHECK(pair_count == 0 || pair_count == hunk.line_count);
        CHECK(scratch.used_size == filled_size);
        if (pair_count == hunk.line_count) {
            high = free_size;
        } else {
            low = free_size + 1;
        }
        arena_rewind(&scratch, 0);
    }
    printf("diff_pair_lines, scratch needed at the limits: %llu bytes of %llu\n", (unsigned long long)low,
           (unsigned long long)DIFF_PAIRING_SCRATCH_SIZE);
    CHECK(low <= DIFF_PAIRING_SCRATCH_SIZE);

    CHECK(arena_allocate(&scratch, scratch.reserved_size - DIFF_PAIRING_SCRATCH_SIZE, 1) != nullptr);
    CHECK(pairing_run(hunk.base_lines, hunk.line_count, hunk.document_lines, hunk.line_count, &scratch, hunk.pairs,
                      hunk.line_count) == hunk.line_count);
    arena_rewind(&scratch, 0);

    CHECK(arena_allocate(&scratch, scratch.reserved_size, 1) != nullptr);
    CHECK(pairing_run(hunk.base_lines, 1, hunk.document_lines, 1, &scratch, hunk.pairs, 1) == 0);
    arena_destroy(&scratch);
    arena_destroy(&arena);
}

static void test_pair_capacity() {
    Arena arena = arena_create(TEST_ARENA_SIZE);
    Arena scratch = arena_create(TEST_ARENA_SIZE);
    TestHunk hunk = test_hunk_create_random(12, 8, 8, 0xca9a, &arena);
    hunk.document_lines[3] = string_literal("nothing like the base line");
    hunk.base_lines[7] = String{};
    DiffLinePair all_pairs[12];
    uint32_t all_pair_count = pairing_run(hunk.base_lines, 12, hunk.document_lines, 12, &scratch, all_pairs, 12);
    CHECK(all_pair_count == 10);
    for (uint32_t pair_capacity = 0; pair_capacity <= 14; pair_capacity += 1) {
        // Two more slots than the capacity given, to see that they are left alone.
        DiffLinePair pairs[16];
        memset(pairs, 0xEE, sizeof(pairs));
        uint32_t pair_count = pairing_run(hunk.base_lines, 12, hunk.document_lines, 12, &scratch, pairs, pair_capacity);
        CHECK(pair_count == minimum(pair_capacity, all_pair_count));
        for (uint32_t index = 0; index < pair_count && pair_count != INVALID_INDEX; index += 1) {
            CHECK(pairs[index].base_line == all_pairs[index].base_line &&
                  pairs[index].document_line == all_pairs[index].document_line);
        }
        CHECK(pairs[pair_capacity].base_line == 0xEEEEEEEE && pairs[pair_capacity + 1].document_line == 0xEEEEEEEE);
    }
    CHECK(diff_pair_lines(hunk.base_lines, 12, hunk.document_lines, 12, &scratch, nullptr, 0) == 0);
    CHECK(diff_pair_lines(nullptr, 0, hunk.document_lines, 12, &scratch, all_pairs, 12) == 0);
    CHECK(diff_pair_lines(hunk.base_lines, 12, nullptr, 0, &scratch, all_pairs, 12) == 0);
    arena_destroy(&scratch);
    arena_destroy(&arena);
}

static void test_line_limit() {
    Arena arena = arena_create(TEST_ARENA_SIZE);
    Arena scratch = arena_create(TEST_ARENA_SIZE);
    TestHunk hunk = test_hunk_create_random(DIFF_PAIRING_LINE_LIMIT + 1, 6, 6, 0x11317, &arena);
    test_hunk_set_commented(&hunk, &arena);
    uint32_t limit = DIFF_PAIRING_LINE_LIMIT;
    CHECK(pairs_are_diagonal(
        hunk.pairs, pairing_run(hunk.base_lines, limit, hunk.document_lines, limit, &scratch, hunk.pairs, limit), limit));
    CHECK(pairing_run(hunk.base_lines, limit + 1, hunk.document_lines, limit, &scratch, hunk.pairs, limit) == 0);
    CHECK(pairing_run(hunk.base_lines, limit, hunk.document_lines, limit + 1, &scratch, hunk.pairs, limit) == 0);
    CHECK(pairing_run(hunk.base_lines, UINT32_MAX, hunk.document_lines, 1, &scratch, hunk.pairs, limit) == 0);
    CHECK(pairing_run(hunk.base_lines, 1, hunk.document_lines, UINT32_MAX, &scratch, hunk.pairs, limit) == 0);
    CHECK(pairing_run(hunk.base_lines, 1, hunk.document_lines, limit, &scratch, hunk.pairs, limit) == 1);
    CHECK(pairing_run(hunk.base_lines, limit, hunk.document_lines, 1, &scratch, hunk.pairs, limit) == 1);
    arena_destroy(&scratch);
    arena_destroy(&arena);
}

// Only the leading DIFF_PAIRING_LINE_SIZE_LIMIT bytes of a line count.
static void test_line_size_limit() {
    Arena arena = arena_create(TEST_ARENA_SIZE);
    Arena scratch = arena_create(TEST_ARENA_SIZE);
    uint64_t random_state = 0x512;
    String start = random_line_create(100, DIFF_PAIRING_LINE_SIZE_LIMIT, &random_state, &arena);
    String other_start = random_line_create(100, DIFF_PAIRING_LINE_SIZE_LIMIT, &random_state, &arena);
    String rest = random_line_create(100, DIFF_PAIRING_LINE_SIZE_LIMIT, &random_state, &arena);
    String other_rest = random_line_create(100, DIFF_PAIRING_LINE_SIZE_LIMIT, &random_state, &arena);
    CHECK(start.size == DIFF_PAIRING_LINE_SIZE_LIMIT && other_start.size == DIFF_PAIRING_LINE_SIZE_LIMIT);

    StringBuilder same_start = string_builder_create(2 * DIFF_PAIRING_LINE_SIZE_LIMIT, &arena);
    string_builder_append(&same_start, start);
    string_builder_append(&same_start, rest);
    StringBuilder same_start_other_rest = string_builder_create(2 * DIFF_PAIRING_LINE_SIZE_LIMIT, &arena);
    string_builder_append(&same_start_other_rest, start);
    string_builder_append(&same_start_other_rest, other_rest);
    StringBuilder other_start_same_rest = string_builder_create(2 * DIFF_PAIRING_LINE_SIZE_LIMIT, &arena);
    string_builder_append(&other_start_same_rest, other_start);
    string_builder_append(&other_start_same_rest, rest);

    String base_line = string_builder_string(&same_start);
    String document_line = string_builder_string(&same_start_other_rest);
    DiffLinePair pair = {};
    CHECK(pairing_run(&base_line, 1, &document_line, 1, &scratch, &pair, 1) == 1);
    document_line = string_builder_string(&other_start_same_rest);
    CHECK(pairing_run(&base_line, 1, &document_line, 1, &scratch, &pair, 1) == 0);
    arena_destroy(&scratch);
    arena_destroy(&arena);
}

static void test_pathological_identical_bytes() {
    Arena arena = arena_create(TEST_ARENA_SIZE);
    Arena scratch = arena_create(TEST_ARENA_SIZE);
    TestHunk hunk = test_hunk_create(DIFF_PAIRING_LINE_LIMIT, &arena);
    uint8_t *bytes = arena_allocate(&arena, DIFF_PAIRING_LINE_SIZE_LIMIT, 1);
    memset(bytes, 'a', DIFF_PAIRING_LINE_SIZE_LIMIT);
    for (uint32_t index = 0; index < hunk.line_count; index += 1) {
        hunk.base_lines[index] = {bytes, DIFF_PAIRING_LINE_SIZE_LIMIT};
        hunk.document_lines[index] = {bytes, DIFF_PAIRING_LINE_SIZE_LIMIT};
    }
    // Every base line resembles every document line equally.
    uint32_t pair_count = pairing_run(hunk.base_lines, hunk.line_count, hunk.document_lines, hunk.line_count, &scratch,
                                      hunk.pairs, hunk.line_count);
    CHECK(pairs_are_diagonal(hunk.pairs, pair_count, hunk.line_count));
    pairing_report_time("256 by 256 lines of 512 identical bytes", &hunk, &scratch);

    // Fewer document lines: each still finds a base line, in order.
    pair_count =
        pairing_run(hunk.base_lines, hunk.line_count, hunk.document_lines, 10, &scratch, hunk.pairs, hunk.line_count);
    CHECK(pair_count == 10);
    arena_destroy(&scratch);
    arena_destroy(&arena);
}

static void test_pathological_empty_lines() {
    Arena arena = arena_create(TEST_ARENA_SIZE);
    Arena scratch = arena_create(TEST_ARENA_SIZE);
    TestHunk hunk = test_hunk_create(DIFF_PAIRING_LINE_LIMIT, &arena);
    // Blank lines pair with each other, in their order.
    CHECK(pairs_are_diagonal(hunk.pairs,
                             pairing_run(hunk.base_lines, hunk.line_count, hunk.document_lines, hunk.line_count, &scratch,
                                         hunk.pairs, hunk.line_count),
                             hunk.line_count));
    pairing_report_time("256 by 256 empty lines", &hunk, &scratch);

    // Lines of spaces and tab characters are as blank as empty ones.
    uint8_t *bytes = arena_allocate(&arena, DIFF_PAIRING_LINE_SIZE_LIMIT, 1);
    memset(bytes, ' ', DIFF_PAIRING_LINE_SIZE_LIMIT);
    bytes[100] = '\t';
    for (uint32_t index = 0; index < hunk.line_count; index += 1) {
        hunk.base_lines[index] = {bytes, DIFF_PAIRING_LINE_SIZE_LIMIT};
        hunk.document_lines[index] = {bytes, index};
    }
    CHECK(pairs_are_diagonal(hunk.pairs,
                             pairing_run(hunk.base_lines, hunk.line_count, hunk.document_lines, hunk.line_count, &scratch,
                                         hunk.pairs, hunk.line_count),
                             hunk.line_count));
    pairing_report_time("256 by 256 lines of spaces", &hunk, &scratch);
    arena_destroy(&scratch);
    arena_destroy(&arena);
}

static void test_pathological_different_lines() {
    Arena arena = arena_create(TEST_ARENA_SIZE);
    Arena scratch = arena_create(TEST_ARENA_SIZE);
    TestHunk hunk = test_hunk_create(DIFF_PAIRING_LINE_LIMIT, &arena);
    uint64_t random_state = 0xd1ff;
    for (uint32_t index = 0; index < 2 * hunk.line_count; index += 1) {
        uint8_t *bytes = arena_allocate(&arena, DIFF_PAIRING_LINE_SIZE_LIMIT, 1);
        for (uint32_t offset = 0; offset < DIFF_PAIRING_LINE_SIZE_LIMIT; offset += 1)
            bytes[offset] = (uint8_t)random_next(&random_state);
        String *lines = index % 2 == 0 ? hunk.base_lines : hunk.document_lines;
        lines[index / 2] = {bytes, DIFF_PAIRING_LINE_SIZE_LIMIT};
    }
    CHECK(pairing_run(hunk.base_lines, hunk.line_count, hunk.document_lines, hunk.line_count, &scratch, hunk.pairs,
                      hunk.line_count) == 0);
    pairing_report_time("256 by 256 lines of 512 random bytes that all differ", &hunk, &scratch);

    // Lines of words that all differ from each other, except that each document line is a base
    // line with a few words replaced: every line finds its own.
    TestHunk edited = test_hunk_create_random(DIFF_PAIRING_LINE_LIMIT, 100, 6, 0xed17, &arena);
    uint32_t pair_count = pairing_run(edited.base_lines, edited.line_count, edited.document_lines, edited.line_count,
                                      &scratch, edited.pairs, edited.line_count);
    CHECK(pairs_are_diagonal(edited.pairs, pair_count, edited.line_count));
    pairing_report_time("256 by 256 lines of 512 bytes, each edited", &edited, &scratch);

    TestHunk typical = test_hunk_create_random(8, 10, 5, 0x7791, &arena);
    test_hunk_set_commented(&typical, &arena);
    pair_count = pairing_run(typical.base_lines, typical.line_count, typical.document_lines, typical.line_count, &scratch,
                             typical.pairs, typical.line_count);
    CHECK(pairs_are_diagonal(typical.pairs, pair_count, typical.line_count));
    pairing_report_time("8 by 8 lines of about 80 bytes, each with a comment appended", &typical, &scratch);
    arena_destroy(&scratch);
    arena_destroy(&arena);
}

// A line of `size` bytes other than spaces and tab characters of which every trigram but those at
// its end sets a bit in the same 64-bit word of the signature. The hash is copied from
// diff_pairing.cpp: when it changes there, these lines are no longer crafted and the test below
// says so.
static String colliding_line_create(uint64_t size, uint64_t *random_state, Arena *arena) {
    constexpr uint32_t LINE_START = 256;
    constexpr uint32_t SIGNATURE_WORD = 5;
    uint8_t *bytes = arena_allocate(arena, size, 1);
    ASSERT(bytes != nullptr);
    uint32_t trigram = (LINE_START << 9) | LINE_START;
    for (uint64_t offset = 0; offset < size; offset += 1) {
        uint32_t first_candidate = (uint32_t)(random_next(random_state) % 256);
        uint32_t chosen = '#';
        for (uint32_t step = 0; step < 256; step += 1) {
            uint32_t candidate = (first_candidate + step) % 256;
            uint32_t candidate_trigram = ((trigram << 9) | candidate) & ((1u << 27) - 1);
            uint64_t bit = (candidate_trigram * 0x9E3779B97F4A7C15ull) >> 54;
            if (candidate != ' ' && candidate != '\t' && bit / 64 == SIGNATURE_WORD) {
                chosen = candidate;
                break;
            }
        }
        bytes[offset] = (uint8_t)chosen;
        trigram = ((trigram << 9) | chosen) & ((1u << 27) - 1);
    }
    return {bytes, size};
}

// Lines built so that the signature holds almost nothing of them: every line fills the same 64
// bits. They cost what other lines cost, and the pairs are well formed; lines that share nothing
// are taken for the same line, which is what the estimate gives up.
static void test_pathological_colliding_trigrams() {
    Arena arena = arena_create(TEST_ARENA_SIZE);
    Arena scratch = arena_create(TEST_ARENA_SIZE);
    TestHunk hunk = test_hunk_create(DIFF_PAIRING_LINE_LIMIT, &arena);
    uint64_t random_state = 0xc0111de;
    for (uint32_t index = 0; index < hunk.line_count; index += 1) {
        hunk.base_lines[index] = colliding_line_create(DIFF_PAIRING_LINE_SIZE_LIMIT, &random_state, &arena);
        hunk.document_lines[index] = colliding_line_create(DIFF_PAIRING_LINE_SIZE_LIMIT, &random_state, &arena);
    }
    ModelSummary base_summary = model_summary_create(hunk.base_lines[0], &arena);
    ModelSummary document_summary = model_summary_create(hunk.document_lines[0], &arena);
    CHECK(base_summary.trigram_count > 400 && document_summary.trigram_count > 400);
    CHECK(model_shared_count(&base_summary, &document_summary) < 50);

    uint32_t pair_count = pairing_run(hunk.base_lines, hunk.line_count, hunk.document_lines, hunk.line_count, &scratch,
                                      hunk.pairs, hunk.line_count);
    CHECK(pair_count != INVALID_INDEX);
    printf("diff_pair_lines, 256 by 256 unrelated lines whose trigrams collide in the signature: %u pairs\n", pair_count);
    CHECK(pair_count > 0);
    pairing_report_time("256 by 256 lines of 512 bytes whose trigrams collide in the signature", &hunk, &scratch);
    arena_destroy(&scratch);
    arena_destroy(&arena);
}

int32_t main() {
    test_hand_written_hunks();
    test_random_hunks();
    test_scratch();
    test_pair_capacity();
    test_line_limit();
    test_line_size_limit();
    test_pathological_identical_bytes();
    test_pathological_colliding_trigrams();
    test_pathological_empty_lines();
    test_pathological_different_lines();
    return test_finish("diff_pairing");
}
