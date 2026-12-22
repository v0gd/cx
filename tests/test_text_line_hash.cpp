#include <cstdio>

#include "base/memory.h"
#include "base/string.h"
#include "test.h"
#include "text/document.h"
#include "text/line_hash.h"

#ifdef NDEBUG
constexpr bool IS_OPTIMIZED_BUILD = true;
#else
constexpr bool IS_OPTIMIZED_BUILD = false;
#endif

constexpr uint64_t TEST_SECRET = 0x5eed5eed5eed5eedull;
constexpr uint64_t HASH_LIMIT = 32ull << 20;

// The construction of line_hash.cpp written a second time from its description, for a line that
// is in memory as a whole: no state between calls, no buffering.
static uint64_t reference_key(uint64_t secret, uint64_t key_index) {
    uint64_t value = secret + (key_index + 1) * 0x9e3779b97f4a7c15ull;
    value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ull;
    value = (value ^ (value >> 27)) * 0x94d049bb133111ebull;
    return value ^ (value >> 31);
}

static uint64_t reference_fold(uint64_t first_factor, uint64_t second_factor) {
    __uint128_t product = (__uint128_t)first_factor * second_factor;
    return (uint64_t)product ^ (uint64_t)(product >> 64);
}

static uint64_t reference_rotate(uint64_t value) {
    return (value << 29) | (value >> 35);
}

static uint64_t reference_line_hash(uint64_t secret, String content) {
    uint64_t keys[8];
    for (uint64_t key_index = 0; key_index < 8; key_index += 1) keys[key_index] = reference_key(secret, key_index);
    keys[2] |= 1;
    keys[5] |= 1;
    keys[7] |= 1;
    uint64_t state = keys[3];
    for (uint64_t offset = 0; offset < content.size; offset += 16) {
        uint8_t block[16] = {};
        memcpy(block, content.data + offset, minimum<uint64_t>(16, content.size - offset));
        uint64_t words[2] = {};
        for (uint32_t byte_index = 0; byte_index < 16; byte_index += 1)
            words[byte_index / 8] |= (uint64_t)block[byte_index] << (8 * (byte_index % 8));
        state = (reference_rotate(state) ^ reference_fold(words[0] + keys[0], words[1] + keys[1])) * keys[2];
    }
    state = (reference_rotate(state) ^ content.size) * keys[2];
    state = reference_fold(state ^ keys[4], keys[5]);
    return reference_fold(state ^ keys[6], keys[7]);
}

struct LineTexts {
    Array<uint8_t> text;
    Array<uint64_t> expected;
    Array<uint64_t> hashes;
    Array<uint8_t> scratch_bytes;
    uint64_t random_state;
};

static LineTexts texts;

// One hash per line by the plainest scan there is: cut at every '\n', drop one '\r' in front of it.
static void expect_line_hashes(String text, Array<uint64_t> *expected) {
    array_clear(expected);
    uint64_t line_start = 0;
    for (uint64_t offset = 0; offset <= text.size; offset += 1) {
        if (offset < text.size && text.data[offset] != '\n') continue;
        uint64_t content_end = offset;
        if (offset < text.size && content_end > line_start && text.data[content_end - 1] == '\r') content_end -= 1;
        *array_append(expected) = line_hash({text.data + line_start, content_end - line_start});
        line_start = offset + 1;
    }
}

static bool hashes_equal(const Array<uint64_t> *a, const Array<uint64_t> *b) {
    return a->count == b->count && (a->count == 0 || memcmp(a->items, b->items, a->count * sizeof(uint64_t)) == 0);
}

static void fill_text(uint8_t *bytes, uint64_t size, uint64_t line_terminator_percent, uint64_t *random_state) {
    for (uint64_t offset = 0; offset < size; offset += 1) {
        uint64_t roll = random_next(random_state) % 100;
        if (roll < line_terminator_percent) {
            bytes[offset] = roll % 2 == 0 ? '\n' : '\r';
        } else {
            bytes[offset] = (uint8_t)(roll % 7 == 0 ? random_next(random_state) % 256 : 'a' + roll % 26);
        }
    }
}

// The text hashed through a snapshot of the document and line by line, against `texts.expected`.
static void check_document_hashes(const Document *document, Arena *arena) {
    DocumentSnapshot snapshot;
    arena_rewind(arena, 0);
    CHECK(document_snapshot_create(&snapshot, document, arena));
    array_clear(&texts.hashes);
    CHECK(document_snapshot_hash_lines(&snapshot, &texts.hashes, nullptr));
    CHECK(hashes_equal(&texts.hashes, &texts.expected));
    CHECK(document_line_count(document) == texts.expected.count);
    if (document_line_count(document) != texts.expected.count) return;
    uint64_t mismatch_count = 0;
    uint64_t stride = texts.expected.count > 20000 ? 1 + random_next(&texts.random_state) % 50 : 1;
    for (uint64_t line = 0; line < texts.expected.count; line += stride) {
        if (document_hash_line(document, line) != texts.expected.items[line]) mismatch_count += 1;
    }
    if (document_hash_line(document, texts.expected.count - 1) != texts.expected.items[texts.expected.count - 1])
        mismatch_count += 1;
    CHECK(mismatch_count == 0);
}

// Builds `text` in an empty document from runs inserted in random order; a run ends behind every
// second '\r' so that many "\r\n" lie in two pieces.
static void document_assemble(Document *document, String text, uint64_t run_size_limit, uint64_t *random_state) {
    constexpr uint64_t RUN_LIMIT = 4096;
    static uint64_t run_starts[RUN_LIMIT + 1];
    static bool is_inserted[RUN_LIMIT];
    uint64_t run_count = 0;
    uint64_t offset = 0;
    while (offset < text.size && run_count + 1 < RUN_LIMIT) {
        run_starts[run_count] = offset;
        run_count += 1;
        uint64_t run_end = minimum(text.size, offset + 1 + random_next(random_state) % run_size_limit);
        for (uint64_t scanned = offset; scanned + 1 < run_end; scanned += 1) {
            if (text.data[scanned] == '\r' && random_next(random_state) % 2 == 0) run_end = scanned + 1;
        }
        offset = run_end;
    }
    if (offset < text.size) {
        run_starts[run_count] = offset;
        run_count += 1;
    }
    run_starts[run_count] = text.size;
    memset(is_inserted, 0, sizeof(is_inserted));
    for (uint64_t inserted_count = 0; inserted_count < run_count; inserted_count += 1) {
        uint64_t run = random_next(random_state) % run_count;
        while (is_inserted[run]) run = (run + 1) % run_count;
        uint64_t document_offset = 0;
        for (uint64_t earlier = 0; earlier < run; earlier += 1) {
            if (is_inserted[earlier]) document_offset += run_starts[earlier + 1] - run_starts[earlier];
        }
        DocumentEdit edit = {document_offset, 0, {text.data + run_starts[run], run_starts[run + 1] - run_starts[run]}};
        CHECK(document_apply_edits(document, &edit, 1, inserted_count / 3));
        is_inserted[run] = true;
    }
}

// The same text reached by different edit histories hashes the same, line for line.
static void test_edit_histories(uint64_t seed, uint64_t size, uint64_t line_terminator_percent) {
    texts.random_state = seed;
    array_clear(&texts.text);
    uint8_t *bytes = array_append(&texts.text, size);
    fill_text(bytes, size, line_terminator_percent, &texts.random_state);
    String text = {bytes, size};
    expect_line_hashes(text, &texts.expected);
    array_clear(&texts.hashes);
    CHECK(text_hash_lines(text, &texts.hashes, nullptr));
    CHECK(hashes_equal(&texts.hashes, &texts.expected));
    Arena arena = arena_create(64ull << 20);

    Document document;
    CHECK(document_create(&document, text, 0, nullptr));
    check_document_hashes(&document, &arena);
    document_destroy(&document);

    CHECK(document_create(&document, {}, 0, nullptr));
    document_assemble(&document, text, 1 + random_next(&texts.random_state) % 300, &texts.random_state);
    check_document_hashes(&document, &arena);
    // Back through a part of the history and forward again: other trees, the same text at the end.
    uint64_t group = 0;
    for (uint32_t repeat = 0; repeat < 20; repeat += 1) document_undo(&document, UINT64_MAX, &group);
    while (document_redo(&document, 7, &group) != DocumentUndoResult::NothingToDo) {}
    check_document_hashes(&document, &arena);
    document_destroy(&document);

    // The text with other bytes scattered through it, which are then removed one run at a time.
    array_clear(&texts.scratch_bytes);
    uint64_t cluttered_size = size + size / 8 + 16;
    uint8_t *cluttered = array_append(&texts.scratch_bytes, cluttered_size);
    uint64_t cluttered_offset = 0;
    constexpr uint64_t CLUTTER_LIMIT = 8192;
    static uint64_t clutter_offsets[CLUTTER_LIMIT];
    static uint64_t clutter_sizes[CLUTTER_LIMIT];
    uint64_t clutter_count = 0;
    for (uint64_t offset = 0; offset <= size; offset += 1) {
        bool is_split_line_terminator = offset > 0 && offset < size && bytes[offset - 1] == '\r' && bytes[offset] == '\n';
        if (clutter_count < CLUTTER_LIMIT && cluttered_offset + 4 + (size - offset) <= cluttered_size &&
            random_next(&texts.random_state) % (is_split_line_terminator ? 2 : 97) == 0) {
            clutter_offsets[clutter_count] = offset;
            clutter_sizes[clutter_count] = 1 + random_next(&texts.random_state) % 3;
            memcpy(cluttered + cluttered_offset, "\r\n\r", clutter_sizes[clutter_count]);
            cluttered_offset += clutter_sizes[clutter_count];
            clutter_count += 1;
        }
        if (offset < size) {
            cluttered[cluttered_offset] = bytes[offset];
            cluttered_offset += 1;
        }
    }
    CHECK(document_create(&document, {cluttered, cluttered_offset}, 0, nullptr));
    for (uint64_t index = clutter_count; index > 0; index -= 1) {
        uint64_t clutter_before_size = 0;
        for (uint64_t earlier = 0; earlier + 1 < index; earlier += 1) clutter_before_size += clutter_sizes[earlier];
        DocumentEdit edit = {clutter_offsets[index - 1] + clutter_before_size, clutter_sizes[index - 1], {}};
        CHECK(document_apply_edits(&document, &edit, 1, index));
    }
    CHECK(document.size == size);
    check_document_hashes(&document, &arena);
    document_destroy(&document);
    arena_destroy(&arena);
}

static void test_reference() {
    uint64_t random_state = 100;
    uint8_t bytes[300];
    uint64_t mismatch_count = 0;
    for (uint64_t size = 0; size <= sizeof(bytes); size += 1) {
        for (uint64_t offset = 0; offset < size; offset += 1) bytes[offset] = (uint8_t)random_next(&random_state);
        if (line_hash({bytes, size}) != reference_line_hash(TEST_SECRET, {bytes, size})) mismatch_count += 1;
    }
    CHECK(mismatch_count == 0);
    CHECK(line_hash({}) == reference_line_hash(TEST_SECRET, {}));
    // Zero bytes at the end are content, not padding.
    memset(bytes, 0, sizeof(bytes));
    for (uint64_t size = 0; size < 40; size += 1) CHECK(line_hash({bytes, size}) != line_hash({bytes, size + 1}));
}

static uint64_t document_line_hash_after(const char *original, const char *inserted, uint64_t offset, uint64_t line) {
    Document document;
    CHECK(document_create(&document, string_from_c_string(original), 0, nullptr));
    DocumentEdit edit = {offset, 0, string_from_c_string(inserted)};
    CHECK(document_apply_edits(&document, &edit, 1, 0));
    uint64_t hash = document_hash_line(&document, line);
    Arena arena = arena_create(1 << 16);
    DocumentSnapshot snapshot;
    CHECK(document_snapshot_create(&snapshot, &document, &arena));
    array_clear(&texts.hashes);
    CHECK(document_snapshot_hash_lines(&snapshot, &texts.hashes, nullptr));
    CHECK(texts.hashes.count == document_line_count(&document) && texts.hashes.items[line] == hash);
    arena_destroy(&arena);
    document_destroy(&document);
    return hash;
}

static void test_line_terminators() {
    uint64_t hash_a = line_hash(string_literal("a"));
    uint64_t hash_a_return = line_hash(string_literal("a\r"));
    uint64_t hash_b = line_hash(string_literal("b"));
    uint64_t hash_empty = line_hash({});
    CHECK(hash_a != hash_a_return && hash_a != hash_b && hash_a != hash_empty);

    array_clear(&texts.hashes);
    CHECK(text_hash_lines(string_literal("a\nb\r\na\r\r\na\rb\n\r\n\r"), &texts.hashes, nullptr));
    CHECK(texts.hashes.count == 6);
    CHECK(texts.hashes.items[0] == hash_a && texts.hashes.items[1] == hash_b && texts.hashes.items[2] == hash_a_return);
    CHECK(texts.hashes.items[3] == line_hash(string_literal("a\rb")) && texts.hashes.items[4] == hash_empty);
    CHECK(texts.hashes.items[5] == line_hash(string_literal("\r")));
    array_clear(&texts.hashes);
    CHECK(text_hash_lines({}, &texts.hashes, nullptr) && texts.hashes.count == 1 && texts.hashes.items[0] == hash_empty);

    // "\r\n" in two pieces is one line terminator.
    CHECK(document_line_hash_after("a\r", "\nb", 2, 0) == hash_a);
    CHECK(document_line_hash_after("a\r", "\nb", 2, 1) == hash_b);
    CHECK(document_line_hash_after("\nb", "a\r", 0, 0) == hash_a);
    CHECK(document_line_hash_after("a\r\nb", "\r", 1, 0) == hash_a_return);
    // A '\r' that no '\n' follows is content: at the end of the text, of a piece, in front of another '\r'.
    CHECK(document_line_hash_after("a", "\r", 1, 0) == hash_a_return);
    CHECK(document_line_hash_after("a\r", "b", 2, 0) == line_hash(string_literal("a\rb")));
    CHECK(document_line_hash_after("a\r", "\r\n", 2, 0) == hash_a_return);
    CHECK(document_line_hash_after("\n", "\r", 0, 0) == hash_empty);
    CHECK(document_line_hash_after("\n", "\r", 1, 1) == line_hash(string_literal("\r")));
    CHECK(document_line_hash_after("b\n\r", "a", 2, 1) == hash_a_return);
}

// Lines of megabytes, larger than the steps in which text is hashed, with '\r' on both sides of a
// step boundary, hashed whole, through pieces of odd sizes, and by the reference.
static void test_huge_lines() {
    uint64_t random_state = 101;
    uint64_t step_size = 1ull << 20;
    uint64_t first_size = 5 * step_size;
    uint64_t second_size = 3 * step_size + 7;
    array_clear(&texts.text);
    uint8_t *bytes = array_append(&texts.text, first_size + second_size + 6);
    for (uint64_t offset = 0; offset < texts.text.count; offset += 1)
        bytes[offset] = (uint8_t)('a' + random_next(&random_state) % 26);
    bytes[step_size - 1] = '\r';
    bytes[2 * step_size - 1] = '\r';
    bytes[2 * step_size] = '\r';
    bytes[first_size - 1] = '\r';
    bytes[first_size] = '\n';
    bytes[first_size + 1] = 'x';
    bytes[first_size + 2] = '\r';
    bytes[first_size + 3] = '\n';
    bytes[texts.text.count - 2] = '\r';
    bytes[texts.text.count - 1] = '\r';
    String text = {bytes, texts.text.count};
    String first = {bytes, first_size - 1};
    String third = {bytes + first_size + 4, text.size - first_size - 4};

    array_clear(&texts.hashes);
    CHECK(text_hash_lines(text, &texts.hashes, nullptr));
    CHECK(texts.hashes.count == 3);
    CHECK(texts.hashes.items[0] == line_hash(first) && texts.hashes.items[0] == reference_line_hash(TEST_SECRET, first));
    CHECK(texts.hashes.items[1] == line_hash(string_literal("x")));
    CHECK(texts.hashes.items[2] == line_hash(third) && texts.hashes.items[2] == reference_line_hash(TEST_SECRET, third));
    expect_line_hashes(text, &texts.expected);
    CHECK(hashes_equal(&texts.hashes, &texts.expected));

    Arena arena = arena_create(64ull << 20);
    Document document;
    for (uint64_t run_size_limit = 3; run_size_limit <= 300000; run_size_limit *= 100) {
        CHECK(document_create(&document, {}, 0, nullptr));
        // The first megabytes in runs of the given size, the rest in one piece.
        uint64_t assembled_size = minimum(text.size, run_size_limit * 1500);
        document_assemble(&document, {text.data, assembled_size}, run_size_limit, &random_state);
        DocumentEdit edit = {assembled_size, 0, {text.data + assembled_size, text.size - assembled_size}};
        CHECK(document_apply_edits(&document, &edit, 1, 0));
        CHECK(document.size == text.size);
        check_document_hashes(&document, &arena);
        document_destroy(&document);
    }
    arena_destroy(&arena);
}

static void test_full_and_cancelled() {
    String text = string_literal("one\ntwo\r\nthree\nfour");
    expect_line_hashes(text, &texts.expected);
    Document document;
    CHECK(document_create(&document, text, 0, nullptr));
    Arena arena = arena_create(1 << 16);
    DocumentSnapshot snapshot;
    CHECK(document_snapshot_create(&snapshot, &document, &arena));

    for (uint64_t capacity = 0; capacity <= 5; capacity += 1) {
        for (uint32_t source = 0; source < 2; source += 1) {
            Array<uint64_t> hashes = array_create<uint64_t>(capacity + 1);
            *array_append(&hashes) = 77;
            bool is_complete = source == 0 ? text_hash_lines(text, &hashes, nullptr)
                                           : document_snapshot_hash_lines(&snapshot, &hashes, nullptr);
            CHECK(is_complete == (capacity >= 4));
            CHECK(hashes.count == minimum<uint64_t>(capacity, 4) + 1 && hashes.items[0] == 77);
            CHECK(memcmp(hashes.items + 1, texts.expected.items, (hashes.count - 1) * sizeof(uint64_t)) == 0);
            array_destroy(&hashes);
        }
    }

    JobControl control = {};
    array_clear(&texts.hashes);
    CHECK(text_hash_lines(text, &texts.hashes, &control) && control.done_size.load() == text.size);
    control.done_size.store(0);
    array_clear(&texts.hashes);
    CHECK(document_snapshot_hash_lines(&snapshot, &texts.hashes, &control) && control.done_size.load() == text.size);
    control.is_cancel_requested.store(true);
    array_clear(&texts.hashes);
    CHECK(!text_hash_lines(text, &texts.hashes, &control) && texts.hashes.count == 0);
    CHECK(!document_snapshot_hash_lines(&snapshot, &texts.hashes, &control) && texts.hashes.count == 0);
    arena_destroy(&arena);
    document_destroy(&document);
}

// Flipping any one bit of a line must flip every bit of the hash about half of the time.
static void test_avalanche() {
    const uint64_t sizes[] = {1, 2, 3, 7, 8, 9, 15, 16, 17, 24, 31, 32, 33, 40, 47, 48, 100, 257};
    uint64_t sample_count = IS_OPTIMIZED_BUILD ? 2000 : 250;
    uint64_t random_state = 102;
    uint8_t line[257];
    double worst_deviation = 0;
    uint64_t flipped_bit_count = 0;
    uint64_t hash_pair_count = 0;
    bool is_every_bit_pair_fair = true;
    for (uint64_t size_index = 0; size_index < sizeof(sizes) / sizeof(sizes[0]); size_index += 1) {
        uint64_t size = sizes[size_index];
        // Seven standard deviations of a fair coin thrown once per different pair of lines: a
        // line of one byte has only 128 pairs that differ in a given bit.
        double tolerance = 7.0 * 0.5 / __builtin_sqrt((double)(size == 1 ? 128 : sample_count));
        for (uint64_t bit = 0; bit < size * 8; bit += 1) {
            uint64_t flip_counts[64] = {};
            for (uint64_t sample = 0; sample < sample_count; sample += 1) {
                for (uint64_t offset = 0; offset < size; offset += 8) {
                    uint64_t word = random_next(&random_state);
                    memcpy(line + offset, &word, minimum<uint64_t>(8, size - offset));
                }
                uint64_t hash = line_hash({line, size});
                line[bit / 8] ^= (uint8_t)(1 << (bit % 8));
                uint64_t difference = hash ^ line_hash({line, size});
                for (uint32_t hash_bit = 0; hash_bit < 64; hash_bit += 1)
                    flip_counts[hash_bit] += (difference >> hash_bit) & 1;
                flipped_bit_count += (uint64_t)__builtin_popcountll(difference);
            }
            hash_pair_count += sample_count;
            for (uint32_t hash_bit = 0; hash_bit < 64; hash_bit += 1) {
                double deviation = (double)flip_counts[hash_bit] / (double)sample_count - 0.5;
                deviation = deviation < 0 ? -deviation : deviation;
                is_every_bit_pair_fair = is_every_bit_pair_fair && deviation < tolerance;
                if (size > 1) worst_deviation = maximum(worst_deviation, deviation);
            }
        }
    }
    double mean_flipped_bit_count = (double)flipped_bit_count / (double)hash_pair_count;
    printf(
        "avalanche: %llu line pairs, %.3f of 64 hash bits flip on average; the least fair of all pairs of a line bit and a hash bit "
        "flips with probability 0.5 +- %.4f (%llu samples each)\n",
        (unsigned long long)hash_pair_count, mean_flipped_bit_count, worst_deviation, (unsigned long long)sample_count);
    CHECK(is_every_bit_pair_fair);
    CHECK(mean_flipped_bit_count > 31.9 && mean_flipped_bit_count < 32.1);
}

// Equal keys among `keys`, counted as the pairs a hash table would see: a run of n equal keys is n - 1.
static uint64_t count_repeated_keys(uint64_t *keys, uint32_t *values, uint64_t count, Arena *scratch) {
    sort_pairs_by_key(keys, values, count, scratch);
    uint64_t repeated_count = 0;
    for (uint64_t index = 1; index < count; index += 1) {
        if (keys[index] == keys[index - 1]) repeated_count += 1;
    }
    return repeated_count;
}

static bool is_near(double value, double expected, double standard_deviation) {
    double difference = value - expected;
    return (difference < 0 ? -difference : difference) <= 6.0 * standard_deviation + 5.0;
}

// Millions of different lines that resemble each other: counters as text and as bytes behind
// zeros, and runs of one byte. No two may collide, and every slice of the hash must behave like
// random bits.
static void test_collisions_and_distribution() {
    uint64_t line_count = IS_OPTIMIZED_BUILD ? 4000000 : 400000;
    array_clear(&texts.hashes);
    uint64_t *hashes = array_append(&texts.hashes, line_count);
    uint8_t line[4096];
    for (uint64_t index = 0; index < line_count; index += 1) {
        uint64_t size = 0;
        if (index < 4096) {
            memset(line, 'a', index);
            size = index;
        } else if (index % 2 == 0) {
            size = (uint64_t)snprintf((char *)line, sizeof(line), "line %llu", (unsigned long long)index);
        } else {
            size = 8 + index % 57;
            memset(line, 0, size);
            memcpy(line + size - 8, &index, 8);
        }
        hashes[index] = line_hash({line, size});
    }

    uint64_t bit_counts[64] = {};
    static uint32_t low_bucket_counts[1 << 16];
    static uint32_t high_bucket_counts[1 << 16];
    memset(low_bucket_counts, 0, sizeof(low_bucket_counts));
    memset(high_bucket_counts, 0, sizeof(high_bucket_counts));
    for (uint64_t index = 0; index < line_count; index += 1) {
        for (uint32_t bit = 0; bit < 64; bit += 1) bit_counts[bit] += (hashes[index] >> bit) & 1;
        low_bucket_counts[hashes[index] & 0xffff] += 1;
        high_bucket_counts[hashes[index] >> 48] += 1;
    }
    double count = (double)line_count;
    bool is_every_bit_balanced = true;
    for (uint32_t bit = 0; bit < 64; bit += 1) {
        is_every_bit_balanced =
            is_every_bit_balanced && is_near((double)bit_counts[bit], count / 2, __builtin_sqrt(count) / 2);
    }
    CHECK(is_every_bit_balanced);
    double expected_bucket_count = count / 65536.0;
    double low_chi_square = 0;
    double high_chi_square = 0;
    for (uint32_t bucket = 0; bucket < 65536; bucket += 1) {
        double low_difference = (double)low_bucket_counts[bucket] - expected_bucket_count;
        double high_difference = (double)high_bucket_counts[bucket] - expected_bucket_count;
        low_chi_square += low_difference * low_difference / expected_bucket_count;
        high_chi_square += high_difference * high_difference / expected_bucket_count;
    }
    CHECK(is_near(low_chi_square, 65535.0, __builtin_sqrt(2.0 * 65535.0)));
    CHECK(is_near(high_chi_square, 65535.0, __builtin_sqrt(2.0 * 65535.0)));

    Arena scratch = arena_create(line_count * 12 + (1 << 16));
    Array<uint64_t> keys = array_create<uint64_t>(line_count);
    Array<uint32_t> values = array_create<uint32_t>(line_count);
    array_append(&keys, line_count);
    array_append(&values, line_count);
    memcpy(keys.items, hashes, line_count * sizeof(uint64_t));
    uint64_t collision_count = count_repeated_keys(keys.items, values.items, line_count, &scratch);
    CHECK(collision_count == 0);
    // Among n random 32-bit values about n * n / 2^33 repeat.
    double expected_repeated_count = count * count / 8589934592.0;
    uint64_t repeated_counts[3];
    for (uint32_t slice = 0; slice < 3; slice += 1) {
        for (uint64_t index = 0; index < line_count; index += 1)
            keys.items[index] = (hashes[index] >> (16 * slice)) & 0xffffffffull;
        repeated_counts[slice] = count_repeated_keys(keys.items, values.items, line_count, &scratch);
        CHECK(is_near((double)repeated_counts[slice], expected_repeated_count, __builtin_sqrt(expected_repeated_count)));
    }
    printf(
        "collisions: %llu among %llu lines; of their 32-bit slices %llu, %llu and %llu repeat (%.0f expected); chi-square of 65536 buckets %.0f and %.0f\n",
        (unsigned long long)collision_count, (unsigned long long)line_count, (unsigned long long)repeated_counts[0],
        (unsigned long long)repeated_counts[1], (unsigned long long)repeated_counts[2], expected_repeated_count,
        low_chi_square, high_chi_square);
    array_destroy(&keys);
    array_destroy(&values);
    arena_destroy(&scratch);
}

// The hashes of the same lines under different secrets, also secrets that differ in one bit, have
// nothing to do with each other.
static void test_secrets() {
    constexpr uint64_t LINE_COUNT = 100000;
    constexpr uint32_t SECRET_COUNT = 4;
    const uint64_t secrets[SECRET_COUNT] = {TEST_SECRET, TEST_SECRET ^ 1, TEST_SECRET ^ (1ull << 63), 0};
    static uint64_t hashes[SECRET_COUNT][LINE_COUNT];
    uint8_t line[80];
    for (uint32_t secret_index = 0; secret_index < SECRET_COUNT; secret_index += 1) {
        line_hash_set_secret(secrets[secret_index]);
        uint64_t random_state = 103;
        uint64_t mismatch_count = 0;
        for (uint64_t index = 0; index < LINE_COUNT; index += 1) {
            // Long enough that no two lines are equal, which would count one answer many times.
            uint64_t size = 8 + random_next(&random_state) % (sizeof(line) - 7);
            for (uint64_t offset = 0; offset < size; offset += 1) line[offset] = (uint8_t)random_next(&random_state);
            hashes[secret_index][index] = line_hash({line, size});
            if (index % 1000 == 0 && hashes[secret_index][index] != reference_line_hash(secrets[secret_index], {line, size}))
                mismatch_count += 1;
        }
        CHECK(mismatch_count == 0);
    }
    line_hash_set_secret(TEST_SECRET);

    for (uint32_t first = 0; first < SECRET_COUNT; first += 1) {
        for (uint32_t second = first + 1; second < SECRET_COUNT; second += 1) {
            uint64_t difference_counts[64] = {};
            uint64_t equal_count = 0;
            uint64_t related_count = 0;
            for (uint64_t index = 0; index < LINE_COUNT; index += 1) {
                uint64_t first_hash = hashes[first][index];
                uint64_t second_hash = hashes[second][index];
                if (first_hash == second_hash) equal_count += 1;
                for (uint32_t bit = 0; bit < 64; bit += 1) difference_counts[bit] += ((first_hash ^ second_hash) >> bit) & 1;
                if (index == 0) continue;
                // Neither the difference nor the xor of two lines' hashes survives a change of the secret.
                uint64_t previous_first_hash = hashes[first][index - 1];
                uint64_t previous_second_hash = hashes[second][index - 1];
                if ((first_hash ^ previous_first_hash) == (second_hash ^ previous_second_hash) ||
                    first_hash - previous_first_hash == second_hash - previous_second_hash ||
                    (first_hash < previous_first_hash) != (second_hash < previous_second_hash)) {
                    related_count += 1;
                }
            }
            bool is_every_bit_independent = true;
            for (uint32_t bit = 0; bit < 64; bit += 1) {
                is_every_bit_independent =
                    is_every_bit_independent &&
                    is_near((double)difference_counts[bit], LINE_COUNT / 2.0, __builtin_sqrt((double)LINE_COUNT) / 2);
            }
            CHECK(equal_count == 0 && is_every_bit_independent);
            // The order of two hashes agrees under both secrets for half of the pairs.
            CHECK(is_near((double)related_count, LINE_COUNT / 2.0, __builtin_sqrt((double)LINE_COUNT) / 2));
        }
    }
}

// Short texts in two pieces cut at every offset, and in three pieces cut at every pair of offsets:
// every "\r\n" is split once, and so is every 16-byte block of every line.
static void test_every_split() {
    uint64_t random_state = 105;
    Arena arena = arena_create(1 << 20);
    uint8_t text_bytes[80];
    uint8_t outer_bytes[80];
    const uint8_t alphabet[8] = {'\n', '\r', '\r', 0, 'a', 'b', 0xC3, ' '};
    uint64_t mismatch_count = 0;
    uint64_t document_count = 0;
    for (uint64_t text_index = 0; text_index < 40; text_index += 1) {
        uint64_t size = text_index < 8 ? text_index : 9 + random_next(&random_state) % 60;
        // Few line terminators in every other text, so that lines are longer than the blocks of the hash.
        uint64_t letter_percent = text_index % 2 == 0 ? 30 : 92;
        for (uint64_t offset = 0; offset < size; offset += 1) {
            bool is_letter = random_next(&random_state) % 100 < letter_percent;
            text_bytes[offset] =
                is_letter ? (uint8_t)('c' + random_next(&random_state) % 20) : alphabet[random_next(&random_state) % 8];
        }
        String text = {text_bytes, size};
        expect_line_hashes(text, &texts.expected);
        // The oracle itself against the second writing of the construction, line by line.
        uint64_t line_start = 0;
        uint64_t line = 0;
        for (uint64_t offset = 0; offset <= size; offset += 1) {
            if (offset < size && text_bytes[offset] != '\n') continue;
            uint64_t content_end =
                offset < size && offset > line_start && text_bytes[offset - 1] == '\r' ? offset - 1 : offset;
            if (texts.expected.items[line] !=
                reference_line_hash(TEST_SECRET, {text_bytes + line_start, content_end - line_start}))
                mismatch_count += 1;
            line_start = offset + 1;
            line += 1;
        }
        array_clear(&texts.hashes);
        if (!text_hash_lines(text, &texts.hashes, nullptr) || !hashes_equal(&texts.hashes, &texts.expected))
            mismatch_count += 1;

        constexpr uint64_t THREE_PIECE_SIZE_LIMIT = 40;
        for (uint64_t first_cut = 0; first_cut <= size; first_cut += 1) {
            for (uint64_t second_cut = first_cut; second_cut <= size; second_cut += 1) {
                if (second_cut < size && size > THREE_PIECE_SIZE_LIMIT) continue;
                // The original is the text without [first_cut, second_cut), which is inserted in a second step.
                memcpy(outer_bytes, text_bytes, first_cut);
                memcpy(outer_bytes + first_cut, text_bytes + second_cut, size - second_cut);
                Document document;
                CHECK(document_create(&document, {outer_bytes, size - (second_cut - first_cut)}, 0, nullptr));
                DocumentEdit edit = {first_cut, 0, {text_bytes + first_cut, second_cut - first_cut}};
                CHECK(document_apply_edits(&document, &edit, 1, 0));
                DocumentSnapshot snapshot;
                arena_rewind(&arena, 0);
                CHECK(document_snapshot_create(&snapshot, &document, &arena));
                array_clear(&texts.hashes);
                if (!document_snapshot_hash_lines(&snapshot, &texts.hashes, nullptr) ||
                    !hashes_equal(&texts.hashes, &texts.expected)) {
                    mismatch_count += 1;
                }
                for (uint64_t document_line = 0;
                     document_line < texts.expected.count && document_line < document_line_count(&document);
                     document_line += 1) {
                    if (document_hash_line(&document, document_line) != texts.expected.items[document_line])
                        mismatch_count += 1;
                }
                document_destroy(&document);
                document_count += 1;
            }
        }
    }
    CHECK(mismatch_count == 0);
    CHECK(document_count > 5000);
    arena_destroy(&arena);
}

// Lines that a hash built with a mistake would confuse without anyone knowing the secret: zero
// bytes against the padding of the last block, sizes that differ by whole blocks, the same blocks
// in another order, a block repeated. All of them differ, so all hashes must, under several secrets.
static void test_structured_lines() {
    constexpr uint64_t BLOCK_SIZE = 16;
    constexpr uint64_t BLOCK_KIND_COUNT = 4;
    constexpr uint64_t SEQUENCE_BLOCK_LIMIT = 5;
    uint8_t blocks[BLOCK_KIND_COUNT][BLOCK_SIZE] = {};
    memcpy(blocks[1], "0123456789abcdef", BLOCK_SIZE);
    memcpy(blocks[2], "89abcdef01234567", BLOCK_SIZE);
    memset(blocks[3], 0xFF, BLOCK_SIZE);
    Array<uint64_t> keys = array_create<uint64_t>(1 << 20);
    Array<uint32_t> values = array_create<uint32_t>(1 << 20);
    Arena scratch = arena_create(16ull << 20);
    uint8_t line[SEQUENCE_BLOCK_LIMIT * BLOCK_SIZE + BLOCK_SIZE];
    const uint64_t secrets[5] = {TEST_SECRET, 0, 1, UINT64_MAX, 0x0123456789abcdefull};
    for (uint32_t secret_index = 0; secret_index < 5; secret_index += 1) {
        line_hash_set_secret(secrets[secret_index]);
        array_clear(&keys);
        // Every sequence of up to five blocks of four kinds, whole and with each cut of its last block.
        // A cut that only drops zero bytes leaves the padded blocks as they were.
        uint64_t sequence_count = 1;
        for (uint64_t block_count = 1; block_count <= SEQUENCE_BLOCK_LIMIT; block_count += 1) {
            sequence_count *= BLOCK_KIND_COUNT;
            for (uint64_t sequence = 0; sequence < sequence_count; sequence += 1) {
                uint64_t digits = sequence;
                for (uint64_t block = 0; block < block_count; block += 1) {
                    memcpy(line + block * BLOCK_SIZE, blocks[digits % BLOCK_KIND_COUNT], BLOCK_SIZE);
                    digits /= BLOCK_KIND_COUNT;
                }
                for (uint64_t cut_size = 0; cut_size < BLOCK_SIZE; cut_size += block_count <= 3 ? 1 : 5) {
                    *array_append(&keys) = line_hash({line, block_count * BLOCK_SIZE - cut_size});
                }
            }
        }
        *array_append(&keys) = line_hash({});
        // Zero bytes only, far more than the sequences above reach.
        static uint8_t zeros[1 << 16];
        for (uint64_t size = SEQUENCE_BLOCK_LIMIT * BLOCK_SIZE + 1; size <= sizeof(zeros); size += size < 4096 ? 1 : 16) {
            *array_append(&keys) = line_hash({zeros, size});
        }
        uint64_t line_count = keys.count;
        array_clear(&values);
        array_append(&values, line_count);
        CHECK(line_count > 14000);
        CHECK(count_repeated_keys(keys.items, values.items, line_count, &scratch) == 0);
    }
    line_hash_set_secret(TEST_SECRET);
    arena_destroy(&scratch);
    array_destroy(&values);
    array_destroy(&keys);
}

static double megabytes_per_second(uint64_t size, uint64_t nanoseconds) {
    return (double)size / 1048576.0 / ((double)nanoseconds / 1e9);
}

// The best of three runs of one of the two functions over the whole text.
static double measure_hash_lines(String text, const DocumentSnapshot *snapshot, uint64_t expected_line_count) {
    uint64_t best_nanoseconds = UINT64_MAX;
    for (uint32_t repeat = 0; repeat < 3; repeat += 1) {
        array_clear(&texts.hashes);
        uint64_t time_before = time_now_nanoseconds();
        bool is_complete = snapshot != nullptr ? document_snapshot_hash_lines(snapshot, &texts.hashes, nullptr)
                                               : text_hash_lines(text, &texts.hashes, nullptr);
        best_nanoseconds = minimum(best_nanoseconds, time_now_nanoseconds() - time_before);
        CHECK(is_complete && texts.hashes.count == expected_line_count);
    }
    return megabytes_per_second(text.size, best_nanoseconds);
}

static void measure_hashing() {
    uint64_t size = 256ull << 20;
    uint64_t line_size = 40;
    array_clear(&texts.text);
    uint8_t *bytes = array_append(&texts.text, size);
    Arena arena = arena_create(64ull << 20);
    Document document;
    DocumentSnapshot snapshot;

    for (uint32_t shape = 0; shape < 2; shape += 1) {
        uint64_t line_count = 1;
        if (shape == 0) {
            for (uint64_t offset = 0; offset < size; offset += 1)
                bytes[offset] = offset % line_size == line_size - 1 ? (uint8_t)'\n' : (uint8_t)('a' + offset % 23);
            line_count = size / line_size + 1;
        } else {
            for (uint64_t offset = 0; offset < size; offset += 1) bytes[offset] = (uint8_t)('a' + offset % 23);
        }
        String text = {bytes, size};
        double text_speed = measure_hash_lines(text, nullptr, line_count);
        uint64_t first_hash = texts.hashes.items[0];

        CHECK(document_create(&document, text, 0, nullptr));
        arena_rewind(&arena, 0);
        CHECK(document_snapshot_create(&snapshot, &document, &arena));
        double snapshot_speed = measure_hash_lines(text, &snapshot, line_count);
        CHECK(texts.hashes.items[0] == first_hash);

        // The same text in a quarter of a million pieces: a byte removed and inserted again at 131072 places.
        Array<DocumentEdit> edits = array_create<DocumentEdit>(DOCUMENT_EDITS_PER_CALL_LIMIT);
        array_append(&edits, DOCUMENT_EDITS_PER_CALL_LIMIT);
        for (uint64_t call = 0; call < 2; call += 1) {
            for (uint64_t index = 0; index < DOCUMENT_EDITS_PER_CALL_LIMIT; index += 1) {
                uint64_t offset = index * 4000 + call * 2000 + 17;
                edits.items[index] = {offset, 1, {bytes + offset, 1}};
            }
            CHECK(document_apply_edits(&document, edits.items, DOCUMENT_EDITS_PER_CALL_LIMIT, call));
        }
        arena_rewind(&arena, 0);
        CHECK(document_snapshot_create(&snapshot, &document, &arena));
        double pieces_speed = measure_hash_lines(text, &snapshot, line_count);
        CHECK(texts.hashes.items[0] == first_hash);

        uint64_t query_count = shape == 0 ? 1000000 : 3;
        uint64_t random_state = 104;
        uint64_t hash_sum = 0;
        uint64_t time_before = time_now_nanoseconds();
        for (uint64_t index = 0; index < query_count; index += 1)
            hash_sum += document_hash_line(&document, random_next(&random_state) % line_count);
        uint64_t line_nanoseconds = (time_now_nanoseconds() - time_before) / query_count;
        CHECK(hash_sum != 0);
        printf(
            "measure: %s: text_hash_lines %.0f MB/s, document_snapshot_hash_lines %.0f MB/s in one piece and %.0f MB/s in %llu pieces, "
            "document_hash_line %llu ns per line\n",
            shape == 0 ? "256 MB of 40-byte lines" : "one line of 256 MB", text_speed, snapshot_speed, pieces_speed,
            (unsigned long long)snapshot.piece_count, (unsigned long long)line_nanoseconds);
        array_destroy(&edits);
        document_destroy(&document);
    }
    arena_destroy(&arena);
}

int32_t main() {
    // Before the first call the secret is 0.
    CHECK(line_hash(string_literal("no secret yet")) == reference_line_hash(0, string_literal("no secret yet")));
    line_hash_set_secret(TEST_SECRET);
    texts.text = array_create<uint8_t>(512ull << 20);
    texts.expected = array_create<uint64_t>(HASH_LIMIT);
    texts.hashes = array_create<uint64_t>(HASH_LIMIT);
    texts.scratch_bytes = array_create<uint8_t>(512ull << 20);

    test_reference();
    test_line_terminators();
    test_huge_lines();
    test_full_and_cancelled();
    test_every_split();
    test_structured_lines();
    test_avalanche();
    test_collisions_and_distribution();
    test_secrets();
    // Texts of a few bytes to 120 KB: mostly line terminators, ordinary lines, long lines.
    uint64_t history_count = IS_OPTIMIZED_BUILD ? 60 : 12;
    for (uint64_t seed = 1; seed <= history_count; seed += 1) {
        test_edit_histories(seed, seed % 5 == 0 ? seed : 2000 * seed, seed % 3 == 0 ? 60 : (seed % 3 == 1 ? 8 : 1));
    }
    if (IS_OPTIMIZED_BUILD && !memory_is_guarded()) measure_hashing();

    array_destroy(&texts.text);
    array_destroy(&texts.expected);
    array_destroy(&texts.hashes);
    array_destroy(&texts.scratch_bytes);
    return test_finish("text_line_hash");
}
